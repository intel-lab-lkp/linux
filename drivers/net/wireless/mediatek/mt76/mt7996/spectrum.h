/* SPDX-License-Identifier: BSD-3-Clause-Clear */

#ifndef __MT7996_SPECTRUM_H
#define __MT7996_SPECTRUM_H

#include <net/spectrum.h>

#define MT7996_SPECTRUM_SUBBUF_SIZE	(17 * 1024)
#define MT7996_SPECTRUM_SUBBUFS		32

enum mt7996_spectrum_bw {
	MT7996_SPECTRUM_BW_20 = 0,
	MT7996_SPECTRUM_BW_40,
	MT7996_SPECTRUM_BW_80,
	MT7996_SPECTRUM_BW_160,
	MT7996_SPECTRUM_BW_320,
	MT7996_SPECTRUM_BW_AUTO,
};

enum mt7996_spectrum_trigger {
	MT7996_SPECTRUM_TRIGGER_DISABLE = 0,
	MT7996_SPECTRUM_TRIGGER_MANUAL,
	MT7996_SPECTRUM_TRIGGER_BACKGROUND,
};

/**
 * MT7996_SPECTRUM_MAX_SAMPLES - maximum number of samples in a single capture
 */
#define MT7996_SPECTRUM_MAX_SAMPLES	2048

/**
 * struct mt7996_spectrum_capture - spectrum data format
 * @tlv:                with @tlv.type being %MT7996_SPECTRUM_CAPTURE_TYPE
 * @adc_bits:           number of bits of a full scale data value
 * @seq:                sequence number, %0 on first capture after
 *                      (re)triggering
 * @timestamp:          time since boot in nanoseconds
 * @capture_node:       data origin along the internal signal path
 * @center_freq_mhz:    frequency (MHz) the radio was tuned to
 * @bandwidth_mhz:      bandwidth (MHz) for which the capture was requested
 * @samplerate_mhz:     samplerate (MHz) of the capture
 * @gain_mb:            gain in mB applied before analog-digital conversion
 * @band:               band, one of &enum nl80211_band
 * @data:               raw I/Q values (signed)
 *
 * The number of I/Q pairs in @data is
 * ``(tlv.length -
 *    (sizeof(struct mt7996_spectrum_capture) -
 *     sizeof(struct spectrum_capture_tlv))) / (2 * sizeof(__le32))``.
 *
 * @seq increases on each successful capture. A gap in the sequence numbers
 * indicates that some captures have been dropped because the relay channel was
 * full due to not being read from.
 */
struct mt7996_spectrum_capture {
	struct spectrum_capture_tlv tlv;

	u8 adc_bits;
	__le32 seq;
	__le64 timestamp;
	__le32 capture_node;
	__le32 center_freq_mhz;
	__le16 bandwidth_mhz;
	__le16 samplerate_mhz;
	__le16 gain_mb;
	u8 band;
	/* private: padding */
	u8 _rsv;
	/* public: */

	struct {
		__le32 i, q;
	} data[];
} __packed;

#endif /* __MT7996_SPECTRUM_H */
