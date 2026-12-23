// SPDX-License-Identifier: GPL-2.0
#include "../iommu/iommu-priv.h"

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
	bool bus_initialized;
	bool upstream_initialized;
	unsigned int nr_callbacks;
	unsigned int physical_resets;
	int callback_rc[5];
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

static void reset_test_real_group_save(struct pci_dev *pdev)
{
	device_lock_assert(&pdev->dev);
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
		/* The fixture owns dev_iommu and must not enter core deinit. */
		rg->dev_iommu[i].iommu_dev = NULL;
		rg->dev[i].dev.iommu = NULL;
		if (rg->dev[i].dev.iommu_group)
			iommu_group_remove_device(&rg->dev[i].dev);
		if (rg->registered[i])
			device_del(&rg->dev[i].dev);
		if (rg->initialized[i])
			put_device(&rg->dev[i].dev);
	}
	if (rg->group) {
		pci_reset_test_group_cleanup(rg->group);
		iommu_group_put(rg->group);
	}
	if (rg->upstream_initialized)
		put_device(&rg->upstream.dev);
	if (rg->bus_initialized)
		put_device(&rg->bus.dev);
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
		ret = device_add(&pdev->dev);
		if (ret)
			goto err;
		rg->registered[i] = true;
		pdev->dev.bus = &pci_bus_type;
		pdev->bus = &rg->bus;
		ret = iommu_group_add_device(rg->group, &pdev->dev);
		if (ret)
			goto err;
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
	device_lock(&rg->dev[0].dev);
	device_lock(&rg->dev[1].dev);
	down_read(&pci_bus_sem);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_real_group_restore);
	last = &rg->dev[1];
	pci_bus_restore_locked(&rg->bus, last, &do_iommu);
	pci_bus_restore_done_locked(&rg->bus);
	kunit_deactivate_static_stub(test, pci_restore_state);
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
				   reset_test_real_group_save);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_real_group_restore);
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
	rg->dev[0].ats_cap = 1;
	rg->dev[1].ats_cap = 0;
	KUNIT_EXPECT_FALSE(test,
		pci_dev_reset_iommu_alias_unsupported(&rg->dev[0]));
	rg->dev[1].ats_cap = 1;
	KUNIT_EXPECT_TRUE(test,
		pci_dev_reset_iommu_alias_unsupported(&rg->dev[0]));

	rc = pci_try_reset_bus(&rg->bus);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rg->physical_resets, 0);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable_config);
	kunit_deactivate_static_stub(test, pci_restore_state);
	kunit_deactivate_static_stub(test, pci_bridge_secondary_bus_reset);
	kunit_deactivate_static_stub(test,
				     pci_bridge_secondary_bus_reset_locked);
	reset_test_real_group_exit(test);
}

static void reset_test_multislot_required_fallback(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	struct reset_test_real_group *rg;
	struct pci_slot slots[2] = {};
	int i, rc;

	reset_test_activate_stubs(test);
	fx->slot[1].hotplug = &fx->hotplug;
	rc = pci_try_reset_bridge(&fx->upstream);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 0);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_deactivate_stubs(test);

	KUNIT_ASSERT_EQ(test, reset_test_real_group_init(test), 0);
	rg = reset_test_current_real_group(test);
	INIT_LIST_HEAD(&rg->bus.slots);
	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		kobject_init(&slots[i].kobj, &reset_test_slot_ktype);
		slots[i].bus = &rg->bus;
		list_add_tail(&slots[i].list, &rg->bus.slots);
	}
	kunit_activate_static_stub(test, pci_dev_save_and_disable,
				   reset_test_real_group_save);
	kunit_activate_static_stub(test, pci_dev_save_and_disable_config,
				   reset_test_real_group_save);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_real_group_restore);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset,
				   reset_test_real_group_bus_reset);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset_locked,
				   reset_test_real_group_bus_reset);
	rc = pci_try_reset_bridge(&rg->upstream);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, rg->physical_resets, 1);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable_config);
	kunit_deactivate_static_stub(test, pci_restore_state);
	kunit_deactivate_static_stub(test, pci_bridge_secondary_bus_reset);
	kunit_deactivate_static_stub(test,
				     pci_bridge_secondary_bus_reset_locked);
	for (i = 0; i < ARRAY_SIZE(slots); i++)
		kobject_put(&slots[i].kobj);
	reset_test_real_group_exit(test);
}
