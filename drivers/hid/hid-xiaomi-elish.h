/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef HID_XIAOMI_ELISH_H
#define HID_XIAOMI_ELISH_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/types.h>

#define ELISH_QUERY_SIZE		32
#define ELISH_QUERY_ID		0x4e
#define ELISH_QUERY_OPCODE		0xa1
#define ELISH_INPUT_INTERFACES		2
#define ELISH_REPORT_SIZE		64
#define ELISH_REPLY_ID		0x24
#define ELISH_NOTIFY_ID		0x26
#define ELISH_STATUS_OPCODE		0xa2
#define ELISH_PAYLOAD_OFFSET		5
#define ELISH_PAYLOAD_SIZE		13
#define ELISH_FLAGS_OFFSET		9
#define ELISH_PROTECTION_OFFSET	18
#define ELISH_CHECKSUM_OFFSET		19
#define ELISH_LINK_MASK		0x03
#define ELISH_STATE_MASK		0x63
#define ELISH_CONNECTED		0x23
#define ELISH_TRX_FAULT		0x01
#define ELISH_POGO_FAULT		0x43

/*
 * A2 framing was inferred from USB captures of cover attach, detach and
 * reattach. Byte 17 varies even within the same connection state. Its
 * meaning and that of the other unused fields remain unknown.
 */
static inline int elish_report_state(const u8 *data, size_t size, u8 report_id)
{
	u8 checksum = 0;
	u8 flags;
	unsigned int i;

	if (size != ELISH_REPORT_SIZE || data[0] != report_id ||
	    data[1] != 0x31 || data[2] != 0x38 || data[3] != 0x80 ||
	    data[4] != ELISH_STATUS_OPCODE ||
	    data[ELISH_PAYLOAD_OFFSET] != ELISH_PAYLOAD_SIZE)
		return -EPROTO;

	for (i = 0; i < ELISH_CHECKSUM_OFFSET; i++)
		checksum += data[i];
	if (checksum != data[ELISH_CHECKSUM_OFFSET])
		return -EBADMSG;

	/* Protection, TRX and pogo faults must not authorize input devices. */
	flags = data[ELISH_FLAGS_OFFSET];
	if (data[ELISH_PROTECTION_OFFSET] ||
	    (flags & ELISH_LINK_MASK) == ELISH_TRX_FAULT ||
	    (flags & ELISH_STATE_MASK) == ELISH_POGO_FAULT)
		return -EIO;
	if ((flags & ELISH_STATE_MASK) == ELISH_CONNECTED)
		return 1;
	if (!(flags & ELISH_LINK_MASK))
		return 0;

	return -EAGAIN;
}

static inline int elish_connection_state(const u8 *data, size_t size)
{
	return elish_report_state(data, size, ELISH_REPLY_ID);
}

static inline int elish_notification_state(const u8 *data, size_t size)
{
	return elish_report_state(data, size, ELISH_NOTIFY_ID);
}

struct elish_gate {
	bool attached;
	bool detach_pending;
	unsigned long detach_since;
};

/* Require two valid disconnected queries separated by the debounce interval. */
static inline bool elish_gate_update(struct elish_gate *gate, int state,
				     unsigned long now, unsigned long debounce)
{
	bool before = gate->attached;

	if (state != 0) {
		gate->detach_pending = false;
		if (state == 1)
			gate->attached = true;
	} else if (gate->attached) {
		if (!gate->detach_pending) {
			gate->detach_pending = true;
			gate->detach_since = now;
		} else if (time_after_eq(now, gate->detach_since + debounce)) {
			gate->attached = false;
			gate->detach_pending = false;
		}
	}

	return gate->attached != before;
}

#endif
