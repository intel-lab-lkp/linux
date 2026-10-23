// SPDX-License-Identifier: GPL-2.0

//! Integer arithmetic helpers.
//!
//! C header: [`include/linux/math64.h`](srctree/include/linux/math64.h).

/// Divides an [`i64`] dividend by an [`i64`] divisor, rounding towards zero.
///
/// # Panics
///
/// Panics if `divisor` is zero, or if `dividend` is [`i64::MIN`] and `divisor` is `-1`.
#[inline]
pub fn div64_s64(dividend: i64, divisor: i64) -> i64 {
    if divisor == 0 {
        panic!("attempt to divide by zero");
    }

    if dividend == i64::MIN && divisor == -1 {
        panic!("attempt to divide with overflow");
    }

    #[cfg(CONFIG_64BIT)]
    {
        dividend / divisor
    }

    #[cfg(not(CONFIG_64BIT))]
    {
        // SAFETY: The checks above exclude a zero divisor and `i64::MIN / -1`.
        unsafe { bindings::div64_s64(dividend, divisor) }
    }
}

/// Divides an [`i64`] dividend by an [`i32`] divisor, returning `(quotient, remainder)`.
///
/// The quotient is rounded towards zero. A non-zero remainder has the sign of `dividend`.
///
/// # Panics
///
/// Panics if `divisor` is zero, or if `dividend` is [`i64::MIN`] and `divisor` is `-1`.
#[inline]
pub fn div_s64_rem(dividend: i64, divisor: i32) -> (i64, i32) {
    if divisor == 0 {
        panic!("attempt to divide by zero");
    }

    if dividend == i64::MIN && divisor == -1 {
        panic!("attempt to divide with overflow");
    }

    #[cfg(CONFIG_64BIT)]
    {
        let divisor = i64::from(divisor);
        let quotient = dividend / divisor;
        let remainder = dividend % divisor;

        // CAST: |remainder| < |divisor| <= 2^31, so the remainder fits in i32.
        (quotient, remainder as i32)
    }

    #[cfg(not(CONFIG_64BIT))]
    {
        let mut remainder = 0;

        // SAFETY: The checks above exclude a zero divisor and `i64::MIN / -1`.
        // `&mut remainder` provides a valid, aligned, writable pointer for this call.
        let quotient = unsafe { bindings::div_s64_rem(dividend, divisor, &mut remainder) };

        (quotient, remainder)
    }
}
