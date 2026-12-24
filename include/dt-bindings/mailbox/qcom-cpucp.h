/* SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause */

#ifndef __DT_BINDINGS_MAILBOX_QCOM_CPUCP_H
#define __DT_BINDINGS_MAILBOX_QCOM_CPUCP_H

#define QCOM_CPUCP_MBOX_CHAN_MASK		0xff
#define QCOM_CPUCP_MBOX_REGION_SHIFT		8
#define QCOM_CPUCP_MBOX_CHAN(region, channel) \
	(((region) << QCOM_CPUCP_MBOX_REGION_SHIFT) | (channel))

#endif
