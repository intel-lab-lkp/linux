// SPDX-License-Identifier: GPL-2.0
#include "../iommu/iommu-priv.h"
#include "../base/base.h"
#include <linux/device/bus.h>

struct reset_test_real_group {
	struct pci_bus bus;
	struct pci_dev dev[2];
	struct pci_dev upstream;
	struct pci_driver driver;
	struct pci_error_handlers err_handler;
	struct dev_iommu dev_iommu[2];
	struct iommu_device iommu_dev;
	struct iommu_ops iommu_ops;
	struct iommu_domain_ops domain_ops;
	struct iommu_domain default_domain;
	struct iommu_domain blocking;
	struct iommu_domain replacement[5];
	struct iommu_attach_handle handles[5];
	struct iommu_group *group;
	bool initialized[2];
	bool registered[2];
	struct subsys_private *pci_bus_ref[2];
	bool bus_initialized;
	bool upstream_initialized;
	unsigned int nr_callbacks;
	unsigned int physical_resets;
	unsigned int attach_calls;
	struct iommu_domain *last_attach_old;
	struct iommu_domain *last_attach_domain;
	int callback_rc[5];
	bool bus_type_registered;
};

static const struct bus_type reset_test_bus_type = {
	.name = "reset-test",
};

static struct reset_test_real_group *reset_test_current_real_group(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;

	return fx->real_group;
}

static void reset_test_device_release(struct device *dev)
{
}

static int reset_test_attach_dev(struct iommu_domain *domain,
				 struct device *dev, struct iommu_domain *old)
{
	struct reset_test_real_group *rg =
		reset_test_current_real_group(kunit_get_current_test());

	rg->attach_calls++;
	rg->last_attach_old = old;
	rg->last_attach_domain = domain;
	return 0;
}

static void reset_test_real_group_done(struct pci_dev *pdev)
{
	struct reset_test_real_group *rg =
		reset_test_current_real_group(kunit_get_current_test());
	unsigned int idx = rg->nr_callbacks;

	if (idx >= ARRAY_SIZE(rg->callback_rc)) {
		rg->nr_callbacks++;
		return;
	}
	rg->callback_rc[idx] = iommu_replace_group_handle(
		rg->group, &rg->replacement[idx], &rg->handles[idx]);
	rg->nr_callbacks++;
}

static void reset_test_real_group_restore(struct pci_dev *pdev)
{
}

static void reset_test_real_group_restore_early(struct pci_dev *pdev,
						bool iommu_reset)
{
	KUNIT_EXPECT_TRUE(kunit_get_current_test(), iommu_reset);
}

static void reset_test_real_group_restore_late(struct pci_dev *pdev,
					       bool iommu_reset)
{
	KUNIT_EXPECT_TRUE(kunit_get_current_test(), iommu_reset);
}

static void reset_test_real_group_save(struct pci_dev *pdev)
{
	device_lock_assert(&pdev->dev);
}

static void reset_test_real_group_save_config(struct pci_dev *pdev,
					      bool bus_locked)
{
	if (bus_locked)
		lockdep_assert_held(&pci_bus_sem);
	reset_test_real_group_save(pdev);
}

static int reset_test_real_group_bus_reset(struct pci_dev *pdev)
{
	struct reset_test_real_group *rg =
		reset_test_current_real_group(kunit_get_current_test());

	rg->physical_resets++;
	return 0;
}

static void reset_test_real_group_exit(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	struct reset_test_real_group *rg = fx->real_group;
	struct iommu_domain *domain;
	int i;

	if (rg->group && rg->dev[0].dev.iommu_group) {
		domain = iommu_get_domain_for_dev(&rg->dev[0].dev);
		if (domain)
			iommu_detach_group_handle(domain, rg->group);
	}
	for (i = 0; i < ARRAY_SIZE(rg->dev); i++) {
		if (rg->pci_bus_ref[i]) {
			rg->dev[i].dev.bus = &reset_test_bus_type;
			subsys_put(rg->pci_bus_ref[i]);
			rg->pci_bus_ref[i] = NULL;
		}
		/* The fixture owns dev_iommu and must not enter core deinit. */
		pci_reset_test_clear_dev_iommu(&rg->dev[i].dev);
		if (rg->dev[i].dev.iommu_group)
			iommu_group_remove_device(&rg->dev[i].dev);
		if (rg->registered[i])
			device_del(&rg->dev[i].dev);
		if (rg->initialized[i])
			reset_test_put_device(test, &rg->dev[i].dev);
	}
	if (rg->group) {
		pci_reset_test_group_cleanup(rg->group);
		iommu_group_put(rg->group);
	}
	if (rg->upstream_initialized)
		reset_test_put_device(test, &rg->upstream.dev);
	if (rg->bus_initialized)
		reset_test_put_device(test, &rg->bus.dev);

	for (i = 0; i < ARRAY_SIZE(rg->dev); i++)
		if (rg->initialized[i])
			reset_test_device_release_wait(&rg->dev[i].dev);
	if (rg->upstream_initialized)
		reset_test_device_release_wait(&rg->upstream.dev);
	if (rg->bus_initialized)
		reset_test_device_release_wait(&rg->bus.dev);
	if (rg->bus_type_registered)
		bus_unregister(&reset_test_bus_type);
	fx->real_group = NULL;
}

static int reset_test_real_group_init(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	struct reset_test_real_group *rg;
	int i, ret;

	rg = kunit_kzalloc(test, sizeof(*rg), GFP_KERNEL);
	if (!rg)
		return -ENOMEM;
	fx->real_group = rg;
	rg->group = iommu_group_alloc();
	if (IS_ERR(rg->group)) {
		ret = PTR_ERR(rg->group);
		rg->group = NULL;
		return ret;
	}
	ret = bus_register(&reset_test_bus_type);
	if (ret)
		goto err;
	rg->bus_type_registered = true;
	device_initialize(&rg->bus.dev);
	rg->bus.dev.release = reset_test_device_release;
	rg->bus_initialized = true;
	device_initialize(&rg->upstream.dev);
	rg->upstream.dev.release = reset_test_device_release;
	rg->upstream_initialized = true;
	rg->iommu_dev.ops = &rg->iommu_ops;
	rg->iommu_ops.default_domain = &rg->default_domain;
	rg->iommu_ops.blocked_domain = &rg->blocking;
	rg->domain_ops.attach_dev = reset_test_attach_dev;
	rg->default_domain.type = IOMMU_DOMAIN_IDENTITY;
	rg->default_domain.ops = &rg->domain_ops;
	rg->blocking.ops = &rg->domain_ops;
	for (i = 0; i < ARRAY_SIZE(rg->replacement); i++)
		rg->replacement[i].ops = &rg->domain_ops;
	rg->err_handler.reset_done = reset_test_real_group_done;
	rg->driver.err_handler = &rg->err_handler;
	INIT_LIST_HEAD(&rg->bus.devices);
	INIT_LIST_HEAD(&rg->bus.children);
	rg->upstream.subordinate = &rg->bus;
	rg->bus.self = &rg->upstream;
	rg->bus.number = 1;

	for (i = 0; i < ARRAY_SIZE(rg->dev); i++) {
		struct pci_dev *pdev = &rg->dev[i];

		pdev->devfn = i;
		pdev->ats_cap = 1;
		pdev->driver = &rg->driver;
		rg->dev_iommu[i].iommu_dev = &rg->iommu_dev;
		mutex_init(&rg->dev_iommu[i].lock);
		pdev->dev.iommu = &rg->dev_iommu[i];
		device_initialize(&pdev->dev);
		rg->initialized[i] = true;
		pdev->dev.release = reset_test_device_release;
		ret = dev_set_name(&pdev->dev, "reset-iommu-%d", i);
		if (ret)
			goto err;
		pdev->dev.bus = &reset_test_bus_type;
		pdev->bus = &rg->bus;
		/* Keep fake devices off the global PCI device list and PCI sysfs. */
		ret = device_add(&pdev->dev);
		if (ret)
			goto err;
		rg->registered[i] = true;
		ret = iommu_group_add_device(rg->group, &pdev->dev);
		if (ret)
			goto err;
		rg->pci_bus_ref[i] = bus_to_subsys(&pci_bus_type);
		if (!rg->pci_bus_ref[i]) {
			ret = -ENODEV;
			goto err;
		}
		pdev->dev.bus = &pci_bus_type;
		list_add_tail(&pdev->bus_list, &rg->bus.devices);
	}
	ret = pci_reset_test_setup_default_domain(rg->group);
	if (ret)
		goto err;
	return 0;
err:
	reset_test_real_group_exit(test);
	return ret;
}

static void reset_test_real_shared_group(struct kunit *test)
{
	static const int expected_rc[] = { -EBUSY, 0, 0, 0, 0 };
	struct reset_test_real_group *rg;
	struct pci_dev *last;
	bool do_iommu = true;
	int i, ret;

	ret = reset_test_real_group_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rg = reset_test_current_real_group(test);
	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]), 0);
	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[1]), 0);

	pci_dev_reset_iommu_done(&rg->dev[0]);
	pci_dev_reset_done(&rg->dev[0]);
	pci_dev_reset_iommu_done(&rg->dev[1]);
	pci_dev_reset_done(&rg->dev[1]);
	pci_dev_reset_done(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rg->nr_callbacks, 3);

	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]), 0);
	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[1]), 0);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_real_group_restore);
	kunit_activate_static_stub(test, pci_restore_state_early,
				   reset_test_real_group_restore_early);
	kunit_activate_static_stub(test, pci_restore_state_late,
				   reset_test_real_group_restore_late);
	device_lock(&rg->dev[0].dev);
	device_lock(&rg->dev[1].dev);
	down_read(&pci_bus_sem);
	last = &rg->dev[1];
	pci_bus_restore_locked(&rg->bus, last, &do_iommu);
	pci_bus_restore_done_locked(&rg->bus);
	kunit_deactivate_static_stub(test, pci_restore_state);
	kunit_deactivate_static_stub(test, pci_restore_state_early);
	kunit_deactivate_static_stub(test, pci_restore_state_late);
	up_read(&pci_bus_sem);
	device_unlock(&rg->dev[1].dev);
	device_unlock(&rg->dev[0].dev);

	KUNIT_EXPECT_EQ(test, rg->nr_callbacks, ARRAY_SIZE(expected_rc));
	for (i = 0; i < ARRAY_SIZE(expected_rc); i++)
		KUNIT_EXPECT_EQ(test, rg->callback_rc[i], expected_rc[i]);
	reset_test_real_group_exit(test);
}

static void reset_test_real_dma_alias_rejected(struct kunit *test)
{
	struct reset_test_real_group *rg;
	int rc;

	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	kunit_activate_static_stub(test, pci_dev_save_and_disable,
				   reset_test_real_group_save);
	kunit_activate_static_stub(test, pci_dev_save_and_disable_config,
				   reset_test_real_group_save_config);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_real_group_restore);
	kunit_activate_static_stub(test, pci_restore_state_early,
				   reset_test_real_group_restore_early);
	kunit_activate_static_stub(test, pci_restore_state_late,
				   reset_test_real_group_restore_late);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset,
				   reset_test_real_group_bus_reset);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset_locked,
				   reset_test_real_group_bus_reset);
	rc = pci_try_reset_bus(&rg->bus);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, rg->physical_resets, 1);
	rg->physical_resets = 0;

	rg->dev[0].dma_alias_mask = kunit_kzalloc(
		test, BITS_TO_LONGS(MAX_NR_DEVFNS) * sizeof(unsigned long),
		GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rg->dev[0].dma_alias_mask);
	set_bit(1, rg->dev[0].dma_alias_mask);
	rg->dev[0].ats_cap = 0;
	KUNIT_EXPECT_FALSE(test,
		pci_dev_reset_iommu_alias_unsupported(&rg->dev[0]));
	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]), 0);
	pci_dev_reset_iommu_done(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 0);
	rg->dev[0].ats_cap = 1;
	rg->dev[1].ats_cap = 0;
	KUNIT_EXPECT_TRUE(test,
		pci_dev_reset_iommu_alias_unsupported(&rg->dev[0]));
	rg->dev[1].ats_cap = 1;
	KUNIT_EXPECT_TRUE(test,
		pci_dev_reset_iommu_alias_unsupported(&rg->dev[0]));
	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 0);

	rc = pci_try_reset_bus(&rg->bus);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rg->physical_resets, 0);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable_config);
	kunit_deactivate_static_stub(test, pci_restore_state);
	kunit_deactivate_static_stub(test, pci_restore_state_early);
	kunit_deactivate_static_stub(test, pci_restore_state_late);
	kunit_deactivate_static_stub(test, pci_bridge_secondary_bus_reset);
	kunit_deactivate_static_stub(test,
				     pci_bridge_secondary_bus_reset_locked);
	reset_test_real_group_exit(test);
}

static void reset_test_real_dma_alias_hotplug(struct kunit *test)
{
	struct reset_test_real_group *rg;
	struct dev_iommu *probe_iommu;
	int rc;

	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	rg->dev[0].dma_alias_mask = kunit_kzalloc(
		test, BITS_TO_LONGS(MAX_NR_DEVFNS) * sizeof(unsigned long),
		GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rg->dev[0].dma_alias_mask);
	set_bit(1, rg->dev[0].dma_alias_mask);

	pci_reset_test_clear_dev_iommu(&rg->dev[1].dev);
	iommu_group_remove_device(&rg->dev[1].dev);
	rg->dev[1].ats_cap = 0;
	rc = pci_dev_reset_iommu_prepare(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	if (rc) {
		reset_test_real_group_exit(test);
		return;
	}

	probe_iommu = kzalloc_obj(*probe_iommu, GFP_KERNEL);
	if (!probe_iommu) {
		pci_dev_reset_iommu_done(&rg->dev[0]);
		reset_test_real_group_exit(test);
		KUNIT_FAIL(test, "failed to allocate hotplug dev_iommu\n");
		return;
	}
	probe_iommu->iommu_dev = &rg->iommu_dev;
	mutex_init(&probe_iommu->lock);
	rg->dev[1].dev.iommu = probe_iommu;
	rc = iommu_group_add_device(rg->group, &rg->dev[1].dev);
	KUNIT_EXPECT_EQ(test, rc, 0);
	if (rc) {
		rg->dev[1].dev.iommu = NULL;
		kfree(probe_iommu);
		pci_dev_reset_iommu_done(&rg->dev[0]);
		reset_test_real_group_exit(test);
		return;
	}

	rg->attach_calls = 0;
	rc = pci_reset_test_attach_group_device(&rg->dev[1].dev);
	KUNIT_EXPECT_EQ(test, rc, -EBUSY);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 0);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);
	rg->iommu_ops.release_domain = &rg->default_domain;
	rg->iommu_dev.dev = &rg->dev[1].dev;
	mutex_lock(&iommu_probe_device_lock);
	pci_reset_test_probe_error_deinit(&rg->dev[1].dev, false);
	mutex_unlock(&iommu_probe_device_lock);
	KUNIT_EXPECT_NULL(test, rg->dev[1].dev.iommu);
	KUNIT_EXPECT_NULL(test, rg->dev[1].dev.iommu_group);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 0);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);
	pci_dev_reset_iommu_done(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 1);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 0);
	reset_test_real_group_exit(test);
}

static void reset_test_real_release_during_reset(struct kunit *test)
{
	struct reset_test_real_group *rg;
	int rc;

	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	KUNIT_ASSERT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]), 0);
	KUNIT_ASSERT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]), 0);
	KUNIT_ASSERT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[1]), 0);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 2);

	pci_reset_test_clear_dev_iommu(&rg->dev[0].dev);
	iommu_group_remove_device(&rg->dev[0].dev);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);
	KUNIT_EXPECT_EQ(test, pci_dev_reset_iommu_prepare(&rg->dev[0]),
			-EAGAIN);

	rg->dev_iommu[0].iommu_dev = &rg->iommu_dev;
	rg->dev[0].dev.iommu = &rg->dev_iommu[0];
	rc = iommu_group_add_device(rg->group, &rg->dev[0].dev);
	KUNIT_EXPECT_EQ(test, rc, 0);
	if (rc) {
		pci_dev_reset_iommu_done(&rg->dev[1]);
		reset_test_real_group_exit(test);
		return;
	}
	rg->attach_calls = 0;
	pci_dev_reset_iommu_done(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 0);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);
	rc = pci_dev_reset_iommu_prepare(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EAGAIN);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);
	pci_dev_reset_iommu_done(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 0);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);

	rc = pci_dev_reset_iommu_prepare(&rg->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	if (!rc) {
		KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 2);
		pci_dev_reset_iommu_done(&rg->dev[0]);
		KUNIT_EXPECT_EQ(test, rg->attach_calls, 2);
		KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 1);
	}

	rc = iommu_replace_group_handle(rg->group, &rg->replacement[0],
					&rg->handles[0]);
	KUNIT_EXPECT_EQ(test, rc, -EBUSY);
	pci_dev_reset_iommu_done(&rg->dev[1]);
	KUNIT_EXPECT_EQ(test, pci_reset_test_recovery_count(rg->group), 0);

	rc = iommu_replace_group_handle(rg->group, &rg->replacement[0],
					&rg->handles[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	if (!rc)
		iommu_detach_group_handle(&rg->replacement[0], rg->group);
	reset_test_real_group_exit(test);
}

static void reset_test_real_release_old_domain(struct kunit *test)
{
	struct reset_test_real_group *rg;
	struct dev_iommu *dev_iommu;
	int rc;

	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	rg->iommu_dev.dev = &rg->dev[1].dev;
	rg->iommu_ops.release_domain = &rg->replacement[1];
	dev_iommu = kzalloc_obj(*dev_iommu, GFP_KERNEL);
	if (!dev_iommu) {
		reset_test_real_group_exit(test);
		KUNIT_FAIL(test, "failed to allocate reset dev_iommu\n");
		return;
	}
	dev_iommu->iommu_dev = &rg->iommu_dev;
	mutex_init(&dev_iommu->lock);
	rg->dev[0].dev.iommu = dev_iommu;
	rc = pci_dev_reset_iommu_prepare(&rg->dev[0]);
	if (rc) {
		rg->dev[0].dev.iommu = &rg->dev_iommu[0];
		kfree(dev_iommu);
		reset_test_real_group_exit(test);
		KUNIT_FAIL(test, "failed to prepare reset release\n");
		return;
	}

	rg->attach_calls = 0;
	rg->last_attach_old = NULL;
	iommu_group_remove_device(&rg->dev[0].dev);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 1);
	KUNIT_EXPECT_PTR_EQ(test, rg->last_attach_old, &rg->blocking);
	KUNIT_EXPECT_PTR_EQ(test, rg->last_attach_domain, &rg->replacement[1]);

	dev_iommu = kzalloc_obj(*dev_iommu, GFP_KERNEL);
	if (!dev_iommu) {
		reset_test_real_group_exit(test);
		KUNIT_FAIL(test, "failed to allocate normal dev_iommu\n");
		return;
	}
	dev_iommu->iommu_dev = &rg->iommu_dev;
	mutex_init(&dev_iommu->lock);
	rg->dev[1].dev.iommu = dev_iommu;
	rg->attach_calls = 0;
	rg->last_attach_old = NULL;
	iommu_group_remove_device(&rg->dev[1].dev);
	KUNIT_EXPECT_EQ(test, rg->attach_calls, 1);
	KUNIT_EXPECT_PTR_EQ(test, rg->last_attach_old, &rg->default_domain);
	KUNIT_EXPECT_PTR_EQ(test, rg->last_attach_domain, &rg->replacement[1]);
	reset_test_real_group_exit(test);
}

struct reset_test_nogroup_release_ctx {
	struct device *dev;
	struct completion started;
	struct completion done;
};

static int reset_test_nogroup_release_worker(void *data)
{
	struct reset_test_nogroup_release_ctx *ctx = data;

	complete(&ctx->started);
	pci_reset_test_release_device(ctx->dev);
	complete(&ctx->done);
	return 0;
}

static void reset_test_nogroup_release_exclusion(struct kunit *test)
{
	struct reset_test_nogroup_release_ctx ctx = {};
	struct dev_iommu *dev_iommu;
	struct task_struct *worker;
	int i;

	ctx.dev = kzalloc_obj(*ctx.dev, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx.dev);
	dev_iommu = kzalloc_obj(*dev_iommu, GFP_KERNEL);
	if (!dev_iommu) {
		kfree(ctx.dev);
		KUNIT_FAIL(test, "failed to allocate no-group dev_iommu\n");
		return;
	}
	ctx.dev->iommu = dev_iommu;
	init_completion(&ctx.started);
	init_completion(&ctx.done);
	mutex_lock(&iommu_probe_device_lock);
	worker = kthread_create(reset_test_nogroup_release_worker, &ctx,
				"iommu-nogroup-release-test");
	if (IS_ERR(worker)) {
		mutex_unlock(&iommu_probe_device_lock);
		dev_iommu_free(ctx.dev);
		kfree(ctx.dev);
		KUNIT_FAIL(test, "failed to create no-group release worker\n");
		return;
	}
	get_task_struct(worker);
	wake_up_process(worker);
	wait_for_completion(&ctx.started);
	for (i = 0; i < 100 && !completion_done(&ctx.done); i++)
		fsleep(1000);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx.done));
	KUNIT_EXPECT_PTR_EQ(test, ctx.dev->iommu, dev_iommu);
	mutex_unlock(&iommu_probe_device_lock);
	wait_for_completion(&ctx.done);
	kthread_stop_put(worker);
	KUNIT_EXPECT_NULL(test, ctx.dev->iommu);
	kfree(ctx.dev);
}

static unsigned int reset_test_pci_bus_kref(void)
{
	struct subsys_private *sp;
	unsigned int refs;

	sp = bus_to_subsys(&pci_bus_type);
	if (!sp)
		return 0;
	refs = kref_read(&sp->subsys.kobj.kref);
	subsys_put(sp);
	return refs;
}

static void reset_test_real_group_bus_refcount(struct kunit *test)
{
	struct reset_test_real_group *rg;
	unsigned int before, during, after;

	before = reset_test_pci_bus_kref();
	KUNIT_ASSERT_GT(test, before, 0);
	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	during = reset_test_pci_bus_kref();
	KUNIT_EXPECT_EQ(test, during, before + ARRAY_SIZE(rg->dev));
	reset_test_real_group_exit(test);
	after = reset_test_pci_bus_kref();
	KUNIT_EXPECT_EQ(test, after, before);
}

static void reset_test_multislot_required_fallback(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	struct reset_test_real_group *rg;
	struct pci_slot *slots;
	struct hotplug_slot *hotplug;
	int i, rc;

	slots = kunit_kcalloc(test, 2, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, slots);
	hotplug = kunit_kcalloc(test, 2, sizeof(*hotplug), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hotplug);
	reset_test_activate_stubs(test);
	rc = pci_try_reset_bridge(&fx->upstream);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 1);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_deactivate_stubs(test);

	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	INIT_LIST_HEAD(&rg->bus.slots);
	for (i = 0; i < 2; i++) {
		kobject_init(&slots[i].kobj, &reset_test_slot_ktype);
		mutex_init(&slots[i].reset_lock);
		slots[i].bus = &rg->bus;
		hotplug[i].ops = &fx->hotplug_ops;
		slots[i].hotplug = &hotplug[i];
		hotplug[i].pci_slot = &slots[i];
		list_add_tail(&slots[i].list, &rg->bus.slots);
	}
	kunit_activate_static_stub(test, pci_dev_save_and_disable,
				   reset_test_real_group_save);
	kunit_activate_static_stub(test, pci_dev_save_and_disable_config,
				   reset_test_real_group_save_config);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_real_group_restore);
	kunit_activate_static_stub(test, pci_restore_state_early,
				   reset_test_real_group_restore_early);
	kunit_activate_static_stub(test, pci_restore_state_late,
				   reset_test_real_group_restore_late);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset,
				   reset_test_real_group_bus_reset);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset_locked,
				   reset_test_real_group_bus_reset);
	rc = pci_try_reset_bridge(&rg->upstream);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 3);
	KUNIT_EXPECT_EQ(test, rg->physical_resets, 0);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable_config);
	kunit_deactivate_static_stub(test, pci_restore_state);
	kunit_deactivate_static_stub(test, pci_restore_state_early);
	kunit_deactivate_static_stub(test, pci_restore_state_late);
	kunit_deactivate_static_stub(test, pci_bridge_secondary_bus_reset);
	kunit_deactivate_static_stub(test,
				     pci_bridge_secondary_bus_reset_locked);
	fx->probe_rc = -EIO;
	rc = pci_try_reset_bridge(&rg->upstream);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 3);
	KUNIT_EXPECT_EQ(test, rg->physical_resets, 0);
	fx->probe_rc = 0;
	for (i = 0; i < 2; i++)
		reset_test_kobject_put(test, &slots[i].kobj);
	for (i = 0; i < 2; i++)
		reset_test_kobject_release_wait(&slots[i].kobj);
	reset_test_real_group_exit(test);
}
