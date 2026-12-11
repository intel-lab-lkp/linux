/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KSZ_IBA_H
#define __KSZ_IBA_H

#include <linux/device.h>
#include <linux/types.h>

#define KSZ_IBA_ETHERTYPE	0x40fe
#define KSZ_IBA_CMD_READ	1
#define KSZ_IBA_CMD_WRITE	2
struct ksz_iba_response_match {
	const u8 *destination;
	const u8 *source;
	u32 command;
	u8 sequence;
	bool tail_tagging;
};

#ifdef CONFIG_KUNIT
bool ksz_iba_response_matches(const u8 *frame, size_t frame_len, bool *init,
			      const struct ksz_iba_response_match *match);
u32 ksz_iba_encode(unsigned int width, u32 reg, u32 value);
u32 ksz_iba_decode(unsigned int width, u32 reg, u32 value);
u32 ksz_iba_command(unsigned int operation, unsigned int width, u32 reg);
unsigned int ksz_iba_attempts(unsigned int operation);
int ksz_iba_validate_control(u32 control, unsigned int cpu_port);
unsigned int ksz_iba_transfer_attempts(unsigned int operation,
				       bool tail_tag_transition);
bool ksz_iba_tail_tag_transition(unsigned int operation, unsigned int width,
				 u32 reg, u32 value, u32 cpu_port_ctrl,
				 bool *enabled);
bool ksz_iba_supplier_unbinding(enum dl_dev_state state);
#endif

#endif /* __KSZ_IBA_H */
