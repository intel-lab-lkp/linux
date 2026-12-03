// SPDX-License-Identifier: GPL-2.0

//! Led mode for the `struct led_classdev_mc`.
//!
//! C header: [`include/linux/led-class-multicolor.h`](srctree/include/linux/led-class-multicolor.h)

use core::{
    fmt::Debug,
    num::NonZero,
    ptr, //
};

use crate::{
    sync::atomic::{
        Atomic,
        Relaxed, //
    },
    types::ScopeGuard, //
};

use super::*;

/// The led mode for the `struct led_classdev_mc`. Leds with this mode can have multiple colors.
pub enum MultiColor {}
impl Mode for MultiColor {
    type Device<'bound, T: LedOps<Mode = Self> + 'bound> = MultiColorDevice<'bound, T>;
}
impl private::Sealed for MultiColor {}

/// The multicolor sub led info representation.
///
/// This structure represents the Rust abstraction for a C `struct mc_subled`.
///
/// # Invariants
///
/// A [`MultiColorSubLed`] instance represents a valid `struct mc_subled`.
#[repr(transparent)]
pub struct MultiColorSubLed(Opaque<bindings::mc_subled>);

/// Builder for [`MultiColorSubLed`].
pub struct MultiColorSubLedBuilder {
    color: Color,
    initial_intensity: u32,
    max_intensity: Option<NonZero<u32>>,
    channel: u32,
}

impl MultiColorSubLed {
    /// Alias for [`MultiColorSubLedBuilder::new()`].
    #[inline]
    pub const fn builder(color: Color) -> MultiColorSubLedBuilder {
        MultiColorSubLedBuilder::new(color)
    }

    /// The color of the sub led.
    #[inline]
    pub fn color(&self) -> Color {
        // SAFETY: `self.0.get()` is guaranteed to be a valid pointer to `mc_subled`.
        let index = unsafe { (*self.0.get()).color_index };

        Color::try_from(index).unwrap_or_default()
    }

    /// Arbitrary data for the driver of the sub led.
    #[inline]
    pub fn channel(&self) -> u32 {
        // SAFETY: `self.0.get()` is guaranteed to be a valid pointer to `mc_subled`.
        unsafe { (*self.0.get()).channel }
    }

    /// Max intensity of the sub led.
    ///
    /// A result of `None` means, equal to [`LedOps::MAX_BRIGHTNESS`].
    #[inline]
    pub fn max_intensity(&self) -> Option<NonZero<u32>> {
        // SAFETY: `self.0.get()` is guaranteed to be a valid pointer to `mc_subled`.
        let max_intensity = unsafe { (*self.0.get()).max_intensity };

        NonZero::new(max_intensity)
    }

    /// The intensity of the sub led.
    #[inline]
    pub fn intensity(&self) -> u32 {
        // SAFETY:
        // - `self.0.get()` is guaranteed to be a valid pointer to `mc_subled`.
        // - C does cause data races, but we treat it as atomic operations.
        let intensity = unsafe { Atomic::from_ptr(&raw mut (*self.0.get()).intensity) };

        intensity.load(Relaxed)
    }

    /// The brightness of the sub led.
    #[inline]
    pub fn brightness(&self) -> u32 {
        // SAFETY:
        // - `self.0.get()` is guaranteed to be a valid pointer to `mc_subled`.
        // - C does cause data races, but we treat it as atomic operations.
        let brightness = unsafe { Atomic::from_ptr(&raw mut (*self.0.get()).brightness) };

        brightness.load(Relaxed)
    }
}

impl MultiColorSubLedBuilder {
    /// Create a new multicolor sub led info.
    #[inline]
    pub const fn new(color: Color) -> Self {
        Self {
            color,
            initial_intensity: 0,
            max_intensity: None,
            channel: 0,
        }
    }

    /// Set arbitrary data for the driver.
    #[inline]
    pub const fn channel(mut self, channel: u32) -> Self {
        self.channel = channel;
        self
    }

    /// Set the initial intensity of the subled.
    #[inline]
    pub const fn initial_intensity(mut self, intensity: u32) -> Self {
        self.initial_intensity = intensity;
        self
    }

    /// Set the maximum supported intensity of the subled.
    #[inline]
    pub const fn max_intensity(mut self, max_intensity: NonZero<u32>) -> Self {
        self.max_intensity = Some(max_intensity);
        self
    }

    /// Build the sub led descriptor.
    #[inline]
    pub const fn build(self) -> MultiColorSubLed {
        MultiColorSubLed(Opaque::new(bindings::mc_subled {
            brightness: 0,
            channel: self.channel,
            color_index: self.color as u32,
            intensity: self.initial_intensity,
            max_intensity: if let Some(max_intensity) = self.max_intensity {
                max_intensity.get()
            } else {
                0
            },
        }))
    }
}

impl Unpin for MultiColorSubLed {}

// SAFETY: `MultiColorSubLed` can be shared among threads.
unsafe impl Sync for MultiColorSubLed {}

impl Clone for MultiColorSubLed {
    fn clone(&self) -> Self {
        Self(Opaque::new(bindings::mc_subled {
            color_index: self.color() as u32,
            brightness: self.brightness(),
            intensity: self.intensity(),
            max_intensity: self.max_intensity().map(NonZero::get).unwrap_or_default(),
            channel: self.channel(),
        }))
    }
}

impl Debug for MultiColorSubLed {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("MultiColorSubLed")
            .field("color", &self.color())
            .field("brightness", &self.brightness())
            .field("intensity", &self.intensity())
            .field("max_intensity", &self.max_intensity())
            .field("channel", &self.channel())
            .finish()
    }
}

/// The multicolor led class device representation.
///
/// This structure represents the Rust abstraction for a multicolor led class device.
#[pin_data(PinnedDrop)]
pub struct MultiColorDevice<'bound, T: 'bound = ()> {
    #[pin]
    ops: T,
    #[pin]
    classdev: Opaque<bindings::led_classdev_mc>,
    _p: PhantomData<&'bound ()>,
}

impl<'init, S: DeviceBuilderState> DeviceBuilder<'init, S> {
    /// Registers a new [`MultiColorDevice`].
    pub fn build_multicolor<'bound: 'init, T: LedOps<Mode = MultiColor> + 'bound>(
        self,
        parent: &'bound device::Device<Bound>,
        ops: impl PinInit<T, Error> + 'init,
        subleds: &'init [MultiColorSubLed],
    ) -> impl PinInit<MultiColorDevice<'bound, T>, Error> + 'init {
        const_assert!(T::MAX_BRIGHTNESS <= i32::MAX.unsigned_abs() || !T::HAS_BRIGHTNESS_GET);

        try_pin_init!(MultiColorDevice {
            ops <- ops,
            classdev <- Opaque::try_ffi_init(|ptr: *mut bindings::led_classdev_mc| {
                let mut colors = [false; bindings::LED_COLOR_ID_MAX as usize];
                for subled in subleds {
                    let color = subled.color() as usize;
                    if colors[color] {
                        dev_err!(parent.as_ref(), "duplicate color in multicolor led\n");
                        return Err(EINVAL);
                    }
                    colors[color] = true;
                }
                let subleds_box = KBox::pin_slice::<_, _, Error, Error>(
                    |index| Ok(subleds[index].clone()),
                    subleds.len(),
                    GFP_KERNEL,
                )?;
                let subleds_box_raw = KBox::into_raw(Pin::into_inner(subleds_box));

                let subled_guard = ScopeGuard::new(|| {
                    // SAFETY: `subleds_box_raw` is guaranteed to be a valid pointer to
                    // `[MultiColorSubLed]`.
                    drop(unsafe { <KBox<[MultiColorSubLed]>>::from_raw(subleds_box_raw) });
                });

                // SAFETY: `try_ffi_init` guarantees that `ptr` is valid for write.
                // `led_classdev_mc` gets fully initialized in-place by
                // `led_classdev_multicolor_register_ext` including `mutex` and `list_head`.
                unsafe {
                    ptr.write(bindings::led_classdev_mc {
                        led_cdev: bindings::led_classdev {
                            brightness_set: (!T::BLOCKING)
                                .then_some(Adapter::<T>::brightness_set_callback),
                            brightness_set_blocking: T::BLOCKING
                                .then_some(Adapter::<T>::brightness_set_blocking_callback),
                            brightness_get: T::HAS_BRIGHTNESS_GET
                                .then_some(Adapter::<T>::brightness_get_callback),
                            blink_set: T::HAS_BLINK_SET.then_some(Adapter::<T>::blink_set_callback),
                            max_brightness: T::MAX_BRIGHTNESS,
                            brightness: self.initial_brightness,
                            color: self.color as u32,
                            name: self.name.map_or(core::ptr::null(), CStrExt::as_char_ptr),
                            ..bindings::led_classdev::default()
                        },
                        num_colors: u32::try_from(subleds_box_raw.len())?,
                        // CAST: By its type invariant `MultiColorSubLed` represents a valid
                        // `mc_subled`.
                        subled_info: subleds_box_raw.cast::<bindings::mc_subled>(),
                    })
                };

                let mut init_data = bindings::led_init_data {
                    fwnode: self
                        .fwnode
                        .as_ref()
                        .map_or(core::ptr::null_mut(), |fwnode| fwnode.as_raw()),
                    default_label: core::ptr::null(),
                    devicename: self
                        .devicename
                        .map_or(core::ptr::null(), CStrExt::as_char_ptr),
                    devname_mandatory: self.devname_mandatory,
                };

                // SAFETY:
                // - `parent.as_ref().as_raw()` is guaranteed to be a pointer to a valid
                //    `device`.
                // - `ptr` is guaranteed to be a pointer to an initialized `led_classdev_mc`.
                to_result(unsafe {
                    bindings::led_classdev_multicolor_register_ext(
                        parent.as_ref().as_raw(),
                        ptr,
                        if self.name.is_none() {
                            &raw mut init_data
                        } else {
                            core::ptr::null_mut()
                        },
                    )
                })?;

                subled_guard.dismiss();

                core::mem::forget(self.fwnode); // keep the reference count incremented

                Ok::<_, Error>(())
            }),
            _p: PhantomData,
        })
    }
}

impl<'bound, T: 'bound> MultiColorDevice<'bound, T> {
    /// # Safety
    /// `led_cdev` must be a valid pointer to a `led_classdev` embedded within a
    /// [`MultiColorDevice`].
    #[inline]
    unsafe fn from_raw<'a>(led_cdev: *mut bindings::led_classdev) -> &'a Self {
        // SAFETY: The function's contract guarantees that `led_cdev` points to a `led_classdev`
        // field embedded within a valid `led::MultiColorDevice`. `container_of!` can therefore
        // safely calculate the address of the containing struct.
        let led_mc_cdev = unsafe { container_of!(led_cdev, bindings::led_classdev_mc, led_cdev) };

        // SAFETY: It is guaranteed that `led_mc_cdev` points to a `led_classdev_mc`
        // field embedded within a valid `led::MultiColorDevice`. `container_of!` can therefore
        // safely calculate the address of the containing struct.
        unsafe { &*container_of!(Opaque::cast_from(led_mc_cdev), Self, classdev) }
    }

    /// Returns the subleds passed to [`DeviceBuilder::build_multicolor()`].
    #[inline]
    pub fn subleds(&self) -> &[MultiColorSubLed] {
        // SAFETY: The existence of `self` guarantees that `self.classdev.get()` is a pointer to a
        // valid `led_classdev_mc`.
        let subled_info = unsafe { (*self.classdev.get()).subled_info };

        // SAFETY: The existence of `self` guarantees that `self.classdev.get()` is a pointer to a
        // valid `led_classdev_mc`.
        let num_colors = unsafe { (*self.classdev.get()).num_colors };

        // SAFETY: `subled_info` is a valid pointer to `mc_subled[num_colors]`.
        // CAST: By its type invariant `MultiColorSubLed` represents a valid `mc_subled`.
        unsafe {
            core::slice::from_raw_parts(
                subled_info.cast::<MultiColorSubLed>(),
                // CAST: It is guaranteed that `num_colors` fits into an `usize`.
                num_colors as usize,
            )
        }
    }
}

impl<'bound, T: LedOps + 'bound> Deref for MultiColorDevice<'bound, T> {
    type Target = T;

    fn deref(&self) -> &Self::Target {
        &self.ops
    }
}

// SAFETY: A `led::MultiColorDevice` can be unregistered from any thread.
unsafe impl<'bound, T: 'bound + Send> Send for MultiColorDevice<'bound, T> {}

// SAFETY: `led::MultiColorDevice` can be shared among threads because all methods of `led::Device`
// are thread safe.
unsafe impl<'bound, T: 'bound + Sync> Sync for MultiColorDevice<'bound, T> {}

struct Adapter<T: LedOps<Mode = MultiColor>> {
    _p: PhantomData<T>,
}

impl<T: LedOps<Mode = MultiColor>> Adapter<T> {
    /// # Safety
    /// `led_cdev` must be a valid pointer to a `led_classdev` embedded within a
    /// `led::MultiColorDevice`.
    /// This function is called on setting the brightness of a led.
    unsafe extern "C" fn brightness_set_callback(
        led_cdev: *mut bindings::led_classdev,
        brightness: u32,
    ) {
        // SAFETY: The function's contract guarantees that `led_cdev` is a valid pointer to a
        // `led_classdev` embedded within a `led::MultiColorDevice`.
        let classdev = unsafe { MultiColorDevice::<T>::from_raw(led_cdev) };

        // SAFETY: `classdev.classdev.get()` is guaranteed to be a pointer to a valid
        // `led_classdev_mc`.
        unsafe { bindings::led_mc_calc_color_components(classdev.classdev.get(), brightness) };

        let _ = classdev.brightness_set(brightness);
    }

    /// # Safety
    /// `led_cdev` must be a valid pointer to a `led_classdev` embedded within a
    /// `led::MultiColorDevice`.
    /// This function is called on setting the brightness of a led immediately.
    unsafe extern "C" fn brightness_set_blocking_callback(
        led_cdev: *mut bindings::led_classdev,
        brightness: u32,
    ) -> i32 {
        from_result(|| {
            // SAFETY: The function's contract guarantees that `led_cdev` is a valid pointer to a
            // `led_classdev` embedded within a `led::MultiColorDevice`.
            let classdev = unsafe { MultiColorDevice::<T>::from_raw(led_cdev) };

            // SAFETY: `classdev.classdev.get()` is guaranteed to be a pointer to a valid
            // `led_classdev_mc`.
            unsafe { bindings::led_mc_calc_color_components(classdev.classdev.get(), brightness) };

            classdev.brightness_set(brightness)?;
            Ok(0)
        })
    }

    /// # Safety
    /// `led_cdev` must be a valid pointer to a `led_classdev` embedded within a
    /// `led::MultiColorDevice`.
    /// This function is called on getting the brightness of a led.
    unsafe extern "C" fn brightness_get_callback(led_cdev: *mut bindings::led_classdev) -> u32 {
        // SAFETY: The function's contract guarantees that `led_cdev` is a valid pointer to a
        // `led_classdev` embedded within a `led::MultiColorDevice`.
        let classdev = unsafe { MultiColorDevice::<T>::from_raw(led_cdev) };

        // CAST: Resulting value will be casted back to i32 in the led subsystem.
        from_result(|| {
            classdev
                .brightness_get()
                .inspect(|val| debug_assert!(*val <= T::MAX_BRIGHTNESS))
                .and_then(|val| Ok(i32::try_from(val)?))
        }) as u32
    }

    /// # Safety
    /// `led_cdev` must be a valid pointer to a `led_classdev` embedded within a
    /// `led::MultiColorDevice`.
    /// `delay_on` and `delay_off` must be valid pointers to `usize` and have
    /// exclusive access for the period of this function.
    /// This function is called on enabling hardware accelerated blinking.
    unsafe extern "C" fn blink_set_callback(
        led_cdev: *mut bindings::led_classdev,
        delay_on: *mut usize,
        delay_off: *mut usize,
    ) -> i32 {
        from_result(|| {
            // SAFETY: The function's contract guarantees that `led_cdev` is a valid pointer to a
            // `led_classdev` embedded within a `led::MultiColorDevice`.
            let classdev = unsafe { MultiColorDevice::<T>::from_raw(led_cdev) };

            classdev.blink_set(
                // SAFETY: The function's contract guarantees that `delay_on` points to a `usize`
                // and is exclusive for the period of this function.
                unsafe { &mut *delay_on },
                // SAFETY: The function's contract guarantees that `delay_off` points to a `usize`
                // and is exclusive for the period of this function.
                unsafe { &mut *delay_off },
            )?;
            Ok(0)
        })
    }
}

#[pinned_drop]
impl<'bound, T: 'bound> PinnedDrop for MultiColorDevice<'bound, T> {
    fn drop(self: Pin<&mut Self>) {
        let raw = self.classdev.get();
        // SAFETY: The existence of `self` guarantees that `self.classdev.get()` is a pointer to a
        // valid `led_classdev_mc`.
        let dev: &device::Device = unsafe { device::Device::from_raw((*raw).led_cdev.dev) };

        let _fwnode = dev
            .fwnode()
            // SAFETY: the reference count of `fwnode` has previously been
            // incremented in `led::DeviceBuilder::build_multicolor`.
            .map(|fwnode| unsafe { ARef::from_raw(NonNull::from(fwnode)) });

        // SAFETY: The existence of `self` guarantees that `self.classdev` has previously been
        // successfully registered with `led_classdev_multicolor_register_ext`.
        unsafe { bindings::led_classdev_multicolor_unregister(raw) };

        // SAFETY: `raw` is guaranteed to be a valid pointer to `led_classdev_mc`.
        let led_cdev = unsafe { &*raw };

        // SAFETY: `led_cdev.subled_info` is guaranteed to be a valid pointer to
        // `[MultiColorSubLed]` with length of `led_cdev.num_colors`.
        // See `led::DeviceBuilder::build_multicolor`.
        drop(unsafe {
            KBox::from_raw(ptr::slice_from_raw_parts_mut(
                led_cdev.subled_info.cast::<MultiColorSubLed>(),
                // CAST: `num_colors` was originally converted from a `usize` in
                // `DeviceBuilder::build_multicolor`. Thus it is guaranteed that
                // `num_colors` fits into an usize.
                led_cdev.num_colors as usize,
            ))
        });
    }
}
