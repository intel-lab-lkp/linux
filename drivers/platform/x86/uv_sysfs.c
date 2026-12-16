// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * This file supports the /sys/firmware/sgi_uv topology tree on HPE UV.
 *
 *  Copyright (c) 2020,2026 Hewlett Packard Enterprise.  All Rights Reserved.
 *  Copyright (c) Justin Ernst
 */

#include <linux/module.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/kobject.h>
#include <linux/vmalloc.h>
#include <asm/uv/bios.h>
#include <asm/uv/uv.h>
#include <asm/uv/uv_hub.h>
#include <asm/uv/uv_geo.h>
#include <asm/uv/uv_mmrs.h>

#define INVALID_CNODE -1
#define	SOCK_EMPTY	((unsigned short)~0)

struct kobject *sgi_uv_kobj;
static struct kset *uv_pcibus_kset;
static struct kset *uv_hubs_kset;
static struct kset *uv_dashboards_kset;
static struct uv_bios_hub_info *hub_buf;
static struct uv_bios_port_info **port_buf;
static struct uv_hub **uv_hubs;
static struct uv_dashboard **uv_dashboards;
static struct uv_pci_top_obj **uv_pci_objs;
static int num_pci_lines;
static int num_cnodes;
static int *prev_obj_to_cnode;
static int uv_bios_obj_cnt;
static signed short uv_master_nasid = -1;
static void *uv_biosheap;

/* Dashboard stats collection controls */
static int latency_stats_enabled;
static int min_latency_stats_enabled;

static const char *uv_type_string(void)
{
	if (is_uv5_hub())
		return "9.0";
	else if (is_uv4a_hub())
		return "7.1";
	else if (is_uv4_hub())
		return "7.0";
	else if (is_uv3_hub())
		return "5.0";
	else if (is_uv2_hub())
		return "3.0";
	else if (uv_get_hubless_system())
		return "0.1";
	else
		return "unknown";
}

static int ordinal_to_nasid(int ordinal)
{
	int pnode;

	if (ordinal < num_cnodes && ordinal >= 0) {
		pnode = uv_blade_to_pnode(ordinal);
		if (pnode != SOCK_EMPTY)
			return UV_PNODE_TO_NASID(pnode);
	}
	return -1;
}

static union geoid_u cnode_to_geoid(int cnode)
{
	union geoid_u geoid;

	uv_bios_get_geoinfo(ordinal_to_nasid(cnode), (u64)sizeof(union geoid_u), (u64 *)&geoid);
	return geoid;
}

static int location_to_bpos(char *location, int *rack, int *slot, int *blade)
{
	char type, r, b, h;
	int idb, idh;

	if (sscanf(location, "%c%03d%c%02d%c%2d%c%d",
			 &r, rack, &type, slot, &b, &idb, &h, &idh) != 8)
		return -1;
	*blade = idb * 2 + idh;

	return 0;
}

static int cache_obj_to_cnode(struct uv_bios_hub_info *obj)
{
	int cnode;
	union geoid_u geoid;
	int obj_rack, obj_slot, obj_blade;
	int rack, slot, blade;

	if (!obj->f.fields.this_part && !obj->f.fields.is_shared)
		return 0;

	if (location_to_bpos(obj->location, &obj_rack, &obj_slot, &obj_blade))
		return -1;

	for (cnode = 0; cnode < num_cnodes; cnode++) {
		geoid = cnode_to_geoid(cnode);
		rack = geo_rack(geoid);
		slot = geo_slot(geoid);
		blade = geo_blade(geoid);

		if (obj_rack == rack && obj_slot == slot && obj_blade == blade) {
			prev_obj_to_cnode[obj->id] = cnode;
			if (ordinal_to_nasid(cnode) != -1)
				break;  /* use first non-empty entry */
		}
	}

	return 0;
}

static int get_obj_to_cnode(int obj_id)
{
	return prev_obj_to_cnode[obj_id];
}

struct uv_hub {
	struct kobject kobj;
	struct uv_bios_hub_info *hub_info;
	struct uv_port **ports;
};

#define to_uv_hub(kobj_ptr) container_of(kobj_ptr, struct uv_hub, kobj)

static ssize_t hub_name_show(struct uv_bios_hub_info *hub_info, char *buf)
{
	return sysfs_emit(buf, "%s\n", hub_info->name);
}

static ssize_t hub_location_show(struct uv_bios_hub_info *hub_info, char *buf)
{
	return sysfs_emit(buf, "%s\n", hub_info->location);
}

static ssize_t hub_partition_show(struct uv_bios_hub_info *hub_info, char *buf)
{
	return sysfs_emit(buf, "%d\n", hub_info->f.fields.this_part);
}

static ssize_t hub_shared_show(struct uv_bios_hub_info *hub_info, char *buf)
{
	return sysfs_emit(buf, "%d\n", hub_info->f.fields.is_shared);
}
static ssize_t hub_nasid_show(struct uv_bios_hub_info *hub_info, char *buf)
{
	int cnode = get_obj_to_cnode(hub_info->id);

	return sysfs_emit(buf, "%d\n", ordinal_to_nasid(cnode));
}
static ssize_t hub_cnode_show(struct uv_bios_hub_info *hub_info, char *buf)
{
	return sysfs_emit(buf, "%d\n", get_obj_to_cnode(hub_info->id));
}

struct hub_sysfs_entry {
	struct attribute attr;
	ssize_t (*show)(struct uv_bios_hub_info *hub_info, char *buf);
	ssize_t (*store)(struct uv_bios_hub_info *hub_info, const char *buf, size_t sz);
};

static struct hub_sysfs_entry name_attribute =
	__ATTR(name, 0444, hub_name_show, NULL);
static struct hub_sysfs_entry location_attribute =
	__ATTR(location, 0444, hub_location_show, NULL);
static struct hub_sysfs_entry partition_attribute =
	__ATTR(this_partition, 0444, hub_partition_show, NULL);
static struct hub_sysfs_entry shared_attribute =
	__ATTR(shared, 0444, hub_shared_show, NULL);
static struct hub_sysfs_entry nasid_attribute =
	__ATTR(nasid, 0444, hub_nasid_show, NULL);
static struct hub_sysfs_entry cnode_attribute =
	__ATTR(cnode, 0444, hub_cnode_show, NULL);

static struct attribute *uv_hub_attrs[] = {
	&name_attribute.attr,
	&location_attribute.attr,
	&partition_attribute.attr,
	&shared_attribute.attr,
	&nasid_attribute.attr,
	&cnode_attribute.attr,
	NULL,
};
ATTRIBUTE_GROUPS(uv_hub);

static void hub_release(struct kobject *kobj)
{
	struct uv_hub *hub = to_uv_hub(kobj);

	kfree(hub);
}

static ssize_t hub_type_show(struct kobject *kobj, struct attribute *attr,
				char *buf)
{
	struct uv_hub *hub = to_uv_hub(kobj);
	struct uv_bios_hub_info *bios_hub_info = hub->hub_info;
	struct hub_sysfs_entry *entry;

	entry = container_of(attr, struct hub_sysfs_entry, attr);

	if (!entry->show)
		return -EIO;

	return entry->show(bios_hub_info, buf);
}

static const struct sysfs_ops hub_sysfs_ops = {
	.show = hub_type_show,
};

static const struct kobj_type hub_attr_type = {
	.release	= hub_release,
	.sysfs_ops	= &hub_sysfs_ops,
	.default_groups	= uv_hub_groups,
};

static int uv_hubs_init(void)
{
	s64 biosr;
	u64 sz;
	int i, ret;

	prev_obj_to_cnode = kmalloc_objs(*prev_obj_to_cnode, uv_bios_obj_cnt);
	if (!prev_obj_to_cnode)
		return -ENOMEM;

	for (i = 0; i < uv_bios_obj_cnt; i++)
		prev_obj_to_cnode[i] = INVALID_CNODE;

	uv_hubs_kset = kset_create_and_add("hubs", NULL, sgi_uv_kobj);
	if (!uv_hubs_kset) {
		ret = -ENOMEM;
		goto err_hubs_kset;
	}
	sz = uv_bios_obj_cnt * sizeof(*hub_buf);
	hub_buf = kzalloc(sz, GFP_KERNEL);
	if (!hub_buf) {
		ret = -ENOMEM;
		goto err_hub_buf;
	}

	biosr = uv_bios_enum_objs((u64)uv_master_nasid, sz, (u64 *)hub_buf);
	if (biosr) {
		ret = -EINVAL;
		goto err_enum_objs;
	}

	uv_hubs = kzalloc_objs(*uv_hubs, uv_bios_obj_cnt);
	if (!uv_hubs) {
		ret = -ENOMEM;
		goto err_enum_objs;
	}

	for (i = 0; i < uv_bios_obj_cnt; i++) {
		uv_hubs[i] = kzalloc_obj(*uv_hubs[i]);
		if (!uv_hubs[i]) {
			i--;
			ret = -ENOMEM;
			goto err_hubs;
		}

		uv_hubs[i]->hub_info = &hub_buf[i];
		cache_obj_to_cnode(uv_hubs[i]->hub_info);

		uv_hubs[i]->kobj.kset = uv_hubs_kset;

		ret = kobject_init_and_add(&uv_hubs[i]->kobj, &hub_attr_type,
					  NULL, "hub_%u", hub_buf[i].id);
		if (ret)
			goto err_hubs;
		kobject_uevent(&uv_hubs[i]->kobj, KOBJ_ADD);
	}
	return 0;

err_hubs:
	for (; i >= 0; i--)
		kobject_put(&uv_hubs[i]->kobj);
	kfree(uv_hubs);
err_enum_objs:
	kfree(hub_buf);
err_hub_buf:
	kset_unregister(uv_hubs_kset);
err_hubs_kset:
	kfree(prev_obj_to_cnode);
	return ret;

}

static void uv_hubs_exit(void)
{
	int i;

	for (i = 0; i < uv_bios_obj_cnt; i++)
		kobject_put(&uv_hubs[i]->kobj);

	kfree(uv_hubs);
	kfree(hub_buf);
	kset_unregister(uv_hubs_kset);
	kfree(prev_obj_to_cnode);
}

struct uv_port {
	struct kobject kobj;
	struct uv_bios_port_info *port_info;
};

#define to_uv_port(kobj_ptr) container_of(kobj_ptr, struct uv_port, kobj)

static ssize_t uv_port_conn_hub_show(struct uv_bios_port_info *port, char *buf)
{
	return sysfs_emit(buf, "%d\n", port->conn_id);
}

static ssize_t uv_port_conn_port_show(struct uv_bios_port_info *port, char *buf)
{
	return sysfs_emit(buf, "%d\n", port->conn_port);
}

struct uv_port_sysfs_entry {
	struct attribute attr;
	ssize_t (*show)(struct uv_bios_port_info *port_info, char *buf);
	ssize_t (*store)(struct uv_bios_port_info *port_info, const char *buf, size_t size);
};

static struct uv_port_sysfs_entry uv_port_conn_hub_attribute =
	__ATTR(conn_hub, 0444, uv_port_conn_hub_show, NULL);
static struct uv_port_sysfs_entry uv_port_conn_port_attribute =
	__ATTR(conn_port, 0444, uv_port_conn_port_show, NULL);

static struct attribute *uv_port_attrs[] = {
	&uv_port_conn_hub_attribute.attr,
	&uv_port_conn_port_attribute.attr,
	NULL,
};
ATTRIBUTE_GROUPS(uv_port);

static void uv_port_release(struct kobject *kobj)
{
	struct uv_port *port = to_uv_port(kobj);

	kfree(port);
}

static ssize_t uv_port_type_show(struct kobject *kobj, struct attribute *attr,
				char *buf)
{
	struct uv_port *port = to_uv_port(kobj);
	struct uv_bios_port_info *port_info = port->port_info;
	struct uv_port_sysfs_entry *entry;

	entry = container_of(attr, struct uv_port_sysfs_entry, attr);

	if (!entry->show)
		return -EIO;

	return entry->show(port_info, buf);
}

static const struct sysfs_ops uv_port_sysfs_ops = {
	.show = uv_port_type_show,
};

static const struct kobj_type uv_port_attr_type = {
	.release	= uv_port_release,
	.sysfs_ops	= &uv_port_sysfs_ops,
	.default_groups	= uv_port_groups,
};

static int uv_ports_init(void)
{
	s64 biosr;
	int j = 0, k = 0, ret, sz;

	port_buf = kzalloc_objs(*port_buf, uv_bios_obj_cnt);
	if (!port_buf)
		return -ENOMEM;

	for (j = 0; j < uv_bios_obj_cnt; j++) {
		sz = hub_buf[j].ports * sizeof(*port_buf[j]);
		port_buf[j] = kzalloc(sz, GFP_KERNEL);
		if (!port_buf[j]) {
			ret = -ENOMEM;
			j--;
			goto err_port_info;
		}
		biosr = uv_bios_enum_ports((u64)uv_master_nasid, (u64)hub_buf[j].id, sz,
					(u64 *)port_buf[j]);
		if (biosr) {
			ret = -EINVAL;
			goto err_port_info;
		}
	}
	for (j = 0; j < uv_bios_obj_cnt; j++) {
		uv_hubs[j]->ports = kzalloc_objs(*uv_hubs[j]->ports,
						 hub_buf[j].ports);
		if (!uv_hubs[j]->ports) {
			ret = -ENOMEM;
			j--;
			goto err_ports;
		}
	}
	for (j = 0; j < uv_bios_obj_cnt; j++) {
		for (k = 0; k < hub_buf[j].ports; k++) {
			uv_hubs[j]->ports[k] = kzalloc_obj(*uv_hubs[j]->ports[k]);
			if (!uv_hubs[j]->ports[k]) {
				ret = -ENOMEM;
				k--;
				goto err_kobj_ports;
			}
			uv_hubs[j]->ports[k]->port_info = &port_buf[j][k];
			ret = kobject_init_and_add(&uv_hubs[j]->ports[k]->kobj, &uv_port_attr_type,
					&uv_hubs[j]->kobj, "port_%d", port_buf[j][k].port);
			if (ret)
				goto err_kobj_ports;
			kobject_uevent(&uv_hubs[j]->ports[k]->kobj, KOBJ_ADD);
		}
	}
	return 0;

err_kobj_ports:
	for (; j >= 0; j--) {
		for (; k >= 0; k--)
			kobject_put(&uv_hubs[j]->ports[k]->kobj);
		if (j > 0)
			k = hub_buf[j-1].ports - 1;
	}
	j = uv_bios_obj_cnt - 1;
err_ports:
	for (; j >= 0; j--)
		kfree(uv_hubs[j]->ports);
	j = uv_bios_obj_cnt - 1;
err_port_info:
	for (; j >= 0; j--)
		kfree(port_buf[j]);
	kfree(port_buf);
	return ret;
}

static void uv_ports_exit(void)
{
	int j, k;

	for (j = 0; j < uv_bios_obj_cnt; j++) {
		for (k = hub_buf[j].ports - 1; k >= 0; k--)
			kobject_put(&uv_hubs[j]->ports[k]->kobj);
	}
	for (j = 0; j < uv_bios_obj_cnt; j++) {
		kfree(uv_hubs[j]->ports);
		kfree(port_buf[j]);
	}
	kfree(port_buf);
}

struct uv_dashboard {
	struct kobject kobj;
	int nasid;
	void *data;
	struct mutex mutex;
	bool warn_unresponsive;
};
#define to_uv_dashboard(kobj_ptr) container_of(kobj_ptr, struct uv_dashboard, kobj)

#define DASHBOARD_SIZE (	\
	is_uv2_hub() ? 0x1800 : \
	is_uv3_hub() ? 0x1800 : \
	is_uv4_hub() ? 0x1800 : \
	/*is_uv5_hub()*/ 0x3AA0)

static inline int get_pnode_of_db(struct uv_dashboard *db)
{
	return UV_NASID_TO_PNODE(db->nasid);
}

/*
 * Sets the dashboard target memory buffer address.
 */
static void set_dashboard_target(struct uv_dashboard *db)
{
	unsigned long mmr_offset;
	unsigned long mmr_value;

	if (db->nasid < 0)
		return;
	/*
	 * Sets the MMR value to the combination of the node id and offset.
	 * Newer UV revisions take the socket physical address relative to
	 * the partition base address rather than the node offset.
	 */
	mmr_offset = UVH_LB_BAU_DASHBOARD_TARGET;
	mmr_value   = uv_gpa_to_gnode(uv_gpa(db->data));
	mmr_value <<= UVH_LB_BAU_DASHBOARD_TARGET_NODE_ID_SHFT;
	if (is_uv3_hub() || is_uv2_hub()) {
		mmr_value |= (uv_gpa_to_offset(uv_gpa(db->data)) &
				UVH_LB_BAU_DASHBOARD_TARGET_OFFSET_MASK);
	} else  {
		mmr_value |= (uv_gpa_to_soc_phys_ram(uv_gpa(db->data)) &
				UVH_LB_BAU_DASHBOARD_TARGET_OFFSET_MASK);
	}
	uv_write_global_mmr64(get_pnode_of_db(db), mmr_offset, mmr_value);
}

/*
 * The two functions set_dump_in_progress and is_dump_in_progress are used to
 * determine when a dump of the dashboard is complete. We use the last byte
 * of the dashboard since it is not actually used -- its value will be zero
 * every dump. Therefore, we set it to a nonzero value and expect it to be
 * zero when the dump completes.
 */
static void set_dump_in_progress(struct uv_dashboard *db)
{
	unsigned char *status;

	status = db->data + DASHBOARD_SIZE - sizeof(unsigned char);
	*status = 0xff;
}

static int is_dump_in_progress(struct uv_dashboard *db)
{
	unsigned char *status;

	status = db->data + DASHBOARD_SIZE - sizeof(unsigned char);
	return (*status == 0xff);
}

static int dump_dashboard(struct uv_dashboard *db)
{
	unsigned long mmr_offset;
	unsigned long mmr_value;
	int i = 0;
	int ret = 0;

	if (db->nasid < 0)
		return -ENXIO;
	set_dashboard_target(db);
	set_dump_in_progress(db);

	/* Force a dump for each dashboard unit, including latency stats */
	mmr_offset = UVH_LB_BAU_DASHBOARD_INTERVAL;

	/* Enable Dashboard */
	if (is_uv(UVX)) {
		mmr_value =
			UVXH_LB_BAU_DASHBOARD_INTERVAL_UNIT_1_ENABLE_MASK |
			UVXH_LB_BAU_DASHBOARD_INTERVAL_UNIT_2_ENABLE_MASK |
			UVXH_LB_BAU_DASHBOARD_INTERVAL_UNIT_3_ENABLE_MASK;
		if (latency_stats_enabled)
			mmr_value |= UVXH_LB_BAU_DASHBOARD_INTERVAL_LATENCY_STATISTICS_ENABLE_MASK;
		if (min_latency_stats_enabled)
			mmr_value |= UVXH_LB_BAU_DASHBOARD_INTERVAL_MIN_LATENCY_ENABLE_MASK;
	} else {
		mmr_value = UVYH_LB_BAU_DASHBOARD_INTERVAL_ENABLE_DASHBOARD_MASK;
	}
	uv_write_global_mmr64(get_pnode_of_db(db), mmr_offset, mmr_value);

	/* Trigger dump */
	uv_write_global_mmr64(get_pnode_of_db(db), mmr_offset, mmr_value
		| UVH_LB_BAU_DASHBOARD_INTERVAL_FORCE_DUMP_TO_MEMORY_MASK);

	/* Wait until the dump is complete */
	do {
		udelay(10);
		i += 10;
		if (i >= (1 * 1000000)) {
			if (db->warn_unresponsive) {
				pr_crit("uv_sysfs: WARNING: NASID %d dashboard is unresponsive.\n",
					db->nasid);
				db->warn_unresponsive = false;
			}
			ret = -EIO;
			break;
		}
	} while (is_dump_in_progress(db));

	/*
	 * Disable and re-enable the Dashboard to reset the interval timer
	 */
	if (is_uv4_hub()) {
		uv_write_global_mmr64(get_pnode_of_db(db), mmr_offset, 0);
		uv_write_global_mmr64(get_pnode_of_db(db), mmr_offset, mmr_value);
	}
	return ret;
}

static size_t uv_dashboard_bin_attr_size(struct kobject *kobj,
				   const struct bin_attribute *attr,
				   int i)
{
	struct uv_dashboard *db = to_uv_dashboard(kobj);

	if (db->nasid < 0)
		return 0;
	return DASHBOARD_SIZE;
}

static ssize_t dashboard_read(struct file *filep, struct kobject *kobj,
		       const struct bin_attribute *bin_attr,
		       char *buf, loff_t off, size_t count)
{
	struct uv_dashboard *db = to_uv_dashboard(kobj);
	ssize_t ret;

	if (db->nasid < 0)
		return -EIO;

	ret = 0;
	mutex_lock(&db->mutex);

	if (off == 0)
		ret = dump_dashboard(db);

	if (ret == 0)
		ret =  memory_read_from_buffer(buf, count, &off,
					       db->data, DASHBOARD_SIZE);

	mutex_unlock(&db->mutex);

	return ret;
}

struct dashboard_sysfs_entry {
	struct attribute attr;
	ssize_t (*show)(struct uv_dashboard *db, char *buf);
	ssize_t (*store)(struct uv_dashboard *db, const char *buf, size_t sz);
};

static const struct bin_attribute bin_attr_dashboard =
	__BIN_ATTR(dashboard, 0444, dashboard_read, NULL, 0);

static const struct bin_attribute *const uv_dashboard_bin_attrs[] = {
	&bin_attr_dashboard,
	NULL,
};

static const struct attribute_group uv_dashboard_group = {
	.bin_attrs = uv_dashboard_bin_attrs,
	.bin_size = uv_dashboard_bin_attr_size,
};

static const struct attribute_group *uv_dashboard_groups[] = {
	&uv_dashboard_group,
	NULL,
};

static void dashboard_release(struct kobject *kobj)
{
	struct uv_dashboard *db = to_uv_dashboard(kobj);

	/* Disable  dashboard. */
	if (db->nasid >= 0)
		uv_write_global_mmr64(get_pnode_of_db(db),
				      UVH_LB_BAU_DASHBOARD_INTERVAL, 0);
	kfree(db->data);

	kfree(db);
}

static ssize_t dashboard_type_show(struct kobject *kobj, struct attribute *attr,
			       char *buf)
{
	struct uv_dashboard *db = to_uv_dashboard(kobj);
	struct dashboard_sysfs_entry *entry;

	entry = container_of(attr, struct dashboard_sysfs_entry, attr);

	if (!entry->show)
		return -EIO;

	return entry->show(db, buf);
}

static const struct sysfs_ops dashboard_sysfs_ops = {
	.show = dashboard_type_show,
};

static const struct kobj_type dashboard_attr_type = {
	.release	= dashboard_release,
	.sysfs_ops	= &dashboard_sysfs_ops,
	.default_groups	= uv_dashboard_groups,
};

static struct uv_dashboard *create_dashboard(int nasid)
{
	struct uv_dashboard *db;

	db = kzalloc_obj(*db);
	if (db == NULL)
		return NULL;

	db->nasid = nasid;
	mutex_init(&db->mutex);
	db->warn_unresponsive = true;

	db->data = kzalloc(DASHBOARD_SIZE, GFP_KERNEL);
	if (db->data == NULL) {
		kfree(db);
		return NULL;
	}

	/* Disable interrupts on current pnode */
	uv_write_global_mmr64(get_pnode_of_db(db),
			      UVH_BAU_DASHBOARD_INT_CONFIG,
			      UVH_BAU_DASHBOARD_INT_CONFIG_M_MASK);

	/* Set interval register to known-valid state. */
	uv_write_global_mmr64(get_pnode_of_db(db),
			      UVH_LB_BAU_DASHBOARD_INTERVAL, 0);

	/* UV5 dashboards require a "throwaway" dump after each reboot */
	if (is_uv5_hub()) {
		set_dashboard_target(db);
		uv_write_global_mmr64(get_pnode_of_db(db), UVH_LB_BAU_DASHBOARD_INTERVAL,
				      UVYH_LB_BAU_DASHBOARD_INTERVAL_ENABLE_DASHBOARD_MASK);
		uv_write_global_mmr64(get_pnode_of_db(db), UVH_LB_BAU_DASHBOARD_INTERVAL,
				      UVYH_LB_BAU_DASHBOARD_INTERVAL_ENABLE_DASHBOARD_MASK
				      | UVH_LB_BAU_DASHBOARD_INTERVAL_FORCE_DUMP_TO_MEMORY_MASK);
		uv_write_global_mmr64(get_pnode_of_db(db), UVH_LB_BAU_DASHBOARD_INTERVAL,
				      0);
	}
	return db;
}

static int uv_dashboards_init(void)
{
	int ret = 0;
	int i;

	if (is_uv(UVX)) {
		latency_stats_enabled = 1;
		if (is_uv4_hub())
			min_latency_stats_enabled = 1;
	}

	uv_dashboards_kset = kset_create_and_add("dashboards", NULL, sgi_uv_kobj);
	if (!uv_dashboards_kset)
		return -ENOMEM;

	uv_dashboards = kzalloc_objs(*uv_dashboards, uv_bios_obj_cnt);
	if (!uv_dashboards) {
		ret = -ENOMEM;
		goto err_dashboards_array;
	}

	for (i = 0; i < uv_bios_obj_cnt; i++) {
		int cnode = get_obj_to_cnode(uv_hubs[i]->hub_info->id);
		int nasid = ordinal_to_nasid(cnode);

		if (nasid >= 0) {
			uv_dashboards[i] = create_dashboard(nasid);
			if (!uv_dashboards[i]) {
				i--;
				ret = -ENOMEM;
				goto err_dashboard;
			}

			uv_dashboards[i]->kobj.kset = uv_dashboards_kset;

			ret = kobject_init_and_add(&uv_dashboards[i]->kobj, &dashboard_attr_type,
						   NULL, "%u", nasid);
			if (ret)
				goto err_dashboard;
			kobject_uevent(&uv_dashboards[i]->kobj, KOBJ_ADD);
		}
	}
	return 0;

err_dashboard:
	for (; i >= 0; i--)
		if (uv_dashboards[i])
			kobject_put(&uv_dashboards[i]->kobj);
	kfree(uv_dashboards);
err_dashboards_array:
	kset_unregister(uv_dashboards_kset);
	return ret;
}

static void uv_dashboards_exit(void)
{
	int i;

	for (i = 0; i < uv_bios_obj_cnt; i++)
		if (uv_dashboards[i])
			kobject_put(&uv_dashboards[i]->kobj);
	kfree(uv_dashboards);
	kset_unregister(uv_dashboards_kset);
}


struct uv_pci_top_obj {
	struct kobject kobj;
	char *type;
	char *location;
	int iio_stack;
	char *ppb_addr;
	int slot;
};

#define to_uv_pci_top_obj(kobj_ptr) container_of(kobj_ptr, struct uv_pci_top_obj, kobj)

static ssize_t uv_pci_type_show(struct uv_pci_top_obj *top_obj, char *buf)
{
	return sysfs_emit(buf, "%s\n", top_obj->type);
}

static ssize_t uv_pci_location_show(struct uv_pci_top_obj *top_obj, char *buf)
{
	return sysfs_emit(buf, "%s\n", top_obj->location);
}

static ssize_t uv_pci_iio_stack_show(struct uv_pci_top_obj *top_obj, char *buf)
{
	return sysfs_emit(buf, "%d\n", top_obj->iio_stack);
}

static ssize_t uv_pci_ppb_addr_show(struct uv_pci_top_obj *top_obj, char *buf)
{
	return sysfs_emit(buf, "%s\n", top_obj->ppb_addr);
}

static ssize_t uv_pci_slot_show(struct uv_pci_top_obj *top_obj, char *buf)
{
	return sysfs_emit(buf, "%d\n", top_obj->slot);
}

struct uv_pci_top_sysfs_entry {
	struct attribute attr;
	ssize_t (*show)(struct uv_pci_top_obj *top_obj, char *buf);
	ssize_t (*store)(struct uv_pci_top_obj *top_obj, const char *buf, size_t size);
};

static struct uv_pci_top_sysfs_entry uv_pci_type_attribute =
	__ATTR(type, 0444, uv_pci_type_show, NULL);
static struct uv_pci_top_sysfs_entry uv_pci_location_attribute =
	__ATTR(location, 0444, uv_pci_location_show, NULL);
static struct uv_pci_top_sysfs_entry uv_pci_iio_stack_attribute =
	__ATTR(iio_stack, 0444, uv_pci_iio_stack_show, NULL);
static struct uv_pci_top_sysfs_entry uv_pci_ppb_addr_attribute =
	__ATTR(ppb_addr, 0444, uv_pci_ppb_addr_show, NULL);
static struct uv_pci_top_sysfs_entry uv_pci_slot_attribute =
	__ATTR(slot, 0444, uv_pci_slot_show, NULL);

static void uv_pci_top_release(struct kobject *kobj)
{
	struct uv_pci_top_obj *top_obj = to_uv_pci_top_obj(kobj);

	kfree(top_obj->type);
	kfree(top_obj->location);
	kfree(top_obj->ppb_addr);
	kfree(top_obj);
}

static ssize_t pci_top_type_show(struct kobject *kobj,
			struct attribute *attr, char *buf)
{
	struct uv_pci_top_obj *top_obj = to_uv_pci_top_obj(kobj);
	struct uv_pci_top_sysfs_entry *entry;

	entry = container_of(attr, struct uv_pci_top_sysfs_entry, attr);

	if (!entry->show)
		return -EIO;

	return entry->show(top_obj, buf);
}

static const struct sysfs_ops uv_pci_top_sysfs_ops = {
	.show = pci_top_type_show,
};

static const struct kobj_type uv_pci_top_attr_type = {
	.release	= uv_pci_top_release,
	.sysfs_ops	= &uv_pci_top_sysfs_ops,
};

static int init_pci_top_obj(struct uv_pci_top_obj *top_obj, char *line)
{
	char *start;
	char type[11], location[14], ppb_addr[15];
	int str_cnt, ret;
	unsigned int tmp_match[2];

	// Minimum line length
	if (strlen(line) < 36)
		return -EINVAL;

	//Line must match format "pcibus %4x:%2x" to be valid
	str_cnt = sscanf(line, "pcibus %4x:%2x", &tmp_match[0], &tmp_match[1]);
	if (str_cnt < 2)
		return -EINVAL;

	/* Connect pcibus to segment:bus number with '_'
	 * to concatenate name tokens.
	 * pcibus 0000:00 ... -> pcibus_0000:00 ...
	 */
	line[6] = '_';

	/* Null terminate after the concatencated name tokens
	 * to produce kobj name string.
	 */
	line[14] = '\0';

	// Use start to index after name tokens string for remainder of line info.
	start = &line[15];

	top_obj->iio_stack = -1;
	top_obj->slot = -1;

	/* r001i01b00h0 BASE IO (IIO Stack 0)
	 * r001i01b00h1 PCIe IO (IIO Stack 1)
	 * r001i01b03h1 PCIe SLOT
	 * r001i01b00h0 NODE IO
	 * r001i01b00h0 Riser
	 * (IIO Stack #) may not be present.
	 */
	if (start[0] == 'r') {
		str_cnt = sscanf(start, "%13s %10[^(] %*s %*s %d)",
				location, type, &top_obj->iio_stack);
		if (str_cnt < 2)
			return -EINVAL;
		top_obj->type = kstrdup(type, GFP_KERNEL);
		if (!top_obj->type)
			return -ENOMEM;
		top_obj->location = kstrdup(location, GFP_KERNEL);
		if (!top_obj->location) {
			kfree(top_obj->type);
			return -ENOMEM;
		}
	}
	/* PPB at 0000:80:00.00 (slot 3)
	 * (slot #) may not be present.
	 */
	else if (start[0] == 'P') {
		str_cnt = sscanf(start, "%10s %*s %14s %*s %d)",
				type, ppb_addr, &top_obj->slot);
		if (str_cnt < 2)
			return -EINVAL;
		top_obj->type = kstrdup(type, GFP_KERNEL);
		if (!top_obj->type)
			return -ENOMEM;
		top_obj->ppb_addr = kstrdup(ppb_addr, GFP_KERNEL);
		if (!top_obj->ppb_addr) {
			kfree(top_obj->type);
			return -ENOMEM;
		}
	} else
		return -EINVAL;

	top_obj->kobj.kset = uv_pcibus_kset;

	ret = kobject_init_and_add(&top_obj->kobj, &uv_pci_top_attr_type, NULL, "%s", line);
	if (ret)
		goto err_add_sysfs;

	if (top_obj->type) {
		ret = sysfs_create_file(&top_obj->kobj, &uv_pci_type_attribute.attr);
		if (ret)
			goto err_add_sysfs;
	}
	if (top_obj->location) {
		ret = sysfs_create_file(&top_obj->kobj, &uv_pci_location_attribute.attr);
		if (ret)
			goto err_add_sysfs;
	}
	if (top_obj->iio_stack >= 0) {
		ret = sysfs_create_file(&top_obj->kobj, &uv_pci_iio_stack_attribute.attr);
		if (ret)
			goto err_add_sysfs;
	}
	if (top_obj->ppb_addr) {
		ret = sysfs_create_file(&top_obj->kobj, &uv_pci_ppb_addr_attribute.attr);
		if (ret)
			goto err_add_sysfs;
	}
	if (top_obj->slot >= 0) {
		ret = sysfs_create_file(&top_obj->kobj, &uv_pci_slot_attribute.attr);
		if (ret)
			goto err_add_sysfs;
	}

	kobject_uevent(&top_obj->kobj, KOBJ_ADD);
	return 0;

err_add_sysfs:
	kobject_put(&top_obj->kobj);
	return ret;
}

static int pci_topology_init(void)
{
	char *pci_top_str, *start, *found, *count;
	size_t sz;
	s64 biosr;
	int l = 0, k = 0;
	int len, ret;

	uv_pcibus_kset = kset_create_and_add("pcibuses", NULL, sgi_uv_kobj);
	if (!uv_pcibus_kset)
		return -ENOMEM;

	for (sz = PAGE_SIZE; sz < 16 * PAGE_SIZE; sz += PAGE_SIZE) {
		pci_top_str = kmalloc(sz, GFP_KERNEL);
		if (!pci_top_str) {
			ret = -ENOMEM;
			goto err_pci_top_str;
		}
		biosr = uv_bios_get_pci_topology((u64)sz, (u64 *)pci_top_str);
		if (biosr == BIOS_STATUS_SUCCESS) {
			len = strnlen(pci_top_str, sz);
			for (count = pci_top_str; count < pci_top_str + len; count++) {
				if (*count == '\n')
					l++;
			}
			num_pci_lines = l;

			uv_pci_objs = kzalloc_objs(*uv_pci_objs, num_pci_lines);
			if (!uv_pci_objs) {
				kfree(pci_top_str);
				ret = -ENOMEM;
				goto err_pci_top_str;
			}
			start = pci_top_str;
			while ((found = strsep(&start, "\n")) != NULL) {
				uv_pci_objs[k] = kzalloc_obj(*uv_pci_objs[k]);
				if (!uv_pci_objs[k]) {
					ret = -ENOMEM;
					goto err_pci_obj;
				}
				ret = init_pci_top_obj(uv_pci_objs[k], found);
				if (ret)
					goto err_pci_obj;
				k++;
				if (k == num_pci_lines)
					break;
			}
		}
		kfree(pci_top_str);
		if (biosr == BIOS_STATUS_SUCCESS || biosr == BIOS_STATUS_UNIMPLEMENTED)
			break;
	}

	return 0;
err_pci_obj:
	k--;
	for (; k >= 0; k--)
		kobject_put(&uv_pci_objs[k]->kobj);
	kfree(uv_pci_objs);
	kfree(pci_top_str);
err_pci_top_str:
	kset_unregister(uv_pcibus_kset);
	return ret;
}

static void pci_topology_exit(void)
{
	int k;

	for (k = 0; k < num_pci_lines; k++)
		kobject_put(&uv_pci_objs[k]->kobj);
	kset_unregister(uv_pcibus_kset);
	kfree(uv_pci_objs);
}

static ssize_t partition_id_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%ld\n", sn_partition_id);
}

static ssize_t coherence_id_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%ld\n", sn_coherency_id);
}

static ssize_t uv_type_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", uv_type_string());
}

static ssize_t uv_archtype_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return uv_get_archtype(buf, PAGE_SIZE);
}

static ssize_t uv_hub_type_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0x%x\n", uv_hub_type());
}

static ssize_t uv_hubless_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0x%x\n", uv_get_hubless_system());
}

static ssize_t uv_db_latency_stats_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", latency_stats_enabled);
}

static ssize_t uv_db_latency_stats_store(struct kobject *kobj,
			struct kobj_attribute *attr, const char *buf, size_t count)
{
	int ret, val;

	ret = kstrtoint(buf, 10, &val);
	if (ret < 0)
		return ret;
	if (val == 0) {
		latency_stats_enabled = val;
		return count;
	}
	// can only be enabled on UVX
	if ((val == 1) && (is_uv(UVX))) {
		latency_stats_enabled = val;
		return count;
	}
	return -EINVAL;
}

static ssize_t uv_db_min_latency_stats_show(struct kobject *kobj,
			struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", min_latency_stats_enabled);
}

static ssize_t uv_db_min_latency_stats_store(struct kobject *kobj,
			struct kobj_attribute *attr, const char *buf, size_t count)
{
	int ret, val;

	ret = kstrtoint(buf, 10, &val);
	if (ret < 0)
		return ret;
	if (val == 0) {
		min_latency_stats_enabled = val;
		return count;
	}
	// can only be enabled on UVX > uv2
	if ((val == 1) && (is_uv(UVX)) && (!is_uv(UV2))) {
		min_latency_stats_enabled = val;
		return count;
	}
	return -EINVAL;
}

static struct kobj_attribute partition_id_attr =
	__ATTR(partition_id, 0444, partition_id_show, NULL);
static struct kobj_attribute coherence_id_attr =
	__ATTR(coherence_id, 0444, coherence_id_show, NULL);
static struct kobj_attribute uv_type_attr =
	__ATTR(uv_type, 0444, uv_type_show, NULL);
static struct kobj_attribute uv_archtype_attr =
	__ATTR(archtype, 0444, uv_archtype_show, NULL);
static struct kobj_attribute uv_hub_type_attr =
	__ATTR(hub_type, 0444, uv_hub_type_show, NULL);
static struct kobj_attribute uv_hubless_attr =
	__ATTR(hubless, 0444, uv_hubless_show, NULL);
static struct kobj_attribute uv_db_latency_stats_attr =
	__ATTR(db_latency_stats, 0644, uv_db_latency_stats_show, uv_db_latency_stats_store);
static struct kobj_attribute uv_db_min_latency_stats_attr =
	__ATTR(db_min_latency_stats, 0644, uv_db_min_latency_stats_show,
	       uv_db_min_latency_stats_store);

static struct attribute *base_attrs[] = {
	&partition_id_attr.attr,
	&coherence_id_attr.attr,
	&uv_type_attr.attr,
	&uv_archtype_attr.attr,
	&uv_hub_type_attr.attr,
	&uv_db_latency_stats_attr.attr,
	&uv_db_min_latency_stats_attr.attr,
	NULL,
};

static const struct attribute_group base_attr_group = {
	.attrs = base_attrs
};

static int initial_bios_setup(void)
{
	u64 v;
	s64 biosr;

	biosr = uv_bios_get_master_nasid((u64)sizeof(uv_master_nasid), (u64 *)&uv_master_nasid);
	if (biosr)
		return -EINVAL;

	biosr = uv_bios_get_heapsize((u64)uv_master_nasid, (u64)sizeof(u64), &v);
	if (biosr)
		return -EINVAL;

	uv_biosheap = vmalloc(v);
	if (!uv_biosheap)
		return -ENOMEM;

	biosr = uv_bios_install_heap((u64)uv_master_nasid, v, (u64 *)uv_biosheap);
	if (biosr) {
		vfree(uv_biosheap);
		return -EINVAL;
	}

	biosr = uv_bios_obj_count((u64)uv_master_nasid, sizeof(u64), &v);
	if (biosr) {
		vfree(uv_biosheap);
		return -EINVAL;
	}
	uv_bios_obj_cnt = (int)v;

	return 0;
}

static struct attribute *hubless_base_attrs[] = {
	&partition_id_attr.attr,
	&uv_type_attr.attr,
	&uv_archtype_attr.attr,
	&uv_hubless_attr.attr,
	NULL,
};

static const struct attribute_group hubless_base_attr_group = {
	.attrs = hubless_base_attrs
};


static int __init uv_sysfs_hubless_init(void)
{
	int ret;

	ret = sysfs_create_group(sgi_uv_kobj, &hubless_base_attr_group);
	if (ret) {
		pr_warn("sysfs_create_group hubless_base_attr_group failed\n");
		kobject_put(sgi_uv_kobj);
	}
	return ret;
}

static int __init uv_sysfs_init(void)
{
	int ret = 0;

	if (!is_uv_system() && !uv_get_hubless_system())
		return -ENODEV;

	num_cnodes = uv_num_possible_blades();

	if (!sgi_uv_kobj)
		sgi_uv_kobj = kobject_create_and_add("sgi_uv", firmware_kobj);
	if (!sgi_uv_kobj) {
		pr_warn("kobject_create_and_add sgi_uv failed\n");
		return -EINVAL;
	}

	if (uv_get_hubless_system())
		return uv_sysfs_hubless_init();

	ret = sysfs_create_group(sgi_uv_kobj, &base_attr_group);
	if (ret) {
		pr_warn("sysfs_create_group base_attr_group failed\n");
		goto err_create_group;
	}

	ret = initial_bios_setup();
	if (ret)
		goto err_bios_setup;

	ret = uv_hubs_init();
	if (ret)
		goto err_hubs_init;

	ret = uv_ports_init();
	if (ret)
		goto err_ports_init;

	ret = pci_topology_init();
	if (ret)
		goto err_pci_init;

	ret = uv_dashboards_init();
	if (ret)
		goto err_dashboards_init;

	return 0;

err_dashboards_init:
	pci_topology_exit();
err_pci_init:
	uv_ports_exit();
err_ports_init:
	uv_hubs_exit();
err_hubs_init:
	vfree(uv_biosheap);
err_bios_setup:
	sysfs_remove_group(sgi_uv_kobj, &base_attr_group);
err_create_group:
	kobject_put(sgi_uv_kobj);
	return ret;
}

static void __exit uv_sysfs_hubless_exit(void)
{
	sysfs_remove_group(sgi_uv_kobj, &hubless_base_attr_group);
	kobject_put(sgi_uv_kobj);
}

static void __exit uv_sysfs_exit(void)
{
	if (!is_uv_system()) {
		if (uv_get_hubless_system())
			uv_sysfs_hubless_exit();
		return;
	}

	uv_dashboards_exit();
	pci_topology_exit();
	uv_ports_exit();
	uv_hubs_exit();
	vfree(uv_biosheap);
	sysfs_remove_group(sgi_uv_kobj, &base_attr_group);
	kobject_put(sgi_uv_kobj);
}

#ifndef MODULE
device_initcall(uv_sysfs_init);
#else
module_init(uv_sysfs_init);
#endif
module_exit(uv_sysfs_exit);

MODULE_AUTHOR("Hewlett Packard Enterprise");
MODULE_DESCRIPTION("Sysfs structure for HPE UV systems");
MODULE_LICENSE("GPL");
