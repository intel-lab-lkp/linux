/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
#ifndef _DT_BINDINGS_RESET_CORTINA_CS7542_H
#define _DT_BINDINGS_RESET_CORTINA_CS7542_H

#define CS7542_RESET_PCIE0	0
#define CS7542_RESET_PCIE1	1
#define CS7542_RESET_PCIE2	2

/* Reserved legacy composite ID; never reinterpret it as an individual line. */
#define CS7542_RESET_NE		3
#define CS7542_RESET_NI		4
#define CS7542_RESET_FE		5
#define CS7542_RESET_TM		6
#define CS7542_RESET_SCH		7
#define CS7542_RESET_QM		8
#define CS7542_RESET_DMA		9
#define CS7542_RESET_NI_XRAM	10
#define CS7542_RESET_FLASH	11

#endif
