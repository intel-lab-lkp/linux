/* SPDX-License-Identifier: ISC */

#ifndef _NET_SPECTRUM
#define _NET_SPECTRUM

#include <linux/compiler_attributes.h>
#include <linux/types.h>

/* Spectrum capture format given to userspace via debugfs.
 *
 * Please keep the type/length at the front position and change
 * other fields after adding another sample type
 *
 * TODO: this might need rework when switching to nl80211-based
 * interface.
 */
enum spectrum_capture_type {
	ATH_FFT_SAMPLE_HT20 = 1,
	ATH_FFT_SAMPLE_HT20_40,
	ATH_FFT_SAMPLE_ATH10K,
	ATH_FFT_SAMPLE_ATH11K,
	MT7996_SPECTRUM_CAPTURE_TYPE,
};

struct spectrum_capture_tlv {
	u8 type;	/* see spectrum_capture_type */
	__be16 length;
	/* type dependent data follows */
} __packed;

#endif /* _NET_SPECTRUM */
