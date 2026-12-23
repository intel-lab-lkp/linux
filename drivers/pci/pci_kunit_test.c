// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>
#include <kunit/static_stub.h>
#include <linux/completion.h>
#include <linux/kthread.h>

#define RESET_EVENT(op, id) (((op) << 8) | (id))

struct reset_test_real_group;

struct reset_test_fixture {
	struct pci_bus bus[2];
	struct pci_dev dev[6];
	struct pci_dev upstream;
	struct pci_slot slot[2];
	struct hotplug_slot hotplug;
	struct hotplug_slot_ops hotplug_ops;
	struct pci_driver driver;
	struct pci_error_handlers err_handler;
	struct dev_iommu dev_iommu;
	struct iommu_device iommu_dev;
	struct reset_test_real_group *real_group;
	u16 events[96];
	unsigned int nr_events;
	unsigned int physical_resets;
	unsigned int hotplug_probes;
	unsigned int recovery_remaining;
	unsigned int callback_failures;
	int physical_rc;
	int fail_id;
};

static void reset_test_fixture_device_release(struct device *dev)
{
}

static void reset_test_slot_release(struct kobject *kobj)
{
}

static const struct kobj_type reset_test_slot_ktype = {
	.release = reset_test_slot_release,
};

static int reset_test_write_lock_worker(void *data)
{
	struct completion *started = data;

	complete(started);
	down_write(&pci_bus_sem);
	up_write(&pci_bus_sem);
	return 0;
}

static void reset_test_record(char op, unsigned int id)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;

	if (fx->nr_events < ARRAY_SIZE(fx->events))
		fx->events[fx->nr_events++] = RESET_EVENT(op, id);
}

static void reset_test_require_iommu(struct reset_test_fixture *fx,
				     struct pci_dev *pdev)
{
	fx->dev_iommu.iommu_dev = &fx->iommu_dev;
	pdev->dev.iommu = &fx->dev_iommu;
	pdev->ats_cap = 1;
	if (pdev->is_virtfn && pdev->physfn)
		pdev->physfn->ats_cap = 1;
}

static void reset_test_clear_iommu(struct reset_test_fixture *fx,
				   struct pci_dev *pdev)
{
	pdev->ats_cap = 0;
	pdev->dev.iommu = NULL;
	if (pdev->is_virtfn && pdev->physfn)
		pdev->physfn->ats_cap = 0;
	fx->dev_iommu.iommu_dev = NULL;
}

static int reset_test_prepare(struct pci_dev *pdev)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;
	unsigned int id = pdev->devfn;

	reset_test_record('P', id);
	return id == fx->fail_id ? -EIO : 0;
}

static void reset_test_done(struct pci_dev *pdev)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;

	if (fx->recovery_remaining)
		fx->recovery_remaining--;
	reset_test_record('I', pdev->devfn);
}

static void reset_test_save(struct pci_dev *pdev)
{
	device_lock_assert(&pdev->dev);
	reset_test_record('S', pdev->devfn);
}

static void reset_test_restore(struct pci_dev *pdev)
{
	reset_test_record('R', pdev->devfn);
}

static int reset_test_hotplug_reset(struct hotplug_slot *slot, bool probe,
				    bool bus_locked)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;

	if (probe) {
		fx->hotplug_probes++;
		return 0;
	}
	fx->physical_resets++;
	reset_test_record('H', 0);
	return fx->physical_rc;
}

static int reset_test_physical_bus_reset(struct pci_dev *pdev)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;

	fx->physical_resets++;
	reset_test_record('B', pdev->devfn);
	return fx->physical_rc;
}

static void reset_test_driver_prepare(struct pci_dev *pdev)
{
}

static void reset_test_driver_done(struct pci_dev *pdev)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;

	if (fx->recovery_remaining)
		fx->callback_failures++;
	reset_test_record('C', pdev->devfn);
}

static int reset_test_bridge_wait(struct pci_dev *dev, char *reset_type)
{
	return 0;
}

static void reset_test_exit(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	int i;

	for (i = 0; i < ARRAY_SIZE(fx->dev); i++)
		put_device(&fx->dev[i].dev);
	put_device(&fx->upstream.dev);
	kobject_put(&fx->slot[1].kobj);
	kobject_put(&fx->slot[0].kobj);
	put_device(&fx->bus[1].dev);
	put_device(&fx->bus[0].dev);
}

static int reset_test_init(struct kunit *test)
{
	struct reset_test_fixture *fx;
	int i;

	fx = kunit_kzalloc(test, sizeof(*fx), GFP_KERNEL);
	if (!fx)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(fx->bus); i++) {
		device_initialize(&fx->bus[i].dev);
		fx->bus[i].dev.release = reset_test_fixture_device_release;
	}
	INIT_LIST_HEAD(&fx->bus[0].devices);
	INIT_LIST_HEAD(&fx->bus[1].devices);
	INIT_LIST_HEAD(&fx->bus[0].children);
	INIT_LIST_HEAD(&fx->bus[1].children);
	INIT_LIST_HEAD(&fx->bus[0].slots);
	kobject_init(&fx->slot[0].kobj, &reset_test_slot_ktype);
	kobject_init(&fx->slot[1].kobj, &reset_test_slot_ktype);
	list_add_tail(&fx->slot[0].list, &fx->bus[0].slots);
	list_add_tail(&fx->slot[1].list, &fx->bus[0].slots);
	fx->slot[0].bus = &fx->bus[0];
	fx->slot[0].hotplug = &fx->hotplug;
	fx->slot[1].bus = &fx->bus[0];
	for (i = 0; i < ARRAY_SIZE(fx->dev); i++) {
		struct pci_bus *bus = i < 4 ? &fx->bus[0] : &fx->bus[1];

		fx->dev[i].devfn = i;
		fx->dev[i].bus = bus;
		fx->dev[i].driver = &fx->driver;
		device_initialize(&fx->dev[i].dev);
		fx->dev[i].dev.release = reset_test_fixture_device_release;
		list_add_tail(&fx->dev[i].bus_list, &bus->devices);
	}
	device_initialize(&fx->upstream.dev);
	fx->upstream.dev.release = reset_test_fixture_device_release;
	fx->upstream.subordinate = &fx->bus[0];
	fx->bus[0].self = &fx->upstream;
	fx->hotplug_ops.reset_slot = reset_test_hotplug_reset;
	fx->hotplug.ops = &fx->hotplug_ops;
	mutex_init(&fx->hotplug.reset_lock);
	fx->dev[0].slot = &fx->slot[0];
	fx->dev[1].slot = &fx->slot[1];
	fx->dev[2].slot = &fx->slot[0];
	fx->dev[3].slot = &fx->slot[0];
	fx->dev[2].subordinate = &fx->bus[1];
	fx->bus[1].self = &fx->dev[2];
	fx->err_handler.reset_prepare = reset_test_driver_prepare;
	fx->err_handler.reset_done = reset_test_driver_done;
	fx->driver.err_handler = &fx->err_handler;
	fx->fail_id = -1;
	test->priv = fx;
	return 0;
}

static void reset_test_activate_stubs(struct kunit *test)
{
	kunit_activate_static_stub(test, pci_dev_save_and_disable,
				   reset_test_save);
	kunit_activate_static_stub(test, pci_dev_save_and_disable_config,
				   reset_test_save);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset,
				   reset_test_physical_bus_reset);
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset_locked,
				   reset_test_physical_bus_reset);
	kunit_activate_static_stub(test, pci_dev_reset_iommu_prepare,
				   reset_test_prepare);
	kunit_activate_static_stub(test, pci_dev_reset_iommu_done,
				   reset_test_done);
	kunit_activate_static_stub(test, pci_restore_state,
				   reset_test_restore);
	kunit_activate_static_stub(test, pci_bridge_wait_for_secondary_bus,
				   reset_test_bridge_wait);
}

static void reset_test_deactivate_stubs(struct kunit *test)
{
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable);
	kunit_deactivate_static_stub(test, pci_dev_save_and_disable_config);
	kunit_deactivate_static_stub(test, pci_bridge_secondary_bus_reset);
	kunit_deactivate_static_stub(test,
				     pci_bridge_secondary_bus_reset_locked);
	kunit_deactivate_static_stub(test, pci_dev_reset_iommu_prepare);
	kunit_deactivate_static_stub(test, pci_dev_reset_iommu_done);
	kunit_deactivate_static_stub(test, pci_restore_state);
	kunit_deactivate_static_stub(test, pci_bridge_wait_for_secondary_bus);
}

static void reset_test_expect_events(struct kunit *test, const u16 *expected,
				     unsigned int count)
{
	struct reset_test_fixture *fx = test->priv;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, fx->nr_events, count);
	for (i = 0; i < min(fx->nr_events, count); i++)
		KUNIT_EXPECT_EQ(test, fx->events[i], expected[i]);
}

static bool reset_test_supported(struct reset_test_fixture *fx,
				 struct pci_slot *slot)
{
	return pci_bus_reset_iommu_supported(&fx->bus[0], slot);
}

static int reset_test_call_prepare(struct reset_test_fixture *fx,
				   struct pci_slot *slot, struct pci_dev **last)
{
	return pci_bus_reset_iommu_prepare(&fx->bus[0], slot, last);
}

static void reset_test_call_restore(struct reset_test_fixture *fx,
				    struct pci_slot *slot, struct pci_dev *last)
{
	bool do_iommu = last;

	pci_slot_restore_locked(slot, last, &do_iommu);
	pci_slot_restore_done_locked(slot);
}

static void reset_test_call_restore_bus(struct reset_test_fixture *fx,
					struct pci_dev *last)
{
	bool do_iommu = last;

	pci_bus_restore_locked(&fx->bus[0], last, &do_iommu);
	pci_bus_restore_done_locked(&fx->bus[0]);
}

static void reset_test_supported_scope(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;

	down_read(&pci_bus_sem);
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	fx->dev[1].is_virtfn = 1;
	fx->dev[1].physfn = &fx->dev[0];
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	KUNIT_EXPECT_TRUE(test, pci_bus_reset_iommu_supported(&fx->bus[0], NULL));
	fx->dev[1].is_virtfn = 0;
	fx->dev[1].physfn = NULL;
	fx->dev[0].is_virtfn = 1;
	fx->dev[0].physfn = &fx->dev[1];
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	reset_test_require_iommu(fx, &fx->dev[0]);
	KUNIT_EXPECT_FALSE(test, reset_test_supported(fx, &fx->slot[0]));
	reset_test_clear_iommu(fx, &fx->dev[0]);
	fx->dev[0].is_virtfn = 0;
	fx->dev[0].physfn = NULL;
#if IS_ENABLED(CONFIG_PCI_IOV) && IS_ENABLED(CONFIG_PCI_ATS)
	fx->bus[1].self = NULL;
	fx->dev[2].subordinate = NULL;
	list_add_tail(&fx->bus[1].node, &fx->bus[0].children);
	fx->dev[4].is_virtfn = 1;
	fx->dev[4].physfn = &fx->dev[1];
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	KUNIT_EXPECT_TRUE(test, pci_bus_reset_iommu_supported(&fx->bus[0], NULL));
	fx->dev[4].physfn = &fx->dev[0];
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	reset_test_require_iommu(fx, &fx->dev[4]);
	KUNIT_EXPECT_FALSE(test, reset_test_supported(fx, &fx->slot[0]));
	reset_test_clear_iommu(fx, &fx->dev[4]);
	fx->dev[4].is_virtfn = 0;
	fx->dev[4].physfn = NULL;
	list_del_init(&fx->bus[1].node);
#endif
	fx->dev[2].subordinate = &fx->bus[1];
	fx->bus[1].self = &fx->dev[2];
	list_add_tail(&fx->bus[1].node, &fx->bus[0].children);
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	fx->dev[4].is_virtfn = 1;
	fx->dev[4].physfn = &fx->dev[0];
	reset_test_require_iommu(fx, &fx->dev[4]);
	KUNIT_EXPECT_FALSE(test, reset_test_supported(fx, &fx->slot[0]));
	KUNIT_EXPECT_FALSE(test, pci_bus_reset_iommu_supported(&fx->bus[0], NULL));
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[1]));
	reset_test_clear_iommu(fx, &fx->dev[4]);
	fx->dev[4].is_virtfn = 0;
	fx->dev[4].physfn = NULL;
	up_read(&pci_bus_sem);
}

static void reset_test_locked_bus_wait(struct kunit *test)
{
	struct pci_bus *bus;
	struct pci_dev *bridge;
	struct completion started;
	struct task_struct *worker;
	bool contended;
	int i, rc = 0;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	bridge = kunit_kzalloc(test, sizeof(*bridge), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	KUNIT_ASSERT_NOT_NULL(test, bridge);
	INIT_LIST_HEAD(&bus->devices);
	bridge->hdr_type = PCI_HEADER_TYPE_BRIDGE;
	bridge->subordinate = bus;
	init_completion(&started);

	down_read(&pci_bus_sem);
	worker = kthread_create(reset_test_write_lock_worker, &started,
				"pci-reset-writer-test");
	if (IS_ERR(worker)) {
		up_read(&pci_bus_sem);
		KUNIT_FAIL(test, "failed to create writer worker\n");
		return;
	}
	get_task_struct(worker);
	wake_up_process(worker);
	wait_for_completion(&started);
	for (i = 0; i < 1000 && !rwsem_is_contended(&pci_bus_sem); i++)
		fsleep(1000);
	contended = rwsem_is_contended(&pci_bus_sem);
	if (contended)
		rc = pci_bridge_wait_for_secondary_bus_locked(bridge, "lock test");
	up_read(&pci_bus_sem);
	kthread_stop_put(worker);

	KUNIT_EXPECT_TRUE(test, contended);
	if (contended)
		KUNIT_EXPECT_EQ(test, rc, 0);
}

static void reset_test_reentrant_lock(struct kunit *test)
{
	static const u16 expected[] = {
		RESET_EVENT('S', 0), RESET_EVENT('S', 2),
		RESET_EVENT('S', 4), RESET_EVENT('S', 5),
		RESET_EVENT('S', 3),
		RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		RESET_EVENT('P', 3), RESET_EVENT('H', 0),
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		RESET_EVENT('I', 5), RESET_EVENT('R', 5),
		RESET_EVENT('I', 3), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 2),
		RESET_EVENT('C', 4), RESET_EVENT('C', 5),
		RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	int rc;

	reset_test_activate_stubs(test);
	fx->recovery_remaining = 5;
	pci_lock_rescan_remove();
	KUNIT_EXPECT_TRUE(test, lockdep_is_held(&pci_rescan_remove_lock) == LOCK_STATE_HELD);
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 2);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	KUNIT_EXPECT_EQ(test, fx->recovery_remaining, 0);
	KUNIT_EXPECT_EQ(test, fx->callback_failures, 0);
	KUNIT_EXPECT_TRUE(test, lockdep_is_held(&pci_rescan_remove_lock) == LOCK_STATE_HELD);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	pci_unlock_rescan_remove();
	reset_test_deactivate_stubs(test);
}

static void reset_test_public_slot_prepare_failure(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	int rc;

	reset_test_activate_stubs(test);
	fx->fail_id = 0;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 2);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 0);
	KUNIT_EXPECT_EQ(test, fx->nr_events, 16);
	if (fx->nr_events)
		KUNIT_EXPECT_EQ(test, fx->events[fx->nr_events - 1],
				RESET_EVENT('C', 3));
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);

	fx->nr_events = 0;
	fx->physical_resets = 0;
	fx->hotplug_probes = 0;
	fx->fail_id = -1;
	fx->physical_rc = -EIO;
	fx->recovery_remaining = 5;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 2);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	KUNIT_EXPECT_EQ(test, fx->recovery_remaining, 0);
	KUNIT_EXPECT_EQ(test, fx->callback_failures, 0);
	KUNIT_EXPECT_EQ(test, fx->nr_events, 26);
	if (fx->nr_events)
		KUNIT_EXPECT_EQ(test, fx->events[fx->nr_events - 1],
				RESET_EVENT('C', 3));
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);
	reset_test_deactivate_stubs(test);
}

static void reset_test_public_bus_entry(struct kunit *test)
{
	static const u16 expected[] = {
		RESET_EVENT('S', 0), RESET_EVENT('S', 1),
		RESET_EVENT('S', 2), RESET_EVENT('S', 4),
		RESET_EVENT('S', 5), RESET_EVENT('S', 3),
		RESET_EVENT('P', 0), RESET_EVENT('P', 1),
		RESET_EVENT('P', 2), RESET_EVENT('P', 4),
		RESET_EVENT('P', 5), RESET_EVENT('P', 3),
		RESET_EVENT('B', 0),
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 1), RESET_EVENT('R', 1),
		RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		RESET_EVENT('I', 5), RESET_EVENT('R', 5),
		RESET_EVENT('I', 3), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 1),
		RESET_EVENT('C', 2), RESET_EVENT('C', 4),
		RESET_EVENT('C', 5), RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	int rc;

	reset_test_activate_stubs(test);
	fx->dev[0].slot = NULL;
	fx->recovery_remaining = 6;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	KUNIT_EXPECT_EQ(test, fx->recovery_remaining, 0);
	KUNIT_EXPECT_EQ(test, fx->callback_failures, 0);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);

	fx->nr_events = 0;
	fx->physical_resets = 0;
	fx->fail_id = 0;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 0);
	KUNIT_EXPECT_EQ(test, fx->nr_events, 19);
	if (fx->nr_events)
		KUNIT_EXPECT_EQ(test, fx->events[fx->nr_events - 1],
				RESET_EVENT('C', 3));
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);

	fx->nr_events = 0;
	fx->fail_id = -1;
	fx->physical_rc = -EIO;
	fx->recovery_remaining = 6;
	fx->callback_failures = 0;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	KUNIT_EXPECT_EQ(test, fx->recovery_remaining, 0);
	KUNIT_EXPECT_EQ(test, fx->callback_failures, 0);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);
	reset_test_deactivate_stubs(test);
}

#if IS_ENABLED(CONFIG_PCI_IOV)
static void reset_test_sriov_public_rejection(struct kunit *test)
{
	static const u16 success[] = {
		RESET_EVENT('S', 0), RESET_EVENT('S', 2),
		RESET_EVENT('S', 4), RESET_EVENT('S', 5),
		RESET_EVENT('S', 3),
		RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		RESET_EVENT('P', 3), RESET_EVENT('H', 0),
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		RESET_EVENT('I', 5), RESET_EVENT('R', 5),
		RESET_EVENT('I', 3), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 2),
		RESET_EVENT('C', 4), RESET_EVENT('C', 5),
		RESET_EVENT('C', 3),
	};
	static const u16 virtual_success[] = {
		RESET_EVENT('S', 0), RESET_EVENT('S', 2), RESET_EVENT('S', 3),
		RESET_EVENT('P', 0), RESET_EVENT('P', 2), RESET_EVENT('P', 3),
		RESET_EVENT('H', 0),
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		RESET_EVENT('I', 3), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 2), RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_sriov *sriov;
	int rc;

	sriov = kunit_kzalloc(test, sizeof(*sriov), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sriov);
	sriov->num_VFs = 1;
	fx->dev[0].is_physfn = 1;
	fx->dev[0].sriov = sriov;
	reset_test_activate_stubs(test);
	fx->fail_id = -1;
	fx->physical_rc = 0;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 2);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_expect_events(test, success, ARRAY_SIZE(success));

	fx->nr_events = 0;
	fx->physical_resets = 0;
	fx->hotplug_probes = 0;
	reset_test_require_iommu(fx, &fx->dev[0]);
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 1);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 0);
	KUNIT_EXPECT_EQ(test, fx->nr_events, 0);
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);

	reset_test_clear_iommu(fx, &fx->dev[0]);
	fx->dev[2].subordinate = NULL;
	fx->bus[1].self = NULL;
	list_add_tail(&fx->bus[1].node, &fx->bus[0].children);
	fx->dev[4].is_virtfn = 1;
	fx->dev[4].physfn = &fx->dev[0];
	fx->nr_events = 0;
	fx->physical_resets = 0;
	fx->hotplug_probes = 0;
	fx->fail_id = -1;
	fx->physical_rc = 0;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 2);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_expect_events(test, virtual_success, ARRAY_SIZE(virtual_success));

	fx->nr_events = 0;
	fx->physical_resets = 0;
	fx->hotplug_probes = 0;
	reset_test_require_iommu(fx, &fx->dev[4]);
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 1);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 0);
	KUNIT_EXPECT_EQ(test, fx->nr_events, 0);
	reset_test_clear_iommu(fx, &fx->dev[4]);
	list_del_init(&fx->bus[1].node);
	fx->dev[2].subordinate = &fx->bus[1];
	fx->bus[1].self = &fx->dev[2];
	fx->dev[4].is_virtfn = 0;
	fx->dev[4].physfn = NULL;
	KUNIT_EXPECT_FALSE(test, lockdep_is_held(&pci_bus_sem) == LOCK_STATE_HELD);
	reset_test_deactivate_stubs(test);
}
#endif

static void reset_test_placeholder_scope(struct kunit *test)
{
	static const u16 expected[] = {
		RESET_EVENT('S', 0), RESET_EVENT('S', 1),
		RESET_EVENT('S', 2), RESET_EVENT('S', 4),
		RESET_EVENT('S', 5), RESET_EVENT('S', 3),
		RESET_EVENT('P', 0), RESET_EVENT('P', 1),
		RESET_EVENT('P', 2), RESET_EVENT('P', 4),
		RESET_EVENT('P', 5), RESET_EVENT('P', 3),
		RESET_EVENT('H', 0),
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 1), RESET_EVENT('R', 1),
		RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		RESET_EVENT('I', 5), RESET_EVENT('R', 5),
		RESET_EVENT('I', 3), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 1),
		RESET_EVENT('C', 2), RESET_EVENT('C', 4),
		RESET_EVENT('C', 5), RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	int i, rc;

	reset_test_activate_stubs(test);
	fx->slot[0].number = PCI_SLOT_PLACEHOLDER;
	for (i = 0; i < ARRAY_SIZE(fx->dev); i++)
		fx->dev[i].slot = NULL;
	rc = pci_try_reset_slot(&fx->slot[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 1);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	reset_test_deactivate_stubs(test);
}

static void reset_test_probe_error_priority(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	int rc;

	reset_test_activate_stubs(test);
	reset_test_require_iommu(fx, &fx->dev[0]);
	fx->slot[0].hotplug = NULL;
	rc = pci_try_reset_slot(&fx->slot[0]);
	KUNIT_EXPECT_EQ(test, rc, -ENOTTY);
	fx->bus[0].self = NULL;
	rc = pci_try_reset_bus(&fx->bus[0]);
	KUNIT_EXPECT_EQ(test, rc, -ENOTTY);
	rc = pci_try_reset_bridge(&fx->upstream);
	KUNIT_EXPECT_EQ(test, rc, -ENOTTY);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 0);
	reset_test_deactivate_stubs(test);
}

static void reset_test_restore_order(struct kunit *test)
{
	static const u16 with_iommu[] = {
		RESET_EVENT('I', 0), RESET_EVENT('R', 0), RESET_EVENT('C', 0),
	};
	static const u16 without_iommu[] = {
		RESET_EVENT('R', 0), RESET_EVENT('C', 0),
	};
	struct reset_test_fixture *fx = test->priv;

	reset_test_activate_stubs(test);
	pci_dev_restore(&fx->dev[0], true);
	pci_dev_reset_done(&fx->dev[0]);
	reset_test_expect_events(test, with_iommu, ARRAY_SIZE(with_iommu));
	fx->nr_events = 0;
	pci_dev_restore(&fx->dev[0], false);
	pci_dev_reset_done(&fx->dev[0]);
	reset_test_expect_events(test, without_iommu, ARRAY_SIZE(without_iommu));
	reset_test_deactivate_stubs(test);
}

static void reset_test_prepare_forward(struct kunit *test)
{
	static const u16 expected[] = {
		RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		RESET_EVENT('P', 3),
	};
	static const u16 restored[] = {
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		RESET_EVENT('I', 5), RESET_EVENT('R', 5),
		RESET_EVENT('I', 3), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 2),
		RESET_EVENT('C', 4), RESET_EVENT('C', 5),
		RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_dev *last = NULL;
	int rc;

	reset_test_activate_stubs(test);
	down_read(&pci_bus_sem);
	rc = reset_test_call_prepare(fx, &fx->slot[0], &last);
	KUNIT_EXPECT_EQ(test, rc, 0);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	KUNIT_EXPECT_PTR_EQ(test, last, &fx->dev[3]);
	fx->nr_events = 0;
	reset_test_call_restore(fx, &fx->slot[0], last);
	reset_test_expect_events(test, restored, ARRAY_SIZE(restored));
	up_read(&pci_bus_sem);
	reset_test_deactivate_stubs(test);
}

static void reset_test_slot_prepare_failures(struct kunit *test)
{
	static const struct {
		int fail_id;
		u16 events[24];
		unsigned int count;
	} cases[] = {
		{ 0, { RESET_EVENT('P', 0),
		       RESET_EVENT('R', 0), RESET_EVENT('R', 2),
		       RESET_EVENT('R', 4), RESET_EVENT('R', 5),
		       RESET_EVENT('R', 3), RESET_EVENT('C', 0),
		       RESET_EVENT('C', 2), RESET_EVENT('C', 4),
		       RESET_EVENT('C', 5), RESET_EVENT('C', 3) }, 11 },
		{ 4, { RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		       RESET_EVENT('P', 4),
		       RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		       RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		       RESET_EVENT('R', 4), RESET_EVENT('R', 5),
		       RESET_EVENT('R', 3), RESET_EVENT('C', 0),
		       RESET_EVENT('C', 2), RESET_EVENT('C', 4),
		       RESET_EVENT('C', 5), RESET_EVENT('C', 3) }, 15 },
		{ 5, { RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		       RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		       RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		       RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		       RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		       RESET_EVENT('R', 5), RESET_EVENT('R', 3),
		       RESET_EVENT('C', 0), RESET_EVENT('C', 2),
		       RESET_EVENT('C', 4), RESET_EVENT('C', 5),
		       RESET_EVENT('C', 3) }, 17 },
		{ 3, { RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		       RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		       RESET_EVENT('P', 3),
		       RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		       RESET_EVENT('I', 2), RESET_EVENT('R', 2),
		       RESET_EVENT('I', 4), RESET_EVENT('R', 4),
		       RESET_EVENT('I', 5), RESET_EVENT('R', 5),
		       RESET_EVENT('R', 3), RESET_EVENT('C', 0),
		       RESET_EVENT('C', 2), RESET_EVENT('C', 4),
		       RESET_EVENT('C', 5), RESET_EVENT('C', 3) }, 19 },
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_dev *last;
	int i, rc;

	reset_test_activate_stubs(test);
	down_read(&pci_bus_sem);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		fx->nr_events = 0;
		fx->fail_id = cases[i].fail_id;
		last = NULL;
		rc = reset_test_call_prepare(fx, &fx->slot[0], &last);
		KUNIT_EXPECT_EQ(test, rc, -EIO);
		reset_test_call_restore(fx, &fx->slot[0], last);
		reset_test_expect_events(test, cases[i].events, cases[i].count);
	}
	up_read(&pci_bus_sem);
	reset_test_deactivate_stubs(test);
}

static void reset_test_bus_prepare_failure(struct kunit *test)
{
	static const u16 expected[] = {
		RESET_EVENT('P', 0), RESET_EVENT('P', 1),
		RESET_EVENT('P', 2),
		RESET_EVENT('I', 0), RESET_EVENT('R', 0),
		RESET_EVENT('I', 1), RESET_EVENT('R', 1),
		RESET_EVENT('R', 2), RESET_EVENT('R', 4),
		RESET_EVENT('R', 5), RESET_EVENT('R', 3),
		RESET_EVENT('C', 0), RESET_EVENT('C', 1),
		RESET_EVENT('C', 2), RESET_EVENT('C', 4),
		RESET_EVENT('C', 5), RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_dev *last = NULL;
	int rc;

	reset_test_activate_stubs(test);
	down_read(&pci_bus_sem);
	fx->fail_id = 2;
	rc = reset_test_call_prepare(fx, NULL, &last);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	reset_test_call_restore_bus(fx, last);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	up_read(&pci_bus_sem);
	reset_test_deactivate_stubs(test);
}

#include "pci_kunit_group_test.c"

static struct kunit_case reset_test_cases[] = {
	KUNIT_CASE(reset_test_supported_scope),
	KUNIT_CASE(reset_test_locked_bus_wait),
	KUNIT_CASE(reset_test_reentrant_lock),
	KUNIT_CASE(reset_test_public_slot_prepare_failure),
	KUNIT_CASE(reset_test_public_bus_entry),
#if IS_ENABLED(CONFIG_PCI_IOV)
	KUNIT_CASE(reset_test_sriov_public_rejection),
#endif
	KUNIT_CASE(reset_test_restore_order),
	KUNIT_CASE(reset_test_prepare_forward),
	KUNIT_CASE(reset_test_slot_prepare_failures),
	KUNIT_CASE(reset_test_bus_prepare_failure),
	KUNIT_CASE(reset_test_real_shared_group),
	KUNIT_CASE(reset_test_real_dma_alias_rejected),
	KUNIT_CASE(reset_test_placeholder_scope),
	KUNIT_CASE(reset_test_probe_error_priority),
	KUNIT_CASE(reset_test_multislot_required_fallback),
	{}
};

static struct kunit_suite reset_test_suite = {
	.name = "pci_reset_iommu_rework",
	.init = reset_test_init,
	.exit = reset_test_exit,
	.test_cases = reset_test_cases,
};

kunit_test_suite(reset_test_suite);
