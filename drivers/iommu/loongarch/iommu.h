/* SPDX-License-Identifier: GPL-2.0 */

#ifndef LOONGARCH_IOMMU_H
#define LOONGARCH_IOMMU_H

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/iommu.h>
#include <linux/sizes.h>
#include <asm/addrspace.h>
#include <linux/io.h>

/* Bit value definition for I/O PTE fields */
#define IOMMU_PTE_PRESENT		(1ULL << 0)	/* Present */
#define IOMMU_PTE_HUGE			(1ULL << 1)	/* HugePage */
#define IOMMU_PTE_READ			(1ULL << 2)	/* Readable */
#define IOMMU_PTE_WRITE			(1ULL << 3)	/* Writeable */
#define IOMMU_PTE_RW			(IOMMU_PTE_PRESENT | IOMMU_PTE_READ | IOMMU_PTE_WRITE)
#define iommu_pte_present(pte)		(pte & IOMMU_PTE_PRESENT)
#define iommu_pte_huge(pte)		(pte & IOMMU_PTE_HUGE)

/* IOMMU page table */
#define IOMMU_IOVA_WIDTH		47
#define IOMMU_PAGE_SHIFT		PAGE_SHIFT
#define IOMMU_PAGE_SIZE			(1UL << IOMMU_PAGE_SHIFT)
#define IOMMU_PAGE_MASK			(~(IOMMU_PAGE_SIZE - 1))
#define IOMMU_LEVEL_STRIDE		(IOMMU_PAGE_SHIFT - 3)
#define IOMMU_PTRS_PER_LEVEL		(IOMMU_PAGE_SIZE >> 3)
#define IOMMU_LEVEL_SHIFT(n)		(((n) * IOMMU_LEVEL_STRIDE) + IOMMU_PAGE_SHIFT)
#define IOMMU_LEVEL_SIZE(n)		(1UL << IOMMU_LEVEL_SHIFT(n))
#define IOMMU_LEVEL_MASK(n)		(~(IOMMU_LEVEL_SIZE(n) - 1))

#define IOMMU_PGDIR_LEVEL0		0
#define IOMMU_PGDIR_LEVEL1		1
#define IOMMU_PGDIR_LEN			(IOMMU_IOVA_WIDTH - IOMMU_PAGE_SHIFT)
#define IOMMU_LEVEL_MAX			DIV_ROUND_UP(IOMMU_PGDIR_LEN, IOMMU_LEVEL_STRIDE)
#define IOMMU_HPAGE_SIZE		IOMMU_LEVEL_SIZE(IOMMU_PGDIR_LEVEL1)
#define IOMMU_HPAGE_MASK		IOMMU_LEVEL_MASK(IOMMU_PGDIR_LEVEL1)

#define iommu_ptable_end(addr, end, level)					\
({	unsigned long __boundary = ((addr) + IOMMU_LEVEL_SIZE(level)) &		\
						 IOMMU_LEVEL_MASK(level);	\
	(__boundary - 1 < (end) - 1) ? __boundary : (end);			\
})

/* To find an entry in an iommu page table directory */
#define iommu_page_index(addr, level)		\
		(((addr) >> ((level * IOMMU_LEVEL_STRIDE) + IOMMU_PAGE_SHIFT))	\
			& (IOMMU_PTRS_PER_LEVEL - 1))

/* IOMMU register definition */
#define LA_IOMMU_IOTLB_CTRL1		0x14
#define  IOTLB_CTRL1_CMD_SHIFT		0
#define   IOTLB_CTRL1_CMD_WRITE		0
#define   IOTLB_CTRL1_CMD_READ		2
#define   IOTLB_CTRL1_CMD_FLUSH_DOMAIN	4
#define   IOTLB_CTRL1_CMD_FLUSH_ALL	5
#define  IOTLB_CTRL1_RW_SHIFT		8
#define   IOTLB_CTRL1_READ		(1 << IOTLB_CTRL1_RW_SHIFT)
#define   IOTLB_CTRL1_WRITE		(0 << IOTLB_CTRL1_RW_SHIFT)
#define  IOTLB_CTRL1_BUSY_SHIFT		16
#define  IOTLB_CTRL1_BUSY		(1 << IOTLB_CTRL1_BUSY_SHIFT)
#define  IOTLB_CTRL1_VALID_SHIFT	31
#define LA_IOMMU_DEV_CTRL0		0x18
#define  DEV_CTRL0_BDF_SHIFT		0
#define  DEV_CTRL0_DOMAIN_SHIFT		16
#define  DEV_CTRL0_VALID_SHIFT		20
#define  DEV_CTRL0_INDEX_SHIFT		24
#define LA_IOMMU_DEV_CTRL1		0x1C
#define  DEV_CTRL1_WRITE		0
#define  DEV_CTRL1_READ			1

/*
 * Physical PGD address with one DOMAIN
 * 00x20 - 0xA0 to support max 16 domain
 */
#define LA_IOMMU_PGD0_LO		0x20
#define LA_IOMMU_PGD0_HI		0x24
#define LA_IOMMU_PGD_LO(x)		(LA_IOMMU_PGD0_LO + (x) * 8)
#define LA_IOMMU_PGD_HI(x)		(LA_IOMMU_PGD0_HI + (x) * 8)

/*
 * Page table walker DIR1/DIR3 with one DOMAIN
 * 0xA0 - 0xE0 to support max 16 domain
 */
#define LA_IOMMU_DIR_CTRL0		0xA0
#define LA_IOMMU_DIR_CTRL(x)		(LA_IOMMU_DIR_CTRL0 + (x) * 4)
#define  DIR_CTRL_DIR3_SHIFT_SHIFT	0
#define  DIR_CTRL_DIR3_WIDTH_SHIFT	6
#define  DIR_CTRL_DIR2_SHIFT_SHIFT	10
#define  DIR_CTRL_DIR2_WIDTH_SHIFT	16
#define  DIR_CTRL_DIR1_SHIFT_SHIFT	20
#define  DIR_CTRL_DIR1_WIDTH_SHIFT	26

/*
 * Page table walker DIR0 with one DOMAIN
 * 0x180 - 0x1C0 to support max 16 domain
 */
#define LA_IOMMU_DIR0_CTRL0		0x180
#define LA_IOMMU_DIR0_CTRL(x)		(LA_IOMMU_DIR0_CTRL0 + (x) * 4)
#define  DIR0_CTR_DIR0_SHIFT_SHIFT	0
#define  DIR0_CTR_DIR0_WIDTH_SHIFT	6
#define LA_IOMMU_IOV_CTRL		0x100
#define  IOV_CTRL_PFM_CNT_EN_SHIFT	0
#define  IOV_CTRL_PREF_EN_SHIFT		8
#define  IOV_CTRL_CLK_GATE_SHIFT	30
#define  IOV_CTRL_ENABLE_SHIFT		31
#define  IOV_CTRL_ENABLE		(1UL << IOV_CTRL_ENABLE_SHIFT)

#define MAX_DOMAIN_ID			16
#define MAX_ATTACHED_DEV_ID		16

struct loongarch_iommu {
	struct list_head	list;		/* for loongarch_iommu_list */
	spinlock_t		domain_lock;	/* Lock for domain alloc and list */
	void			*domain_map;	/* Bitmap of global domains */
	struct list_head	dom_list;	/* List of all domain privates */

	spinlock_t		device_lock;
	void			*device_map;	/* Bitmap of attached device */

	spinlock_t		hw_lock;
	u16			devid;
	int			segment;	/* PCI segment */
	void __iomem		*vaddr;		/* base address of register space */
	struct pci_dev		*pdev;
	struct iommu_device	iommu_dev;
	struct device		*dev;
};

struct loongarch_iommu_info {
	struct list_head	list;		/* for dom_info->iommu_devlist */
	struct loongarch_iommu	*iommu;
	spinlock_t		devlock;	/* priv dev list lock */
	struct list_head	dev_list;	/* List of all devices in this domain iommu */
	unsigned int		dev_cnt;	/* devices assigned to this domain iommu */
	short			id;
};

struct loongarch_iommu_domain {
	struct iommu_domain	domain;
	spinlock_t		lock;		/* Lock for head */
	struct list_head	head;

	void			*pgd;
	int			node;
};

struct loongarch_dom_info {
	struct list_head	list;		/* for loongarch_iommu->dom_list */
	struct loongarch_iommu_domain *domain;
};

struct loongarch_iommu_dev_info {
	struct list_head	list;		/* for info->dev_list */
	struct loongarch_iommu	*iommu;
	struct loongarch_iommu_info *iommu_info;
	struct iommu_domain	*domain;
	struct device		*dev;
	int			index;		/* index in device table */
	unsigned short		bdf;
};

static inline unsigned long *iommu_pte_offset(unsigned long *ptep, unsigned long addr, int level)
{
	return ptep + iommu_page_index(addr, level);
}
#endif	/* LOONGARCH_IOMMU_H */
