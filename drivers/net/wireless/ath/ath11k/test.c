// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * KUnit regression tests for ath11k crash recovery and resource ownership
 *
 * Exercises ath11k production crash recovery flow (ath11k_core_reconfigure_on_crash),
 * verifying error recovery paths, deterministic TX status allocation failure,
 * preservation of HAL SRNG lifecycle, and enforcement of -ESHUTDOWN on subsequent sends.
 */

#include <kunit/test.h>
#include <kunit/device.h>
#include <linux/dma-mapping.h>
#include <linux/skbuff.h>
#include <linux/vmalloc.h>

#include "core.h"
#include "hal.h"
#include "hal_desc.h"
#include "ce.h"
#include "dp.h"
#include "dp_tx.h"
#include "hif.h"

struct ath11k_test_fixture {
	struct device *dev;
	struct ath11k_base *ab;
};

static void ath11k_test_dummy_timer(struct timer_list *t)
{
}

static u32 ath11k_test_read32(struct ath11k_base *ab, u32 address)
{
	return 0;
}

static void ath11k_test_write32(struct ath11k_base *ab, u32 address, u32 data)
{
}

static void ath11k_test_irq_enable(struct ath11k_base *ab)
{
}

static void ath11k_test_irq_disable(struct ath11k_base *ab)
{
}

static int ath11k_test_hif_start(struct ath11k_base *ab)
{
	return 0;
}

static void ath11k_test_hif_stop(struct ath11k_base *ab)
{
}

static int ath11k_test_map_service_to_pipe(struct ath11k_base *ab, u16 service_id,
					   u8 *ul_pipe, u8 *dl_pipe)
{
	return 0;
}

static const struct ath11k_hif_ops ath11k_test_hif_ops = {
	.read32 = ath11k_test_read32,
	.write32 = ath11k_test_write32,
	.irq_enable = ath11k_test_irq_enable,
	.irq_disable = ath11k_test_irq_disable,
	.start = ath11k_test_hif_start,
	.stop = ath11k_test_hif_stop,
	.map_service_to_pipe = ath11k_test_map_service_to_pipe,
};

static int ath11k_test_start_firmware(struct ath11k_base *ab,
				      enum ath11k_firmware_mode mode)
{
	return 0;
}

static void ath11k_test_stop_firmware(struct ath11k_base *ab)
{
}

static int ath11k_test_core_start(struct ath11k_base *ab)
{
	return 0;
}

static int ath11k_test_pdev_create(struct ath11k_base *ab)
{
	return 0;
}

static int ath11k_test_init(struct kunit *test)
{
	struct ath11k_test_fixture *fx;
	struct ath11k_base *ab;
	struct device *dev;
	int ret;

	fx = kunit_kzalloc(test, sizeof(*fx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fx);

	dev = kunit_device_register(test, "ath11k_kunit_dev");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(32));
	fx->dev = dev;

	ab = ath11k_core_alloc(dev, 0, ATH11K_BUS_PCI);
	KUNIT_ASSERT_NOT_NULL(test, ab);
	fx->ab = ab;
	test->priv = fx;

	ab->hif.ops = &ath11k_test_hif_ops;

	timer_setup(&ab->mon_reap_timer, ath11k_test_dummy_timer, 0);

	ab->hw_rev = ATH11K_HW_WCN6855_HW21;
	ret = ath11k_core_pre_init(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = ath11k_hal_srng_init(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = ath11k_ce_alloc_pipes(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = ath11k_ce_init_pipes(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = ath11k_dp_alloc(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ab->test_ops.start_firmware = ath11k_test_start_firmware;
	ab->test_ops.stop_firmware = ath11k_test_stop_firmware;
	ab->test_ops.core_start = ath11k_test_core_start;
	ab->test_ops.pdev_create = ath11k_test_pdev_create;
	ab->test_ops.fail_tx_status_alloc = false;
	ab->test_ops.stop_firmware_called = 0;

	return 0;
}

static void ath11k_test_exit(struct kunit *test)
{
	struct ath11k_test_fixture *fx = test->priv;
	struct ath11k_base *ab;

	if (!fx || !fx->ab)
		return;

	ab = fx->ab;
	ath11k_dp_free(ab);
	ath11k_ce_free_pipes(ab);
	ath11k_hal_srng_deinit(ab);
	ath11k_fw_destroy(ab);
	ath11k_core_free(ab);
}

/*
 * Test 1: Successful recovery.
 * Verifies that standard crash reconfiguration succeeds, clears recovery and
 * crash-flush flags, allocates DP resources, and keeps HAL SRNG intact.
 */
static void ath11k_test_recovery_success(struct kunit *test)
{
	struct ath11k_test_fixture *fx = test->priv;
	struct ath11k_base *ab = fx->ab;
	int ret;

	set_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);

	ret = ath11k_core_reconfigure_on_crash(ab);
	KUNIT_EXPECT_EQ(test, ret, 0);

	KUNIT_EXPECT_FALSE(test, test_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags));
	KUNIT_EXPECT_NOT_NULL(test, ab->dp.tx_ring[0].tx_status);
	KUNIT_EXPECT_NOT_NULL(test, ab->hal.rdp.vaddr);
	KUNIT_EXPECT_NOT_NULL(test, ab->hal.srng_config);
}

/*
 * Test 2: Failure at TX status allocation during recovery.
 * Verifies that when TX status allocation fails during crash recovery:
 * 1. Recovery returns -ENOMEM.
 * 2. ATH11K_FLAG_CRASH_FLUSH is set to protect against subsequent traffic.
 * 3. Firmware stop is invoked.
 * 4. DP tx_status is NULL.
 * 5. HAL SRNG memory and config are preserved (not freed prematurely).
 */
static void ath11k_test_recovery_tx_status_alloc_fail(struct kunit *test)
{
	struct ath11k_test_fixture *fx = test->priv;
	struct ath11k_base *ab = fx->ab;
	int ret;

	/* Run initial successful recovery to establish initialized state */
	set_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);
	ret = ath11k_core_reconfigure_on_crash(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, ab->dp.tx_ring[0].tx_status);

	/* Trigger recovery with injected TX status allocation failure */
	set_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);
	ab->test_ops.fail_tx_status_alloc = true;
	ab->test_ops.stop_firmware_called = 0;

	ret = ath11k_core_reconfigure_on_crash(ab);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);

	/* CRASH_FLUSH must be set to protect the driver against entry calls */
	KUNIT_EXPECT_TRUE(test, test_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags));
	KUNIT_EXPECT_GT(test, ab->test_ops.stop_firmware_called, 0);
	KUNIT_EXPECT_NULL(test, ab->dp.tx_ring[0].tx_status);

	/* HAL SRNG memory must NOT be deinited on recovery failure */
	KUNIT_EXPECT_NOT_NULL(test, ab->hal.rdp.vaddr);
	KUNIT_EXPECT_NOT_NULL(test, ab->hal.srng_config);
}

/*
 * Test 3: Prevention of subsequent unsafe operations after recovery failure.
 * Verifies that after TX status allocation fails during recovery, subsequent
 * CE and DP send operations return -ESHUTDOWN rather than touching hardware
 * or dereferencing freed/uninitialized memory.
 */
static void ath11k_test_recovery_subsequent_send_prevented(struct kunit *test)
{
	struct ath11k_test_fixture *fx = test->priv;
	struct ath11k_base *ab = fx->ab;
	struct sk_buff *skb;
	int ret;

	/* Run recovery with allocation failure */
	set_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);
	ab->test_ops.fail_tx_status_alloc = true;
	ret = ath11k_core_reconfigure_on_crash(ab);
	KUNIT_ASSERT_EQ(test, ret, -ENOMEM);
	KUNIT_ASSERT_TRUE(test, test_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags));

	/* CE send on CE 3 (WMI control pipe) must be blocked with -ESHUTDOWN */
	skb = dev_alloc_skb(64);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	ret = ath11k_ce_send(ab, skb, 3, 0);
	KUNIT_EXPECT_EQ(test, ret, -ESHUTDOWN);
	dev_kfree_skb(skb);

	/* DP TX REO command must also be blocked with -ESHUTDOWN */
	ret = ath11k_dp_tx_send_reo_cmd(ab, NULL, 0, NULL, NULL);
	KUNIT_EXPECT_EQ(test, ret, -ESHUTDOWN);
}

/*
 * Test 4: Resource ownership and cleanup after recovery failure.
 * Verifies that after recovery failure, a subsequent recovery attempt
 * when memory is available succeeds, clears CRASH_FLUSH, and tears down
 * cleanly without double-free or corruption.
 */
static void ath11k_test_recovery_resource_cleanup_and_teardown(struct kunit *test)
{
	struct ath11k_test_fixture *fx = test->priv;
	struct ath11k_base *ab = fx->ab;
	int ret;

	/* Step 1: Initial failure */
	set_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);
	ab->test_ops.fail_tx_status_alloc = true;
	ret = ath11k_core_reconfigure_on_crash(ab);
	KUNIT_ASSERT_EQ(test, ret, -ENOMEM);
	KUNIT_ASSERT_TRUE(test, test_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags));

	/* Step 2: Memory becomes available, retry recovery */
	ab->test_ops.fail_tx_status_alloc = false;
	set_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);
	ret = ath11k_core_reconfigure_on_crash(ab);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags));
	KUNIT_EXPECT_FALSE(test, test_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags));
	KUNIT_EXPECT_NOT_NULL(test, ab->dp.tx_ring[0].tx_status);
	KUNIT_EXPECT_NOT_NULL(test, ab->hal.rdp.vaddr);
	KUNIT_EXPECT_NOT_NULL(test, ab->hal.srng_config);
}

/*
 * Test 5: DP TX status allocation sizing and kvmalloc lifecycle.
 * Verifies that TX status ring size is 1 MiB (order-8 contiguous allocation),
 * that ath11k_dp_alloc allocates it, and ath11k_dp_free frees and NULLs it.
 */
static void ath11k_test_dp_tx_status_kvmalloc(struct kunit *test)
{
	struct ath11k_test_fixture *fx = test->priv;
	struct ath11k_base *ab = fx->ab;
	size_t size;
	int ret;

	size = DP_TX_COMP_RING_SIZE * sizeof(struct hal_wbm_release_ring);
	KUNIT_EXPECT_EQ(test, size, (size_t)1048576);

	/* DP was allocated in fixture init, verify tx_status is present */
	KUNIT_EXPECT_NOT_NULL(test, ab->dp.tx_ring[0].tx_status);

	/* Free and verify tx_status is NULLed */
	ath11k_dp_free(ab);
	KUNIT_EXPECT_NULL(test, ab->dp.tx_ring[0].tx_status);

	/* Reallocate and verify kvmalloc successfully allocates it again */
	ret = ath11k_dp_alloc(ab);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_NOT_NULL(test, ab->dp.tx_ring[0].tx_status);
}

static struct kunit_case ath11k_recovery_test_cases[] = {
	KUNIT_CASE(ath11k_test_recovery_success),
	KUNIT_CASE(ath11k_test_recovery_tx_status_alloc_fail),
	KUNIT_CASE(ath11k_test_recovery_subsequent_send_prevented),
	KUNIT_CASE(ath11k_test_recovery_resource_cleanup_and_teardown),
	KUNIT_CASE(ath11k_test_dp_tx_status_kvmalloc),
	{}
};

static struct kunit_suite ath11k_recovery_test_suite = {
	.name = "ath11k-recovery",
	.init = ath11k_test_init,
	.exit = ath11k_test_exit,
	.test_cases = ath11k_recovery_test_cases,
};

kunit_test_suite(ath11k_recovery_test_suite);
