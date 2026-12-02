// SPDX-License-Identifier: GPL-2.0

//! Nova Core GPU Driver

use kernel::{
    debugfs,
    driver::Registration,
    pci,
    prelude::*,
    InPlaceModule, //
};

pub mod api;
mod driver;
mod falcon;
mod fb;
mod firmware;
mod fsp;
mod gpu;
mod gsp;
mod irq;
mod mctp;
mod mm;
#[macro_use]
mod num;
mod regs;
mod sbuffer;
#[cfg(CONFIG_NOVA_CORE_SELFTESTS)]
mod selftest;
mod vbios;
mod vgpu;

pub(crate) const MODULE_NAME: &core::ffi::CStr = <LocalModule as kernel::ModuleMetadata>::NAME;

// TODO: Move this into per-module data once that exists.
static mut DEBUGFS_ROOT: Option<debugfs::Dir> = None;

kernel::sync::global_lock! {
    // SAFETY: Initialized once in `NovaCoreModule::init` before driver registration
    // and cleared in `DebugfsRootGuard::drop` after driver unregistration.
    unsafe(uninit) static RETAINED_LOGS: Mutex<KVec<gsp::logs::RetainedLogEntry>> = KVec::new();
}

/// Returns whether GSP-RM `debugfs` log buffers should be retained after teardown.
pub(crate) fn keep_gsp_logging() -> bool {
    module_parameters::keep_gsp_logging.value()
}

/// Returns the module-wide `debugfs` root directory (`nova-core`).
pub(crate) fn debugfs_root() -> &'static debugfs::Dir {
    #[allow(static_mut_refs)]
    // SAFETY: `DEBUGFS_ROOT` is initialized before driver registration and cleared
    // only after driver unregistration, so no device code can race with its mutation.
    //
    // PANIC: `DEBUGFS_ROOT` is always `Some` while the PCI driver is registered.
    unsafe { DEBUGFS_ROOT.as_ref() }.expect("DEBUGFS_ROOT not initialized")
}

/// Removes any retained `debugfs` log directory previously stored for `dev_name`.
pub(crate) fn clear_retained_logs_for(dev_name: &CStr) {
    let mut retained = RETAINED_LOGS.lock();
    retained.retain(|entry| entry.dev_name() != dev_name);
}

/// Publishes a retained snapshot of GSP log buffers in `debugfs` until module unload.
pub(crate) fn store_retained_logs(dev_name: &CStr, logs: gsp::logs::RetainedLogs) -> Result {
    let mut retained = RETAINED_LOGS.lock();
    retained.retain(|entry| entry.dev_name() != dev_name);

    let entry = gsp::logs::RetainedLogEntry::new(debugfs_root(), dev_name, logs)?;
    retained.push(entry, GFP_KERNEL)?;

    Ok(())
}

/// Guard that clears retained logs and `DEBUGFS_ROOT` when dropped.
struct DebugfsRootGuard;

impl Drop for DebugfsRootGuard {
    fn drop(&mut self) {
        // Drop retained `debugfs` scopes and free the `KVec` backing allocation
        // before removing `DEBUGFS_ROOT`.
        *RETAINED_LOGS.lock() = KVec::new();

        // SAFETY: This guard is dropped after `_driver` (due to field order),
        // so the driver is unregistered and no probe() can be running.
        unsafe { DEBUGFS_ROOT = None };
    }
}

#[pin_data]
struct NovaCoreModule {
    // Fields are dropped in declaration order, so `_driver` is dropped first,
    // then `_debugfs_guard` clears retained logs and `DEBUGFS_ROOT`.
    #[pin]
    _driver: Registration<pci::Adapter<driver::NovaCoreDriver>>,
    _debugfs_guard: DebugfsRootGuard,
}

impl InPlaceModule for NovaCoreModule {
    fn init(module: &'static kernel::ThisModule) -> impl PinInit<Self, Error> {
        let dir = debugfs::Dir::new(c"nova-core");

        // SAFETY: We are the only driver code running during init, so `RETAINED_LOGS`
        // is initialized exactly once before any driver callback can access it.
        unsafe { RETAINED_LOGS.init() };

        // SAFETY: We are the only driver code running during init, so there
        // cannot be any concurrent access to `DEBUGFS_ROOT`.
        unsafe { DEBUGFS_ROOT = Some(dir) };

        try_pin_init!(Self {
            _driver <- Registration::new(MODULE_NAME, module),
            _debugfs_guard: DebugfsRootGuard,
        })
    }
}

module! {
    type: NovaCoreModule,
    name: "nova-core",
    authors: ["Danilo Krummrich"],
    description: "Nova Core GPU driver",
    license: "GPL v2",
    firmware: [],
    params: {
        keep_gsp_logging: bool {
            default: false,
            description: "Retain GSP-RM debugfs log buffers after probe failure or unbind",
        },
    },
}

kernel::module_firmware!(firmware::ModInfoBuilder);
