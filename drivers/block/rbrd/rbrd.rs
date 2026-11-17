// SPDX-License-Identifier: GPL-2.0

//! A RAM backed block device driver written in Rust.
//!
//! The driver is based on the Rust null block driver and works like the C
//! `brd` driver: every device stores its contents in pages that are allocated
//! on the first write to them. Unlike `brd`, the pages are tracked in a flat
//! array with one slot per page of the device, allocated when the device is
//! created, instead of in an XArray. Reads of never written areas return
//! zeroes. Discards free whole pages.
//!
//! Devices are created through configfs:
//!
//! ```text
//! mkdir /sys/kernel/config/rbrd/rram0
//! echo 512 > /sys/kernel/config/rbrd/rram0/size     # MiB
//! echo 1 > /sys/kernel/config/rbrd/rram0/power      # creates /dev/rram0
//! ```
//!
//! The contents of a device are lost when it is powered off.

mod configfs;

use kernel::{
    bindings,
    block::{
        self,
        bio::Segment,
        mq::{
            self,
            gen_disk::{
                self,
                GenDisk, //
            },
            Command,
            Operations,
            TagSet, //
        }, //
    },
    page::{
        Page,
        PagePrivateBitGuard,
        PAGE_SHIFT,
        PAGE_SIZE, //
    },
    prelude::*,
    sync::{
        aref::ARef,
        atomic::{
            Acquire,
            Atomic,
            Full,
            Relaxed, //
        },
        Arc, //
    }, //
};

use core::ptr::{
    self,
    NonNull, //
};

module! {
    type: RamDiskModule,
    name: "rbrd",
    authors: ["Vitaly Wool"],
    description: "Rust RAM backed block device driver",
    license: "GPL v2",
}

#[pin_data]
struct RamDiskModule {
    #[pin]
    configfs_subsystem: kernel::configfs::Subsystem<configfs::Config>,
}

impl kernel::InPlaceModule for RamDiskModule {
    fn init(_module: &'static ThisModule) -> impl PinInit<Self, Error> {
        pr_info!("Rust RAM block driver loaded\n");

        try_pin_init!(Self {
            configfs_subsystem <- configfs::subsystem(),
        })
    }
}

/// Maximum size of a single discard request.
///
/// Discards are processed in atomic context, page by page. Bound the amount of
/// work done per request; larger discards are split by the block layer.
const MAX_DISCARD_SECTORS: u32 = (128 << 20) >> block::SECTOR_SHIFT;

/// GFP flags for allocations in the I/O path, which must not sleep.
fn io_gfp() -> kernel::alloc::Flags {
    GFP_NOWAIT | __GFP_NOWARN
}

struct RamDisk;

impl RamDisk {
    fn new(name: &CStr, block_size: u32, capacity_mib: u64) -> Result<GenDisk<Self>> {
        if capacity_mib == 0 {
            return Err(EINVAL);
        }

        let capacity_sectors = capacity_mib
            .checked_mul(1 << (20 - block::SECTOR_SHIFT))
            .ok_or(EINVAL)?;
        let nr_pages = usize::try_from(capacity_mib)?
            .checked_mul((1 << 20) / PAGE_SIZE)
            .ok_or(EINVAL)?;

        // One hardware queue per CPU. Besides avoiding contention on a single
        // hardware context, this keeps blk-mq from attaching the mq-deadline
        // scheduler, which it does by default for single queue devices.
        //
        // Requests are completed within `queue_rq()`, which releases their tag
        // right away, so only a few tags per queue are ever in use at once. A
        // small depth keeps the requests preallocated for every queue cheap.
        let tagset = Arc::pin_init(TagSet::new(kernel::cpu::nr_cpu_ids(), 32, 1), GFP_KERNEL)?;
        let storage = KBox::try_pin_init(Storage::new(nr_pages), GFP_KERNEL)?;

        gen_disk::GenDiskBuilder::new()
            .capacity_sectors(capacity_sectors)
            .logical_block_size(block_size)?
            .physical_block_size(block_size)?
            .max_hw_discard_sectors(MAX_DISCARD_SECTORS)
            .discard_granularity(PAGE_SIZE as u32)
            .build(fmt!("{}", name.to_str()?), tagset, storage)
    }
}

/// A flat array of page slots, one per page of the device.
///
/// Each slot is either null or holds a pointer obtained from
/// [`Page::into_raw`], i.e. owns one reference to that page.
struct PageArray(KVVec<Atomic<*mut bindings::page>>);

impl PageArray {
    fn new(nr_pages: usize) -> Result<Self> {
        let mut slots = KVVec::with_capacity(nr_pages, GFP_KERNEL)?;
        for _ in 0..nr_pages {
            // Cannot fail: the capacity was reserved above.
            slots.push(Atomic::new(ptr::null_mut()), GFP_KERNEL)?;
        }
        Ok(Self(slots))
    }

    fn slot(&self, index: usize) -> Option<&Atomic<*mut bindings::page>> {
        self.0.get(index)
    }
}

impl Drop for PageArray {
    fn drop(&mut self) {
        for slot in self.0.iter() {
            if let Some(ptr) = NonNull::new(slot.xchg(ptr::null_mut(), Relaxed)) {
                // SAFETY: Non-null slots hold pointers from `Page::into_raw`
                // and own the reference they stand for, which we take back.
                drop(unsafe { Page::from_raw(ptr) });
            }
        }
    }
}

/// The backing store of a RAM disk.
///
/// Slot `n` of `pages` holds the page for bytes `n * PAGE_SIZE .. (n + 1) *
/// PAGE_SIZE` of the device, or null if it was never written or since
/// discarded.
///
/// The slot array is allocated up front and lives as long as the device, so,
/// unlike the nodes of an XArray, it never needs RCU protection, and no lock is
/// taken to look up, insert or remove a page: [`Self::lookup_page`] is an
/// atomic load followed by a speculative reference (see [`Page::try_get_raw`]),
/// [`Self::try_insert_page`] a compare-and-exchange on an empty slot, and
/// [`Self::discard`] an exchange with null. The price is 8 bytes of slot per
/// page of capacity, whether or not it is ever written.
///
/// Rust's raw page access requires that a page is not read and written, or
/// written twice, concurrently, a guarantee the C `brd` driver does not itself
/// provide for overlapping I/O. A bit spinlock in `page->private` of each
/// backing page provides it here (see [`Storage::lock_copy`]). It is held only
/// for the duration of a single copy, never while looking up, allocating or
/// removing a page.
#[pin_data]
struct Storage {
    pages: PageArray,
}

/// The bit of `page->private` that serializes copies to and from a backing
/// page.
const PAGE_COPY_LOCK_BIT: u32 = 0;

impl Storage {
    /// Locks the copy lock of a backing page.
    fn lock_copy(page: &Page) -> PagePrivateBitGuard<'_, PAGE_COPY_LOCK_BIT> {
        // SAFETY: Backing pages are allocated by this driver with
        // `Page::alloc_page` and never handed to anybody else, and their
        // `private` field is only used for this lock.
        unsafe { page.lock_private_bit::<PAGE_COPY_LOCK_BIT>() }
    }

    fn new(nr_pages: usize) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            pages: PageArray::new(nr_pages)?,
        })
    }

    /// Looks up the page for `index`, without taking any lock.
    ///
    /// Takes a reference on the page in the slot with an operation that fails
    /// if the page's reference count has already reached zero, i.e. if a
    /// concurrent [`Self::discard`] already released it, and then re-reads the
    /// slot to confirm it still holds the same page, retrying otherwise:
    /// without that check, a page that was concurrently discarded and whose
    /// memory was reused for something else in the meantime could be mistaken
    /// for one that is still ours. See [`Page::try_get_raw`] for more on why
    /// this is safe.
    fn lookup_page(&self, index: usize) -> Option<Page> {
        let slot = self.pages.slot(index)?;

        loop {
            let ptr = NonNull::new(slot.load(Acquire))?;

            // SAFETY: Every non-null pointer stored in a slot came from
            // `Page::into_raw`, i.e. is a `struct page` pointer; `struct page`
            // objects are never freed or reused for anything else, so `ptr`
            // always points at a valid one, whether or not it is (still)
            // actually owned by this slot.
            let Some(page) = (unsafe { Page::try_get_raw(ptr) }) else {
                // The page's last reference was already dropped concurrently.
                return None;
            };

            if slot.load(Relaxed) == ptr.as_ptr() {
                return Some(page);
            }

            // The slot was concurrently emptied, or now holds a different
            // page; `page` is not (or no longer) ours to use. Drop our
            // reference and retry.
            drop(page);
        }
    }

    /// Allocates a page and installs it at `index` if the slot is still empty.
    ///
    /// Returns `None` if another writer installed a page there first, in which
    /// case the caller looks it up again.
    fn try_insert_page(&self, index: usize) -> Result<Option<Page>> {
        let slot = self.pages.slot(index).ok_or(EIO)?;
        let page = Page::alloc_page(io_gfp() | __GFP_ZERO | __GFP_HIGHMEM)?;
        // Take our own reference before handing ownership of `page` to the
        // slot, which keeps the other one.
        let ours = page.get();
        let ptr = page.into_raw();

        // `Full` ordering publishes the zeroed page contents along with the
        // pointer, pairing with the `Acquire` load in `lookup_page()`.
        if slot.cmpxchg(ptr::null_mut(), ptr.as_ptr(), Full).is_ok() {
            return Ok(Some(ours));
        }

        drop(ours);
        // SAFETY: `ptr` came from `into_raw` above and was not stored, so we
        // still own the reference it stands for.
        drop(unsafe { Page::from_raw(ptr) });
        Ok(None)
    }

    /// Transfer all data of `rq` between the request buffers and the backing
    /// store.
    fn transfer(&self, rq: &mq::Request<RamDisk>, write: bool) -> Result {
        for bio in rq.bio_iter() {
            for segment in bio.segment_iter() {
                self.transfer_segment(&segment, write)?;
            }
        }
        Ok(())
    }

    /// Transfer one segment, splitting it where it crosses a page boundary of
    /// the backing store.
    fn transfer_segment(&self, segment: &Segment<'_>, write: bool) -> Result {
        let start = segment.sector() << block::SECTOR_SHIFT;
        let mut done = 0;

        // The block layer never issues I/O beyond the capacity of the device,
        // which the array covers in full; check it once per segment.
        if !segment.is_empty() {
            let last = (start + segment.len() as u64 - 1) >> PAGE_SHIFT;
            if usize::try_from(last)? >= self.pages.0.len() {
                return Err(EIO);
            }
        }

        while done < segment.len() {
            let pos = start + done as u64;
            let index = usize::try_from(pos >> PAGE_SHIFT)?;
            let page_off = (pos as usize) & (PAGE_SIZE - 1);
            let len = (segment.len() - done).min(PAGE_SIZE - page_off);

            if write {
                self.write_chunk(segment, done, index, page_off, len)?;
            } else {
                self.read_chunk(segment, done, index, page_off, len)?;
            }

            done += len;
        }

        Ok(())
    }

    fn read_chunk(
        &self,
        segment: &Segment<'_>,
        off: usize,
        index: usize,
        page_off: usize,
        len: usize,
    ) -> Result {
        match self.lookup_page(index) {
            Some(page) => {
                let _guard = Self::lock_copy(&page);
                // SAFETY: the page's copy lock rules out a concurrent write to
                // it.
                unsafe { segment.copy_from_page(off, &page, page_off, len) }
            }
            // Never written; reads as zeroes.
            None => segment.zero(off, len),
        }
    }

    fn write_chunk(
        &self,
        segment: &Segment<'_>,
        off: usize,
        index: usize,
        page_off: usize,
        len: usize,
    ) -> Result {
        let page = loop {
            if let Some(page) = self.lookup_page(index) {
                break page;
            }
            if let Some(page) = self.try_insert_page(index)? {
                break page;
            }
        };

        let _guard = Self::lock_copy(&page);
        // SAFETY: the page's copy lock rules out a concurrent read or write to
        // it.
        unsafe { segment.copy_to_page(off, &page, page_off, len) }
    }

    /// Free all backing pages that are entirely covered by the range.
    fn discard(&self, sector: u64, bytes: u32) {
        let start = sector << block::SECTOR_SHIFT;
        let end = start + u64::from(bytes);
        let first = start.div_ceil(PAGE_SIZE as u64);
        let last = end >> PAGE_SHIFT;

        for index in first..last {
            let Some(slot) = usize::try_from(index)
                .ok()
                .and_then(|index| self.pages.0.get(index))
            else {
                break;
            };

            if let Some(ptr) = NonNull::new(slot.xchg(ptr::null_mut(), Full)) {
                // SAFETY: Non-null slots hold pointers from `Page::into_raw`
                // and own the reference they stand for, which we just took
                // back by emptying the slot. A concurrent `lookup_page()` that
                // already took its own reference keeps the page alive until
                // that reference is dropped too.
                drop(unsafe { Page::from_raw(ptr) });
            }
        }
    }
}

#[vtable]
impl Operations for RamDisk {
    type QueueData = Pin<KBox<Storage>>;

    fn queue_rq(storage: Pin<&Storage>, rq: ARef<mq::Request<Self>>, _is_last: bool) -> Result {
        // On error, `rq` is dropped and the error is returned to the block
        // layer, which ends the request. `ENOMEM` from a failed page allocation
        // becomes `BLK_STS_RESOURCE`, which makes the block layer retry the
        // request later. Retrying is safe, since every transfer is idempotent.
        match rq.command() {
            Command::Read => storage.transfer(&rq, false)?,
            Command::Write => storage.transfer(&rq, true)?,
            Command::Discard => storage.discard(rq.sector(), rq.bytes()),
            // There is no volatile cache; data is in RAM once written.
            Command::Flush => {}
            Command::WriteZeroes | Command::Other(_) => return Err(EOPNOTSUPP),
        }

        mq::Request::end_ok(rq)
            .map_err(|_e| kernel::error::code::EIO)
            // We take no refcounts on the request, so we expect to be able to
            // end the request. The request reference must be unique at this
            // point, and so `end_ok` cannot fail.
            .expect("Fatal error - expected to be able to end request");

        Ok(())
    }

    fn commit_rqs(_storage: Pin<&Storage>) {}

    fn complete(_rq: ARef<mq::Request<Self>>) {
        // All requests are completed synchronously in `queue_rq`.
    }
}
