/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * This header provides constants for binding thead,th1520-mbox.
 *
 * Copyright (C) 2026 Institute of Software, Chinese Academy of Sciences (ISCAS)
 */

#ifndef _DT_BINDINGS_MAILBOX_THEAD_TH1520_MBOX_H
#define _DT_BINDINGS_MAILBOX_THEAD_TH1520_MBOX_H

/* Bit 0 represents whether ACK is polled by the remote */
#define TH1520_MBOX_REMOTE_POLL_ACK 1

/* Bit 1 represents whether ACK is polled locally */
#define TH1520_MBOX_LOCAL_POLL_ACK 2

#endif
