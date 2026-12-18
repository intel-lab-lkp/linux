/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MMC_CORE_BLOCK_H
#define _MMC_CORE_BLOCK_H

struct mmc_queue;
struct request;

void mmc_blk_cqe_recovery(struct mmc_queue *mq);

enum mmc_issued;

enum mmc_issued mmc_blk_mq_issue_rq(struct mmc_queue *mq, struct request *req);
void mmc_blk_mq_complete(struct request *req);
void mmc_blk_mq_recovery(struct mmc_queue *mq);

struct work_struct;

void mmc_blk_mq_complete_work(struct work_struct *work);

struct mmc_card;
struct gendisk;
struct notifier_block;

enum mmc_blk_event {
	MMC_BLK_CARD_ADDED,
	MMC_BLK_CARD_REMOVED,
};

/**
 * struct mmc_blk_event_data - payload of the MMC block notifier events
 * @card: card behind the disk
 * @disk: disk of the card's main block device
 *
 * Both pointers are valid only until the notifier callback returns, for
 * MMC_BLK_CARD_REMOVED only until the notifier chain returns. Take a
 * reference, for example with get_device(&card->dev), to keep the card. That
 * does not keep card->host: finish all accesses to it before returning from
 * MMC_BLK_CARD_REMOVED and before mmc_blk_unregister_notifier().
 */
struct mmc_blk_event_data {
	struct mmc_card *card;
	struct gendisk *disk;
};

int mmc_blk_register_notifier(struct notifier_block *nb);
void mmc_blk_unregister_notifier(struct notifier_block *nb);
int mmc_blk_select_user_area(struct mmc_card *card);

#endif
