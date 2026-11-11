/* SPDX-License-Identifier: GPL-2.0 */
/*
 * CS-Lab Warp - 68k <-> ARM dual-port RAM protocol
 *
 * Copyright 2026 Paolo Pisati <p.pisati@gmail.com>
 *
 * The Warp boards pair the 68k with an ARM co-processor. The two talk
 * through a dual-port RAM window and a shared interrupt control register,
 * both of which sit at fixed offsets inside the board's Zorro space.
 *
 * This describes only the small part of that interface this driver uses:
 * the control register bits, the handful of commands behind the sysfs
 * attributes, and the diagnostic reply. The board firmware implements many
 * more commands - see the vendor sources for the full protocol.
 *
 * Multi-byte fields are laid out as the 68k sees them, and the wire format
 * assumes 2-byte alignment for 32-bit members. That is what m68k gcc does
 * by default, so no packing attribute is needed here - but it does mean the
 * kernel must not be built with -malign-int, which would push every 32-bit
 * member to a 4-byte boundary and desynchronise the layout from the board.
 * The static_assert()s at the end of this file catch that.
 */

#ifndef _WARP_MFD_H
#define _WARP_MFD_H

#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/stddef.h>
#include <linux/types.h>

/* Offsets from the start of the board's Zorro window. */
#define WARP_OFFSET_DPREG_CR	0x1000	/* dual-port interrupt control reg */
#define WARP_OFFSET_DPRAM	0x2000	/* dual-port RAM */
#define WARP_OFFSET_ATA		0x6000	/* on-board IDE interface */

#define WARP_DPRAM_SIZE		0x2000
#define WARP_ATA_SIZE		0x1800

/*
 * Interrupt control register. Writes are read-modify-write requests rather
 * than plain stores: OR in DPREG_CR_SET to set the named bits, or write them
 * with DPREG_CR_CLR to clear them. Reads return the raw bit state.
 */
#define DPREG_CR_SET		0x80000000	/* set the bits in this word */
#define DPREG_CR_CLR		0x00000000	/* clear the bits in this word */
#define DPREG_CR_IE_ARM		BIT(0)		/* ARM irq enable */
#define DPREG_CR_IE_68K		BIT(1)		/* 68k irq enable */
#define DPREG_CR_MP_ARM		BIT(2)		/* message pending (ARM) */
#define DPREG_CR_MP_68K		BIT(3)		/* message pending (68k) */
#define DPREG_CR_MR_ARM		BIT(4)		/* message received (ARM) */
#define DPREG_CR_MR_68K		BIT(5)		/* message received (68k) */
#define DPREG_CR_IE_ETHRX	BIT(6)		/* ethernet rx irq enable */
#define DPREG_CR_IF_ETHRX	BIT(9)		/* ethernet rx irq flag */

#define WARP_BOARDNAME_LEN	32
#define WARP_WIFI_SSID_LEN	128
#define WARP_WIFI_PASS_LEN	128

/* Command opcodes. Only the ones this driver issues are listed. */
enum warp_cmd_id {
	WARP_CMD_SELECT_KICK	= 5,
	WARP_CMD_GET_DIAG	= 6,
};

/* Reply opcodes, as reported in struct warp_rpl_hdr::rpl. */
enum warp_rpl_id {
	WARP_RPL_NOP		= 0,
	WARP_RPL_DIAG		= 1,
};

struct warp_cmd_hdr {
	u32	cmd;			/* enum warp_cmd_id */
};

struct warp_cmd_select_kick {
	struct warp_cmd_hdr	hdr;
	u8			kick_nr;
};

union warp_cmd {
	struct warp_cmd_hdr		hdr;
	struct warp_cmd_select_kick	select_kick;
};

struct warp_rpl_hdr {
	u32	rpl;
};

/*
 * Reply to WARP_CMD_GET_DIAG. Fields this driver does not expose are kept
 * so the ones after them land at the right offset.
 *
 * The board reports its sensors as IEEE-754 binary32. They are kept as raw
 * bit patterns because the kernel cannot use the FPU; warp_f32_to_milli()
 * decodes them with integer arithmetic.
 *
 * turbo_level and tz_corr_secs are reported by the firmware but no longer
 * maintained by it; treat their contents as stale.
 */
struct warp_diag {
	struct warp_rpl_hdr	hdr;
	u32			vcc5v;			/* binary32 */
	u32			vbatt;			/* binary32 */
	u32			t60_ntc;		/* binary32 */
	u32			t60_internal;		/* binary32 */
	u32			t_arm;			/* binary32 */
	u32			hw_ver;
	u32			fmw_ver;
	u32			turbo_level;		/* obsolete, stale */
	u32			fan_percent;
	char			board_name[WARP_BOARDNAME_LEN] __nonstring;
	u32			kickstart_nr;
	u32			usb_dev_status[2];
	char			wifi_ssid[WARP_WIFI_SSID_LEN] __nonstring;
	char			wifi_pass[WARP_WIFI_PASS_LEN] __nonstring;
	u32			native_ide_enabled;
	s32			temp_reg_cpu;
	s32			temp_reg_min_pwm;
	u8			ide_ior_as;
	u8			ide_ior_ng;
	u8			ide_iow_as;
	u8			ide_iow_ng;
	u8			ide_ack_as;
	s32			tz_corr_secs;		/* obsolete */
	u8			board_type;
	u32			wifi_state;
	u32			cpu_freq_mhz;		/* binary32 */
	u32			cpu_clk_phase_shift_deg; /* binary32 */
};

union warp_reply {
	struct warp_rpl_hdr	hdr;
	struct warp_diag	diag;
};

/*
 * The board decides these offsets, not the compiler. If a toolchain change
 * moves them, every field past the first mismatch decodes as garbage, so
 * fail the build instead.
 */
static_assert(offsetof(struct warp_diag, board_name) == 40);
static_assert(offsetof(struct warp_diag, wifi_ssid) == 84);
static_assert(offsetof(struct warp_diag, wifi_pass) == 212);
static_assert(offsetof(struct warp_diag, wifi_state) == 364);
static_assert(sizeof(struct warp_diag) == 376);

#endif /* _WARP_MFD_H */
