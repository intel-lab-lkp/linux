/* SPDX-License-Identifier: GPL-2.0+ WITH Linux-syscall-note */
/*
 * Controls header for IT6625/IT6626 driver
 */

#ifndef _UAPI_LINUX_IT6625_H
#define _UAPI_LINUX_IT6625_H

#include <linux/v4l2-controls.h>

/*
 * Currently detected HDMI audio sampling rate, in Hz. Read-only.
 * 0 means the rate is unavailable/unknown: no audio is currently
 * present on the input, the hardware reported a sample-rate id this
 * driver doesn't recognize, or the status read itself failed. Never a
 * literal 0 Hz sample rate.
 */
#define V4L2_CID_IT6625_AUDIO_SAMPLING_RATE	(V4L2_CID_USER_IT6625_BASE + 0)

/*
 * Whether HDMI audio is currently present on the input. Read-only.
 */
#define V4L2_CID_IT6625_AUDIO_PRESENT		(V4L2_CID_USER_IT6625_BASE + 1)

/*
 * Coding type of the HDMI audio stream, as last successfully read from the
 * bridge. Read-only menu. It is kept, not cleared, when audio goes away or
 * a status read fails, so it describes the current stream only while
 * V4L2_CID_IT6625_AUDIO_PRESENT is set and
 * V4L2_CID_IT6625_AUDIO_SAMPLING_RATE is non-zero.
 *
 * LPCM:  linear PCM, captured as is.
 * NLPCM, HBR: IEC 61937 compressed stream, as reported by the bridge
 *        firmware (which also reports HBR for plain 48 kHz DTS). The
 *        capture layout follows V4L2_CID_IT6625_AUDIO_SAMPLING_RATE: at
 *        768/705.6 kHz (TrueHD/MAT, DTS-HD MA) 8 channels on 4 I2S lanes
 *        at a quarter of that rate, otherwise (AC-3, DTS, ...) 2 channels
 *        at that rate.
 * DSD:   one-bit audio; not capturable.
 */
#define V4L2_CID_IT6625_AUDIO_TYPE		(V4L2_CID_USER_IT6625_BASE + 2)

enum v4l2_it6625_audio_type {
	V4L2_IT6625_AUDIO_TYPE_LPCM = 0,
	V4L2_IT6625_AUDIO_TYPE_NLPCM = 1,
	V4L2_IT6625_AUDIO_TYPE_HBR = 2,
	V4L2_IT6625_AUDIO_TYPE_DSD = 3,
};

#endif /* _UAPI_LINUX_IT6625_H */
