// SPDX-License-Identifier: GPL-2.0

//! Integer arithmetic helpers.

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

/// Returns the remainder of an [`i64`] dividend divided by an [`i32`] divisor.
///
/// A non-zero remainder has the sign of `dividend`.
///
/// # Panics
///
/// Panics if `divisor` is zero, or if `dividend` is [`i64::MIN`] and `divisor` is `-1`.
#[inline]
pub fn rem_s64(dividend: i64, divisor: i32) -> i64 {
    if divisor == 0 {
        panic!("attempt to calculate the remainder with a divisor of zero");
    }

    if dividend == i64::MIN && divisor == -1 {
        panic!("attempt to calculate the remainder with overflow");
    }

    #[cfg(CONFIG_64BIT)]
    {
        dividend % i64::from(divisor)
    }

    #[cfg(not(CONFIG_64BIT))]
    {
        let mut rem = 0;

        // SAFETY: The checks above exclude a zero divisor and `i64::MIN / -1`.
        // `&mut rem` provides a valid, aligned, writable pointer for this call.
        unsafe { bindings::div_s64_rem(dividend, divisor, &mut rem) };

        i64::from(rem)
    }
}
