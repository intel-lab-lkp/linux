// SPDX-License-Identifier: GPL-2.0 or MIT

//! GPU virtual memory management using the DRM GPUVM framework.
//!
//! This module manages GPU virtual address spaces, providing memory isolation and
//! the illusion of owning the entire virtual address (VA) range, similar to CPU virtual memory.
//! Each virtual memory (VM) area is backed by ARM64 LPAE Stage 1 page tables and can be
//! mapped into hardware address space (AS) slots for GPU execution.

use core::marker::PhantomData;
use core::num::NonZeroU64;
use core::ops::Range;

use kernel::{
    alloc::AllocError,
    device::{
        Bound,
        Device, //
    },
    drm::{
        gem::BaseObject,
        gpuvm::{
            DriverGpuVm,
            GpuVaAlloc,
            GpuVm,
            GpuVmBo,
            OpMap,
            OpMapRequest,
            OpMapped,
            OpRemap,
            OpRemapped,
            OpUnmap,
            OpUnmapped,
            UniqueRefGpuVm, //
        }, //
    },
    fmt,
    id_pool::IdPool,
    impl_flags,
    io::PhysAddr,
    iommu::pgtable::{
        prot,
        IoPageTable,
        ARM64LPAES1, //
    },
    new_mutex,
    num::{
        casts::FromSafeCast,
        cv, //
    },
    prelude::*,
    ptr::{
        Alignable,
        Alignment, //
    },
    sizes::{
        LargeSizeConstants,
        SizeConstants, //
    },
    sync::{
        aref::ARef,
        atomic::{
            Acquire,
            Atomic,
            Release, //
        },
        Arc,
        Mutex, //
    },
    uapi,
    xarray::{
        AllocKind,
        XArray, //
    }, //
};

use crate::{
    driver::{
        TyrDrmDevice,
        TyrDrmDriver, //
    },
    gem,
    gem::Bo,
    gpu::GpuInfo,
    mmu::{
        address_space::VmAsData,
        Mmu, //
    },
    regs::gpu_control::MMU_FEATURES,
};

/// With a 4KiB granule, 2MiB is the smallest block mapping size
/// and corresponds to a 2 MiB huge page.
///
/// ARM64 LPAE stage 1 translation (4 KiB granule):
///
/// L0 (512 GiB per entry)
///  |
/// L1 (1 GiB per entry) ---- 1 GiB block
///  |
/// L2 (2 MiB per entry) ---- 2 MiB block
///  |
/// L3 (4 KiB per entry) ---- 4 KiB page
///
/// See [AArch64 Memory Management Guide - Translation granule].
///
/// [AArch64 Memory Management Guide - Translation granule]:
/// https://support.arm.com/documentation/101811/0106/Translation-granule
const PT_MIN_BLOCK_SIZE: usize = usize::SZ_2M;

impl_flags!(
    /// Flags controlling virtual memory mapping behavior.
    ///
    /// These flags control access permissions and caching behavior for GPU virtual
    /// memory mappings.
    #[derive(Debug, Clone, Default, Copy, PartialEq, Eq)]
    pub(crate) struct VmMapFlags(u32);

    /// Individual flags that can be combined in [`VmMapFlags`].
    #[derive(Debug, Clone, Copy, PartialEq, Eq)]
    pub(crate) enum VmFlag {
        /// Map as read-only.
        Readonly =
            cv!(uapi::drm_panthor_vm_bind_op_flags_DRM_PANTHOR_VM_BIND_OP_MAP_READONLY => u32),
        /// Map as non-executable.
        Noexec = cv!(uapi::drm_panthor_vm_bind_op_flags_DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC => u32),
        /// Map as uncached.
        Uncached =
            cv!(uapi::drm_panthor_vm_bind_op_flags_DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED => u32),
    }
);

impl VmMapFlags {
    /// Convert the flags to `pgtable::prot`.
    fn to_prot(self) -> u32 {
        let mut prot = 0;

        if self.contains(VmFlag::Readonly) {
            prot |= prot::READ;
        } else {
            prot |= prot::READ | prot::WRITE;
        }

        if self.contains(VmFlag::Noexec) {
            prot |= prot::NOEXEC;
        }

        if !self.contains(VmFlag::Uncached) {
            prot |= prot::CACHE;
        }

        prot
    }
}

impl fmt::Display for VmMapFlags {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let mut first = true;

        if self.contains(VmFlag::Readonly) {
            write!(f, "READONLY")?;
            first = false;
        }
        if self.contains(VmFlag::Noexec) {
            if !first {
                write!(f, " | ")?;
            }
            write!(f, "NOEXEC")?;
            first = false;
        }

        if self.contains(VmFlag::Uncached) {
            if !first {
                write!(f, " | ")?;
            }
            write!(f, "UNCACHED")?;
        }

        Ok(())
    }
}

impl TryFrom<u32> for VmMapFlags {
    type Error = Error;

    fn try_from(value: u32) -> Result<Self, Self::Error> {
        let valid = Self::all_bits();

        if value & !valid != 0 {
            return Err(EINVAL);
        }
        Ok(Self(value))
    }
}

/// User VA size request for a user VM.
pub(crate) enum UserVaRequest {
    /// Split based on `task_size()` and the GPU VA range.
    Auto,
    /// Caller-specified size; construction guarantees `> 0`.
    Fixed(NonZeroU64),
}

impl UserVaRequest {
    /// UAPI boundary normalization: `0` -> [`Auto`](Self::Auto).
    pub(crate) fn from_uapi(v: u64) -> Self {
        match NonZeroU64::new(v) {
            Some(size) => Self::Fixed(size),
            None => Self::Auto,
        }
    }
}

/// Operation type, packed into the top nibble of
/// `drm_panthor_vm_bind_op::flags`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum VmBindOpType {
    /// Map a BO range into the VM.
    Map,
    /// Unmap a VA range.
    Unmap,
}

impl VmBindOpType {
    /// Bits occupied by the op type in `drm_panthor_vm_bind_op::flags`.
    pub(crate) const MASK: u32 = {
        // CAST: The binding is `i32`; same width and a bitmask, so `as u32` keeps the bits.
        uapi::drm_panthor_vm_bind_op_flags_DRM_PANTHOR_VM_BIND_OP_TYPE_MASK as u32
    };
}

impl TryFrom<u32> for VmBindOpType {
    type Error = Error;

    fn try_from(flags: u32) -> Result<Self, Self::Error> {
        const MAP: u32 =
            cv!(uapi::drm_panthor_vm_bind_op_flags_DRM_PANTHOR_VM_BIND_OP_TYPE_MAP => u32);
        const UNMAP: u32 =
            cv!(uapi::drm_panthor_vm_bind_op_flags_DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP => u32);

        match flags & Self::MASK {
            MAP => Ok(Self::Map),
            UNMAP => Ok(Self::Unmap),
            _ => Err(EINVAL),
        }
    }
}

/// Final user/kernel VA layout for a VM.
pub(crate) struct VmLayout {
    /// Full GPU VA range covered by this VM.
    pub(crate) full: Range<u64>,
    /// User-accessible VA range. Empty for MCU VMs.
    pub(crate) user: Range<u64>,
}

impl VmLayout {
    /// Kernel VA range, reserved for future kernel object allocation.
    #[expect(dead_code)]
    pub(crate) fn kernel(&self) -> Range<u64> {
        self.user.end..self.full.end
    }

    /// Compute a user/kernel split for a user VM from the full GPU VA range and
    /// a user request.
    pub(crate) fn compute(full: Range<u64>, req: UserVaRequest) -> Result<Self> {
        // Minimum VA space reserved for kernel objects (heaps, ring buffers, ...).
        const MIN_KERNEL_VA: u64 = u64::SZ_256M;

        if full.end <= MIN_KERNEL_VA {
            return Err(EINVAL);
        }

        let user_max = full.end - MIN_KERNEL_VA;

        let user_end = match req {
            UserVaRequest::Fixed(v) => {
                let user_size = v.get();
                if user_size > user_max {
                    return Err(EINVAL);
                }
                user_size
            }
            UserVaRequest::Auto => {
                let task_size = u64::from_safe_cast(current!().task_size());
                let candidate = if task_size < full.end {
                    task_size
                } else {
                    // If the range exceeds 4G, split it in two so CPU and
                    // GPU share the same addresses (SVM).
                    if full.end > u64::SZ_4G {
                        full.end / 2
                    } else {
                        user_max
                    }
                };
                candidate.min(user_max)
            }
        };

        let delta = full.end - user_end;
        // Pick a kernel VA range that's a power of two, to have a clear split.
        let kernel_va_range = 1u64 << delta.ilog2();
        let kernel_va_start = full.end - kernel_va_range;
        let full_start = full.start;

        Ok(Self {
            full,
            user: full_start..kernel_va_start,
        })
    }
}

/// Arguments for a virtual memory map operation.
struct VmMapArgs<'res> {
    /// Access permissions and caching behavior for the mapping.
    flags: VmMapFlags,
    /// GEM buffer object registered with the GPUVM framework.
    vm_bo: ARef<GpuVmBo<GpuVmData<'res>>>,
    /// Offset in bytes from the start of the buffer object.
    bo_offset: u64,
}

/// Type of virtual memory operation.
enum VmOpType<'res> {
    /// Map a GEM buffer object into the virtual address space.
    Map(VmMapArgs<'res>),
    /// Unmap a region from the virtual address space.
    Unmap,
}

/// Preallocated resources needed to execute a VM operation.
///
/// VM operations may require allocating new GPUVA objects to track mappings.
/// To avoid allocation failures during the operation, preallocate the
/// maximum number of GPUVAs that might be needed.
struct VmOpResources<'res> {
    /// Preallocated GPUVA objects for remap operations.
    ///
    /// Partial unmap requests or map requests overlapping existing mappings
    /// will trigger a remap call, which needs to register up to three VA
    /// objects (one for the new mapping, and two for the previous and next
    /// mappings).
    preallocated_gpuvas: [Option<GpuVaAlloc<GpuVmData<'res>>>; 3],
}

/// Request to execute a virtual memory operation.
struct VmOpRequest<'res> {
    /// Request type.
    op_type: VmOpType<'res>,

    /// Region of the virtual address space covered by this request.
    region: Range<u64>,
}

/// Arguments for a page table map operation.
struct PtMapArgs {
    /// Memory protection flags describing allowed accesses for this mapping.
    ///
    /// This is directly derived from [`VmMapFlags`] via [`VmMapFlags::to_prot`].
    prot: u32,
}

/// Type of page table operation.
enum PtOpType {
    /// Map pages into the page table.
    Map(PtMapArgs),
    /// Unmap pages from the page table.
    Unmap,
}

/// Context for updating the GPU page table.
///
/// This context is created when beginning a page table update operation and
/// automatically flushes changes when dropped. It ensures that the
/// Memory Management Unit (MMU) state is properly managed and Translation
/// Lookaside Buffer (TLB) entries are flushed.
pub(crate) struct PtUpdateContext<'a, 'res> {
    /// Device used for DMA-mapping GEM shmem SG tables.
    dev: &'a Device<Bound>,

    /// Page table.
    pt: &'a IoPageTable<'res, ARM64LPAES1>,

    /// MMU manager.
    mmu: &'a Mmu<'res>,

    /// Reference to the address space data to pass to the MMU functions.
    as_data: &'a VmAsData<'res>,

    /// Region of the virtual address space covered by this request.
    region: Range<u64>,

    /// Operation type.
    op_type: PtOpType,

    /// Preallocated resources that can be used when executing the request.
    resources: &'a mut VmOpResources<'res>,
}

impl<'a, 'res> PtUpdateContext<'a, 'res> {
    /// Creates a new page table update context.
    ///
    /// This prepares the MMU for a page table update.
    /// The context will automatically flush the TLB and
    /// complete the update when dropped.
    fn new(
        dev: &'a Device<Bound>,
        pt: &'a IoPageTable<'res, ARM64LPAES1>,
        mmu: &'a Mmu<'res>,
        as_data: &'a VmAsData<'res>,
        region: Range<u64>,
        op_type: PtOpType,
        resources: &'a mut VmOpResources<'res>,
    ) -> Result<PtUpdateContext<'a, 'res>> {
        mmu.start_vm_update(as_data, &region)?;

        Ok(Self {
            dev,
            pt,
            mmu,
            as_data,
            region,
            op_type,
            resources,
        })
    }

    /// Finds one of our pre-allocated VAs.
    fn preallocated_gpuva(&mut self) -> Result<GpuVaAlloc<GpuVmData<'res>>> {
        self.resources
            .preallocated_gpuvas
            .iter_mut()
            .find_map(|f| f.take())
            .ok_or(EINVAL)
    }

    /// Returns an unused GPUVA object to the preallocated pool.
    /// If the pool is already full, the unused allocation is simply dropped.
    fn return_preallocated_gpuva(&mut self, gpuva: GpuVaAlloc<GpuVmData<'res>>) {
        if let Some(slot) = self
            .resources
            .preallocated_gpuvas
            .iter_mut()
            .find(|slot| slot.is_none())
        {
            *slot = Some(gpuva);
        }
    }

    /// Widens the AS lock to also cover `region`.
    ///
    /// A remap can rebuild fragments beyond the originally locked request,
    /// so the lock is grown to the union of the two before those fragments
    /// are torn down. The locked region only ever grows, so several remaps
    /// in one unmap union onto a single widening lock.
    fn extend_lock(&mut self, region: Range<u64>) -> Result {
        let union =
            u64::min(self.region.start, region.start)..u64::max(self.region.end, region.end);
        if union != self.region {
            self.mmu.extend_vm_update(self.as_data, &union)?;
            self.region = union;
        }
        Ok(())
    }
}

impl Drop for PtUpdateContext<'_, '_> {
    fn drop(&mut self) {
        if let Err(e) = self.mmu.end_vm_update(self.as_data) {
            dev_err!(self.dev, "Failed to end VM update {:?}", e);
        }

        if let Err(e) = self.mmu.flush_vm(self.as_data) {
            dev_err!(self.dev, "Failed to flush VM {:?}", e);
        }
    }
}

/// Driver implementation for the GPUVM framework.
///
/// Implements [`DriverGpuVm`] to provide VM operation callbacks (map, unmap, remap)
/// and associated types for buffer objects, virtual addresses, and contexts.
pub(crate) struct GpuVmData<'a> {
    /// Range that failed page-table updates may have left out of sync with
    /// the VA tree. Outside it, the page table matches the VA tree. It is
    /// empty until the first failure.
    pt_out_of_sync: Range<u64>,
    _phantom: PhantomData<&'a ()>,
}

impl<'a> GpuVmData<'a> {
    /// Records the region potentially left out of sync with gpuvm
    /// after a failed page-table update.
    fn mark_failed(&mut self, region: &Range<u64>) {
        // Out of an abundance of caution, expand the affected region
        // in case it was mapped as a block (i.e. a huge page).
        let block = Alignment::new::<{ PT_MIN_BLOCK_SIZE }>();
        let end = region.end.align_up(block).unwrap_or(u64::MAX);
        let region = region.start.align_down(block)..end;

        let span = &mut self.pt_out_of_sync;
        *span = if span.is_empty() {
            region
        } else {
            span.start.min(region.start)..span.end.max(region.end)
        };
        // TODO when vm bind is enabled:
        // 1) Turn the VM into a state where it can't be used.
        // 2) disable the hardware address space so that gpu can't access failed mapping
    }

    /// Unmaps `region` from the page table.
    ///
    /// A failed update can leave holes in the range it covered, so only the
    /// part of `region` inside `pt_out_of_sync` is unmapped page by page.
    fn unmap(&mut self, context: &PtUpdateContext<'_, '_>, region: Range<u64>) -> Result {
        // Determine if any part of the region may be out of sync with gpuvm.
        let span = &self.pt_out_of_sync;
        let to_probe = region.start.max(span.start)..region.end.min(span.end);

        if to_probe.is_empty() {
            return self.unmap_in_sync(context, region);
        }

        self.unmap_in_sync(context, region.start..to_probe.start)
            .and_then(|()| pt_unmap_mapped(context.dev, context.pt, to_probe.clone()))
            .and_then(|()| self.unmap_in_sync(context, to_probe.end..region.end))
            .inspect_err(|_| self.mark_failed(&region))
    }

    /// Unmaps `region`, which lies outside `pt_out_of_sync` and so is fully mapped.
    fn unmap_in_sync(&mut self, context: &PtUpdateContext<'_, '_>, region: Range<u64>) -> Result {
        if pt_unmap(context.dev, context.pt, region.clone()).is_ok() {
            return Ok(());
        }

        self.mark_failed(&region);
        pt_unmap_mapped(context.dev, context.pt, region)
    }
}

/// Per-mapping private data stored on each `GpuVa`.
///
/// A remap splits an existing mapping and may have to rebuild page-table
/// entries for the surviving fragments. Those fragments keep the protection
/// of the original mapping, so the protection flags are recorded here.
pub(crate) struct GpuVaData {
    /// Memory protection flags of this mapping, as passed to `pt_map`.
    prot: u32,
}

/// GPU virtual address space.
///
/// Each VM can be mapped into a hardware address space slot.
#[pin_data]
pub(crate) struct Vm<'a, 'res> {
    /// Data referenced by an AS when the VM is active
    as_data: Arc<VmAsData<'res>>,
    /// MMU manager.
    mmu: &'a Mmu<'res>,
    /// Parent device used for DMA mapping and page-table operations.
    dev: &'res Device<Bound>,
    /// DRM GPUVM core for managing virtual address space.
    #[pin]
    gpuvm_unique: Mutex<UniqueRefGpuVm<GpuVmData<'res>>>,
    /// Non-core part of the GPUVM. Can be used for stuff that doesn't modify the
    /// internal mapping tree, like GpuVm::obtain()
    gpuvm: ARef<GpuVm<GpuVmData<'res>>>,
    /// VA layout for this VM.
    pub(crate) layout: VmLayout,
    /// Whether the VM is unusable.
    unusable: Atomic<bool>,
}

impl<'a, 'res> Vm<'a, 'res> {
    /// Creates the MCU/firmware VM.
    ///
    /// The MCU VM is entirely kernel-managed: it has no user-accessible range.
    pub(crate) fn new_for_fw<'b>(
        dev: &'res Device<Bound>,
        ddev: &'b TyrDrmDevice,
        mmu: &'a Mmu<'res>,
        gpu_info: &'b GpuInfo,
    ) -> impl PinInit<Self, Error> + 'b
    where
        'a: 'b,
    {
        // As in panthor: the CSF MCU is a Cortex-M7 and can only address 4G.
        let layout = VmLayout {
            full: 0..u64::SZ_4G,
            user: 0..0u64,
        };
        Self::new_internal(dev, ddev, mmu, gpu_info, layout)
    }

    /// Creates a user VM, splitting the GPU VA range per `user_va`.
    pub(crate) fn new_for_user<'b>(
        dev: &'res Device<Bound>,
        ddev: &'b TyrDrmDevice,
        mmu: &'a Mmu<'res>,
        gpu_info: &'b GpuInfo,
        user_va: UserVaRequest,
    ) -> impl PinInit<Self, Error> + 'b
    where
        'a: 'b,
    {
        pin_init::pin_init_scope(move || {
            let mmu_features = MMU_FEATURES::from_raw(gpu_info.mmu_features);
            let va_bits = mmu_features.va_bits().get();
            let range = 0..(1u64 << va_bits);

            let layout = VmLayout::compute(range.clone(), user_va).inspect_err(|_| {
                dev_dbg!(
                    dev,
                    "Failed to split GPU VA range {:#x}..{:#x} into user and kernel regions\n",
                    range.start,
                    range.end
                );
            })?;
            Ok(Self::new_internal(dev, ddev, mmu, gpu_info, layout))
        })
    }

    /// Initializes a VM with the given layout.
    fn new_internal<'b>(
        dev: &'res Device<Bound>,
        ddev: &'b TyrDrmDevice,
        mmu: &'a Mmu<'res>,
        gpu_info: &'b GpuInfo,
        layout: VmLayout,
    ) -> impl PinInit<Self, Error> + 'b
    where
        'a: 'b,
    {
        pin_init::pin_init_scope(move || {
            let mmu_features = MMU_FEATURES::from_raw(gpu_info.mmu_features);
            let va_bits = mmu_features.va_bits().get();
            let pa_bits = mmu_features.pa_bits().get();

            let reserve_range = 0..0u64;

            // dummy_obj is used to initialize the GPUVM tree.
            let dummy_obj = gem::new_dummy_object(ddev).inspect_err(|e| {
                dev_err!(dev, "Failed to create dummy GEM object: {:?}", e);
            })?;

            let gpuvm_unique = GpuVm::new::<Error, _>(
                c"Tyr::GpuVm",
                ddev,
                &*dummy_obj,
                layout.full.clone(),
                reserve_range,
                GpuVmData::<'res> {
                    pt_out_of_sync: 0..0,
                    _phantom: PhantomData::<&()>,
                },
            )
            .inspect_err(|e| {
                dev_err!(dev, "Failed to create GpuVm: {:?}", e);
            })?;
            let gpuvm = ARef::from(&*gpuvm_unique);

            let as_data = Arc::pin_init(VmAsData::new(mmu, dev, va_bits, pa_bits), GFP_KERNEL)?;

            Ok(try_pin_init!(Self {
                as_data,
                dev,
                mmu,
                gpuvm,
                gpuvm_unique <- new_mutex!(gpuvm_unique),
                layout,
                unusable: Atomic::new(false),
            }))
        })
    }

    /// Returns the parent device used by this VM for DMA mapping and page-table operations.
    pub(crate) fn dev(&self) -> &'res Device<Bound> {
        self.dev
    }

    /// Activate the VM in a hardware address space slot.
    pub(crate) fn activate(&self) -> Result {
        self.mmu
            .activate_vm(self.as_data.as_arc_borrow())
            .inspect_err(|e| {
                dev_err!(self.dev, "Failed to activate VM: {:?}", e);
            })
    }

    /// Deactivate the VM by evicting it from its address space slot.
    fn deactivate(&self) -> Result {
        self.mmu.deactivate_vm(&self.as_data).inspect_err(|e| {
            dev_err!(self.dev, "Failed to deactivate VM: {:?}", e);
        })
    }

    /// Kills the VM by deactivating it and unmapping all regions.
    pub(crate) fn kill(&self) {
        self.mark_unusable();
        let _ = self.deactivate();
        let _ = self
            .unmap_range(
                self.layout.full.start,
                self.layout.full.end - self.layout.full.start,
            )
            .inspect_err(|e| {
                dev_err!(self.dev, "Failed to unmap range during deactivate: {:?}", e);
            });
    }

    /// Marks the VM unusable.
    pub(crate) fn mark_unusable(&self) {
        self.unusable.store(true, Release);
    }

    pub(crate) fn is_unusable(&self) -> bool {
        self.unusable.load(Acquire)
    }

    /// Executes a virtual memory operation.
    ///
    /// This handles both map and unmap operations by coordinating between the
    /// GPUVM framework and the hardware page table.
    fn exec_op<'b>(
        &self,
        gpuvm_unique: &mut UniqueRefGpuVm<GpuVmData<'res>>,
        req: VmOpRequest<'res>,
        resources: &'b mut VmOpResources<'res>,
    ) -> Result {
        let pt = &self.as_data.page_table;

        match req.op_type {
            VmOpType::Map(args) => {
                let mut pt_upd = PtUpdateContext::new(
                    self.dev,
                    pt,
                    self.mmu,
                    &self.as_data,
                    req.region,
                    PtOpType::Map(PtMapArgs {
                        prot: args.flags.to_prot(),
                    }),
                    resources,
                )?;

                gpuvm_unique.sm_map(OpMapRequest {
                    addr: pt_upd.region.start,
                    range: pt_upd.region.end - pt_upd.region.start,
                    gem_offset: args.bo_offset,
                    vm_bo: &args.vm_bo,
                    context: &mut pt_upd,
                })
                //PtUpdateContext drops here flushing the page table
            }
            VmOpType::Unmap => {
                let mut pt_upd = PtUpdateContext::new(
                    self.dev,
                    pt,
                    self.mmu,
                    &self.as_data,
                    req.region,
                    PtOpType::Unmap,
                    resources,
                )?;

                gpuvm_unique.sm_unmap(
                    pt_upd.region.start,
                    pt_upd.region.end - pt_upd.region.start,
                    &mut pt_upd,
                )
                //PtUpdateContext drops here flushing the page table
            }
        }
    }

    /// Maps a GEM buffer object range into the VM at the specified virtual address.
    ///
    /// This creates a mapping from GPU virtual address `va` to the physical pages
    /// backing the GEM object, starting at `bo_offset` bytes into the object and
    /// spanning `map_size` bytes. The mapping respects the access permissions and
    /// caching behavior specified in `flags`.
    pub(crate) fn map_bo_range(
        &self,
        bo: &Bo,
        bo_offset: u64,
        map_size: u64,
        va: u64,
        flags: VmMapFlags,
    ) -> Result {
        if map_size == 0
            || va % u64::SZ_4K != 0
            || bo_offset % u64::SZ_4K != 0
            || map_size % u64::SZ_4K != 0
        {
            return Err(EINVAL);
        }

        let bo_size = u64::try_from(bo.size()).map_err(|_| EOVERFLOW)?;
        let bo_end = bo_offset.checked_add(map_size).ok_or(EINVAL)?;

        if bo_end > bo_size {
            dev_err!(
                self.dev,
                "BO mapping range {:#x}..{:#x} exceeds BO size {:#x}",
                bo_offset,
                bo_end,
                bo_size
            );
            return Err(EINVAL);
        }

        let va_end: u64 = va.checked_add(map_size).ok_or(EINVAL)?;

        let req = VmOpRequest {
            op_type: VmOpType::Map(VmMapArgs {
                vm_bo: self.gpuvm.obtain(bo, ())?,
                flags,
                bo_offset,
            }),
            region: va..va_end,
        };
        let mut resources = VmOpResources {
            preallocated_gpuvas: [
                Some(GpuVaAlloc::<GpuVmData<'res>>::new(GFP_KERNEL)?),
                Some(GpuVaAlloc::<GpuVmData<'res>>::new(GFP_KERNEL)?),
                Some(GpuVaAlloc::<GpuVmData<'res>>::new(GFP_KERNEL)?),
            ],
        };
        let result = {
            let mut gpuvm_unique = self.gpuvm_unique.lock();
            // Check under the GPUVM lock, which the kill path also takes to
            // unmap, so this serializes against a concurrent teardown.
            if self.is_unusable() {
                dev_err!(
                    self.dev,
                    "Failed to map VA {:#x}..{:#x}: VM is unusable\n",
                    req.region.start,
                    req.region.end
                );
                // Drop the vm_bo reference before the deferred cleanup
                // below runs; otherwise the vm_bo would leak.
                drop(req);
                Err(EINVAL)
            } else {
                self.exec_op(gpuvm_unique.as_mut().get_mut(), req, &mut resources)
            }
        };
        // We flush the defer cleanup list now. Things will be different in
        // the asynchronous VM_BIND path, where we want the cleanup to
        // happen outside the DMA signalling path.
        self.gpuvm.deferred_cleanup();
        result
    }

    /// Unmaps a virtual address range from the VM.
    ///
    /// This removes any existing mappings in the specified range, freeing the
    /// virtual address space for reuse.
    pub(crate) fn unmap_range(&self, va: u64, size: u64) -> Result {
        if size == 0 || va % u64::SZ_4K != 0 || size % u64::SZ_4K != 0 {
            return Err(EINVAL);
        }

        let end = va.checked_add(size).ok_or(EINVAL)?;

        if va < self.layout.full.start || end > self.layout.full.end {
            dev_err!(
                self.dev,
                "Unmap range {:#x}..{:#x} exceeds VM range {:#x}..{:#x}",
                va,
                end,
                self.layout.full.start,
                self.layout.full.end
            );
            return Err(EINVAL);
        }

        let req = VmOpRequest {
            op_type: VmOpType::Unmap,
            region: va..end,
        };

        let full_vm = va == self.layout.full.start && end == self.layout.full.end;

        let mut resources = VmOpResources {
            preallocated_gpuvas: if full_vm {
                // Unmapping the entire VM cannot split an existing mapping,
                // so no GPUVA objects are needed for remap operations.
                [None, None, None]
            } else {
                [
                    Some(GpuVaAlloc::<GpuVmData<'res>>::new(GFP_KERNEL)?),
                    Some(GpuVaAlloc::<GpuVmData<'res>>::new(GFP_KERNEL)?),
                    Some(GpuVaAlloc::<GpuVmData<'res>>::new(GFP_KERNEL)?),
                ]
            },
        };
        let result = {
            let mut gpuvm_unique = self.gpuvm_unique.lock();
            self.exec_op(gpuvm_unique.as_mut().get_mut(), req, &mut resources)
        };
        // We flush the defer cleanup list now. Things will be different in
        // the asynchronous VM_BIND path, where we want the cleanup to
        // happen outside the DMA signalling path.
        self.gpuvm.deferred_cleanup();
        result
    }
}

impl<'a> DriverGpuVm for GpuVmData<'a> {
    type Driver = TyrDrmDriver;
    type Object = Bo;
    type VmBoData = ();
    type VaData = GpuVaData;
    type SmContext<'ctx>
        = PtUpdateContext<'ctx, 'a>
    where
        Self: 'ctx;

    /// Create a new mapping.
    fn sm_step_map<'op>(
        &mut self,
        op: OpMap<'op, Self>,
        context: &mut Self::SmContext<'_>,
    ) -> Result<OpMapped<'op, Self>, Error> {
        let start_iova = op.addr();
        let mut iova = start_iova;
        let mut bytes_left_to_map = op.length();
        let mut gem_offset = op.gem_offset();

        // Make sure that the end of the requested GEM range doesn't run past the
        // end of the GEM buffer itself.
        let gem_range_end = op.gem_offset().checked_add(op.length()).ok_or(EINVAL)?;

        if gem_range_end > u64::from_safe_cast(op.obj().size()) {
            dev_err!(
                context.dev,
                "Requested GEM range ends at {} which is beyond the GEM buffer size {}",
                gem_range_end,
                op.obj().size()
            );
            return Err(EINVAL);
        }

        // Return any error here before modifying the page table.
        let gpuva = context.preallocated_gpuva()?;

        let sgt = op.obj().sg_table(context.dev).inspect_err(|e| {
            dev_err!(context.dev, "Failed to get sg_table: {:?}", e);
        })?;
        let prot = match &context.op_type {
            PtOpType::Map(args) => args.prot,
            _ => {
                return Err(EINVAL);
            }
        };

        for sgt_entry in sgt.iter() {
            // Expressly convert to u64 to work with arm 32-bit builds.
            #[allow(clippy::useless_conversion)]
            let mut paddr = u64::from(sgt_entry.dma_address());
            let mut sgt_entry_length = u64::from(sgt_entry.dma_len());

            if bytes_left_to_map == 0 {
                break;
            }

            if gem_offset > 0 {
                // Skip the entire SGT entry if the gem_offset exceeds its length.
                let skip = u64::min(sgt_entry_length, gem_offset);
                paddr += skip;
                sgt_entry_length -= skip;
                gem_offset -= skip;
            }

            if sgt_entry_length == 0 {
                continue;
            }

            let len = u64::min(sgt_entry_length, bytes_left_to_map);

            let segment_mapped = match pt_map(context.dev, context.pt, iova, paddr, len, prot) {
                Ok(segment_mapped) => segment_mapped,
                Err(e) => {
                    // clean up any successful mappings from previous SGT entries.
                    let total_mapped = iova - start_iova;
                    if total_mapped > 0 {
                        let _ = pt_unmap(
                            context.dev,
                            context.pt,
                            start_iova..(start_iova + total_mapped),
                        );
                    }
                    self.mark_failed(&(start_iova..start_iova + op.length()));
                    return Err(e);
                }
            };

            bytes_left_to_map -= segment_mapped;
            iova += segment_mapped;
        }

        if bytes_left_to_map != 0 {
            let total_mapped = iova - start_iova;

            if total_mapped > 0 {
                if pt_unmap(context.dev, context.pt, start_iova..iova).is_err() {
                    self.mark_failed(&(start_iova..iova));
                }
            }

            dev_err!(
                context.dev,
                "SG table is too small for requested mapping: {} bytes remain",
                bytes_left_to_map
            );

            return Err(EINVAL);
        }

        let op = op.insert(gpuva, GpuVaData { prot });

        Ok(op)
    }

    /// Indicates that an existing mapping should be removed.
    fn sm_step_unmap<'op>(
        &mut self,
        op: OpUnmap<'op, Self>,
        context: &mut Self::SmContext<'_>,
    ) -> Result<OpUnmapped<'op, Self>, Error> {
        let start_iova = op.va().addr();
        let length = op.va().length();

        let region = start_iova..(start_iova + length);
        self.unmap(context, region.clone()).inspect_err(|e| {
            dev_err!(
                context.dev,
                "Failed to unmap region {:#x}..{:#x}: {:?}",
                region.start,
                region.end,
                e
            );
        })?;

        let (op_unmapped, _va_removed) = op.remove();

        Ok(op_unmapped)
    }

    /// Split up an existing mapping.
    fn sm_step_remap<'op>(
        &mut self,
        op: OpRemap<'op, Self>,
        context: &mut Self::SmContext<'_>,
    ) -> Result<OpRemapped<'op, Self>, Error> {
        let unmap_start = if let Some(prev) = op.prev() {
            prev.addr() + prev.length()
        } else {
            op.va_to_unmap().addr()
        };

        let unmap_end = if let Some(next) = op.next() {
            next.addr()
        } else {
            op.va_to_unmap().addr() + op.va_to_unmap().length()
        };

        // The surviving fragments inherit the protection of the mapping being
        // split.
        let prot = op.va_to_unmap().data().prot;

        let block = Alignment::SZ_2M;
        let aligned_start = unmap_start.align_down(block);
        let aligned_end = unmap_end.align_up(block).ok_or(EINVAL)?;

        // An end may only be expanded if the fragment the expansion sweeps and
        // rebuilds is fully mapped and physically contiguous, because the
        // rebuild maps it linearly from a single recovered address. A genuine
        // 2MB block is always contiguous, so this never misses one and the
        // partial-block unmap can never reach arm-lpae. A fragmented region is
        // never expanded, so its sub-range unmap stays correct.
        let head_paddr = match op.prev() {
            Some(prev) if aligned_start < unmap_start && prev.addr() <= aligned_start => {
                contiguous_phys(context.pt, aligned_start..unmap_start)
            }
            _ => None,
        };
        let tail_paddr = match op.next() {
            Some(next) if aligned_end > unmap_end && next.addr() + next.length() >= aligned_end => {
                contiguous_phys(context.pt, unmap_end..aligned_end)
            }
            _ => None,
        };

        let region_start = if head_paddr.is_some() {
            aligned_start
        } else {
            unmap_start
        };
        let region_end = if tail_paddr.is_some() {
            aligned_end
        } else {
            unmap_end
        };

        let prev_va = context.preallocated_gpuva()?;
        let next_va = context.preallocated_gpuva()?;

        if region_end > region_start {
            let region = region_start..region_end;
            context.extend_lock(region.clone())?;
            self.unmap(context, region.clone()).inspect_err(|e| {
                dev_err!(
                    context.dev,
                    "Failed to unmap remap region {:#x}..{:#x}: {:?}",
                    region.start,
                    region.end,
                    e
                );
            })?;
        }

        if let Some(head_paddr) = head_paddr {
            pt_map(
                context.dev,
                context.pt,
                aligned_start,
                head_paddr,
                unmap_start - aligned_start,
                prot,
            )
            .inspect_err(|_| self.mark_failed(&(region_start..region_end)))?;
        }
        if let Some(tail_paddr) = tail_paddr {
            pt_map(
                context.dev,
                context.pt,
                unmap_end,
                tail_paddr,
                aligned_end - unmap_end,
                prot,
            )
            .inspect_err(|_| self.mark_failed(&(region_start..region_end)))?;
        }

        let (op_remapped, remap_ret) =
            op.remap([prev_va, next_va], GpuVaData { prot }, GpuVaData { prot });

        if let Some(unused_va) = remap_ret.unused_va {
            context.return_preallocated_gpuva(unused_va);
        }

        Ok(op_remapped)
    }
}

/// Returns the base physical address of `range` if every 4KB page in it is
/// mapped and the whole range is physically contiguous, otherwise `None`.
///
/// `range` is a sub-block fragment, so its length is below 2MB and the walk
/// visits at most 511 pages.
fn contiguous_phys(pt: &IoPageTable<'_, ARM64LPAES1>, range: Range<u64>) -> Option<u64> {
    let start_usize = usize::try_from(range.start).ok()?;

    // SAFETY: The page table is exclusively accessed through the
    // `&mut UniqueRefGpuVm` held under the `gpuvm_unique` mutex for the duration of
    // the VM update, so no other io-pgtable operation runs concurrently.
    let base = unsafe { pt.iova_to_phys(start_usize) }?;
    // Expressly convert to u64 to work with arm 32-bit builds.
    #[allow(clippy::useless_conversion)]
    let base = u64::from(base);

    let mut iova = range.start + u64::SZ_4K;
    while iova < range.end {
        let offset = iova - range.start;
        let iova_usize = usize::try_from(iova).ok()?;
        // SAFETY: The page table is exclusively accessed through the
        // `&mut UniqueRefGpuVm` held under the `gpuvm_unique` mutex, so no
        // concurrent io-pgtable operation runs.
        let paddr = unsafe { pt.iova_to_phys(iova_usize) }?;
        // Expressly convert to u64 to work with arm 32-bit builds.
        #[allow(clippy::useless_conversion)]
        let paddr = u64::from(paddr);
        if paddr != base + offset {
            return None;
        }
        iova += u64::SZ_4K;
    }

    Some(base)
}

/// This function selects the largest supported block size (currently 4KB or 2MB)
/// that can be used for a mapping at the given address and size, respecting alignment constraints.
///
/// We can map multiple pages at once but we can't exceed the size of the
/// table entry itself. So, if mapping 4KB pages, figure out how many pages
/// can be mapped before we hit the 2MB boundary. Or, if mapping 2MB pages,
/// figure out how many pages can be mapped before hitting the 1GB boundary
/// Returns the page size (4KB or 2MB) and the number of pages that can be mapped at that size.
fn get_pgsize(addr: u64, size: u64) -> (usize, usize) {
    // Get the distance to the next boundary of 2MB block
    let blk_offset_2m = addr.wrapping_neg() % u64::SZ_2M;

    // Use 4K blocks if the address is not 2MB aligned, or we have less than 2MB to map
    if blk_offset_2m != 0 || size < u64::SZ_2M {
        let pgcount = if blk_offset_2m == 0 {
            size / u64::SZ_4K
        } else {
            u64::min(blk_offset_2m, size) / u64::SZ_4K
        };
        // CAST: This path covers less than one 2MB block, so `pgcount` is below 512.
        #[expect(clippy::as_conversions)]
        let pgcount = pgcount as usize;

        return (usize::SZ_4K, pgcount);
    }

    let blk_offset_1g = addr.wrapping_neg() % u64::SZ_1G;
    let blk_offset = if blk_offset_1g == 0 {
        u64::SZ_1G
    } else {
        blk_offset_1g
    };
    let pgcount = u64::min(blk_offset, size) / u64::SZ_2M;
    // CAST: `blk_offset` is at most 1GB, so `pgcount` is at most 512.
    #[expect(clippy::as_conversions)]
    let pgcount = pgcount as usize;

    (usize::SZ_2M, pgcount)
}

/// Maps a physical address range into the page table at the specified virtual address.
///
/// This function maps `len` bytes of physical memory starting at `paddr` to the
/// virtual address `iova`, using the protection flags specified in `prot`. It
/// automatically selects optimal page sizes to minimize page table overhead.
///
/// If the mapping fails partway through, an attempt is made to unmap
/// all successfully mapped pages before returning an error.
///
/// Returns the number of bytes successfully mapped.
fn pt_map(
    dev: &Device,
    pt: &IoPageTable<'_, ARM64LPAES1>,
    iova: u64,
    paddr: u64,
    len: u64,
    prot: u32,
) -> Result<u64> {
    let mut segment_mapped = 0u64;
    while segment_mapped < len {
        let remaining = len - segment_mapped;
        let curr_iova = iova + segment_mapped;
        let curr_paddr = paddr + segment_mapped;

        let (pgsize, pgcount) = get_pgsize(curr_iova | curr_paddr, remaining);

        // On 32-bit systems, usize is only 32 bits, so check that
        // the iova can be converted without truncation.
        let curr_iova = match usize::try_from(curr_iova) {
            Ok(curr_iova) => curr_iova,
            Err(_) => {
                dev_err!(
                    dev,
                    "curr_iova {:#x} cannot be represented as usize (max {:#x})",
                    curr_iova,
                    usize::MAX
                );

                if segment_mapped > 0 {
                    let _ = pt_unmap(dev, pt, iova..(iova + segment_mapped));
                }

                return Err(EOVERFLOW);
            }
        };

        // CAST: `PhysAddr` is as wide as a DMA address on the platforms we care about.
        #[expect(clippy::as_conversions)]
        let curr_paddr = curr_paddr as PhysAddr;

        // SAFETY:
        // No other io-pgtable operation can currently access this range because Tyr holds
        // the gpuvm_unique mutex for the entire sm_map() operation.
        // The addresses being mapped won't overlap any existing mappings in this
        // page table because drm_gpuvm_sm_map() checks each requested mapping and either unmaps
        // or remaps any overlap before creating the new mapping.
        let (mapped, result) =
            unsafe { pt.map_pages(curr_iova, curr_paddr, pgsize, pgcount, prot, GFP_KERNEL) };

        if let Err(e) = result {
            // If map_pages fails, mapped will be zero because the ARM LPAE backend
            // only updates the mapped value after the entire request succeeds.
            dev_err!(dev, "pt.map_pages failed at iova {:#x}: {:?}", curr_iova, e);
            if segment_mapped > 0 {
                let _ = pt_unmap(dev, pt, iova..(iova + segment_mapped));
            }
            return Err(e);
        }

        if mapped == 0 {
            dev_err!(dev, "Failed to map any pages at iova {:#x}", curr_iova);
            if segment_mapped > 0 {
                let _ = pt_unmap(dev, pt, iova..(iova + segment_mapped));
            }
            return Err(ENOMEM);
        }

        segment_mapped += u64::from_safe_cast(mapped);
    }

    Ok(segment_mapped)
}

/// Unmaps a virtual address range from the page table.
///
/// This function removes all page table entries in the specified range,
/// automatically handling different page sizes that may be present.
fn pt_unmap(dev: &Device, pt: &IoPageTable<'_, ARM64LPAES1>, range: Range<u64>) -> Result {
    let mut iova = range.start;
    let mut bytes_left_to_unmap = range.end - range.start;

    while bytes_left_to_unmap > 0 {
        // It is fine to use just the iova to determine the page size
        // because if the actual mapping was represented with smaller page sizes,
        // (e.g. because the physical address was not 2MiB aligned)
        // the ARM LPAE backend will notice and handle the lower-level table correctly.
        let (pgsize, pgcount) = get_pgsize(iova, bytes_left_to_unmap);

        // On 32-bit systems, usize is only 32 bits, so check that
        // the iova can be converted without truncation.
        let iova_usize = usize::try_from(iova).map_err(|_| {
            dev_err!(
                dev,
                "IOVA {:#x} cannot be represented as usize (max {:#x})",
                iova,
                usize::MAX
            );
            EOVERFLOW
        })?;

        // SAFETY:
        // No other io-pgtable operation can currently access this range because Tyr holds
        // the gpuvm_unique mutex for all vm update operations.
        // Every range passed here is fully mapped, so this page table has one
        // or more consecutive mappings starting at `iova` with the total size
        // of `pgcount * pgsize`.
        let unmapped = unsafe { pt.unmap_pages(iova_usize, pgsize, pgcount) };

        if unmapped == 0 {
            dev_err!(dev, "Failed to unmap any bytes at iova {:#x}", iova_usize);
            return Err(EINVAL);
        }

        let unmapped = u64::from_safe_cast(unmapped);
        bytes_left_to_unmap = bytes_left_to_unmap.checked_sub(unmapped).ok_or(EINVAL)?;
        iova += unmapped;
    }

    Ok(())
}

/// Unmaps the pages of `range` that are still mapped, skipping any holes.
fn pt_unmap_mapped(dev: &Device, pt: &IoPageTable<'_, ARM64LPAES1>, range: Range<u64>) -> Result {
    let mut run_start = None;
    let mut iova = range.start;

    while iova < range.end {
        let iova_usize = usize::try_from(iova).map_err(|_| EOVERFLOW)?;

        // SAFETY: The VM update holds the `gpuvm_unique` mutex, so no other
        // io-pgtable operation runs on this page table.
        let mapped = unsafe { pt.iova_to_phys(iova_usize) }.is_some();

        match (mapped, run_start) {
            (true, None) => run_start = Some(iova),
            (false, Some(start)) => {
                pt_unmap(dev, pt, start..iova)?;
                run_start = None;
            }
            _ => {}
        }

        iova += u64::SZ_4K;
    }

    match run_start {
        Some(start) => pt_unmap(dev, pt, start..range.end),
        None => Ok(()),
    }
}

/// Maximum number of VMs a single file may hold, matching panthor's
/// `PANTHOR_MAX_VMS_PER_FILE`.
const MAX_VMS_PER_FILE: usize = 32;

/// Per-open-file pool of VMs.
#[pin_data(PinnedDrop)]
pub(crate) struct VmPool<'a> {
    #[pin]
    ids: Mutex<IdPool>,
    #[pin]
    vms: XArray<Arc<Vm<'a, 'a>>>,
}

/// Error returned when a VM cannot be added to the pool. The caller
/// owns the teardown of the VM in [`AddError::vm`].
pub(crate) struct AddError<'a> {
    pub(crate) error: Error,
    pub(crate) vm: Arc<Vm<'a, 'a>>,
}

impl<'a> VmPool<'a> {
    /// Creates a new [`VmPool`].
    ///
    /// IDs start at 1, so [`MAX_VMS_PER_FILE`] + 1 slots are needed.
    pub(crate) fn new() -> Result<impl PinInit<Self>, AllocError> {
        let ids = IdPool::with_capacity(MAX_VMS_PER_FILE + 1, GFP_KERNEL)?;
        Ok(pin_init!(Self {
            ids <- new_mutex!(ids),
            vms <- XArray::new(AllocKind::Alloc),
        }))
    }

    /// Stores the VM and returns the allocated ID.
    ///
    /// On failure - ID space exhausted or a store failure - the VM is
    /// returned in an [`AddError`] so the caller owns the teardown.
    // TODO: allocate IDs with the XArray directly (once it grows range
    // allocation, the equivalent of C's `XA_LIMIT`) and drop the IdPool.
    pub(crate) fn add(&self, vm: Arc<Vm<'a, 'a>>) -> Result<u32, AddError<'a>> {
        let id32 = {
            let mut ids = self.ids.lock();
            match ids.find_unused_id(1) {
                Some(unused) => {
                    let id32 = unused.as_u32();
                    unused.acquire();
                    id32
                }
                None => return Err(AddError { error: EBUSY, vm }),
            }
        };

        let mut vms = self.vms.lock();
        match vms.store(usize::from_safe_cast(id32), vm.clone(), GFP_KERNEL) {
            Ok(prev_vm) => {
                if let Some(prev_vm) = prev_vm {
                    // An existing VM at the freshly allocated slot means the
                    // IdPool and the XArray are out of sync: the stored VM is
                    // a pool entry, so the pool kills it and the caller's VM
                    // is returned for teardown.
                    drop(vms.remove(usize::from_safe_cast(id32)));
                    drop(vms);
                    prev_vm.kill();
                    self.ids.lock().release_id(usize::from_safe_cast(id32));
                    dev_err!(vm.dev(), "VM id {id32} marked free but still in use\n");
                    return Err(AddError { error: EBUSY, vm });
                }
                Ok(id32)
            }
            Err(err) => {
                // Drop the XArray spinlock before acquiring the `ids` mutex.
                drop(vms);
                // Release the pooled id; the VM never entered the pool, so it
                // is returned to the caller for teardown.
                self.ids.lock().release_id(usize::from_safe_cast(id32));
                Err(AddError {
                    error: err.error,
                    vm: err.value,
                })
            }
        }
    }

    /// Removes and kills the VM with the given ID.
    pub(crate) fn remove(&self, id: u32) -> Result {
        let mut vms = self.vms.lock();
        let vm = match vms.remove(usize::from_safe_cast(id)) {
            Some(vm) => vm,
            None => return Err(EINVAL),
        };
        // Drop the XArray spinlock before killing, since `kill()` may sleep.
        drop(vms);
        // Kill the VM before handing the id back to the pool, so a VM is
        // never reusable while still alive.
        vm.kill();
        self.ids.lock().release_id(usize::from_safe_cast(id));
        Ok(())
    }

    /// Gets a shared reference to the VM with the given ID.
    pub(crate) fn get(&self, id: u32) -> Option<Arc<Vm<'a, 'a>>> {
        let vms = self.vms.lock();
        let borrow = vms.get(usize::from_safe_cast(id))?;
        Some(Arc::from(borrow))
    }
}

#[pinned_drop]
impl PinnedDrop for VmPool<'_> {
    fn drop(self: Pin<&mut Self>) {
        // Kill every VM left in the pool. The ID range is bounded by
        // `MAX_VMS_PER_FILE`, so this loop is cheap and runs at file close.
        for id in 1..=MAX_VMS_PER_FILE {
            // Release the XArray lock guard before killing: `kill()` may sleep.
            let vm = self.vms.lock().remove(id);
            if let Some(vm) = vm {
                vm.kill();
            }
        }
    }
}
