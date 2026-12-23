// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2017, 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/align.h>
#include <linux/cleanup.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/firmware/qcom/qcom_dump_table.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>

#define QCOM_DUMP_TABLE_VERSION		QCOM_DUMP_MAKE_VERSION(2, 0)

/* Maximum number of entries supported by a dump table. */
#define QCOM_DUMP_MAX_ENTRIES		0x150

/* Room for the "regions" parameter. */
#define QCOM_DUMP_REGIONS_BUF_SIZE SZ_8K

struct qcom_dump_table {
	u32 version;
	u32 num_entries;
	union {
		struct qcom_dump_entry_48 entries_48[QCOM_DUMP_MAX_ENTRIES];
		struct qcom_dump_entry_56 entries_56[QCOM_DUMP_MAX_ENTRIES];
	};
};

struct qcom_dump_state {
	u64 table_phys;
	u64 shm_bridge_handle;
	struct qcom_dump_table *table;
	bool has_instance;
};

/**
 * struct qcom_dump_layout - Entry layout parsed by the firmware.
 * @has_instance: Entries are 56 bytes and carry an instance id, otherwise
 *		  they are 48 bytes.
 */
struct qcom_dump_layout {
	bool has_instance;
};

static const struct qcom_dump_layout qcom_dump_layout_48 = { .has_instance = false };
static const struct qcom_dump_layout qcom_dump_layout_56 = { .has_instance = true };

static const struct of_device_id qcom_dump_of_match[] = {
	{ .compatible = "qcom,dump-table-48", .data = &qcom_dump_layout_48 },
	{ .compatible = "qcom,dump-table-56", .data = &qcom_dump_layout_56 },
	{ }
};

/**
 * struct qcom_dump_region - One dump region requested through "regions".
 * @id: Dump data identifier.
 * @size: Size of the dump buffer in bytes.
 * @name: Region name.
 * @instance: Instance of @id, only used with 56-byte entries.
 */
struct qcom_dump_region {
	u32 id;
	u32 size;
	char name[sizeof_field(struct qcom_dump_data, name)];
	u64 instance;
};

struct qcom_dump_pdata {
	bool has_instance;
	unsigned int num_regions;
	struct qcom_dump_region regions[];
};

/*
 * Dump table layout
 * ------------------------
 *
 * IMEM (qcom,dump-table-48 or -56)
 * +------------------------------------------------+
 * |offset 0x000: qcom_dump_st.table_phys (8 bytes) |
 * |offset 0x724: total_size         (8 bytes)      |
 * +------------------------------------------------+
 *
 * DMA-coherent buffer allocated in qcom_dump_setup() (dump_vaddr / phys_addr)
 * +---------------------------------------------------------------------------+
 * | struct qcom_dump_table  "base table"                                      |
 * |   version     = QCOM_DUMP_TABLE_VERSION                                   |
 * |   num_entries                                                             |
 * |   entries[0]  = { id    = QCOM_DUMP_TABLE_APPS,                           |
 * |                   type  = QCOM_DUMP_TYPE_TABLE,                           |
 * |                   addr  = phys addr of "apps table" below }               |
 * +---------------------------------------------------------------------------+
 * | struct qcom_dump_table  "apps table"                                      |
 * |   version     = QCOM_DUMP_TABLE_VERSION                                   |
 * |   num_entries                                                             |
 * |   entries[0]  = { id    = <id of region 0>,                               |
 * |                   type  = QCOM_DUMP_TYPE_DATA,                            |
 * |                   addr  = phys addr of qcom_dump_data #0 below            |
 * |                   instance_id = <instance of region 0> } (56-byte only)   |
 * |   entries[1]  = { ... region 1 ... }                                      |
 * |   ...                                                                     |
 * +---------------------------------------------------------------------------+
 * |   struct qcom_dump_data #0 (name/addr/len of dump buffer  #0)             |
 * |   raw dump buffer #0      (size bytes of region 0)                        |
 * +---------------------------------------------------------------------------+
 * |   struct qcom_dump_data #1 (name/addr/len of dump buffer  #1)             |
 * |   raw dump buffer #1      (size bytes of region 1)                        |
 * +---------------------------------------------------------------------------+
 * |   ...                                                                     |
 * +---------------------------------------------------------------------------+
 *
 * qcom_dump_st.table       - kernel virtual address of the "base table" above.
 * qcom_dump_st.table_phys  - physical address of the "base table", also mirrored
 *                       into IMEM so that firmware can locate it after a crash.
 *
 * Each valid region gets one QCOM_DUMP_TYPE_DATA entry in the
 * "apps table", which references its struct qcom_dump_data header;
 * that header in turn points at the actual dump buffer located immediately
 * after it in memory.
 */
static struct qcom_dump_state qcom_dump_st;

/*
 * Append an entry in the layout the firmware parses. @instance_id is only
 * meaningful, and only stored, for the 56 byte layout.
 */
static void qcom_dump_add_entry(struct qcom_dump_table *table, u32 id, u32 type,
				u64 addr, u64 instance_id)
{
	u32 i = table->num_entries;

	if (qcom_dump_st.has_instance) {
		table->entries_56[i].id = id;
		table->entries_56[i].type = type;
		table->entries_56[i].addr = addr;
		table->entries_56[i].instance_id = instance_id;
	} else {
		table->entries_48[i].id = id;
		table->entries_48[i].type = type;
		table->entries_48[i].addr = addr;
	}
	table->num_entries++;
}

static int qcom_dump_register_subtable(enum qcom_dump_table_ids table_id, u64 addr)
{
	struct qcom_dump_table *table = qcom_dump_st.table;

	if (!table || table->num_entries >= QCOM_DUMP_MAX_ENTRIES)
		return -EINVAL;

	qcom_dump_add_entry(table, table_id, QCOM_DUMP_TYPE_TABLE, addr, 0);

	return 0;
}

static struct qcom_dump_table *qcom_dump_find_subtable(enum qcom_dump_table_ids table_id)
{
	struct qcom_dump_table *table = qcom_dump_st.table;
	int i;
	unsigned long offset;
	u64 addr = 0;

	if (!table) {
		pr_err("base table does not exist\n");
		return ERR_PTR(-EINVAL);
	}

	if (qcom_dump_st.has_instance) {
		for (i = 0; i < QCOM_DUMP_MAX_ENTRIES; i++) {
			if (table->entries_56[i].id == table_id) {
				addr = table->entries_56[i].addr;
				break;
			}
		}
	} else {
		for (i = 0; i < QCOM_DUMP_MAX_ENTRIES; i++) {
			if (table->entries_48[i].id == table_id) {
				addr = table->entries_48[i].addr;
				break;
			}
		}
	}

	if (i == QCOM_DUMP_MAX_ENTRIES || !addr) {
		pr_err("base table entry %d invalid\n", table_id);
		return ERR_PTR(-EINVAL);
	}

	/*
	 * Table address stored in dump entries are physical addresses
	 * within the DMA-coherent allocation. Convert the stored physical
	 * address back into a kernel virtual address by computing its
	 * offset from the base table.
	 */
	offset = addr - qcom_dump_st.table_phys;
	table = (void *)qcom_dump_st.table + offset;

	return table;
}

static int qcom_dump_register_data(enum qcom_dump_table_ids table_id,
				   u32 id, u64 addr, u64 instance)
{
	struct qcom_dump_table *table;

	table = qcom_dump_find_subtable(table_id);
	if (IS_ERR(table))
		return PTR_ERR(table);

	if (!table || table->num_entries >= QCOM_DUMP_MAX_ENTRIES)
		return -EINVAL;

	qcom_dump_add_entry(table, id, QCOM_DUMP_TYPE_DATA, addr, instance);

	return 0;
}

/**
 * qcom_dump_create_tables() - Create dump tables in the allocated buffer.
 * @dump_vaddr: Base virtual address of the dump region.
 * @phys_addr: Physical address corresponding to @dump_vaddr.
 *
 * Create the base table and apps table used by firmware
 * to locate registered dump regions after a crash.
 *
 * Return: 0 on success or a negative error code.
 */
static int qcom_dump_create_tables(void *dump_vaddr, phys_addr_t phys_addr)
{
	struct qcom_dump_table *table;
	int ret;

	qcom_dump_st.table = dump_vaddr;
	qcom_dump_st.table->version = QCOM_DUMP_TABLE_VERSION;
	qcom_dump_st.table_phys = phys_addr;
	dump_vaddr +=  sizeof(*table);
	phys_addr += sizeof(*table);
	table = dump_vaddr;
	table->version = QCOM_DUMP_TABLE_VERSION;
	ret = qcom_dump_register_subtable(QCOM_DUMP_TABLE_APPS, phys_addr);
	if (ret) {
		pr_err("apps data table register failed\n");
		return ret;
	}

	return 0;
}

/**
 * qcom_dump_imem_set() - Write the dump table address and size to IMEM.
 * @table_phys: Physical address of the base table, 0 to clear.
 * @size: Total size of the dump buffer, 0 to clear.
 *
 * Return: 0 on success or a negative error code.
 */
static int qcom_dump_imem_set(u64 table_phys, u64 size)
{
	void __iomem *imem_table_base, *imem_table_size;
	struct device_node *np;

	np = of_find_matching_node(NULL, qcom_dump_of_match);
	if (!np) {
		pr_err("base table DT node does not exist\n");
		return -ENODEV;
	}

	imem_table_base = of_iomap(np, 0);
	imem_table_size = of_iomap(np, 1);
	of_node_put(np);
	if (!imem_table_base || !imem_table_size) {
		pr_err("base table imem offset mapping failed\n");
		if (imem_table_base)
			iounmap(imem_table_base);
		if (imem_table_size)
			iounmap(imem_table_size);
		return -ENOMEM;
	}

	memcpy_toio(imem_table_base, &table_phys, sizeof(table_phys));
	memcpy_toio(imem_table_size, &size, sizeof(size));

	/* Ensure write to imem_table_base and imem_table_size is complete before unmapping */
	mb();
	iounmap(imem_table_base);
	iounmap(imem_table_size);

	return 0;
}

#define QCOM_DUMP_DATA_HDR_SIZE sizeof(struct qcom_dump_data)

/**
 * qcom_dump_setup() - Set up the dump tables and publish them to the firmware.
 * @pdev: Platform device.
 *
 * Calculate the required memory size from the configured regions,
 * allocate a DMA-coherent buffer, create dump tables and
 * expose the base table address through IMEM.
 *
 * Return: 0 on success or a negative error code.
 */
static int qcom_dump_setup(struct platform_device *pdev)
{
	struct qcom_dump_data *dump_data;
	const struct qcom_dump_pdata *pdata = dev_get_platdata(&pdev->dev);
	size_t total_size;
	unsigned int i;
	int ret;
	dma_addr_t dma_handle;
	phys_addr_t phys_addr;
	struct sg_table qcom_dump_sgt;
	void *dump_vaddr;

	/* For dump table registration with IMEM */
	total_size = sizeof(struct qcom_dump_table) * 2;
	for (i = 0; i < pdata->num_regions; i++)
		total_size += pdata->regions[i].size + QCOM_DUMP_DATA_HDR_SIZE;

	total_size = ALIGN(total_size, SZ_4K);
	dump_vaddr = dmam_alloc_coherent(&pdev->dev, total_size,
					 &dma_handle, GFP_KERNEL);
	if (!dump_vaddr) {
		dev_err(&pdev->dev, "Failed to allocate %zu bytes for dump\n",
			total_size);
		return -ENOMEM;
	}

	ret = dma_get_sgtable(&pdev->dev, &qcom_dump_sgt, dump_vaddr,
			      dma_handle, total_size);
	if (ret) {
		dev_err(&pdev->dev, "Failed to get sgtable, ret=%d\n", ret);
		return ret;
	}
	phys_addr = page_to_phys(sg_page(qcom_dump_sgt.sgl));
	sg_free_table(&qcom_dump_sgt);

	memset(dump_vaddr, 0x0, total_size);
	ret = qcom_tzmem_shm_bridge_create(phys_addr, total_size,
					   &qcom_dump_st.shm_bridge_handle);
	if (ret) {
		dev_err(&pdev->dev, "Failed to create shm bridge, ret=%d\n", ret);
		return ret;
	}

	qcom_dump_st.has_instance = pdata->has_instance;
	ret = qcom_dump_create_tables(dump_vaddr, phys_addr);
	if (ret) {
		dev_err(&pdev->dev, "Dump table set up is failed\n");
		goto delete_shm_bridge;
	}

	dump_vaddr += (sizeof(struct qcom_dump_table) * 2);
	phys_addr += (sizeof(struct qcom_dump_table) * 2);
	for (i = 0; i < pdata->num_regions; i++) {
		const struct qcom_dump_region *region = &pdata->regions[i];

		dump_data = dump_vaddr;
		/* The buffer immediately follows its qcom_dump_data header */
		dump_data->addr = phys_addr + QCOM_DUMP_DATA_HDR_SIZE;
		dump_data->len = region->size;
		strscpy(dump_data->name, region->name,
			sizeof(dump_data->name));
		ret = qcom_dump_register_data(QCOM_DUMP_TABLE_APPS, region->id, phys_addr,
					      region->instance);
		if (ret)
			dev_err(&pdev->dev, "Data dump setup failed, id = 0x%x\n",
				region->id);

		dump_vaddr += (region->size + QCOM_DUMP_DATA_HDR_SIZE);
		phys_addr += (region->size  + QCOM_DUMP_DATA_HDR_SIZE);
	}

	ret = qcom_dump_imem_set(qcom_dump_st.table_phys, total_size);
	if (ret)
		goto delete_shm_bridge;

	dev_info(&pdev->dev, "table at 0x%llx, %zu bytes, published to IMEM\n",
		 qcom_dump_st.table_phys, total_size);
	return 0;

delete_shm_bridge:
	qcom_tzmem_shm_bridge_delete(qcom_dump_st.shm_bridge_handle);
	memset(&qcom_dump_st, 0, sizeof(qcom_dump_st));

	return ret;
}

static int qcom_dump_probe(struct platform_device *pdev)
{
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret < 0)
		return ret;

	ret = qcom_dump_setup(pdev);
	return ret;
}

static void qcom_dump_remove(struct platform_device *pdev)
{
	if (qcom_dump_imem_set(0, 0))
		dev_warn(&pdev->dev, "Failed to clear the IMEM table location\n");

	qcom_tzmem_shm_bridge_delete(qcom_dump_st.shm_bridge_handle);
	memset(&qcom_dump_st, 0, sizeof(qcom_dump_st));
}

static struct platform_driver qcom_dump_driver = {
	.probe = qcom_dump_probe,
	.remove = qcom_dump_remove,
	.driver = {
		.name = "qcom_dump_table",
		.suppress_bind_attrs = true,
	},
};

static struct platform_device *qcom_dump_pdev;

static char qcom_dump_regions[QCOM_DUMP_REGIONS_BUF_SIZE];

/*
 * The parameters may be given more than once, which is how bootconfig renders
 * an array, and each value may itself be a comma-separated list. Collect all
 * of them in one static buffer: for a built-in driver this runs before the
 * allocators are up.
 */
static int qcom_dump_regions_set(const char *val, const struct kernel_param *kp)
{
	size_t len = strlen(qcom_dump_regions);

	if (!val || !*val) {
		pr_warn("empty regions value ignored\n");
		return 0;
	}

	if (len + strlen(val) + 2 > sizeof(qcom_dump_regions)) {
		pr_warn("regions buffer full, ignoring \"%s\"\n", val);
		return 0;
	}

	if (len)
		qcom_dump_regions[len++] = ',';
	strscpy(qcom_dump_regions + len, val, sizeof(qcom_dump_regions) - len);

	return 0;
}

static const struct kernel_param_ops qcom_dump_regions_ops = {
	.set = qcom_dump_regions_set,
};
module_param_cb(regions, &qcom_dump_regions_ops, NULL, 0);
MODULE_PARM_DESC(regions, "Comma-separated dump regions: <name>:<id>:<size>[:<instance>] (instance requires 56-byte entries)");

/**
 * qcom_dump_parse_region() - Parse one region spec.
 * @spec: Region spec to parse, modified in place.
 * @has_instance: Whether the entry layout carries an instance id.
 * @region: Region to fill in.
 *
 * Return: 0 on success or a negative error code if the region is invalid.
 */
static int __init qcom_dump_parse_region(char *spec, bool has_instance,
					 struct qcom_dump_region *region)
{
	char *name = strsep(&spec, ":");
	char *id = strsep(&spec, ":");
	char *size = strsep(&spec, ":");
	char *instance = strsep(&spec, ":");

	/* A leftover spec means there are more fields than expected */
	if (!name || !*name || !id || !size || spec || has_instance != !!instance) {
		pr_warn("malformed region, expected %s, skipping\n",
			has_instance ? "<name>:<id>:<size>:<instance>" :
			"<name>:<id>:<size>");
		return -EINVAL;
	}

	if (strlen(name) >= sizeof(region->name)) {
		pr_warn("region name '%s' too long, skipping\n", name);
		return -EINVAL;
	}

	if (kstrtou32(id, 0, &region->id)) {
		pr_warn("invalid id for '%s', skipping\n", name);
		return -EINVAL;
	}

	if (kstrtou32(size, 0, &region->size) || !region->size) {
		pr_warn("invalid size for '%s', skipping\n", name);
		return -EINVAL;
	}

	region->instance = 0;
	if (has_instance && kstrtou64(instance, 0, &region->instance)) {
		pr_warn("invalid instance for '%s', skipping\n", name);
		return -EINVAL;
	}

	strscpy(region->name, name, sizeof(region->name));

	return 0;
}

static bool __init qcom_dump_region_is_dup(const struct qcom_dump_pdata *pdata,
					   const struct qcom_dump_region *region,
					   bool has_instance)
{
	unsigned int i;

	for (i = 0; i < pdata->num_regions; i++) {
		if (pdata->regions[i].id != region->id)
			continue;

		if (has_instance) {
			if (pdata->regions[i].instance != region->instance)
				continue;
			pr_warn("id 0x%x instance %llu of '%s' already used by '%s', skipping\n",
				region->id, region->instance, region->name,
				pdata->regions[i].name);
		} else {
			pr_warn("id 0x%x of '%s' already used by '%s', skipping\n",
				region->id, region->name, pdata->regions[i].name);
		}
		return true;
	}

	return false;
}

static int __init qcom_dump_init(void)
{
	const struct of_device_id *match;
	const struct qcom_dump_layout *layout;
	struct device_node *np;
	struct qcom_dump_region region;
	struct qcom_dump_pdata *pdata __free(kfree) = NULL;
	char *p = qcom_dump_regions;
	char *spec;
	const char *c;
	unsigned int num = 1;
	int ret;

	if (!*qcom_dump_regions)
		return -ENODEV;

	np = of_find_matching_node_and_match(NULL, qcom_dump_of_match, &match);
	if (!np) {
		pr_warn("regions are set but no IMEM dump-table node found\n");
		return -ENODEV;
	}
	layout = match->data;
	of_node_put(np);

	for (c = qcom_dump_regions; *c; c++)
		if (*c == ',')
			num++;

	pdata = kzalloc(struct_size(pdata, regions,
				    min_t(unsigned int, num, QCOM_DUMP_MAX_ENTRIES)),
				    GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	pdata->has_instance = layout->has_instance;

	while ((spec = strsep(&p, ","))) {
		if (!*spec)
			continue;

		if (pdata->num_regions >= QCOM_DUMP_MAX_ENTRIES) {
			pr_warn("entries exceed limit %d, ignoring the rest\n",
				QCOM_DUMP_MAX_ENTRIES);
			break;
		}

		if (qcom_dump_parse_region(spec, layout->has_instance, &region))
			continue;
		if (qcom_dump_region_is_dup(pdata, &region, layout->has_instance))
			continue;

		pdata->regions[pdata->num_regions++] = region;
	}

	if (!pdata->num_regions)
		return -ENODEV;

	ret = platform_driver_register(&qcom_dump_driver);
	if (ret)
		return ret;

	qcom_dump_pdev = platform_device_register_data(NULL, "qcom_dump_table",
						       PLATFORM_DEVID_NONE, pdata,
						       struct_size(pdata, regions,
								   pdata->num_regions));
	if (IS_ERR(qcom_dump_pdev)) {
		platform_driver_unregister(&qcom_dump_driver);
		return PTR_ERR(qcom_dump_pdev);
	}

	return 0;
}
module_init(qcom_dump_init);

static void __exit qcom_dump_exit(void)
{
	platform_device_unregister(qcom_dump_pdev);
	platform_driver_unregister(&qcom_dump_driver);
}
module_exit(qcom_dump_exit);

MODULE_DESCRIPTION("Qualcomm dump table driver");
MODULE_LICENSE("GPL");
