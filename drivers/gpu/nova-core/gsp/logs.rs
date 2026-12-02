// SPDX-License-Identifier: GPL-2.0-only

//! GSP-RM LIBOS logging buffers and `debugfs` retention.
//!
//! GSP-RM emits encoded printf-like diagnostics into three DMA ring buffers
//! (`loginit`, `logintr`, `logrm`) and sends PMU LIBOS print dumps over the
//! message queue (`logpmu`). All four buffers are exposed through `debugfs`.
//!
//! When the `keep_gsp_logging` module parameter is enabled, any non-empty
//! buffers are snapshotted into regular kernel memory when the [`Gsp`]
//! instance is dropped (for example after a `probe()` failure or device
//! unbind) and kept mounted in `debugfs` until the module unloads or the same
//! device probes again.

use kernel::{
    debugfs::{
        self,
        BinaryWriter, //
    },
    device,
    dma::Coherent,
    fs::file,
    io::{
        io_project,
        Io, //
    },
    new_mutex,
    prelude::*,
    str::CString,
    sync::{
        Arc,
        Mutex, //
    },
    transmute::FromBytes,
    uaccess::UserSliceWriter, //
};

use crate::{
    gsp::{
        fw::UcodeLibOsPrintHeader,
        PteArray,
        GSP_PAGE_SIZE, //
    },
    sbuffer::SBufferIter, //
};

/// Number of GSP pages to use in a RM log buffer.
const RM_LOG_BUFFER_NUM_PAGES: usize = 0x10;

/// Size in bytes of each DMA-backed GSP-RM log buffer.
const LOG_BUFFER_SIZE: usize = RM_LOG_BUFFER_NUM_PAGES * GSP_PAGE_SIZE;

/// Returns `true` if `put_ptr` indicates valid logged data in a buffer of `buffer_size` bytes.
///
/// Offset 0 of a LIBOS log buffer stores the `u64` put pointer (`pp`). Initially `pp == 0`.
/// Once GSP-RM writes entries, `pp` points to the next `u64` slot in the buffer, so valid
/// logging data satisfies `1 <= pp < buffer_size / size_of::<u64>()`.
pub(crate) const fn log_put_pointer_is_valid(put_ptr: u64, buffer_size: usize) -> bool {
    let max_entries = (buffer_size / size_of::<u64>()) as u64;
    put_ptr >= 1 && put_ptr < max_entries
}

/// DMA-backed GSP-RM logging buffer.
///
/// The logging buffers are byte queues that contain encoded printf-like
/// messages from GSP-RM. They need to be decoded by a special application
/// that can parse the buffers.
///
/// The `loginit` buffer contains logs from early GSP-RM init and
/// exception dumps. The `logrm` buffer contains the subsequent logs. Both are
/// written to directly by GSP-RM and can be any multiple of [`GSP_PAGE_SIZE`].
///
/// The physical address map for the log buffer is stored in the buffer
/// itself, starting with offset 1. Offset 0 contains the "put" pointer (`pp`).
/// Initially, `pp` is equal to 0. If the buffer has valid logging data in it,
/// then `pp` points to the index into the buffer where the next logging entry
/// will be written. Therefore, the logging data is valid if:
/// `1 <= pp < sizeof(buffer) / sizeof(u64)`.
pub(super) struct LogBuffer<'a>(Coherent<'a, [u8; LOG_BUFFER_SIZE]>);

impl<'a> LogBuffer<'a> {
    /// Creates a new [`LogBuffer`] mapped on `dev`.
    pub(super) fn new(dev: &'a device::Device<device::Bound>) -> Result<Self> {
        let obj = Self(Coherent::zeroed(dev, GFP_KERNEL)?);

        let start_addr = obj.0.dma_address();

        let pte_view = io_project!(
            obj.0,
            [build: size_of::<u64>()..][build: ..RM_LOG_BUFFER_NUM_PAGES * size_of::<u64>()]
        )
        .try_cast::<PteArray<RM_LOG_BUFFER_NUM_PAGES>>()?;
        PteArray::init(pte_view, start_addr)?;

        Ok(obj)
    }

    /// Returns the underlying coherent DMA allocation for LIBOS init arguments.
    pub(super) fn dma_coherent(&self) -> &Coherent<'a, [u8; LOG_BUFFER_SIZE]> {
        &self.0
    }

    /// Reads the put pointer stored at offset 0 of the buffer.
    fn put_pointer(&self) -> u64 {
        let mut bytes = [0u8; size_of::<u64>()];
        io_project!(self.0, [build: ..size_of::<u64>()]).copy_to_slice(&mut bytes);
        u64::from_le_bytes(bytes)
    }

    /// Copies the buffer into regular kernel memory if it contains valid logged data.
    fn snapshot(&self) -> Result<Option<KVVec<u8>>> {
        if !log_put_pointer_is_valid(self.put_pointer(), LOG_BUFFER_SIZE) {
            return Ok(None);
        }

        let mut copy = KVVec::zeroed(LOG_BUFFER_SIZE, GFP_KERNEL)?;
        io_project!(self.0, [build: ..]).copy_to_slice(copy.as_mut_slice());
        Ok(Some(copy))
    }
}

/// Inner state of [`PmuLogBuffer`], protected by a [`Mutex`].
struct PmuLogBufferInner {
    data: KVVec<u8>,
    has_data: bool,
}

/// Kernel-memory buffer storing the latest PMU `UCODE_LIBOS_PRINT` dump.
///
/// Unlike `loginit`, `logintr`, and `logrm`, the PMU print buffer is delivered
/// via an asynchronous `UCODE_LIBOS_PRINT` GSP RPC event rather than DMA and
/// is always at most [`GSP_PAGE_SIZE`] bytes.
#[pin_data]
pub(crate) struct PmuLogBuffer {
    #[pin]
    inner: Mutex<PmuLogBufferInner>,
}

impl PmuLogBuffer {
    /// Creates an in-place initializer for a zeroed [`PmuLogBuffer`].
    pub(crate) fn new() -> impl PinInit<Self, Error> {
        pin_init::pin_init_scope(|| {
            let data = KVVec::zeroed(GSP_PAGE_SIZE, GFP_KERNEL)?;
            Ok(try_pin_init!(Self {
                inner <- new_mutex!(PmuLogBufferInner {
                    data,
                    has_data: false,
                }),
            }))
        })
    }

    /// Parses a `UCODE_LIBOS_PRINT` event payload and stores it if it comes from the PMU.
    ///
    /// # Errors
    ///
    /// - `EINVAL` if the header or payload is truncated.
    /// - `ENOMSG` if the event belongs to an engine class other than PMU.
    /// - `E2BIG` if the advertised buffer exceeds [`GSP_PAGE_SIZE`].
    pub(crate) fn capture_event(&self, contents: (&[u8], &[u8])) -> Result<usize> {
        let total_len = contents.0.len().saturating_add(contents.1.len());
        let header_len = size_of::<UcodeLibOsPrintHeader>();
        if total_len < header_len {
            return Err(EINVAL);
        }

        let mut sbuf = SBufferIter::new_reader([contents.0, contents.1]);
        let mut hdr_bytes = [0u8; size_of::<UcodeLibOsPrintHeader>()];
        sbuf.read_exact(&mut hdr_bytes)?;

        let hdr = UcodeLibOsPrintHeader::from_bytes_copy(&hdr_bytes).ok_or(EIO)?;
        if !hdr.is_pmu() {
            return Err(ENOMSG);
        }

        let buf_size = hdr.buf_size();
        if buf_size > GSP_PAGE_SIZE {
            return Err(E2BIG);
        }

        if buf_size > total_len - header_len {
            return Err(EINVAL);
        }

        let mut guard = self.inner.lock();
        if buf_size > 0 {
            sbuf.read_exact(&mut guard.data[..buf_size])?;
            guard.data[buf_size..].fill(0);
            guard.has_data = true;
        } else {
            guard.data.fill(0);
            guard.has_data = false;
        }

        Ok(buf_size)
    }

    /// Copies the PMU log buffer if a non-empty dump has been captured.
    fn snapshot(&self) -> Result<Option<KVVec<u8>>> {
        let guard = self.inner.lock();
        if !guard.has_data {
            return Ok(None);
        }

        let mut copy = KVVec::with_capacity(guard.data.len(), GFP_KERNEL)?;
        copy.extend_from_slice(guard.data.as_slice(), GFP_KERNEL)?;
        Ok(Some(copy))
    }
}

impl BinaryWriter for PmuLogBuffer {
    fn write_to_slice(
        &self,
        writer: &mut UserSliceWriter,
        offset: &mut file::Offset,
    ) -> Result<usize> {
        let guard = self.inner.lock();
        guard.data.write_to_slice(writer, offset)
    }
}

/// Snapshot of non-empty GSP-RM log buffers retained in `debugfs` after device teardown.
pub(crate) struct RetainedLogs {
    loginit: Option<KVVec<u8>>,
    logintr: Option<KVVec<u8>>,
    logrm: Option<KVVec<u8>>,
    logpmu: Option<KVVec<u8>>,
}

impl RetainedLogs {
    /// Returns `true` if none of the buffers contain logged data.
    fn is_empty(&self) -> bool {
        self.loginit.is_none()
            && self.logintr.is_none()
            && self.logrm.is_none()
            && self.logpmu.is_none()
    }

    /// Populates `dir` with read-only binary files for each retained buffer.
    fn populate_debugfs<'data>(&'data self, dir: &debugfs::ScopedDir<'data, '_>) {
        if let Some(buf) = &self.loginit {
            dir.read_binary_file(c"loginit", buf);
        }
        if let Some(buf) = &self.logintr {
            dir.read_binary_file(c"logintr", buf);
        }
        if let Some(buf) = &self.logrm {
            dir.read_binary_file(c"logrm", buf);
        }
        if let Some(buf) = &self.logpmu {
            dir.read_binary_file(c"logpmu", buf);
        }
    }
}

/// Retained `debugfs` directory entry owned at module scope for a single PCI device.
pub(crate) struct RetainedLogEntry {
    dev_name: CString,
    _scope: Pin<KBox<debugfs::Scope<RetainedLogs>>>,
}

impl RetainedLogEntry {
    /// Creates a retained `debugfs` scope under `parent` named `dev_name`.
    pub(crate) fn new(parent: &debugfs::Dir, dev_name: &CStr, logs: RetainedLogs) -> Result<Self> {
        let owned_name = CString::try_from(dev_name)?;
        let scope = KBox::pin_init(
            parent.scope(logs, &owned_name, |retained, dir| {
                retained.populate_debugfs(dir);
            }),
            GFP_KERNEL,
        )?;

        Ok(Self {
            dev_name: owned_name,
            _scope: scope,
        })
    }

    /// Returns the device name identifying this retained `debugfs` directory.
    pub(crate) fn dev_name(&self) -> &CStr {
        &self.dev_name
    }
}

/// Live GSP-RM log buffers exposed via `debugfs` while the device is bound.
///
/// Because [`debugfs::Scope`] drops its `debugfs` directory entry before dropping
/// its inner data, [`Drop::drop`] on `LogBuffers` runs only after the live
/// `debugfs` directory has been removed and no readers remain. When
/// `keep_gsp_logging` is set, `drop` safely snapshots the buffers into regular
/// kernel memory and re-exposes them under the module-level `debugfs` root.
pub(super) struct LogBuffers<'a> {
    dev: &'a device::Device<device::Bound>,
    /// Init log buffer.
    pub(super) loginit: LogBuffer<'a>,
    /// Interrupts log buffer.
    pub(super) logintr: LogBuffer<'a>,
    /// RM log buffer.
    pub(super) logrm: LogBuffer<'a>,
    /// PMU log buffer populated from `UCODE_LIBOS_PRINT` events.
    pub(super) logpmu: Arc<PmuLogBuffer>,
}

impl<'a> LogBuffers<'a> {
    /// Creates a new [`LogBuffers`] collection for `dev`.
    pub(super) fn new(
        dev: &'a device::Device<device::Bound>,
        loginit: LogBuffer<'a>,
        logintr: LogBuffer<'a>,
        logrm: LogBuffer<'a>,
        logpmu: Arc<PmuLogBuffer>,
    ) -> Self {
        Self {
            dev,
            loginit,
            logintr,
            logrm,
            logpmu,
        }
    }

    /// Snapshots all non-empty log buffers into regular kernel memory.
    fn snapshot(&self) -> Result<RetainedLogs> {
        Ok(RetainedLogs {
            loginit: self.loginit.snapshot()?,
            logintr: self.logintr.snapshot()?,
            logrm: self.logrm.snapshot()?,
            logpmu: self.logpmu.snapshot()?,
        })
    }
}

impl Drop for LogBuffers<'_> {
    fn drop(&mut self) {
        if !cfg!(CONFIG_DEBUG_FS) || !crate::keep_gsp_logging() {
            return;
        }

        let retained = match self.snapshot() {
            Ok(retained) => retained,
            Err(e) => {
                dev_warn!(
                    self.dev,
                    "Failed to snapshot GSP logging buffers: {:?}\n",
                    e
                );
                return;
            }
        };

        if retained.is_empty() {
            dev_dbg!(
                self.dev,
                "GSP logging buffers are empty; nothing to retain\n"
            );
            return;
        }

        match crate::store_retained_logs(self.dev.name(), retained) {
            Ok(()) => dev_info!(self.dev, "Retained GSP logging buffers in debugfs\n"),
            Err(e) => dev_warn!(
                self.dev,
                "Failed to retain GSP logging buffers in debugfs: {:?}\n",
                e
            ),
        }
    }
}

#[kunit_tests(nova_core_gsp_logs)]
mod tests {
    use super::*;

    const PMU_ENG_DESC: u32 = 0xf3d722 << 8;

    fn make_event(eng_desc: u32, advertised_size: u32, payload: &[u8]) -> Result<KVec<u8>> {
        let mut msg = KVec::with_capacity(8 + payload.len(), GFP_KERNEL)?;
        msg.extend_from_slice(&eng_desc.to_le_bytes(), GFP_KERNEL)?;
        msg.extend_from_slice(&advertised_size.to_le_bytes(), GFP_KERNEL)?;
        msg.extend_from_slice(payload, GFP_KERNEL)?;
        Ok(msg)
    }

    #[test]
    fn put_pointer_bounds() {
        let max_entries = (LOG_BUFFER_SIZE / size_of::<u64>()) as u64;
        assert!(!log_put_pointer_is_valid(0, LOG_BUFFER_SIZE));
        assert!(log_put_pointer_is_valid(1, LOG_BUFFER_SIZE));
        assert!(log_put_pointer_is_valid(max_entries - 1, LOG_BUFFER_SIZE));
        assert!(!log_put_pointer_is_valid(max_entries, LOG_BUFFER_SIZE));
        assert!(!log_put_pointer_is_valid(u64::MAX, LOG_BUFFER_SIZE));
    }

    #[test]
    fn pmu_log_capture_and_overwrite() -> Result {
        let pmu = Arc::pin_init(PmuLogBuffer::new(), GFP_KERNEL)?;
        assert!(pmu.snapshot()?.is_none());

        // Split header and payload across two ring slices to simulate wraparound.
        let payload = b"PMU LIBOS TEST LOG";
        let raw = make_event(PMU_ENG_DESC, payload.len() as u32, payload)?;
        let (part1, part2) = raw.as_slice().split_at(5);
        assert_eq!(pmu.capture_event((part1, part2))?, payload.len());

        let snap = pmu.snapshot()?.ok_or(EIO)?;
        assert_eq!(snap.len(), GSP_PAGE_SIZE);
        assert_eq!(&snap[..payload.len()], payload);
        assert!(snap[payload.len()..].iter().all(|&b| b == 0));

        // A shorter subsequent event must zero-pad the remainder.
        let shorter = b"OK";
        let raw2 = make_event(PMU_ENG_DESC, shorter.len() as u32, shorter)?;
        assert_eq!(pmu.capture_event((raw2.as_slice(), &[]))?, shorter.len());

        let snap2 = pmu.snapshot()?.ok_or(EIO)?;
        assert_eq!(&snap2[..shorter.len()], shorter);
        assert!(snap2[shorter.len()..].iter().all(|&b| b == 0));

        Ok(())
    }

    #[test]
    fn pmu_log_rejects_invalid_events_without_clobbering() -> Result {
        let pmu = Arc::pin_init(PmuLogBuffer::new(), GFP_KERNEL)?;
        let valid = b"KEEP";
        let raw = make_event(PMU_ENG_DESC, valid.len() as u32, valid)?;
        pmu.capture_event((raw.as_slice(), &[]))?;

        // Truncated header.
        assert_eq!(pmu.capture_event((&[0u8; 4], &[])), Err(EINVAL));

        // Unknown engine class.
        let bad_class = make_event(0x123456 << 8, 4, b"ABCD")?;
        assert_eq!(pmu.capture_event((bad_class.as_slice(), &[])), Err(ENOMSG));

        // Oversized buffer (> GSP_PAGE_SIZE).
        let too_big = make_event(PMU_ENG_DESC, (GSP_PAGE_SIZE + 1) as u32, &[])?;
        assert_eq!(pmu.capture_event((too_big.as_slice(), &[])), Err(E2BIG));

        // Truncated payload (advertised 16 bytes, only 4 present).
        let truncated = make_event(PMU_ENG_DESC, 16, b"ABCD")?;
        assert_eq!(pmu.capture_event((truncated.as_slice(), &[])), Err(EINVAL));

        // Existing valid contents must remain intact after rejected events.
        let snap = pmu.snapshot()?.ok_or(EIO)?;
        assert_eq!(&snap[..valid.len()], valid);

        Ok(())
    }
}
