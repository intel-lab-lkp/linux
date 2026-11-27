/* SPDX-License-Identifier: GPL-2.0 */
/*
 * amlogic.h - hardware cryptographic offloader for Amlogic SoC
 *
 * Copyright (C) 2018-2019 Corentin LABBE <clabbe@baylibre.com>
 */
#include <crypto/aes.h>
#include <crypto/sha2.h>
#include <crypto/engine.h>
#include <crypto/skcipher.h>
#include <linux/debugfs.h>
#include <linux/crypto.h>
#include <linux/scatterlist.h>

#define MESON_DECRYPT 0
#define MESON_ENCRYPT 1

#define DESC_MODE_KEY (0x1 << 20)
#define DESC_MODE_AES_128 (0x8 << 20)
#define DESC_MODE_AES_192 (0x9 << 20)
#define DESC_MODE_AES_256 (0xa << 20)

#define MAXDESC 64

#define DESC_OPMODE_ECB (0 << 26)
#define DESC_OPMODE_CBC (1 << 26)
#define DESC_OPMODE_SHA (0 << 26)

#define DESC_MAXLEN GENMASK(16, 0)

#define DESC_MODE_SHA1   (0x5 << 20)
#define DESC_MODE_SHA224 (0x7 << 20)
#define DESC_MODE_SHA256 (0x6 << 20)

#define DESC_LAST BIT(18)
#define DESC_BEGIN BIT(24)
#define DESC_END BIT(25)
#define DESC_ENCRYPTION BIT(28)
#define DESC_OWN BIT(31)

#define MESON_SHA_BUFFER_SIZE (SHA256_DIGEST_SIZE + 16)

/*
 * struct meson_desc - Descriptor for DMA operations
 * Note that without datasheet, some are unknown
 * @t_status:	Descriptor of the cipher operation (see description below)
 * @t_src:	Physical address of data to read
 * @t_dst:	Physical address of data to write
 * t_status is segmented like this:
 * @len:	0-16	length of data to operate
 * @irq:	17	Ignored by hardware
 * @eoc:	18	End means the descriptor is the last
 * @loop:	19	Unknown
 * @mode:	20-23	Type of algorithm (AES, SHA)
 * @begin:	24	Unknown
 * @end:	25	Unknown
 * @op_mode:	26-27	Blockmode (CBC, ECB)
 * @enc:	28	0 means decryption, 1 is for encryption
 * @block:	29	Unknown
 * @error:	30	Unknown
 * @owner:	31	owner of the descriptor, 1 own by HW
 */
struct meson_desc {
	__le32 t_status;
	__le32 t_src;
	__le32 t_dst;
};

/*
 * struct meson_flow - Information used by each flow
 * @engine:	ptr to the crypto_engine for this flow
 * @keylen:	keylen for this flow operation
 * @complete:	completion for the current task on this flow
 * @irq:	IRQ number for amlogic-crypto
 * @t_phy:	Physical address of task
 * @tl:		pointer to the current ce_task for this flow
 * @stat_req:	number of request done by this flow
 */
struct meson_flow {
	struct crypto_engine *engine;
	struct completion complete;
	int irq;
	unsigned int keylen;
	dma_addr_t t_phy;
	struct meson_desc *tl;
#ifdef CONFIG_CRYPTO_DEV_AMLOGIC_GXL_DEBUG
	unsigned long stat_req;
#endif
};

/*
 * struct meson_pdata - SoC series dependent data.
 * @reg_descs:	offset to descriptors register
 * @reg_status:	offset to status register
 * @setup_desc_cnt:	number of setup descriptor to configure.
 * @hasher_supported:	indecates whether hasher is supported.
 * @support_192bit_key:	indicates whether platform support AES 192-bit key
 */
struct meson_pdata {
	u32 descs_reg;
	u32 status_reg;
	u32 setup_desc_cnt;
	bool hasher_supported;
	bool support_192bit_key;
};

/*
 * struct meson_dev - main container for all this driver information
 * @base:	base address of amlogic-crypto
 * @dev:	the platform device
 * @chanlist:	array of all flow
 * @flow:	flow to use in next request
 * @flow_cnt:	flow count for amlogic-crypto
 * @dbgfs_dir:	Debugfs dentry for statistic directory
 * @dbgfs_stats: Debugfs dentry for statistic counters
 */
struct meson_dev {
	void __iomem *base;
	struct device *dev;
	const struct meson_pdata *pdata;
	struct meson_flow *chanlist;
	atomic_t flow;
	int flow_cnt;
#ifdef CONFIG_CRYPTO_DEV_AMLOGIC_GXL_DEBUG
	struct dentry *dbgfs_dir;
#endif
};

/*
 * struct meson_cipher_req_ctx - context for a skcipher request
 * @op_dir:	direction (encrypt vs decrypt) for this request
 * @flow:	the flow to use for this request
 */
struct meson_cipher_req_ctx {
	u32 op_dir;
	int flow;
	struct skcipher_request fallback_req;	// keep at the end
};

/*
 * struct meson_cipher_tfm_ctx - context for a skcipher TFM
 * @keyiv:		key data
 * @keylen:		len of the key
 * @keymode:		The keymode(type and size of key) associated with this TFM
 * @mc:			pointer to the private data of driver handling this TFM
 * @fallback_tfm:	pointer to the fallback TFM
 */
struct meson_cipher_tfm_ctx {
	u8 keyiv[AES_MAX_KEY_SIZE + AES_BLOCK_SIZE];
	u32 keylen;
	u32 keymode;
	struct meson_dev *mc;
	struct crypto_skcipher *fallback_tfm;
};

/*
 * struct meson_hasher_req_ctx - context for a hasher request
 * @state:		state data
 * @partial:		partial buffer data. Contains sent data which
 *			size < blocksize
 * @partial_size:	size of the partial buffer
 * @partial_addr:	physical address of partial buffer
 * @partial_mapped:	indicates is partial buffer currently mapped or not
 * @begin_req:		indicates this is the first request
 * @final_req:		indicates this is the final request
 * @digest_req:		indicates a one-shot digest request
 * @flow:		the flow to use for this request
 */
struct meson_hasher_req_ctx {
	u8 state[SHA256_DIGEST_SIZE + 16] ____cacheline_aligned;
	u8 partial[SHA256_BLOCK_SIZE] ____cacheline_aligned;
	unsigned int partial_size ____cacheline_aligned;
	dma_addr_t partial_addr;
	bool partial_mapped;

	bool begin_req;
	bool final_req;
	bool digest_req;
	int flow;
};

/*
 * struct meson_hasher_tfm_ctx - context for a hasher TFM
 * @enginectx:		crypto_engine used by this TFM
 * @mc:			pointer to the private data of driver handling this TFM
 */
struct meson_hasher_tfm_ctx {
	struct meson_dev *mc;
};

/*
 * struct meson_alg_template - crypto_alg template
 * @type:		the CRYPTO_ALG_TYPE for this template
 * @blockmode:		the type of block operation
 * @mc:			pointer to the meson_dev structure associated with this template
 * @alg:		one of sub struct must be used
 * @stat_req:		number of request done on this template
 * @stat_fb:		total of all data len done on this template
 */
struct meson_alg_template {
	u32 type;
	u32 blockmode;
	union {
		struct skcipher_engine_alg skcipher;
		struct ahash_engine_alg ahash;
	} alg;
	struct meson_dev *mc;
#ifdef CONFIG_CRYPTO_DEV_AMLOGIC_GXL_DEBUG
	unsigned long stat_req;
	unsigned long stat_fb;
#endif
};

int meson_get_engine_number(struct meson_dev *mc);

void meson_dma_start(struct meson_dev *mc, int flow);

int meson_register_algs(struct meson_dev *mc, struct meson_alg_template *algs,
			unsigned int count);
void meson_unregister_algs(struct meson_dev *mc, struct meson_alg_template *algs,
			   unsigned int count);

int meson_cipher_register(struct meson_dev *mc);
void meson_cipher_unregister(struct meson_dev *mc);
void meson_cipher_debugfs_show(struct seq_file *seq, void *v);
int meson_handle_cipher_request(struct crypto_engine *engine, void *areq);

int meson_hasher_register(struct meson_dev *mc);
void meson_hasher_unregister(struct meson_dev *mc);
