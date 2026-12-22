// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>
#include <kunit/static_stub.h>

#define RESET_EVENT(op, id) (((op) << 8) | (id))

struct reset_test_fixture {
	struct pci_bus bus[2];
	struct pci_dev dev[6];
	struct pci_dev upstream;
	struct pci_slot slot[2];
	struct hotplug_slot hotplug;
	struct hotplug_slot_ops hotplug_ops;
	struct pci_driver driver;
	struct pci_error_handlers err_handler;
	u16 events[96];
	unsigned int nr_events;
	unsigned int physical_resets;
	unsigned int hotplug_probes;
	int physical_rc;
	int fail_id;
};

static void reset_test_record(char op, unsigned int id)
{
	struct reset_test_fixture *fx = kunit_get_current_test()->priv;

	if (fx->nr_events < ARRAY_SIZE(fx->events))
		fx->events[fx->nr_events++] = RESET_EVENT(op, id);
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

static int reset_test_hotplug_reset(struct hotplug_slot *slot, bool probe)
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

static void reset_test_driver_done(struct pci_dev *pdev)
{
	reset_test_record('C', pdev->devfn);
}

static int reset_test_bridge_wait(struct pci_dev *dev, char *reset_type)
{
	return 0;
}

static int reset_test_init(struct kunit *test)
{
	struct reset_test_fixture *fx;
	int i;

	fx = kunit_kzalloc(test, sizeof(*fx), GFP_KERNEL);
	if (!fx)
		return -ENOMEM;
	INIT_LIST_HEAD(&fx->bus[0].devices);
	INIT_LIST_HEAD(&fx->bus[1].devices);
	INIT_LIST_HEAD(&fx->bus[0].children);
	INIT_LIST_HEAD(&fx->bus[1].children);
	INIT_LIST_HEAD(&fx->bus[0].slots);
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
		mutex_init(&fx->dev[i].dev.mutex);
		lockdep_set_novalidate_class(&fx->dev[i].dev.mutex);
		list_add_tail(&fx->dev[i].bus_list, &bus->devices);
	}
	mutex_init(&fx->upstream.dev.mutex);
	lockdep_set_novalidate_class(&fx->upstream.dev.mutex);
	fx->upstream.subordinate = &fx->bus[0];
	fx->bus[0].self = &fx->upstream;
	fx->hotplug_ops.reset_slot = reset_test_hotplug_reset;
	fx->hotplug.ops = &fx->hotplug_ops;
	fx->dev[0].slot = &fx->slot[0];
	fx->dev[1].slot = &fx->slot[1];
	fx->dev[2].slot = &fx->slot[0];
	fx->dev[3].slot = &fx->slot[0];
	fx->dev[2].subordinate = &fx->bus[1];
	fx->bus[1].self = &fx->dev[2];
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
	kunit_activate_static_stub(test, pci_bridge_secondary_bus_reset,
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
	kunit_deactivate_static_stub(test, pci_bridge_secondary_bus_reset);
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
}

static void reset_test_call_restore_bus(struct reset_test_fixture *fx,
					struct pci_dev *last)
{
	bool do_iommu = last;

	pci_bus_restore_locked(&fx->bus[0], last, &do_iommu);
}

static void reset_test_supported_scope(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;

	pci_lock_rescan_remove();
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	fx->dev[1].is_virtfn = 1;
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	KUNIT_EXPECT_FALSE(test, pci_bus_reset_iommu_supported(&fx->bus[0], NULL));
	fx->dev[1].is_virtfn = 0;
	fx->dev[0].is_virtfn = 1;
	KUNIT_EXPECT_FALSE(test, reset_test_supported(fx, &fx->slot[0]));
	fx->dev[0].is_virtfn = 0;
#if IS_ENABLED(CONFIG_PCI_IOV) && IS_ENABLED(CONFIG_PCI_ATS)
	fx->bus[1].self = NULL;
	fx->dev[2].subordinate = NULL;
	list_add_tail(&fx->bus[1].node, &fx->bus[0].children);
	fx->dev[4].is_virtfn = 1;
	fx->dev[4].physfn = &fx->dev[1];
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	KUNIT_EXPECT_FALSE(test, pci_bridge_reset_iommu_supported(&fx->bus[0]));
	KUNIT_EXPECT_FALSE(test, pci_bus_reset_iommu_supported(&fx->bus[0], NULL));
	fx->dev[4].physfn = &fx->dev[0];
	KUNIT_EXPECT_FALSE(test, reset_test_supported(fx, &fx->slot[0]));
	fx->dev[4].is_virtfn = 0;
	fx->dev[4].physfn = NULL;
	list_del_init(&fx->bus[1].node);
#endif
	fx->dev[2].subordinate = &fx->bus[1];
	fx->bus[1].self = &fx->dev[2];
	list_add_tail(&fx->bus[1].node, &fx->bus[0].children);
	KUNIT_EXPECT_TRUE(test, reset_test_supported(fx, &fx->slot[0]));
	pci_unlock_rescan_remove();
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
		RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		RESET_EVENT('C', 0), RESET_EVENT('R', 2),
		RESET_EVENT('I', 2), RESET_EVENT('C', 2),
		RESET_EVENT('R', 4), RESET_EVENT('I', 4),
		RESET_EVENT('C', 4), RESET_EVENT('R', 5),
		RESET_EVENT('I', 5), RESET_EVENT('C', 5),
		RESET_EVENT('R', 3), RESET_EVENT('I', 3),
		RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	int rc;

	reset_test_activate_stubs(test);
	pci_lock_rescan_remove();
	KUNIT_EXPECT_TRUE(test, pci_rescan_remove_held_by_current());
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 2);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	KUNIT_EXPECT_TRUE(test, pci_rescan_remove_held_by_current());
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
	KUNIT_EXPECT_FALSE(test, pci_rescan_remove_held_by_current());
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
		RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		RESET_EVENT('C', 0), RESET_EVENT('R', 1),
		RESET_EVENT('I', 1), RESET_EVENT('C', 1),
		RESET_EVENT('R', 2), RESET_EVENT('I', 2),
		RESET_EVENT('C', 2), RESET_EVENT('R', 4),
		RESET_EVENT('I', 4), RESET_EVENT('C', 4),
		RESET_EVENT('R', 5), RESET_EVENT('I', 5),
		RESET_EVENT('C', 5), RESET_EVENT('R', 3),
		RESET_EVENT('I', 3), RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	int rc;

	reset_test_activate_stubs(test);
	fx->dev[0].slot = NULL;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, 0);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	KUNIT_EXPECT_FALSE(test, pci_rescan_remove_held_by_current());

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
	KUNIT_EXPECT_FALSE(test, pci_rescan_remove_held_by_current());

	fx->nr_events = 0;
	fx->fail_id = -1;
	fx->physical_rc = -EIO;
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 1);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	KUNIT_EXPECT_FALSE(test, pci_rescan_remove_held_by_current());
	reset_test_deactivate_stubs(test);
}

#if IS_ENABLED(CONFIG_PCI_IOV)
static void reset_test_sriov_public_rejection(struct kunit *test)
{
	struct reset_test_fixture *fx = test->priv;
	struct pci_sriov *sriov;
	int rc;

	sriov = kunit_kzalloc(test, sizeof(*sriov), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sriov);
	sriov->num_VFs = 1;
	fx->dev[0].is_physfn = 1;
	fx->dev[0].sriov = sriov;
	reset_test_activate_stubs(test);
	rc = pci_reset_bus(&fx->dev[0]);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, fx->hotplug_probes, 1);
	KUNIT_EXPECT_EQ(test, fx->physical_resets, 0);
	KUNIT_EXPECT_EQ(test, fx->nr_events, 0);
	KUNIT_EXPECT_FALSE(test, pci_rescan_remove_held_by_current());
	reset_test_deactivate_stubs(test);
}
#endif

static void reset_test_restore_order(struct kunit *test)
{
	static const u16 with_iommu[] = {
		RESET_EVENT('R', 0), RESET_EVENT('I', 0), RESET_EVENT('C', 0),
	};
	static const u16 without_iommu[] = {
		RESET_EVENT('R', 0), RESET_EVENT('C', 0),
	};
	struct reset_test_fixture *fx = test->priv;

	reset_test_activate_stubs(test);
	pci_dev_restore(&fx->dev[0], true);
	reset_test_expect_events(test, with_iommu, ARRAY_SIZE(with_iommu));
	fx->nr_events = 0;
	pci_dev_restore(&fx->dev[0], false);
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
		RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		RESET_EVENT('C', 0), RESET_EVENT('R', 2),
		RESET_EVENT('I', 2), RESET_EVENT('C', 2),
		RESET_EVENT('R', 4), RESET_EVENT('I', 4),
		RESET_EVENT('C', 4), RESET_EVENT('R', 5),
		RESET_EVENT('I', 5), RESET_EVENT('C', 5),
		RESET_EVENT('R', 3), RESET_EVENT('I', 3),
		RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_dev *last = NULL;
	int rc;

	reset_test_activate_stubs(test);
	pci_lock_rescan_remove();
	rc = reset_test_call_prepare(fx, &fx->slot[0], &last);
	KUNIT_EXPECT_EQ(test, rc, 0);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	KUNIT_EXPECT_PTR_EQ(test, last, &fx->dev[3]);
	fx->nr_events = 0;
	reset_test_call_restore(fx, &fx->slot[0], last);
	reset_test_expect_events(test, restored, ARRAY_SIZE(restored));
	pci_unlock_rescan_remove();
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
		       RESET_EVENT('R', 0), RESET_EVENT('C', 0),
		       RESET_EVENT('R', 2), RESET_EVENT('C', 2),
		       RESET_EVENT('R', 4), RESET_EVENT('C', 4),
		       RESET_EVENT('R', 5), RESET_EVENT('C', 5),
		       RESET_EVENT('R', 3), RESET_EVENT('C', 3) }, 11 },
		{ 4, { RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		       RESET_EVENT('P', 4),
		       RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		       RESET_EVENT('C', 0), RESET_EVENT('R', 2),
		       RESET_EVENT('I', 2), RESET_EVENT('C', 2),
		       RESET_EVENT('R', 4), RESET_EVENT('C', 4),
		       RESET_EVENT('R', 5), RESET_EVENT('C', 5),
		       RESET_EVENT('R', 3), RESET_EVENT('C', 3) }, 15 },
		{ 5, { RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		       RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		       RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		       RESET_EVENT('C', 0), RESET_EVENT('R', 2),
		       RESET_EVENT('I', 2), RESET_EVENT('C', 2),
		       RESET_EVENT('R', 4), RESET_EVENT('I', 4),
		       RESET_EVENT('C', 4), RESET_EVENT('R', 5),
		       RESET_EVENT('C', 5), RESET_EVENT('R', 3),
		       RESET_EVENT('C', 3) }, 17 },
		{ 3, { RESET_EVENT('P', 0), RESET_EVENT('P', 2),
		       RESET_EVENT('P', 4), RESET_EVENT('P', 5),
		       RESET_EVENT('P', 3),
		       RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		       RESET_EVENT('C', 0), RESET_EVENT('R', 2),
		       RESET_EVENT('I', 2), RESET_EVENT('C', 2),
		       RESET_EVENT('R', 4), RESET_EVENT('I', 4),
		       RESET_EVENT('C', 4), RESET_EVENT('R', 5),
		       RESET_EVENT('I', 5), RESET_EVENT('C', 5),
		       RESET_EVENT('R', 3), RESET_EVENT('C', 3) }, 19 },
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_dev *last;
	int i, rc;

	reset_test_activate_stubs(test);
	pci_lock_rescan_remove();
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		fx->nr_events = 0;
		fx->fail_id = cases[i].fail_id;
		last = NULL;
		rc = reset_test_call_prepare(fx, &fx->slot[0], &last);
		KUNIT_EXPECT_EQ(test, rc, -EIO);
		reset_test_call_restore(fx, &fx->slot[0], last);
		reset_test_expect_events(test, cases[i].events, cases[i].count);
	}
	pci_unlock_rescan_remove();
	reset_test_deactivate_stubs(test);
}

static void reset_test_bus_prepare_failure(struct kunit *test)
{
	static const u16 expected[] = {
		RESET_EVENT('P', 0), RESET_EVENT('P', 1),
		RESET_EVENT('P', 2),
		RESET_EVENT('R', 0), RESET_EVENT('I', 0),
		RESET_EVENT('C', 0), RESET_EVENT('R', 1),
		RESET_EVENT('I', 1), RESET_EVENT('C', 1),
		RESET_EVENT('R', 2), RESET_EVENT('C', 2),
		RESET_EVENT('R', 4), RESET_EVENT('C', 4),
		RESET_EVENT('R', 5), RESET_EVENT('C', 5),
		RESET_EVENT('R', 3), RESET_EVENT('C', 3),
	};
	struct reset_test_fixture *fx = test->priv;
	struct pci_dev *last = NULL;
	int rc;

	reset_test_activate_stubs(test);
	pci_lock_rescan_remove();
	fx->fail_id = 2;
	rc = reset_test_call_prepare(fx, NULL, &last);
	KUNIT_EXPECT_EQ(test, rc, -EIO);
	reset_test_call_restore_bus(fx, last);
	reset_test_expect_events(test, expected, ARRAY_SIZE(expected));
	pci_unlock_rescan_remove();
	reset_test_deactivate_stubs(test);
}

static struct kunit_case reset_test_cases[] = {
	KUNIT_CASE(reset_test_supported_scope),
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
	{}
};

static struct kunit_suite reset_test_suite = {
	.name = "pci_reset_iommu_rework",
	.init = reset_test_init,
	.test_cases = reset_test_cases,
};

kunit_test_suite(reset_test_suite);
