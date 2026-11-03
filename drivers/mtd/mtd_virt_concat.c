// SPDX-License-Identifier: GPL-2.0+
/*
 * Virtual concat MTD device driver
 *
 * Copyright (C) 2018 Bernhard Frauendienst
 * Author: Bernhard Frauendienst <kernel@nospam.obeliks.de>
 */

#include <linux/device.h>
#include <linux/mtd/mtd.h>
#include "mtdcore.h"
#include <linux/mtd/partitions.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/slab.h>
#include <linux/mtd/concat.h>

#define CONCAT_PROP "part-concat-next"
#define CONCAT_POSTFIX "concat"
#define MIN_DEV_PER_CONCAT 1

static LIST_HEAD(concat_node_list);

/**
 * struct mtd_virt_concat_node - components of a concatenation
 * @head: List handle
 * @count: Number of nodes
 * @nodes: Pointer to the nodes (partitions) to concatenate
 * @concat: Parts found so far: subdev[i] is the partition of nodes[i], or NULL.
 *          Each holds a reference to its part.
 * @vdev: The concatenated device, if it is registered
 */
struct mtd_virt_concat_node {
	struct list_head head;
	unsigned int count;
	struct mtd_concat *concat;
	struct mtd_virt_concat_dev *vdev;
	struct device_node *nodes[] __counted_by(count);
};

/**
 * struct mtd_virt_concat_dev - A concatenated device
 * @mtd: The device, from mtd_concat_create()
 * @refs: One for the registration and one for each user of the device
 * @num_parts: Number of entries in @parts
 * @parts: The parts of the device, each holding a reference to its part
 */
struct mtd_virt_concat_dev {
	struct mtd_info *mtd;
	struct kref refs;
	unsigned int num_parts;
	struct mtd_info *parts[] __counted_by(num_parts);
};

/**
 * mtd_is_part_concat - Check if the device is already part
 *                       of a concatenated device
 * @dev:        pointer to 'device_node'
 *
 * Return: true if the device is already part of a concatenation,
 *         false otherwise.
 */
static bool mtd_is_part_concat(struct device_node *dev)
{
	struct mtd_virt_concat_node *item;
	int idx;

	list_for_each_entry(item, &concat_node_list, head) {
		for (idx = 0; idx < item->count; idx++) {
			if (item->nodes[idx] == dev)
				return true;
		}
	}
	return false;
}

/*
 * A part is never registered on its own, so its refcnt, which the MTD core
 * only uses for registered devices, counts the concat item and the
 * concatenated devices that hold it. A part can outlive its master's
 * unregistration in a concatenated device that is still in use.
 */
static void mtd_virt_concat_free_part(struct kref *refcnt)
{
	struct mtd_info *part = container_of(refcnt, struct mtd_info, refcnt);

	kfree(part->name);
	kfree(part);
}

static void mtd_virt_concat_put_part(struct mtd_info *part)
{
	kref_put(&part->refcnt, mtd_virt_concat_free_part);
}

static void mtd_virt_concat_release(struct kref *refs)
{
	struct mtd_virt_concat_dev *vdev =
		container_of(refs, struct mtd_virt_concat_dev, refs);
	unsigned int i;

	kfree(vdev->mtd->name);
	mtd_concat_destroy(vdev->mtd);
	for (i = 0; i < vdev->num_parts; i++)
		mtd_virt_concat_put_part(vdev->parts[i]);
	kfree(vdev);
}

/*
 * A concatenated device has no parent, so it is its own master: the MTD core
 * calls these for each of its users, the last _put_device() after it is done
 * with the device.
 */
static int mtd_virt_concat_get_device(struct mtd_info *mtd)
{
	struct mtd_virt_concat_dev *vdev = mtd->priv;

	kref_get(&vdev->refs);
	return 0;
}

static void mtd_virt_concat_put_device(struct mtd_info *mtd)
{
	struct mtd_virt_concat_dev *vdev = mtd->priv;

	kref_put(&vdev->refs, mtd_virt_concat_release);
}

/* Unregister the concatenated device of @item, if it is registered */
static void mtd_virt_concat_unregister(struct mtd_virt_concat_node *item)
{
	struct mtd_virt_concat_dev *vdev = item->vdev;

	if (vdev) {
		item->vdev = NULL;
		del_mtd_device(vdev->mtd);
		kref_put(&vdev->refs, mtd_virt_concat_release);
	}
}

void mtd_virt_concat_destroy_joins(void)
{
	struct mtd_virt_concat_node *item;
	int idx;

	list_for_each_entry(item, &concat_node_list, head) {
		mtd_virt_concat_unregister(item);
		for (idx = 0; idx < item->count; idx++) {
			if (item->concat->subdev[idx])
				mtd_virt_concat_put_part(item->concat->subdev[idx]);
		}
		kfree(item->concat);
		item->concat = NULL;
	}
}

/**
 * mtd_virt_concat_destroy - Destroy the concats that include partitions of
 *                           an MTD device
 * @mtd:        pointer to 'mtd_info'
 *
 * Called when the master of @mtd is unregistered. Partitions of that master
 * that are part of a concatenation were never registered on their own, so
 * unregister every concat that includes one of them, and free them once no
 * concatenated device that is still in use holds them. The other parts stay
 * with the concat item, which is joined again once all its parts are back.
 *
 * Return: 0.
 */
int mtd_virt_concat_destroy(struct mtd_info *mtd)
{
	struct mtd_info *part, *master = mtd_get_master(mtd);
	struct mtd_virt_concat_node *item;
	struct mtd_concat *concat;
	int idx;

	list_for_each_entry(item, &concat_node_list, head) {
		concat = item->concat;

		for (idx = 0; idx < item->count; idx++) {
			part = concat->subdev[idx];
			if (!part || mtd_get_master(part) != master)
				continue;

			mtd_virt_concat_unregister(item);
			concat->subdev[idx] = NULL;
			concat->num_subdev--;
			mtd_virt_concat_put_part(part);
		}
	}

	return 0;
}

/**
 * mtd_virt_concat_create_item - Create a concat item
 * @parts:        pointer to 'device_node'
 * @count:        number of mtd devices that make up
 *                the concatenated device.
 *
 * Return: 0 on success, -error otherwise.
 */
static int mtd_virt_concat_create_item(struct device_node *parts,
				       unsigned int count)
{
	struct mtd_virt_concat_node *item;
	struct mtd_concat *concat;
	int i;

	for (i = 0; i < (count - 1); i++) {
		if (mtd_is_part_concat(of_parse_phandle(parts, CONCAT_PROP, i)))
			return 0;
	}

	item = kzalloc_flex(*item, nodes, count);
	if (!item)
		return -ENOMEM;

	item->count = count;

	/*
	 * The partition in which "part-concat-next" property
	 * is defined is the first device in the list of concat
	 * devices.
	 */
	item->nodes[0] = parts;

	for (i = 1; i < count; i++)
		item->nodes[i] = of_parse_phandle(parts, CONCAT_PROP, (i - 1));

	concat = kzalloc_flex(*concat, subdev, count);
	if (!concat) {
		kfree(item);
		return -ENOMEM;
	}

	item->concat = concat;

	list_add_tail(&item->head, &concat_node_list);

	return 0;
}

void mtd_virt_concat_destroy_items(void)
{
	struct mtd_virt_concat_node *item, *temp;
	int i;

	list_for_each_entry_safe(item, temp, &concat_node_list, head) {
		list_del(&item->head);
		for (i = 0; i < item->count; i++)
			of_node_put(item->nodes[i]);

		kfree(item);
	}
}

/**
 * mtd_virt_concat_add - Add a mtd device to the concat list
 * @mtd:        pointer to 'mtd_info'
 *
 * Return: true on success, false otherwise.
 */
bool mtd_virt_concat_add(struct mtd_info *mtd)
{
	struct mtd_virt_concat_node *item;
	struct mtd_concat *concat;
	int idx;

	list_for_each_entry(item, &concat_node_list, head) {
		concat = item->concat;
		for (idx = 0; idx < item->count; idx++) {
			if (item->nodes[idx] == mtd->dev.of_node) {
				if (concat->subdev[idx])
					return false;
				kref_init(&mtd->refcnt);
				concat->subdev[idx] = mtd;
				concat->num_subdev++;
				return true;
			}
		}
	}
	return false;
}

/**
 * mtd_virt_concat_node_create - List all the concatenations found in DT
 *
 * Return: 0 on success, -error otherwise.
 */
int mtd_virt_concat_node_create(void)
{
	struct device_node *parts = NULL;
	int ret = 0, count = 0;

	/* List all the concatenations found in DT */
	do {
		parts = of_find_node_with_property(parts, CONCAT_PROP);
		if (!of_device_is_available(parts))
			continue;

		if (mtd_is_part_concat(parts))
			continue;

		count = of_count_phandle_with_args(parts, CONCAT_PROP, NULL);
		if (count < MIN_DEV_PER_CONCAT)
			continue;

		/*
		 * The partition in which "part-concat-next" property is defined
		 * is also part of the concat device, so increament count by 1.
		 */
		count++;

		ret = mtd_virt_concat_create_item(parts, count);
		if (ret) {
			of_node_put(parts);
			goto destroy_items;
		}
	} while (parts);

	return ret;

destroy_items:
	mtd_virt_concat_destroy_items();

	return ret;
}

/**
 * mtd_virt_concat_create_join - Create and register the concatenated
 *                                 MTD device.
 *
 * Return: 0 on success, -error otherwise.
 */
int mtd_virt_concat_create_join(void)
{
	struct mtd_virt_concat_node *item;
	struct mtd_virt_concat_dev *vdev;
	struct mtd_concat *concat;
	struct mtd_info *mtd;
	ssize_t name_sz;
	int ret, idx;
	char *name;

	list_for_each_entry(item, &concat_node_list, head) {
		concat = item->concat;
		/*
		 * Check if item->count != concat->num_subdev, it indicates
		 * that the MTD information for all devices included in the
		 * concatenation are not handy, concat MTD device can't be
		 * created hence switch to next concat device.
		 */
		if (item->count != concat->num_subdev || item->vdev) {
			continue;
		} else {
			/* Calculate the legth of the name of the virtual device */
			for (idx = 0, name_sz = 0; idx < concat->num_subdev; idx++)
				name_sz += (strlen(concat->subdev[idx]->name) + 1);
			name_sz += strlen(CONCAT_POSTFIX);
			name = kmalloc(name_sz + 1, GFP_KERNEL);
			if (!name)
				return -ENOMEM;

			ret = 0;
			for (idx = 0; idx < concat->num_subdev; idx++) {
				ret += sprintf((name + ret), "%s-",
					       concat->subdev[idx]->name);
			}
			sprintf((name + ret), CONCAT_POSTFIX);

			vdev = kzalloc_flex(*vdev, parts, item->count);
			if (!vdev) {
				kfree(name);
				return -ENOMEM;
			}
			vdev->num_parts = item->count;

			mtd = mtd_concat_create(concat->subdev, concat->num_subdev, name);
			if (!mtd) {
				kfree(vdev);
				kfree(name);
				return -ENXIO;
			}
			/* Arbitrary set the first device as parent */
			mtd->dev = concat->subdev[0]->dev;
			mtd->priv = vdev;
			mtd->_get_device = mtd_virt_concat_get_device;
			mtd->_put_device = mtd_virt_concat_put_device;
			vdev->mtd = mtd;
			kref_init(&vdev->refs);
			for (idx = 0; idx < item->count; idx++) {
				vdev->parts[idx] = concat->subdev[idx];
				kref_get(&vdev->parts[idx]->refcnt);
			}

			/* Add the mtd device */
			ret = add_mtd_device(mtd);
			if (ret) {
				kref_put(&vdev->refs, mtd_virt_concat_release);
				return ret;
			}
			item->vdev = vdev;
		}
	}

	return 0;
}
