/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2026 Hisilicon Limited.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM libahci

#if !defined(_TRACE_LIBAHCI_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_LIBAHCI_H

#include <linux/libata.h>
#include <linux/tracepoint.h>

#define AHCI_TRACE_GLOBAL_REGS	64
#define AHCI_TRACE_PORT_REGS	32

DECLARE_EVENT_CLASS(ahci_global_reg_dump,

	TP_PROTO(struct ata_link *link, const u32 *global_regs),

	TP_ARGS(link, global_regs),

	TP_STRUCT__entry(
		__field(unsigned int, ata_port)
		__array(u32, global_regs, AHCI_TRACE_GLOBAL_REGS)
	),

	TP_fast_assign(
		__entry->ata_port = link->ap->print_id;
		memcpy(__entry->global_regs, global_regs,
		       sizeof(__entry->global_regs));
	),

	TP_printk("ata_port=%u global=%s",
		  __entry->ata_port,
		  __print_array(__entry->global_regs,
				AHCI_TRACE_GLOBAL_REGS, 4))
);

DEFINE_EVENT(ahci_global_reg_dump, ahci_global_softreset_start,
	     TP_PROTO(struct ata_link *link, const u32 *global_regs),
	     TP_ARGS(link, global_regs));

DEFINE_EVENT(ahci_global_reg_dump, ahci_global_softreset_done,
	     TP_PROTO(struct ata_link *link, const u32 *global_regs),
	     TP_ARGS(link, global_regs));

DEFINE_EVENT(ahci_global_reg_dump, ahci_global_hardreset_start,
	     TP_PROTO(struct ata_link *link, const u32 *global_regs),
	     TP_ARGS(link, global_regs));

DEFINE_EVENT(ahci_global_reg_dump, ahci_global_hardreset_done,
	     TP_PROTO(struct ata_link *link, const u32 *global_regs),
	     TP_ARGS(link, global_regs));

DEFINE_EVENT(ahci_global_reg_dump, ahci_global_eh_start,
	     TP_PROTO(struct ata_link *link, const u32 *global_regs),
	     TP_ARGS(link, global_regs));

DEFINE_EVENT(ahci_global_reg_dump, ahci_global_eh_done,
	     TP_PROTO(struct ata_link *link, const u32 *global_regs),
	     TP_ARGS(link, global_regs));

DECLARE_EVENT_CLASS(ahci_port_reg_dump,

	TP_PROTO(struct ata_link *link, const u32 *port_regs),

	TP_ARGS(link, port_regs),

	TP_STRUCT__entry(
		__field(unsigned int, ata_port)
		__array(u32, port_regs, AHCI_TRACE_PORT_REGS)
	),

	TP_fast_assign(
		__entry->ata_port = link->ap->print_id;
		memcpy(__entry->port_regs, port_regs,
		       sizeof(__entry->port_regs));
	),

	TP_printk("ata_port=%u port=%s",
		  __entry->ata_port,
		  __print_array(__entry->port_regs,
				AHCI_TRACE_PORT_REGS, 4))
);

DEFINE_EVENT(ahci_port_reg_dump, ahci_port_softreset_start,
	     TP_PROTO(struct ata_link *link, const u32 *port_regs),
	     TP_ARGS(link, port_regs));

DEFINE_EVENT(ahci_port_reg_dump, ahci_port_softreset_done,
	     TP_PROTO(struct ata_link *link, const u32 *port_regs),
	     TP_ARGS(link, port_regs));

DEFINE_EVENT(ahci_port_reg_dump, ahci_port_hardreset_start,
	     TP_PROTO(struct ata_link *link, const u32 *port_regs),
	     TP_ARGS(link, port_regs));

DEFINE_EVENT(ahci_port_reg_dump, ahci_port_hardreset_done,
	     TP_PROTO(struct ata_link *link, const u32 *port_regs),
	     TP_ARGS(link, port_regs));

DEFINE_EVENT(ahci_port_reg_dump, ahci_port_eh_start,
	     TP_PROTO(struct ata_link *link, const u32 *port_regs),
	     TP_ARGS(link, port_regs));

DEFINE_EVENT(ahci_port_reg_dump, ahci_port_eh_done,
	     TP_PROTO(struct ata_link *link, const u32 *port_regs),
	     TP_ARGS(link, port_regs));

#endif /* _TRACE_LIBAHCI_H */

/* This part must be outside protection */
#include <trace/define_trace.h>
