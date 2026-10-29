/* SPDX-License-Identifier: GPL-2.0-only */
/* Hygon Family 0x18 Data Fabric (DF) node interfaces */
#ifndef _ASM_X86_HYGON_NODE_H
#define _ASM_X86_HYGON_NODE_H

#include <linux/types.h>

/* DF function indices supported by hygon_node_get_func(). */
#define HYGON_DF_F3	3
#define HYGON_DF_F4	4

/*
 * Hygon Core and DDR Dies (CDDs) start at DFID 4. Each CDD contains
 * CPU cores and UMCs. I/O Dies (IODs) occupy DFIDs 0-3.
 */
#define HYGON_CDD_DFID_BASE	4

/**
 * enum hygon_node_type - DF node type, derived from DFID
 * @HYGON_NODE_IOD: I/O die (DFID < HYGON_CDD_DFID_BASE); no UMC.
 * @HYGON_NODE_CDD: Core and DDR Die (DFID >= HYGON_CDD_DFID_BASE);
 *                  contains CPU cores and UMC controllers.
 */
enum hygon_node_type {
	HYGON_NODE_IOD = 0,
	HYGON_NODE_CDD = 1,
};

/**
 * struct hygon_node_info - DF node information
 * @socket_id: Physical socket ID, F1x200[30:28]
 * @dfid:      Data Fabric ID, model-dependent source
 * @type:      HYGON_NODE_CDD or HYGON_NODE_IOD
 */
struct hygon_node_info {
	u8			socket_id;
	u8			dfid;
	enum hygon_node_type	type;
};

#endif /* _ASM_X86_HYGON_NODE_H */
