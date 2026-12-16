// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   ALSA driver for Reloop Jockey 3 devices
 *   Ploytec PCM encoding/decoding functions for the S24_3LE format (3 bytes per sample)
 *
 *   Copyright (c) 2026 by Frank van de Pol <fvdpol@gmail.com>
 */

#include <linux/cache.h>
#include <linux/prefetch.h>
#include <linux/unaligned.h>
#include <linux/string.h>
#include "ploytec_codec.h"

/**
 * DOC: Why the wire format looks like this
 *
 * The "bit-plane" layout implemented below is not an arbitrary scramble; it is
 * a direct image of how the hardware moves audio. On the Jockey 3 the USB
 * device controller (NXP ISP1583) runs in split-bus mode, and the serial
 * data lines of the capture ADCs are wired straight onto the low bits of its
 * 16-bit DMA bus - one converter per bus bit. The controller samples the whole
 * bus once per bit clock and streams the result to the host, so every byte on
 * the wire is a snapshot of all the channel data lines at one instant.
 *
 * Decoding a frame is therefore a transpose:
 *
 * - The byte index is one bit-clock tick, most significant bit first: wire
 *   byte 0 carries bit 23 of the current sample, wire byte 23 carries bit 0.
 * - The bit position within each byte is one physical converter line, that is
 *   one channel (bit 0, bit 1, bit 2, ... for successive converters).
 * - The frame is two 24-byte halves, the left and right sub-frames of the
 *   underlying I2S frame. On capture an 8-byte gap sits between and after the
 *   halves: it is the unused tail of each 32-bit I2S slot (64-byte frame).
 *   Playback is generated on the byte-wide microprocessor bus instead, so its
 *   slots are packed to 24 bits with no gap (48-byte frame).
 *
 * Because the geometry follows from the I2S timing and the DMA bus width, it
 * is fixed regardless of how many converters are populated. That is why the
 * codec always works in 8-channel-wide slices and simply ignores the bit
 * positions that carry no converter (the Jockey 3 populates three capture
 * lines and two playback lines).
 *
 * This is a model inferred from the board schematic and the observed stream
 * rather than from vendor documentation, but it accounts for every bit of the
 * format the functions below implement.
 */

#if IS_ENABLED(CONFIG_SND_USB_JOCKEY3_REFERENCE_CODEC)

/*
 * The reference implementation of the Ploytec codec performs a bit
 * gather/scatter operation with minimal optimization. It mainly serves as a
 * readable definition of the wire format, and as the oracle the optimized
 * variants below are validated against.
 *
 * Selected by CONFIG_SND_USB_JOCKEY3_REFERENCE_CODEC.
 */

/**
 * ploytec_encode_s24_3le() - Encode 4-channel S24_3LE to 48-byte Ploytec frame
 * @dest: 48-byte destination buffer
 * @src: 12-byte source buffer (4 channels * 3 bytes)
 *
 * Ploytec Bit-Plane Interleaving (Playback):
 * The firmware uses a non-standard "bit-plane" format where bits from different
 * channels are interleaved into the same byte.
 * - Each 48-byte frame carries one PCM frame: a single sample for each of
 *   the 4 channels, spread one bit per wire byte.
 * - Bytes 0-23: ALSA Channels 1 & 3
 * - Bytes 24-47: ALSA Channels 2 & 4
 * - Within each 24-byte block, bits are grouped by significance:
 *   - [0-7]: Most significant bits
 *   - [8-15]: Middle bits
 *   - [16-23]: Least significant bits
 * - bit 0 of each byte corresponds to the first channel in the pair.
 * - bit 1 of each byte corresponds to the second channel in the pair.
 */
static inline void ploytec_encode_s24_3le(u8 *dest, const u8 *src)
{
	int i;

	for (i = 0; i < 8; i++) {
		/* First 24 bytes: odd channels (ALSA Ch 1 & 3) */
		dest[i]      = (((src[2] >> (7 - i)) & 1) << 0) | (((src[8] >> (7 - i)) & 1) << 1);
		dest[8 + i]  = (((src[1] >> (7 - i)) & 1) << 0) | (((src[7] >> (7 - i)) & 1) << 1);
		dest[16 + i] = (((src[0] >> (7 - i)) & 1) << 0) | (((src[6] >> (7 - i)) & 1) << 1);

		/* Second 24 bytes: even channels (ALSA Ch 2 & 4) */
		dest[24 + i] = (((src[5] >> (7 - i)) & 1) << 0) | (((src[11] >> (7 - i)) & 1) << 1);
		dest[32 + i] = (((src[4] >> (7 - i)) & 1) << 0) | (((src[10] >> (7 - i)) & 1) << 1);
		dest[40 + i] = (((src[3] >> (7 - i)) & 1) << 0) | (((src[9]  >> (7 - i)) & 1) << 1);
	}
}

/**
 * ploytec_decode_s24_3le() - Decode 64-byte Ploytec frame to 6-channel S24_3LE
 * @dest: 18-byte destination buffer (6 channels * 3 bytes)
 * @src: 64-byte source buffer
 *
 * Ploytec Bit-Plane Interleaving (Capture):
 * Similar to encoding, the capture path interleaves 3 pairs of channels
 * into bit-planes (bit 0, 1, and 2 of each byte).
 * - Bytes 0x00-0x17: Pair 1 (bits 0,1,2)
 * - Bytes 0x20-0x37: Pair 2 (bits 0,1,2)
 */
static inline void ploytec_decode_s24_3le(u8 *dest, const u8 *src)
{
	int i;

	memset(dest, 0, 18);
	for (i = 0; i < 8; i++) {
		/* Channel 1: odd channel 1 (bit 0 of bytes 0x00-0x17) */
		dest[0x00] |= ((src[0x10 + i] & 0x01) << (7 - i));	// Ch1 LSB byte
		dest[0x01] |= ((src[0x08 + i] & 0x01) << (7 - i));
		dest[0x02] |= ((src[0x00 + i] & 0x01) << (7 - i));	// Ch1 MSB byte

		/* Channel 2: even channel 2 (bit 0 of bytes 0x20-0x37) */
		dest[0x03] |= ((src[0x30 + i] & 0x01) << (7 - i));
		dest[0x04] |= ((src[0x28 + i] & 0x01) << (7 - i));
		dest[0x05] |= ((src[0x20 + i] & 0x01) << (7 - i));

		/* Channel 3: odd channel 3 (bit 1 of bytes 0x00-0x17) */
		dest[0x06] |= (((src[0x10 + i] & 0x02) >> 1) << (7 - i));
		dest[0x07] |= (((src[0x08 + i] & 0x02) >> 1) << (7 - i));
		dest[0x08] |= (((src[0x00 + i] & 0x02) >> 1) << (7 - i));

		/* Channel 4: even channel 4 (bit 1 of bytes 0x20-0x37) */
		dest[0x09] |= (((src[0x30 + i] & 0x02) >> 1) << (7 - i));
		dest[0x0A] |= (((src[0x28 + i] & 0x02) >> 1) << (7 - i));
		dest[0x0B] |= (((src[0x20 + i] & 0x02) >> 1) << (7 - i));

		/* Channel 5: odd channel 5 (bit 2 of bytes 0x00-0x17) */
		dest[0x0C] |= (((src[0x10 + i] & 0x04) >> 2) << (7 - i));
		dest[0x0D] |= (((src[0x08 + i] & 0x04) >> 2) << (7 - i));
		dest[0x0E] |= (((src[0x00 + i] & 0x04) >> 2) << (7 - i));

		/* Channel 6: even channel 6 (bit 2 of bytes 0x20-0x37) */
		dest[0x0F] |= (((src[0x30 + i] & 0x04) >> 2) << (7 - i));
		dest[0x10] |= (((src[0x28 + i] & 0x04) >> 2) << (7 - i));
		dest[0x11] |= (((src[0x20 + i] & 0x04) >> 2) << (7 - i));
	}
}
#elif defined(CONFIG_64BIT)
/**
 * DOC: Ploytec bit-plane interleaving optimization
 *
 * CORE PERFORMANCE PROBLEM:
 * The Ploytec firmware uses a non-standard "bit-plane" format where bits
 * from different channels are interleaved into the same byte. The naive
 * implementation processes data bit-by-bit using heavily nested loops,
 * causing massive CPU overhead due to serial bit-shifting operations,
 * branch mispredictions, and an inability to utilize hardware pipelines.
 *
 * THE SOLUTION: SWAR (SIMD Within A Register) & INT-MULTIPLIERS
 * Instead of bit-by-bit iteration, we treat entire 32-bit or 64-bit blocks
 * of memory as parallel vector lanes inside standard CPU registers. This
 * completely eliminates loops and branches, reducing operations to a small,
 * deterministic chain of native processor instructions.
 *
 * -------------------------------------------------------------------------
 * 1. ENCODING MATH: BIT-SPREAD LOOKUP TABLES (LUT)
 * -------------------------------------------------------------------------
 * To encode, we must take a single 8-bit channel byte (e.g., b7 b6 b5 ... b0)
 * and "spread" its bits across an 8-byte destination block so that each bit
 * lands on bit 0 of 8 separate bytes.
 *
 * 64-Bit Implementation:
 * We use a constant 256-entry 64-bit LUT (ploytec_bit_spread_64). For any
 * byte value, the table returns a u64 where the bits are perfectly spaced out:
 * Input Byte:  0b11000000
 * u64 Return:  0x0000000000000101 (Bit 7 and 6 mapped to byte 0 and 1)
 *
 * By loading the spread values of two channels simultaneously, we shift the
 * second channel by 1 (<< 1) to align its bits to bit position 1, and bitwise
 * OR them together. This encodes two full channels into an 8-byte frame using
 * just two lookups and a single 64-bit store.
 *
 * 32-Bit Implementation:
 * A 32-bit register cannot hold 8 spread bytes at once. Thus, the 32-bit
 * variant splits the input byte into two 4-bit nibbles, which share one
 * 16-entry 32-bit LUT (ploytec_bit_spread_32). Each lookup fills 4 bytes of
 * destination memory natively using 32-bit registers, maintaining low
 * register pressure and avoiding 64-bit arithmetic emulation penalties on
 * 32-bit architectures (like ARM32/armhf).
 *
 * -------------------------------------------------------------------------
 * 2. DECODING MATH: PARALLEL BIT GATHER VIA MAGIC MULTIPLIERS
 * -------------------------------------------------------------------------
 * To decode, we must perform the inverse: extract a specific bit position
 * from 8 consecutive bytes in memory and pack them back into a single byte.
 *
 * 64-Bit Implementation (`pack_bit_plane64`):
 * 1. Load 8 bytes into a u64 register.
 * 2. Shift right by the desired bit index and mask with 0x0101010101010101ULL.
 * This leaves the target bit isolated as bit 0 of every single byte.
 * 3. Multiply the masked u64 by the magic constant: 0x8040201008040201ULL.
 *
 * This multiplication acts as a parallel shift-and-add engine:
 * Byte 7 is multiplied by 0x01 (shifted << 0)
 * Byte 6 is multiplied by 0x02 (shifted << 1)
 * ...
 * Byte 0 is multiplied by 0x80 (shifted << 7)
 *
 * The mathematical properties of this multiplication collapse all 8 isolated
 * bits perfectly into the most significant byte (the highest 8 bits) of the
 * u64 register. A final logical shift right (>> 56) extracts the completed
 * audio byte in a single operation.
 *
 * 32-Bit Implementation (`pack_bit_plane32`):
 * To avoid emulating 64-bit multiplication on a 32-bit CPU, we read two
 * separate 4-byte halves into native u32 registers. We apply the 32-bit
 * magic multiplier (0x08040201U) to both halves independently. This collapses
 * each half into a 4-bit nibble at the top of each register. We then combine
 * the two resulting nibbles `(high << 4) | low` to form the final byte.
 *
 * -------------------------------------------------------------------------
 * 3. ENDIANNESS & ALIGNMENT MITIGATION
 * -------------------------------------------------------------------------
 * All bitwise shifting (`<<`, `>>`) and multiplier math inside CPU registers
 * is inherently endian-agnostic. However, reading and writing these multi-byte
 * integers (u32/u64) directly to physical RAM introduces two system hazards:
 * - Byte Inversion on Big Endian architectures (e.g., MIPS, PowerPC).
 * - Kernel Alignment Faults (SIGBUS) on alignment-strict processors.
 *
 * To ensure safe, architecture-independent execution, all memory interfaces
 * utilize the kernel's `get_unaligned_le32/64` and `put_unaligned_le32/64`
 * macros (or user-space memcpy/bswap equivalents).
 *
 * On little-endian architectures with unaligned support (x86_64, arm64, armhf),
 * the compiler optimizes these macros completely out, compiling down to standard,
 * zero-overhead native instruction loads and stores. On big-endian or strict-
 * alignment architectures, the macros safely handle arbitrary memory addresses
 * and emit hardware byte-swaps (`rev`) automatically.
 *
 * -------------------------------------------------------------------------
 * 4. EMPIRICAL PERFORMANCE TESTING
 * -------------------------------------------------------------------------
 * Compared to the reference implementation, testing of these optimized
 * versions showed a significant improvement, justifying the added complexity
 * from these optimizations. The table shows the speed-up and the time in ns
 * for encoding (4ch) or decoding (6ch) a sample frame on the validation
 * hardware, measured inside the kernel through the batch API, at the batch
 * sizes the driver uses (10 frames per encode call, 8 per decode):
 *
 *                      Encode                      Decode
 *   Arch    Bit  speed-up  cached  memory   speed-up  cached  memory
 *   i386     32      5.0x    10.0    10.1       5.6x    19.2    19.6
 *   x86_64   64     10.0x     1.8     1.9      10.6x     4.0     4.2
 *   armhf    32      5.6x   164.6   240.2       7.0x   367.3   473.8
 *   arm64    64      6.7x    13.9    16.9       4.4x    48.4    58.8
 *
 * "cached" has the source in the L1 cache, "memory" outside the L1 and L2
 * caches. The decoder sees the latter, as captured data comes in by DMA. The
 * speed-up is against the portable reference codec on the same machine, with
 * a cached source, so it is comparable across rows; the times are not.
 *
 * i386 on a Core i5-6500, x86_64 on a Core i7-1370P, armhf on a Raspberry
 * Pi 1B+ (ARMv6), arm64 on a Raspberry Pi 4B.
 */

/*
 * Bit (7 - i) of @b in bit 0 of byte i, for all eight bytes: copy @b to every
 * byte, keep in each the one bit it is to carry, and let the addition move
 * "not zero" to bit 7. No byte carries into the next: 0x80 + 0x7f is 0xff.
 */
#define SPREAD(b)							\
	(((((b) * 0x0101010101010101ULL & 0x0102040810204080ULL) +	\
	   0x7f7f7f7f7f7f7f7fULL) >> 7) & 0x0101010101010101ULL)

/* The 8-byte bit-plane pattern of every possible input byte */
static const u64 ploytec_bit_spread_64[256] = {
	SPREAD(0x00), SPREAD(0x01), SPREAD(0x02), SPREAD(0x03),
	SPREAD(0x04), SPREAD(0x05), SPREAD(0x06), SPREAD(0x07),
	SPREAD(0x08), SPREAD(0x09), SPREAD(0x0a), SPREAD(0x0b),
	SPREAD(0x0c), SPREAD(0x0d), SPREAD(0x0e), SPREAD(0x0f),
	SPREAD(0x10), SPREAD(0x11), SPREAD(0x12), SPREAD(0x13),
	SPREAD(0x14), SPREAD(0x15), SPREAD(0x16), SPREAD(0x17),
	SPREAD(0x18), SPREAD(0x19), SPREAD(0x1a), SPREAD(0x1b),
	SPREAD(0x1c), SPREAD(0x1d), SPREAD(0x1e), SPREAD(0x1f),
	SPREAD(0x20), SPREAD(0x21), SPREAD(0x22), SPREAD(0x23),
	SPREAD(0x24), SPREAD(0x25), SPREAD(0x26), SPREAD(0x27),
	SPREAD(0x28), SPREAD(0x29), SPREAD(0x2a), SPREAD(0x2b),
	SPREAD(0x2c), SPREAD(0x2d), SPREAD(0x2e), SPREAD(0x2f),
	SPREAD(0x30), SPREAD(0x31), SPREAD(0x32), SPREAD(0x33),
	SPREAD(0x34), SPREAD(0x35), SPREAD(0x36), SPREAD(0x37),
	SPREAD(0x38), SPREAD(0x39), SPREAD(0x3a), SPREAD(0x3b),
	SPREAD(0x3c), SPREAD(0x3d), SPREAD(0x3e), SPREAD(0x3f),
	SPREAD(0x40), SPREAD(0x41), SPREAD(0x42), SPREAD(0x43),
	SPREAD(0x44), SPREAD(0x45), SPREAD(0x46), SPREAD(0x47),
	SPREAD(0x48), SPREAD(0x49), SPREAD(0x4a), SPREAD(0x4b),
	SPREAD(0x4c), SPREAD(0x4d), SPREAD(0x4e), SPREAD(0x4f),
	SPREAD(0x50), SPREAD(0x51), SPREAD(0x52), SPREAD(0x53),
	SPREAD(0x54), SPREAD(0x55), SPREAD(0x56), SPREAD(0x57),
	SPREAD(0x58), SPREAD(0x59), SPREAD(0x5a), SPREAD(0x5b),
	SPREAD(0x5c), SPREAD(0x5d), SPREAD(0x5e), SPREAD(0x5f),
	SPREAD(0x60), SPREAD(0x61), SPREAD(0x62), SPREAD(0x63),
	SPREAD(0x64), SPREAD(0x65), SPREAD(0x66), SPREAD(0x67),
	SPREAD(0x68), SPREAD(0x69), SPREAD(0x6a), SPREAD(0x6b),
	SPREAD(0x6c), SPREAD(0x6d), SPREAD(0x6e), SPREAD(0x6f),
	SPREAD(0x70), SPREAD(0x71), SPREAD(0x72), SPREAD(0x73),
	SPREAD(0x74), SPREAD(0x75), SPREAD(0x76), SPREAD(0x77),
	SPREAD(0x78), SPREAD(0x79), SPREAD(0x7a), SPREAD(0x7b),
	SPREAD(0x7c), SPREAD(0x7d), SPREAD(0x7e), SPREAD(0x7f),
	SPREAD(0x80), SPREAD(0x81), SPREAD(0x82), SPREAD(0x83),
	SPREAD(0x84), SPREAD(0x85), SPREAD(0x86), SPREAD(0x87),
	SPREAD(0x88), SPREAD(0x89), SPREAD(0x8a), SPREAD(0x8b),
	SPREAD(0x8c), SPREAD(0x8d), SPREAD(0x8e), SPREAD(0x8f),
	SPREAD(0x90), SPREAD(0x91), SPREAD(0x92), SPREAD(0x93),
	SPREAD(0x94), SPREAD(0x95), SPREAD(0x96), SPREAD(0x97),
	SPREAD(0x98), SPREAD(0x99), SPREAD(0x9a), SPREAD(0x9b),
	SPREAD(0x9c), SPREAD(0x9d), SPREAD(0x9e), SPREAD(0x9f),
	SPREAD(0xa0), SPREAD(0xa1), SPREAD(0xa2), SPREAD(0xa3),
	SPREAD(0xa4), SPREAD(0xa5), SPREAD(0xa6), SPREAD(0xa7),
	SPREAD(0xa8), SPREAD(0xa9), SPREAD(0xaa), SPREAD(0xab),
	SPREAD(0xac), SPREAD(0xad), SPREAD(0xae), SPREAD(0xaf),
	SPREAD(0xb0), SPREAD(0xb1), SPREAD(0xb2), SPREAD(0xb3),
	SPREAD(0xb4), SPREAD(0xb5), SPREAD(0xb6), SPREAD(0xb7),
	SPREAD(0xb8), SPREAD(0xb9), SPREAD(0xba), SPREAD(0xbb),
	SPREAD(0xbc), SPREAD(0xbd), SPREAD(0xbe), SPREAD(0xbf),
	SPREAD(0xc0), SPREAD(0xc1), SPREAD(0xc2), SPREAD(0xc3),
	SPREAD(0xc4), SPREAD(0xc5), SPREAD(0xc6), SPREAD(0xc7),
	SPREAD(0xc8), SPREAD(0xc9), SPREAD(0xca), SPREAD(0xcb),
	SPREAD(0xcc), SPREAD(0xcd), SPREAD(0xce), SPREAD(0xcf),
	SPREAD(0xd0), SPREAD(0xd1), SPREAD(0xd2), SPREAD(0xd3),
	SPREAD(0xd4), SPREAD(0xd5), SPREAD(0xd6), SPREAD(0xd7),
	SPREAD(0xd8), SPREAD(0xd9), SPREAD(0xda), SPREAD(0xdb),
	SPREAD(0xdc), SPREAD(0xdd), SPREAD(0xde), SPREAD(0xdf),
	SPREAD(0xe0), SPREAD(0xe1), SPREAD(0xe2), SPREAD(0xe3),
	SPREAD(0xe4), SPREAD(0xe5), SPREAD(0xe6), SPREAD(0xe7),
	SPREAD(0xe8), SPREAD(0xe9), SPREAD(0xea), SPREAD(0xeb),
	SPREAD(0xec), SPREAD(0xed), SPREAD(0xee), SPREAD(0xef),
	SPREAD(0xf0), SPREAD(0xf1), SPREAD(0xf2), SPREAD(0xf3),
	SPREAD(0xf4), SPREAD(0xf5), SPREAD(0xf6), SPREAD(0xf7),
	SPREAD(0xf8), SPREAD(0xf9), SPREAD(0xfa), SPREAD(0xfb),
	SPREAD(0xfc), SPREAD(0xfd), SPREAD(0xfe), SPREAD(0xff),
};

#undef SPREAD

/**
 * ploytec_encode_s24_3le_lut64() - Encode 4-channel S24_3LE using the 64-bit LUT bit-spread method
 * @dest: 48-byte destination buffer
 * @src: 12-byte source buffer (4 channels * 3 bytes)
 *
 * Optimized, CONFIG_64BIT equivalent of ploytec_encode_s24_3le(); produces
 * identical output. See the bit-plane layout on ploytec_encode_s24_3le()
 * and the optimization note above for the LUT technique used here.
 */
static inline void ploytec_encode_s24_3le_lut64(u8 *dest, const u8 *src)
{
	/*
	 * put_unaligned_le64 safely writes a 64-bit value in Little Endian
	 * order, even if the target CPU is Big Endian or alignment-strict.
	 */

	// First 24 bytes: odd channels (ALSA Ch 1 & 3)
	put_unaligned_le64(ploytec_bit_spread_64[src[2]] |
			   (ploytec_bit_spread_64[src[8]] << 1), dest + 0);
	put_unaligned_le64(ploytec_bit_spread_64[src[1]] |
			   (ploytec_bit_spread_64[src[7]] << 1), dest + 8);
	put_unaligned_le64(ploytec_bit_spread_64[src[0]] |
			   (ploytec_bit_spread_64[src[6]] << 1), dest + 16);

	// Second 24 bytes: even channels (ALSA Ch 2 & 4)
	put_unaligned_le64(ploytec_bit_spread_64[src[5]] |
			   (ploytec_bit_spread_64[src[11]] << 1), dest + 24);
	put_unaligned_le64(ploytec_bit_spread_64[src[4]] |
			   (ploytec_bit_spread_64[src[10]] << 1), dest + 32);
	put_unaligned_le64(ploytec_bit_spread_64[src[3]] |
			   (ploytec_bit_spread_64[src[9]] << 1), dest + 40);
}

/**
 * pack_bit_plane64() - Gather bit @bit_index of 8 consecutive bytes into one byte
 * @val: 8 source bytes loaded as a little-endian u64
 * @bit_index: bit position (0-7) to extract from each source byte
 *
 * Return: the gathered byte, using the magic-multiplier technique described
 * in the optimization note above.
 */
static inline u8 pack_bit_plane64(u64 val, int bit_index)
{
	// Shift target bit to bit 0 of each byte, then mask it
	u64 masked = (val >> bit_index) & 0x0101010101010101ULL;

	/*
	 * Multiplier acts as a parallel shift-and-add, collecting the bits
	 * into the highest byte of the u64.
	 */
	return (u8)((masked * 0x8040201008040201ULL) >> 56);
}

/**
 * ploytec_decode_s24_3le_pack64() - Decode a Ploytec frame using the 64-bit magic-multiplier method
 * @dest: 18-byte destination buffer (6 channels * 3 bytes)
 * @src: 64-byte source buffer
 *
 * Optimized, CONFIG_64BIT equivalent of ploytec_decode_s24_3le(); produces
 * identical output. See the bit-plane layout on ploytec_decode_s24_3le()
 * and the optimization note above for the gather technique used here.
 */
static inline void ploytec_decode_s24_3le_pack64(u8 *dest, const u8 *src)
{
	u64 blocks_0_17_low  = get_unaligned_le64(src + 0x00);
	u64 blocks_0_17_mid  = get_unaligned_le64(src + 0x08);
	u64 blocks_0_17_high = get_unaligned_le64(src + 0x10);

	u64 blocks_20_37_low  = get_unaligned_le64(src + 0x20);
	u64 blocks_20_37_mid  = get_unaligned_le64(src + 0x28);
	u64 blocks_20_37_high = get_unaligned_le64(src + 0x30);

	// Channel 1 (Bit 0 of bytes 0x00-0x17)
	dest[0x00] = pack_bit_plane64(blocks_0_17_high, 0);
	dest[0x01] = pack_bit_plane64(blocks_0_17_mid,  0);
	dest[0x02] = pack_bit_plane64(blocks_0_17_low,  0);

	// Channel 2 (Bit 0 of bytes 0x20-0x37)
	dest[0x03] = pack_bit_plane64(blocks_20_37_high, 0);
	dest[0x04] = pack_bit_plane64(blocks_20_37_mid,  0);
	dest[0x05] = pack_bit_plane64(blocks_20_37_low,  0);

	// Channel 3 (Bit 1 of bytes 0x00-0x17)
	dest[0x06] = pack_bit_plane64(blocks_0_17_high, 1);
	dest[0x07] = pack_bit_plane64(blocks_0_17_mid,  1);
	dest[0x08] = pack_bit_plane64(blocks_0_17_low,  1);

	// Channel 4 (Bit 1 of bytes 0x20-0x37)
	dest[0x09] = pack_bit_plane64(blocks_20_37_high, 1);
	dest[0x0A] = pack_bit_plane64(blocks_20_37_mid,  1);
	dest[0x0B] = pack_bit_plane64(blocks_20_37_low,  1);

	// Channel 5 (Bit 2 of bytes 0x00-0x17)
	dest[0x0C] = pack_bit_plane64(blocks_0_17_high, 2);
	dest[0x0D] = pack_bit_plane64(blocks_0_17_mid,  2);
	dest[0x0E] = pack_bit_plane64(blocks_0_17_low,  2);

	// Channel 6 (Bit 2 of bytes 0x20-0x37)
	dest[0x0F] = pack_bit_plane64(blocks_20_37_high, 2);
	dest[0x10] = pack_bit_plane64(blocks_20_37_mid,  2);
	dest[0x11] = pack_bit_plane64(blocks_20_37_low,  2);
}

#else /* optimized codec, 32-bit build */

/*
 * The 4-byte bit-plane pattern of every possible nibble: bit (3 - i) of the
 * index in bit 0 of byte i. Both nibbles of a byte use it.
 */
static const u32 ploytec_bit_spread_32[16] = {
	0x00000000, 0x01000000, 0x00010000, 0x01010000,
	0x00000100, 0x01000100, 0x00010100, 0x01010100,
	0x00000001, 0x01000001, 0x00010001, 0x01010001,
	0x00000101, 0x01000101, 0x00010101, 0x01010101,
};

/**
 * spread_byte_pair32() - Spread one byte of two channels over 8 wire bytes
 * @dest: 8-byte destination
 * @first: byte of the channel carried in bit 0
 * @second: byte of the channel carried in bit 1
 *
 * Takes the bytes by value, so that each is loaded once although the compiler
 * has to assume that the stores to @dest change the source buffer.
 */
static inline void spread_byte_pair32(u8 *dest, u8 first, u8 second)
{
	/*
	 * put_unaligned_le32 safely writes a 32-bit value in Little Endian
	 * order, even if the target CPU is Big Endian or alignment-strict.
	 */
	put_unaligned_le32(ploytec_bit_spread_32[first >> 4] |
			   (ploytec_bit_spread_32[second >> 4] << 1), dest);
	put_unaligned_le32(ploytec_bit_spread_32[first & 0xf] |
			   (ploytec_bit_spread_32[second & 0xf] << 1), dest + 4);
}

/**
 * ploytec_encode_s24_3le_lut32() - Encode 4-channel S24_3LE using the 32-bit LUT bit-spread method
 * @dest: 48-byte destination buffer
 * @src: 12-byte source buffer (4 channels * 3 bytes)
 *
 * 32-bit equivalent of ploytec_encode_s24_3le_lut64() for architectures
 * without efficient native 64-bit arithmetic; produces identical output.
 */
static inline void ploytec_encode_s24_3le_lut32(u8 *dest, const u8 *src)
{
	// First 24 bytes: odd channels (ALSA Ch 1 & 3), most significant byte first
	spread_byte_pair32(dest + 0, src[2], src[8]);
	spread_byte_pair32(dest + 8, src[1], src[7]);
	spread_byte_pair32(dest + 16, src[0], src[6]);

	// Second 24 bytes: even channels (ALSA Ch 2 & 4)
	spread_byte_pair32(dest + 24, src[5], src[11]);
	spread_byte_pair32(dest + 32, src[4], src[10]);
	spread_byte_pair32(dest + 40, src[3], src[9]);
}

/**
 * pack_bit_plane32() - Gather bit @bit_index of 8 consecutive bytes into one byte
 * @high_4_bytes: first 4 source bytes of the block, holding the high nibble (bits 7-4)
 * @low_4_bytes: last 4 source bytes of the block, holding the low nibble (bits 3-0)
 * @bit_index: bit position (0-7) to extract from each source byte
 *
 * Return: the gathered byte, using the magic-multiplier technique described
 * in the optimization note above.
 */
static inline u8 pack_bit_plane32(u32 high_4_bytes, u32 low_4_bytes, int bit_index)
{
	// Isolate the targeted bit index across all 4 bytes simultaneously
	u32 high_masked = (high_4_bytes >> bit_index) & 0x01010101U;
	u32 low_masked  = (low_4_bytes  >> bit_index) & 0x01010101U;

	// Use 32-bit multiplier to gather bits 0,1,2,3 into the highest byte
	u8 high_bits = (u8)((high_masked * 0x08040201U) >> 24);
	u8 low_bits  = (u8)((low_masked  * 0x08040201U) >> 24);

	// Combine the upper 4 bits and lower 4 bits into the single output audio byte
	return (high_bits << 4) | low_bits;
}

/**
 * ploytec_decode_s24_3le_pack32() - Decode a Ploytec frame using the 32-bit magic-multiplier method
 * @dest: 18-byte destination buffer (6 channels * 3 bytes)
 * @src: 64-byte source buffer
 *
 * 32-bit equivalent of ploytec_decode_s24_3le_pack64() for architectures
 * without efficient native 64-bit arithmetic; produces identical output.
 */
static inline void ploytec_decode_s24_3le_pack32(u8 *dest, const u8 *src)
{
	// Pre-load all required 4-byte chunks into native 32-bit registers
	u32 src_00_high = get_unaligned_le32(src + 0x00);
	u32 src_04_low  = get_unaligned_le32(src + 0x04);
	u32 src_08_high = get_unaligned_le32(src + 0x08);
	u32 src_0C_low  = get_unaligned_le32(src + 0x0C);
	u32 src_10_high = get_unaligned_le32(src + 0x10);
	u32 src_14_low  = get_unaligned_le32(src + 0x14);

	u32 src_20_high = get_unaligned_le32(src + 0x20);
	u32 src_24_low  = get_unaligned_le32(src + 0x24);
	u32 src_28_high = get_unaligned_le32(src + 0x28);
	u32 src_2C_low  = get_unaligned_le32(src + 0x2C);
	u32 src_30_high = get_unaligned_le32(src + 0x30);
	u32 src_34_low  = get_unaligned_le32(src + 0x34);

	// --- Channel 1: Bit 0 of bytes 0x00-0x17 ---
	dest[0x00] = pack_bit_plane32(src_10_high, src_14_low, 0);
	dest[0x01] = pack_bit_plane32(src_08_high, src_0C_low, 0);
	dest[0x02] = pack_bit_plane32(src_00_high, src_04_low, 0);

	// --- Channel 2: Bit 0 of bytes 0x20-0x37 ---
	dest[0x03] = pack_bit_plane32(src_30_high, src_34_low, 0);
	dest[0x04] = pack_bit_plane32(src_28_high, src_2C_low, 0);
	dest[0x05] = pack_bit_plane32(src_20_high, src_24_low, 0);

	// --- Channel 3: Bit 1 of bytes 0x00-0x17 ---
	dest[0x06] = pack_bit_plane32(src_10_high, src_14_low, 1);
	dest[0x07] = pack_bit_plane32(src_08_high, src_0C_low, 1);
	dest[0x08] = pack_bit_plane32(src_00_high, src_04_low, 1);

	// --- Channel 4: Bit 1 of bytes 0x20-0x37 ---
	dest[0x09] = pack_bit_plane32(src_30_high, src_34_low, 1);
	dest[0x0A] = pack_bit_plane32(src_28_high, src_2C_low, 1);
	dest[0x0B] = pack_bit_plane32(src_20_high, src_24_low, 1);

	// --- Channel 5: Bit 2 of bytes 0x00-0x17 ---
	dest[0x0C] = pack_bit_plane32(src_10_high, src_14_low, 2);
	dest[0x0D] = pack_bit_plane32(src_08_high, src_0C_low, 2);
	dest[0x0E] = pack_bit_plane32(src_00_high, src_04_low, 2);

	// --- Channel 6: Bit 2 of bytes 0x20-0x37 ---
	dest[0x0F] = pack_bit_plane32(src_30_high, src_34_low, 2);
	dest[0x10] = pack_bit_plane32(src_28_high, src_2C_low, 2);
	dest[0x11] = pack_bit_plane32(src_20_high, src_24_low, 2);
}
#endif

/*
 * Bind the build's chosen implementation to a single pair of names, so that
 * everything below is free of conditional compilation.
 */
#if IS_ENABLED(CONFIG_SND_USB_JOCKEY3_REFERENCE_CODEC)

const char * const ploytec_codec_name = "portable reference";

static inline void ploytec_encode_frame(u8 *dest, const u8 *src)
{
	ploytec_encode_s24_3le(dest, src);
}

static inline void ploytec_decode_frame(u8 *dest, const u8 *src)
{
	ploytec_decode_s24_3le(dest, src);
}

#elif defined(CONFIG_64BIT)

const char * const ploytec_codec_name = "64-bit optimized";

static inline void ploytec_encode_frame(u8 *dest, const u8 *src)
{
	ploytec_encode_s24_3le_lut64(dest, src);
}

static inline void ploytec_decode_frame(u8 *dest, const u8 *src)
{
	ploytec_decode_s24_3le_pack64(dest, src);
}

#else

const char * const ploytec_codec_name = "32-bit optimized";

static inline void ploytec_encode_frame(u8 *dest, const u8 *src)
{
	ploytec_encode_s24_3le_lut32(dest, src);
}

static inline void ploytec_decode_frame(u8 *dest, const u8 *src)
{
	ploytec_decode_s24_3le_pack32(dest, src);
}

#endif

/**
 * ploytec_encode_batch() - Encode a number of 4-channel S24_3LE to 48-byte Ploytec frames
 * @dest: n_frames * 48-byte destination buffer (Ploytec playback frame)
 * @src: n_frames * 12-byte source buffer (4 channels * 3 bytes)
 * @n_frames: number of frames to process in this batch
 */
void ploytec_encode_batch(u8 *dest, const u8 *src, const int n_frames)
{
	for (int f = 0; f < n_frames; f++) {
		ploytec_encode_frame(dest, src);
		dest += PLOYTEC_PLAYBACK_FRAME_SIZE;
		src += PLOYTEC_PLAYBACK_PCM_FRAME_SIZE;
	}
}

/*
 * Captured data comes in by DMA, so it is usually not in the cache, and not
 * every CPU reads ahead by itself: a Raspberry Pi 1 spends half of the decoding
 * time waiting for it. Ask for a frame while the one before it is decoded.
 */
static inline void ploytec_prefetch_capture_frame(const u8 *src)
{
	for (int i = 0; i < PLOYTEC_CAPTURE_FRAME_SIZE; i += L1_CACHE_BYTES)
		prefetch(src + i);
}

/**
 * ploytec_decode_batch() - Decode a number of 64-byte Ploytec frames to 6-channel S24_3LE
 * @dest: n_frames * 18-byte destination buffer (6 channels * 3 bytes)
 * @src: n_frames * 64-byte source buffer
 * @n_frames: number of frames to process in this batch
 */
void ploytec_decode_batch(u8 *dest, const u8 *src, const int n_frames)
{
	for (int f = 0; f < n_frames; f++) {
		/* Not past the packet: another URB's buffer may follow it */
		if (f + 1 < n_frames)
			ploytec_prefetch_capture_frame(src + PLOYTEC_CAPTURE_FRAME_SIZE);

		ploytec_decode_frame(dest, src);
		dest += PLOYTEC_CAPTURE_PCM_FRAME_SIZE;
		src += PLOYTEC_CAPTURE_FRAME_SIZE;
	}
}
