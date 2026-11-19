/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#ifndef _SPI_DW_G2_H
#define _SPI_DW_G2_H

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irqreturn.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>
#include <linux/string.h>

#ifdef CONFIG_DEBUG_FS
#include <linux/debugfs.h>
#endif

/* Identification */
#define DW_SPI_G2_REG_MAP_VERSION       0x00
#define DW_SPI_G2_HW_CAPABILITIES       0x04
#define DW_SPI_G2_VERSION_ID            0x8C

/* Dedicated CS Offset */
#define DW_SPI_G2_DEDICATED_CS_BASE             0x1AC
#define DW_SPI_G2_DEDICATED_CS_STRIDE           0x14
#define DW_SPI_G2_DEDICATED_CS_EN               0x50
#define DW_SPI_G2_CS_OFFSET(cs) \
	(DW_SPI_G2_DEDICATED_CS_BASE + (cs) * DW_SPI_G2_DEDICATED_CS_STRIDE)

/* Dedicated CS Blocks */
#define DW_SPI_G2_CTRLR0(cs)            (DW_SPI_G2_CS_OFFSET(cs) + 0x04)
#define DW_SPI_G2_SPI_CTRLR0(cs)        (DW_SPI_G2_CS_OFFSET(cs) + 0x08)
#define DW_SPI_G2_BAUDR(cs)             (DW_SPI_G2_CS_OFFSET(cs) + 0x0C)
#define DW_SPI_G2_CTRLR1(cs)            (DW_SPI_G2_CS_OFFSET(cs) + 0x10)
#define DW_SPI_G2_SPI_CTRLR1(cs)        (DW_SPI_G2_CS_OFFSET(cs) + 0x14)

/*
 * XIP (eXecute In Place) registers for direct memory-mapped access
 */
#define DW_SPI_G2_XIP_HEADER                    0x124
#define DW_SPI_G2_XIP_SER                       0x128
#define DW_SPI_G2_XIP_CNT_TIME_OUT              0x12C
#define DW_SPI_G2_XIP_WR_SER                    0x134

/*
 * XIP_CNT_TIME_OUT fields
 * XTOC[7:0]: timeout in hclk cycles to deselect target in continuous mode
 *            if no AHB request arrives within this time. Max value 0xFF.
 */
#define DW_SPI_G2_XIP_XTOC_MASK                 GENMASK(7, 0)
#define DW_SPI_G2_XIP_XTOC_DEFAULT              0xFFU

/* Dedicated CS XIP register base offsets (per-CS stride = 0x10) */
#define DW_SPI_G2_XIP_CTRL_BASE                 0x22C
#define DW_SPI_G2_XIP_CTRL_STRIDE               0x10
#define DW_SPI_G2_XIP_CTRL(cs) \
	(DW_SPI_G2_XIP_CTRL_BASE + (cs) * DW_SPI_G2_XIP_CTRL_STRIDE)
#define DW_SPI_G2_XIP_MODE_BITS(cs)             (DW_SPI_G2_XIP_CTRL(cs) + 0x04)
#define DW_SPI_G2_XIP_INCR_INST(cs)             (DW_SPI_G2_XIP_CTRL(cs) + 0x08)
#define DW_SPI_G2_XIP_WRAP_INST(cs)             (DW_SPI_G2_XIP_CTRL(cs) + 0x0C)

/* XIP Write registers (per-CS stride = 0x0C: 3 regs × 4 bytes) */
#define DW_SPI_G2_XIP_WR_CTRL_BASE              0x270
#define DW_SPI_G2_XIP_WR_CTRL_STRIDE            0x0C
#define DW_SPI_G2_XIP_WRITE_CTRL(cs) \
	(DW_SPI_G2_XIP_WR_CTRL_BASE + (cs) * DW_SPI_G2_XIP_WR_CTRL_STRIDE)
#define DW_SPI_G2_XIP_WRITE_INCR_INST(cs)       (DW_SPI_G2_XIP_WRITE_CTRL(cs) + 0x04)
#define DW_SPI_G2_XIP_WRITE_WRAP_INST(cs)       (DW_SPI_G2_XIP_WRITE_CTRL(cs) + 0x08)

/* XIP_CTRL fields (SSI_CSx_XIP_CTRL register) */
#define DW_SPI_G2_XIP_CTRL_FRF_MASK             GENMASK(1, 0)
#define DW_SPI_G2_XIP_CTRL_TRANS_TYPE_MASK      GENMASK(3, 2)
#define DW_SPI_G2_XIP_CTRL_ADDR_L_MASK          GENMASK(7, 4)
#define DW_SPI_G2_XIP_CTRL_INST_L_MASK          GENMASK(10, 9)
#define DW_SPI_G2_XIP_CTRL_MD_BITS_EN           BIT(12)
#define DW_SPI_G2_XIP_CTRL_WAIT_CYCLES_MASK     GENMASK(17, 13)
#define DW_SPI_G2_XIP_CTRL_DFS_HC               BIT(18)
#define DW_SPI_G2_XIP_CTRL_DDR_EN               BIT(19)
#define DW_SPI_G2_XIP_CTRL_INST_DDR_EN          BIT(20)
#define DW_SPI_G2_XIP_CTRL_RXDS_EN              BIT(21)
#define DW_SPI_G2_XIP_CTRL_INST_EN              BIT(22)
#define DW_SPI_G2_XIP_CTRL_CONT_XFER_EN         BIT(23)
#define DW_SPI_G2_XIP_CTRL_HYPERBUS_EN          BIT(24)
#define DW_SPI_G2_XIP_CTRL_RXDS_SIG_EN          BIT(25)
#define DW_SPI_G2_XIP_CTRL_XIP_MBL_MASK         GENMASK(27, 26)
#define DW_SPI_G2_XIP_CTRL_PREFETCH_EN          BIT(29)
#define DW_SPI_G2_XIP_CTRL_RXDS_VL_EN           BIT(30)

/* XIP_WRITE_CTRL fields (SSI_CSx_XIP_WRITE_CTRL register) */
#define DW_SPI_G2_XIP_WR_CTRL_FRF_MASK          GENMASK(1, 0)
#define DW_SPI_G2_XIP_WR_CTRL_TRANS_TYPE_MASK   GENMASK(3, 2)
#define DW_SPI_G2_XIP_WR_CTRL_ADDR_L_MASK       GENMASK(7, 4)
#define DW_SPI_G2_XIP_WR_CTRL_INST_L_MASK       GENMASK(9, 8)
#define DW_SPI_G2_XIP_WR_CTRL_DDR_EN            BIT(10)
#define DW_SPI_G2_XIP_WR_CTRL_INST_DDR_EN       BIT(11)
#define DW_SPI_G2_XIP_WR_CTRL_HYPERBUS_EN       BIT(12)
#define DW_SPI_G2_XIP_WR_CTRL_RXDS_SIG_EN       BIT(13)
#define DW_SPI_G2_XIP_WR_CTRL_DM_EN             BIT(14)
#define DW_SPI_G2_XIP_WR_CTRL_WAIT_CYCLES_MASK  GENMASK(20, 16)
#define DW_SPI_G2_XIP_WR_CTRL_DFS_HC            BIT(21)

/*
 * NOR-XIP-write helper constants (used by dw_spi_g2_dirmap_write_nor_xip())
 *
 * The XIP_WRITE_CTRL register has no auto-WREN and no auto-WIP-poll
 * support, so a NOR Page Program issued through the XIP-write engine
 * must be wrapped per-byte with WREN + 1-byte XIP store + WIP poll.
 * These opcodes are JEDEC standard and apply to all SPI-NOR devices.
 */
#define DW_SPI_G2_NOR_OP_WREN           0x06    /* Write Enable */
#define DW_SPI_G2_NOR_OP_RDSR1          0x05    /* Read Status Register 1 */
#define DW_SPI_G2_NOR_SR1_WIP           BIT(0)  /* Write-In-Progress in SR1 */
#define DW_SPI_G2_NOR_WIP_TIMEOUT_MS    100     /* WIP poll timeout */

#define DW_SPI_G2_SSIENR                0x4C
#define DW_SPI_G2_SER                   0x54
#define DW_SPI_G2_TXFTLR                0x58
#define DW_SPI_G2_RXFTLR                0x5c
#define DW_SPI_G2_TXFLR                 0x60
#define DW_SPI_G2_RXFLR                 0x64
#define DW_SPI_G2_SR                    0x6C
#define DW_SPI_G2_DR0                   0x90
#define DW_SPI_G2_DR1                   0x94
#define DW_SPI_G2_DR(i)                 (DW_SPI_G2_DR0 + ((i) * 4))
#define DW_SPI_G2_IMR                   0x70
#define DW_SPI_G2_ISR                   0x74
#define DW_SPI_G2_RISR                  0x78
#define DW_SPI_G2_ICR                   0x7C
#define DW_SPI_G2_IDR                   0x88


/* ISR bit masks (interrupt status) */
#define DW_SPI_G2_ISR_TXEI              BIT(0)  /* TX FIFO Empty */
#define DW_SPI_G2_ISR_TXOI              BIT(1)  /* TX FIFO Overflow */
#define DW_SPI_G2_ISR_RXUI              BIT(2)  /* RX FIFO Underflow */
#define DW_SPI_G2_ISR_RXOI              BIT(3)  /* RX FIFO Overflow */
#define DW_SPI_G2_ISR_RXFI              BIT(4)  /* RX FIFO Full */
#define DW_SPI_G2_ISR_MSTI              BIT(5)  /* Multi-Master Error */
#define DW_SPI_G2_ISR_XRXOI             BIT(6)  /* Extended RX Overflow */
#define DW_SPI_G2_ISR_TXUI              BIT(7)  /* TX FIFO Underflow */

/* ICR bit masks (write 1 to clear corresponding interrupt) */
#define DW_SPI_G2_ICR_TXOICR            BIT(1)  /* TX FIFO Overflow Clear */
#define DW_SPI_G2_ICR_RXUICR            BIT(2)  /* RX FIFO Underflow Clear */
#define DW_SPI_G2_ICR_RXOICR            BIT(3)  /* RX FIFO Overflow Clear */
#define DW_SPI_G2_ICR_MSTICR            BIT(5)  /* Multi-Master Clear */
#define DW_SPI_G2_ICR_XRXOICR           BIT(6)  /* Extended RX Overflow Clear */
#define DW_SPI_G2_ICR_TXUICR            BIT(7)  /* TX FIFO Underflow Clear */
#define DW_SPI_G2_ICR_AXIEICR           BIT(8)  /* AXI Error Clear */
#define DW_SPI_G2_ICR_SPITEICR          BIT(10) /* SPI Transmit Error Clear */
#define DW_SPI_G2_ICR_DONEICR           BIT(11) /* SSI Done Clear */
#define DW_SPI_G2_ICR_SPIWSFICR         BIT(13) /* SPI Write Status Fail Clear */
#define DW_SPI_G2_ICR_ECCCEICR          BIT(15) /* ECC Correctable Error Clear */
#define DW_SPI_G2_ICR_ECCUCEICR         BIT(16) /* ECC Uncorrectable Error Clear */
#define DW_SPI_G2_ICR_PVTTICR           BIT(17) /* PVT Tracking Interrupt Clear */
/* Clear all writable bits */
#define DW_SPI_G2_ICR_ALL               0x0003AFFF

/*
 * Per-CS DDR drive edge registers.
 * Controls which clock edge drives output data in DDR/DTR mode.
 * CSL offsets: CS0=0x218, CS1=0x21C, CS2=0x220, CS3=0x224 (stride=4).
 */
#define DW_SPI_G2_DDR_DRIVE_EDGE_BASE   0x218
#define DW_SPI_G2_DDR_DRIVE_EDGE(cs)   (DW_SPI_G2_DDR_DRIVE_EDGE_BASE + (cs) * 0x04)

/*
 * Per-CS RX sample delay registers.
 * The register at 0x24 is DEDICATED_CS_RX_SAMPLE_DELAY_OFFSET (a pointer
 * register, resetval = 0x200). The actual per-CS data registers start at
 * 0x204 with a 4-byte stride.
 */
#define DW_SPI_G2_RX_SAMPLE_DLY_BASE    0x204
#define DW_SPI_G2_RX_SAMPLE_DELAY(cs)  (DW_SPI_G2_RX_SAMPLE_DLY_BASE + (cs) * 0x04)


/* CTRLR0 CLK_LOOP_EN (cleared for RX_SAMPLE_DELAY / RXDS modes) */
#define DW_SPI_G2_CTRLR0_CLK_LOOP_EN    BIT(18)

/* RX sampling modes (mutually exclusive) */
enum dw_spi_g2_sampling_mode {
	DW_SPI_G2_SAMPLING_RX_DELAY,    /* RX_SAMPLE_DELAY register */
	DW_SPI_G2_SAMPLING_DATA_STROBE, /* RXDS/DQS from flash (DTR mode) */
};

/* CTRLR0 fields */
#define DW_SPI_G2_CTRLR0_DFS_MASK     GENMASK(4, 0)
#define DW_SPI_G2_CTRLR0_FRF_MASK     GENMASK(15, 14)
#define DW_SPI_G2_CTRLR0_TMOD_MASK    GENMASK(11, 10)
#define DW_SPI_G2_CTRLR0_SCPHA        BIT(8)
#define DW_SPI_G2_CTRLR0_SCPOL        BIT(9)
#define DW_SPI_G2_CTRLR0_SRL          BIT(12)

/* SPI_CTRLR0 fields */
#define DW_SPI_G2_SPI_CTRLR0_TRANS_TYPE_SHIFT        0
#define DW_SPI_G2_SPI_CTRLR0_TRANS_TYPE_MASK         GENMASK(1, 0)
#define DW_SPI_G2_SPI_CTRLR0_ADDR_L_SHIFT            2
#define DW_SPI_G2_SPI_CTRLR0_ADDR_L_MASK             GENMASK(5, 2)
#define DW_SPI_G2_SPI_CTRLR0_INST_L_SHIFT            8
#define DW_SPI_G2_SPI_CTRLR0_INST_L_MASK             GENMASK(9, 8)
#define DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLE_SHIFT        11
#define DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLE_MASK         GENMASK(15, 11)
#define DW_SPI_G2_SPI_CTRLR0_WAIT_CYCLES_MAX         0x1FU
#define DW_SPI_G2_SPI_CTRLR0_DDR_EN_MASK             BIT(16)
#define DW_SPI_G2_SPI_CTRLR0_INST_DDR_EN_MASK        BIT(17)
#define DW_SPI_G2_SPI_CTRLR0_INST_RXDS_EN_MASK       BIT(18)

#define DW_SPI_G2_SPI_CTRLR0_ADDR_L_MAX			0xFU
#define DW_SPI_G2_SPI_CTRLR0_ADDR_L_BITS_PER_STEP	4U
#define DW_SPI_G2_ADDR_L_MAX_BITS \
	((unsigned int)(DW_SPI_G2_SPI_CTRLR0_ADDR_L_MAX * \
			DW_SPI_G2_SPI_CTRLR0_ADDR_L_BITS_PER_STEP))

/* TMOD values */
#define DW_SPI_G2_CTRLR0_TMOD_TR		0x0     /* xmit & recv */
#define DW_SPI_G2_CTRLR0_TMOD_TO		0x1	/* xmit only */
#define DW_SPI_G2_CTRLR0_TMOD_RO		0x2	/* recv only */
#define DW_SPI_G2_CTRLR0_TMOD_EEPROMREAD	0x3	/* eeprom read mode */

/* FRF */
#define DW_SPI_G2_FRF_STANDARD              0x0
#define DW_SPI_G2_FRF_DUAL                  0x1
#define DW_SPI_G2_FRF_QUAD                  0x2
#define DW_SPI_G2_FRF_OCTAL                 0x3

/* Transfer Type */
#define DW_SPI_G2_TRANS_TYPE_TT0                0x0
#define DW_SPI_G2_TRANS_TYPE_TT1                0x1
#define DW_SPI_G2_TRANS_TYPE_TT2                0x2
#define DW_SPI_G2_TRANS_TYPE_TT3                0x3

/* SR bits */
#define DW_SPI_G2_SR_BUSY               BIT(0)
#define DW_SPI_G2_SR_TFNF               BIT(1)
#define DW_SPI_G2_SR_TFE                BIT(2)
#define DW_SPI_G2_SR_RFNE               BIT(3)
#define DW_SPI_G2_SR_RFF                BIT(4)
#define DW_SPI_G2_SR_WIP                BIT(7)

/* DFS encoding */
#define DW_SPI_G2_DFS_8BIT              7U
#define DW_SPI_G2_DFS_16BIT             15U
#define DW_SPI_G2_DFS_32BIT             31U
#define DW_SPI_G2_DFS_ENCODE(bits)      ((bits) - 1)

/* INST_L encoding */
#define DW_SPI_G2_INST_L_0              0x0
#define DW_SPI_G2_INST_L_4              0x1
#define DW_SPI_G2_INST_L_8              0x2
#define DW_SPI_G2_INST_L_16             0x3

static inline u32 dw_spi_g2_inst_len(unsigned int n)
{
	switch (n) {
	case 0:
		return DW_SPI_G2_INST_L_0;
	case 1:
		return DW_SPI_G2_INST_L_8;
	case 2:
		return DW_SPI_G2_INST_L_16;
	default:
		return DW_SPI_G2_INST_L_8;
	}
}

/* ADDR_L encoding */
#define DW_SPI_G2_ADDR_L_0              0x0
#define DW_SPI_G2_ADDR_L_4              0x1
#define DW_SPI_G2_ADDR_L_8              0x2
#define DW_SPI_G2_ADDR_L_16             0x4
#define DW_SPI_G2_ADDR_L_24             0x6
#define DW_SPI_G2_ADDR_L_32             0x8

/*
 * Map @addr_nbytes to ADDR_L register encoding.
 *
 * ADDR_L encoding: Each increment = 4 bits. ADDR_L=n means n×4 bits.
 *   ADDR_L=0 == 0 bits,  ADDR_L=2 == 8 bits (1 byte),  ADDR_L=4 == 16 bits (2 bytes), etc.
 *
 * Formula: ADDR_L = (addr_bits / 4) = (addr_nbytes × 8) / 4 = addr_nbytes × 2
 *
 * Note: This function assumes byte-aligned addresses (multiple of 8 bits), which
 * matches the Linux spi-mem framework's addr.nbytes field. The hardware supports
 * non-byte-aligned lengths (4, 12, 20 bits, etc.) via other ADDR_L values (1, 3, 5),
 * but the spi-mem framework does not expose bit-level addressing.
 *
 * Caller must ensure addr_nbytes * 8 <= DW_SPI_G2_ADDR_L_MAX_BITS (60 bits).
 */
static inline u32 dw_spi_g2_addr_len(unsigned int addr_nbytes)
{
	return addr_nbytes ? addr_nbytes * 2U : 0U;
}

/* Maximum data chunk per spi_mem_op. */
#define DW_G2_MAX_CHUNK		(64 * 1024U)

/* Timeout in microseconds for polling operations */
#define DW_SPI_G2_TIMEOUT_US	200000U

/* Default max frequency in Hz (100 MHz) */
#define DW_SPI_G2_DEF_MAX_FREQ	100000000U

/* Default FIFO depth */
#define DW_SPI_G2_FIFO_LEN	256U

/* Maximum chip selects supported */
#define DW_SPI_G2_MAX_CS	4U

/*
 * Maximum baud rate divisor value for BAUDR register.
 * BAUDR encoding: bit[0]=passthrough_en, bits[15:1]=SCKDV (divisor).
 * Max SCKDV = 0x7FFF (32767), encoded as BAUDR = 0xFFFE (65534).
 * Note: divisor must be even (BAUDR >= 2), except BAUDR=1 (passthrough).
 */
#define DW_SPI_G2_MAX_BAUDR	65534U

/*
 * Maximum data bytes for register operations (stack buffer size - 1 for opcode).
 * Register ops use small stack buffers: tx_buf[16] and rx_tmp[16].
 * Buffer layout: [opcode (1 byte)][data (up to 15 bytes)].
 * This is sufficient for typical SPI NOR register commands:
 *   - RDID: 3 bytes
 *   - RDSR: 1-2 bytes
 *   - RDFR: 1 byte
 *   - etc.
 * Larger transfers use indirect read/write with FIFO (up to DW_G2_MAX_CHUNK).
 */
/*
 * Maximum total transfer size (cmd + addr + dummy + data) for reg_op
 * (TR mode). Must fit within both the TX and RX FIFOs. Each FIFO has
 * fifo_len entries (typically 256); we use a compile-time cap here and
 * check against the runtime fifo_len in is_reg_op().
 */
#define DW_SPI_G2_REG_OP_BUF_SIZE	256U

struct dw_spi_g2_cfg {
	u8 tmode;
	u8 dfs;
	u32 ndf;
	u32 freq;
};

struct dw_spi_g2 {
	struct device          *dev;
	struct spi_controller  *ctlr;

	void __iomem           *regs;
	resource_size_t         paddr;
	int                     irq;

	u32                     cs;
	u32                     fifo_len;
	u32                     caps;
	/* Static controller identity, read once at probe */
	u32                     version_id;
	u32                     hw_caps;
	u32                     max_freq;
	u32                     clk_rate;

	/* Current message transfer state info */
	const void		*tx;
	unsigned int		tx_len;
	void			*rx;
	unsigned int		rx_len;
	u8			n_bytes;

	struct spi_device       *curr_spi;
	struct completion       mem_done;
	int                     error;

	/* XIP (Direct Mapping) support */
	void __iomem		*xip_mem;
	resource_size_t		xip_phys;
	size_t			xip_len;
	bool			use_xip;
	bool			xip_continuous_mode;
	bool			xip_prefetch_mode;

	/* Per-CS RX sample delay (in SSI clock cycles) */
	u8			rx_sample_dly[DW_SPI_G2_MAX_CS];
	u8			cur_rx_sample_dly;
	u32			def_rx_sample_dly_ns;

	/* Flash type detection for timing workarounds */
	bool			is_nand;


	/* DMA support for FIFO/Indirect operations (External DMA) */
	struct dma_chan		*tx_chan;
	struct dma_chan		*rx_chan;
	struct completion	tx_dma_complete;
	struct completion	rx_dma_complete;
	bool			use_dma_indirect;  /* DMA for FIFO operations */
	bool			use_dma_read;      /* DMA for XIP (placeholder) */
	u32			dma_caps;          /* DMA capability flags */

#ifdef CONFIG_DEBUG_FS
	struct dentry *debugfs;
	struct debugfs_regset32 regset;
#endif
};

struct dw_spi_g2_memtrx {
	u8              opcode;
	u8              inst_len;
	u32             addr;
	u8              addr_len;
	u8              dummy_cycles;
	u32             data_len;
	bool            is_read;
	bool            is_write;
	const u8        *tx;
	u8              *rx;
};

/* Low-level register access */
/*
 * Use the barrier-embedding readl()/writel() accessors (not the *_relaxed
 * variants) so every register access is ordered with respect to normal
 * memory: writel()'s wmb drains prior stores before the MMIO write and
 * readl()'s rmb completes the read before subsequent accesses. This
 * guarantees, for example, that DR0 TX-FIFO fills reach the controller
 * before the CS-asserting SER write triggers the transfer, without
 * needing explicit wmb() barriers on the transfer paths.
 */
static inline u32 dw_spi_g2_readl(void __iomem *base, u32 off)
{
	return readl(base + off);
}

static inline void dw_spi_g2_writel(void __iomem *base, u32 off, u32 val)
{
	writel(val, base + off);
}

/* APIs */
int dw_spi_g2_setup(struct spi_device *spi);

int dw_spi_g2_init(struct dw_spi_g2 *dws);

void dw_spi_g2_deinit(struct dw_spi_g2 *dws);

int dw_spi_g2_hw_init(struct dw_spi_g2 *dws);


void dw_spi_g2_update_config(struct dw_spi_g2 *dws, struct spi_device *spi,
			     struct dw_spi_g2_cfg *cfg);

int dw_spi_g2_transfer_one(struct spi_controller *ctlr, struct spi_device *spi,
			   struct spi_transfer *xfer);

int dw_spi_g2_adjust_mem_op_size(struct spi_mem *mem, struct spi_mem_op *op);

irqreturn_t dw_spi_g2_irq(int irq, void *dev_id);

/* XIP/Direct mapping support */
int dw_spi_g2_dirmap_create(struct spi_mem_dirmap_desc *desc);
ssize_t dw_spi_g2_dirmap_read(struct spi_mem_dirmap_desc *desc,
			      u64 offs, size_t len, void *buf);
ssize_t dw_spi_g2_dirmap_write(struct spi_mem_dirmap_desc *desc,
			       u64 offs, size_t len, const void *buf);

u32 dw_spi_g2_op_freq(struct dw_spi_g2 *dws,
		      const struct spi_mem_op *op);
void dw_spi_g2_program_baudr(struct dw_spi_g2 *dws, u32 freq);

/* Helpers */
static inline void dw_spi_g2_enable(struct dw_spi_g2 *dws, bool en)
{
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SSIENR, en ? 1 : 0);
}

static inline void dw_spi_g2_target_disable(struct dw_spi_g2 *dws, u32 cs)
{
	u32 reg_val = dw_spi_g2_readl(dws->regs, DW_SPI_G2_DEDICATED_CS_EN);

	reg_val &= ~BIT(cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DEDICATED_CS_EN, reg_val);
}

static inline void dw_spi_g2_target_enable(struct dw_spi_g2 *dws, u32 cs)
{
	u32 reg_val = dw_spi_g2_readl(dws->regs, DW_SPI_G2_DEDICATED_CS_EN);

	reg_val |= BIT(cs);
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_DEDICATED_CS_EN, reg_val);
}

static inline void dw_spi_g2_cs_assert(struct dw_spi_g2 *dws, u32 cs)
{
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, BIT(cs));
}

static inline void dw_spi_g2_cs_deassert(struct dw_spi_g2 *dws, u32 cs)
{
	dw_spi_g2_writel(dws->regs, DW_SPI_G2_SER, 0);
}

static inline int dw_spi_g2_wait_tfnf(struct dw_spi_g2 *dws)
{
	u32 sr;

	return readl_poll_timeout(dws->regs + DW_SPI_G2_SR, sr,
				  sr & DW_SPI_G2_SR_TFNF, 1, DW_SPI_G2_TIMEOUT_US);
}

static inline int dw_spi_g2_wait_rfne(struct dw_spi_g2 *dws)
{
	u32 sr;

	return readl_poll_timeout(dws->regs + DW_SPI_G2_SR, sr,
				  sr & DW_SPI_G2_SR_RFNE, 1, DW_SPI_G2_TIMEOUT_US);
}

static inline int dw_spi_g2_wait_idle(struct dw_spi_g2 *dws)
{
	u32 sr;

	return readl_poll_timeout(dws->regs + DW_SPI_G2_SR, sr,
				  !(sr & DW_SPI_G2_SR_BUSY), 1, DW_SPI_G2_TIMEOUT_US);
}

/*
 * Transfer control: enable CS register block, assert CS line, enable SSI.
 * Starts the SPI transfer — controller begins clocking data.
 */
static inline void dw_spi_g2_transfer_begin(struct dw_spi_g2 *dws)
{
	dw_spi_g2_target_enable(dws, dws->cs);
	dw_spi_g2_cs_assert(dws, dws->cs);
	dw_spi_g2_enable(dws, true);
}

/*
 * Transfer control: disable SSI, deassert CS line, disable CS register block.
 * Ends the SPI transfer and cleanly releases the bus.
 */
static inline void dw_spi_g2_transfer_end(struct dw_spi_g2 *dws)
{
	dw_spi_g2_enable(dws, false);
	dw_spi_g2_cs_deassert(dws, dws->cs);
	dw_spi_g2_target_disable(dws, dws->cs);
}

/* Sampling mode configuration */
void dw_spi_g2_set_sampling_mode(struct dw_spi_g2 *dws, u8 cs,
				 enum dw_spi_g2_sampling_mode mode);

#endif /* __SPI_DW_G2_H__ */
