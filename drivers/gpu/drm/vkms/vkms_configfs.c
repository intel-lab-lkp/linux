// SPDX-License-Identifier: GPL-2.0+
#include <linux/cleanup.h>
#include <linux/configfs.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <drm/drm_fourcc.h>

#include "vkms_drv.h"
#include "vkms_config.h"
#include "vkms_configfs.h"
#include "vkms_connector.h"

/**
 * VKMS_SUPPORTED_COLOR_ENCODINGS - Bitmask of all supported color encodings in VKMS
 */
#define VKMS_SUPPORTED_COLOR_ENCODINGS (	\
	BIT(DRM_COLOR_YCBCR_BT601) |		\
	BIT(DRM_COLOR_YCBCR_BT709) |		\
	BIT(DRM_COLOR_YCBCR_BT2020))

/**
 * VKMS_SUPPORTED_COLOR_RANGES - Bitmask of all supported color ranges in VKMS
 */
#define VKMS_SUPPORTED_COLOR_RANGES (		\
	BIT(DRM_COLOR_YCBCR_LIMITED_RANGE) |	\
	BIT(DRM_COLOR_YCBCR_FULL_RANGE))

/* To avoid registering configfs more than once or unregistering on error */
static bool is_configfs_registered;

/**
 * struct vkms_configfs_device - Configfs representation of a VKMS device
 *
 * @group: Top level configuration group that represents a VKMS device.
 * Initialized when a new directory is created under "/config/vkms/"
 * @planes_group: Default subgroup of @group at "/config/vkms/planes"
 * @crtcs_group: Default subgroup of @group at "/config/vkms/crtcs"
 * @encoders_group: Default subgroup of @group at "/config/vkms/encoders"
 * @connectors_group: Default subgroup of @group at "/config/vkms/connectors"
 * @config: Configuration of the VKMS device. Its @lock field protects it
 * against concurrent access
 * @enabled: The device is created or destroyed when this option changes
 */
struct vkms_configfs_device {
	struct config_group group;
	struct config_group planes_group;
	struct config_group crtcs_group;
	struct config_group encoders_group;
	struct config_group connectors_group;

	struct vkms_config *config;
	bool enabled;
};

/**
 * struct vkms_configfs_plane - Configfs representation of a plane
 *
 * @group: Top level configuration group that represents a plane.
 * Initialized when a new directory is created under "/config/vkms/planes"
 * @possible_crtcs_group: Default subgroup of @group at "plane/possible_crtcs"
 * @dev: The vkms_configfs_device this plane belongs to
 * @config: Configuration of the VKMS plane
 */
struct vkms_configfs_plane {
	struct config_group group;
	struct config_group possible_crtcs_group;
	struct vkms_configfs_device *dev;
	struct vkms_config_plane *config;
};

/**
 * struct vkms_configfs_crtc - Configfs representation of a CRTC
 *
 * @group: Top level configuration group that represents a CRTC.
 * Initialized when a new directory is created under "/config/vkms/crtcs"
 * @dev: The vkms_configfs_device this CRTC belongs to
 * @config: Configuration of the VKMS CRTC
 */
struct vkms_configfs_crtc {
	struct config_group group;
	struct vkms_configfs_device *dev;
	struct vkms_config_crtc *config;
};

/**
 * struct vkms_configfs_encoder - Configfs representation of a encoder
 *
 * @group: Top level configuration group that represents a encoder.
 * Initialized when a new directory is created under "/config/vkms/encoders"
 * @possible_crtcs_group: Default subgroup of @group at "encoder/possible_crtcs"
 * @dev: The vkms_configfs_device this encoder belongs to
 * @config: Configuration of the VKMS encoder
 */
struct vkms_configfs_encoder {
	struct config_group group;
	struct config_group possible_crtcs_group;
	struct vkms_configfs_device *dev;
	struct vkms_config_encoder *config;
};

/**
 * struct vkms_configfs_connector - Configfs representation of a connector
 *
 * @group: Top level configuration group that represents a connector.
 * Initialized when a new directory is created under "/config/vkms/connectors"
 * @possible_encoders_group: Default subgroup of @group at
 * "connector/possible_encoders"
 * @parent_group: Default subgroup of @group at "connector/parent"
 * @dev: The vkms_configfs_device this connector belongs to
 * @config: Configuration of the VKMS connector
 */
struct vkms_configfs_connector {
	struct config_group group;
	struct config_group possible_encoders_group;
	struct config_group parent_group;
	struct vkms_configfs_device *dev;
	struct vkms_config_connector *config;
};

#define device_item_to_vkms_configfs_device(item) \
	container_of(to_config_group((item)), struct vkms_configfs_device, \
		     group)

#define child_group_to_vkms_configfs_device(group) \
	device_item_to_vkms_configfs_device((&(group)->cg_item)->ci_parent)

#define plane_item_to_vkms_configfs_plane(item) \
	container_of(to_config_group((item)), struct vkms_configfs_plane, group)

#define plane_possible_crtcs_item_to_vkms_configfs_plane(item) \
	container_of(to_config_group((item)), struct vkms_configfs_plane, \
		     possible_crtcs_group)

#define crtc_item_to_vkms_configfs_crtc(item) \
	container_of(to_config_group((item)), struct vkms_configfs_crtc, group)

#define encoder_item_to_vkms_configfs_encoder(item) \
	container_of(to_config_group((item)), struct vkms_configfs_encoder, \
		     group)

#define encoder_possible_crtcs_item_to_vkms_configfs_encoder(item) \
	container_of(to_config_group((item)), struct vkms_configfs_encoder, \
		     possible_crtcs_group)

#define connector_item_to_vkms_configfs_connector(item) \
	container_of(to_config_group((item)), struct vkms_configfs_connector, \
		     group)

#define connector_possible_encoders_item_to_vkms_configfs_connector(item) \
	container_of(to_config_group((item)), struct vkms_configfs_connector, \
		     possible_encoders_group)

#define connector_parent_item_to_vkms_configfs_connector(item) \
	container_of(to_config_group((item)), struct vkms_configfs_connector, \
		     parent_group)

static ssize_t crtc_writeback_show(struct config_item *item, char *page)
{
	struct vkms_configfs_crtc *crtc;
	bool writeback;

	crtc = crtc_item_to_vkms_configfs_crtc(item);

	scoped_guard(mutex, &crtc->dev->config->lock)
		writeback = vkms_config_crtc_get_writeback(crtc->config);

	return sprintf(page, "%d\n", writeback);
}

static ssize_t crtc_writeback_store(struct config_item *item, const char *page,
				    size_t count)
{
	struct vkms_configfs_crtc *crtc;
	bool writeback;

	crtc = crtc_item_to_vkms_configfs_crtc(item);

	if (kstrtobool(page, &writeback))
		return -EINVAL;

	scoped_guard(mutex, &crtc->dev->config->lock) {
		if (crtc->dev->enabled)
			return -EBUSY;

		vkms_config_crtc_set_writeback(crtc->config, writeback);
	}

	return (ssize_t)count;
}

CONFIGFS_ATTR(crtc_, writeback);

static struct configfs_attribute *crtc_item_attrs[] = {
	&crtc_attr_writeback,
	NULL,
};

static void crtc_release(struct config_item *item)
{
	struct vkms_configfs_crtc *crtc;
	struct mutex *lock;

	crtc = crtc_item_to_vkms_configfs_crtc(item);
	lock = &crtc->dev->config->lock;

	scoped_guard(mutex, lock) {
		vkms_config_destroy_crtc(crtc->dev->config, crtc->config);
		kfree(crtc);
	}
}

static struct configfs_item_operations crtc_item_operations = {
	.release	= &crtc_release,
};

static const struct config_item_type crtc_item_type = {
	.ct_attrs	= crtc_item_attrs,
	.ct_item_ops	= &crtc_item_operations,
	.ct_owner	= THIS_MODULE,
};

static struct config_group *make_crtc_group(struct config_group *group,
					    const char *name)
{
	struct vkms_configfs_device *dev;
	struct vkms_configfs_crtc *crtc;
	int ret;

	dev = child_group_to_vkms_configfs_device(group);

	scoped_guard(mutex, &dev->config->lock) {
		if (dev->enabled)
			return ERR_PTR(-EBUSY);

		crtc = kzalloc_obj(*crtc);
		if (!crtc)
			return ERR_PTR(-ENOMEM);

		crtc->dev = dev;

		crtc->config = vkms_config_create_crtc(dev->config);
		if (IS_ERR(crtc->config)) {
			ret = PTR_ERR(crtc->config);
			kfree(crtc);
			return ERR_PTR(ret);
		}

		config_group_init_type_name(&crtc->group, name, &crtc_item_type);
	}

	return &crtc->group;
}

static struct configfs_group_operations crtcs_group_operations = {
	.make_group	= &make_crtc_group,
};

static const struct config_item_type crtc_group_type = {
	.ct_group_ops	= &crtcs_group_operations,
	.ct_owner	= THIS_MODULE,
};

static int plane_possible_crtcs_allow_link(struct config_item *src,
					   struct config_item *target)
{
	struct vkms_configfs_plane *plane;
	struct vkms_configfs_crtc *crtc;
	int ret;

	if (target->ci_type != &crtc_item_type)
		return -EINVAL;

	plane = plane_possible_crtcs_item_to_vkms_configfs_plane(src);
	crtc = crtc_item_to_vkms_configfs_crtc(target);

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		ret = vkms_config_plane_attach_crtc(plane->config, crtc->config);
	}

	return ret;
}

static void plane_possible_crtcs_drop_link(struct config_item *src,
					   struct config_item *target)
{
	struct vkms_configfs_plane *plane;
	struct vkms_configfs_crtc *crtc;

	plane = plane_possible_crtcs_item_to_vkms_configfs_plane(src);
	crtc = crtc_item_to_vkms_configfs_crtc(target);

	scoped_guard(mutex, &plane->dev->config->lock)
		vkms_config_plane_detach_crtc(plane->config, crtc->config);
}

static struct configfs_item_operations plane_possible_crtcs_item_operations = {
	.allow_link	= plane_possible_crtcs_allow_link,
	.drop_link	= plane_possible_crtcs_drop_link,
};

static const struct config_item_type plane_possible_crtcs_group_type = {
	.ct_item_ops	= &plane_possible_crtcs_item_operations,
	.ct_owner	= THIS_MODULE,
};

static ssize_t plane_type_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;
	enum drm_plane_type type;

	plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock)
		type = vkms_config_plane_get_type(plane->config);

	return sprintf(page, "%u\n", type);
}

static ssize_t plane_type_store(struct config_item *item, const char *page,
				size_t count)
{
	struct vkms_configfs_plane *plane;
	enum drm_plane_type type;

	plane = plane_item_to_vkms_configfs_plane(item);

	if (kstrtouint(page, 10, &type))
		return -EINVAL;

	if (type != DRM_PLANE_TYPE_OVERLAY && type != DRM_PLANE_TYPE_PRIMARY &&
	    type != DRM_PLANE_TYPE_CURSOR)
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_type(plane->config, type);
	}

	return (ssize_t)count;
}

static ssize_t plane_supported_rotations_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int plane_supported_rotations;

	scoped_guard(mutex, &plane->dev->config->lock)
		plane_supported_rotations = vkms_config_plane_get_supported_rotations(plane->config);

	return sprintf(page, "%u\n", plane_supported_rotations);
}

static ssize_t plane_supported_rotations_store(struct config_item *item,
					       const char *page, size_t count)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	int ret;
	unsigned int val = 0;

	ret = kstrtouint(page, 0, &val);
	if (ret)
		return ret;

	/* Should be a supported value */
	if (val & ~(DRM_MODE_ROTATE_MASK | DRM_MODE_REFLECT_MASK))
		return -EINVAL;
	/* Should at least provide one rotation */
	if (!(val & DRM_MODE_ROTATE_MASK))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_supported_rotations(plane->config, val);
	}

	return count;
}

static ssize_t plane_default_rotation_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int plane_default_rotation;

	scoped_guard(mutex, &plane->dev->config->lock) {
		plane_default_rotation = vkms_config_plane_get_default_rotation(plane->config);
	}

	return sprintf(page, "%u\n", plane_default_rotation);
}

static ssize_t plane_default_rotation_store(struct config_item *item,
					    const char *page, size_t count)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	int ret;
	unsigned int val = 0;

	ret = kstrtouint(page, 0, &val);
	if (ret)
		return ret;

	/* Should be a supported value */
	if (val & ~(DRM_MODE_ROTATE_MASK | DRM_MODE_REFLECT_MASK))
		return -EINVAL;

	/* Should contain exactly one rotation */
	if (!is_power_of_2(val & DRM_MODE_ROTATE_MASK))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_default_rotation(plane->config, val);
	}

	return count;
}

static ssize_t plane_supported_color_ranges_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int supported_color_ranges;

	scoped_guard(mutex, &plane->dev->config->lock)
		supported_color_ranges = vkms_config_plane_get_supported_color_ranges(plane->config);

	return sprintf(page, "%u\n", supported_color_ranges);
}

static ssize_t plane_supported_color_ranges_store(struct config_item *item,
						  const char *page, size_t count)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	int ret;
	unsigned int val = 0;

	ret = kstrtouint(page, 0, &val);
	if (ret)
		return ret;

	/* Should be a supported value */
	if (val & ~VKMS_SUPPORTED_COLOR_RANGES)
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_supported_color_ranges(plane->config, val);
	}

	return count;
}

static ssize_t plane_default_color_range_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int default_color_range;

	scoped_guard(mutex, &plane->dev->config->lock)
		default_color_range = vkms_config_plane_get_default_color_range(plane->config);

	return sprintf(page, "%lu\n", BIT(default_color_range));
}

static ssize_t plane_default_color_range_store(struct config_item *item,
					       const char *page, size_t count)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int val;
	int ret = 0;

	ret = kstrtouint(page, 0, &val);
	if (ret)
		return ret;

	/* Should be a supported value */
	if (val & ~VKMS_SUPPORTED_COLOR_RANGES)
		return -EINVAL;

	if (!is_power_of_2(val))
		return -EINVAL;

	/* Convert bit position to the proper enum value */
	val = ffs(val) + DRM_COLOR_YCBCR_LIMITED_RANGE - 1;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_default_color_range(plane->config, val);
	}

	return count;
}

static ssize_t plane_supported_color_encodings_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int supported_color_encodings;

	scoped_guard(mutex, &plane->dev->config->lock)
		supported_color_encodings = vkms_config_plane_get_supported_color_encodings(plane->config);

	return sprintf(page, "%u\n", supported_color_encodings);
}

static ssize_t plane_supported_color_encodings_store(struct config_item *item,
						     const char *page, size_t count)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	int ret;
	unsigned int val = 0;

	ret = kstrtouint(page, 0, &val);
	if (ret)
		return ret;

	/* Should be a supported value */
	if (val & ~(VKMS_SUPPORTED_COLOR_ENCODINGS))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_supported_color_encodings(plane->config, val);
	}

	return count;
}

static ssize_t plane_default_color_encoding_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	unsigned int default_color_encoding;

	scoped_guard(mutex, &plane->dev->config->lock)
		default_color_encoding = BIT(vkms_config_plane_get_default_color_encoding(plane->config));

	return sprintf(page, "%u\n", default_color_encoding);
}

static ssize_t plane_default_color_encoding_store(struct config_item *item,
						  const char *page, size_t count)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);
	int ret;
	unsigned int val = 0;

	ret = kstrtouint(page, 0, &val);
	if (ret)
		return ret;

	/* Should be a supported value */
	if (val & ~VKMS_SUPPORTED_COLOR_ENCODINGS)
		return -EINVAL;

	/* Ensure val is a single bit set */
	if (!is_power_of_2(val))
		return -EINVAL;

	/* Convert bit position to the proper enum value */
	val = __ffs(val) + DRM_COLOR_YCBCR_BT601;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_default_color_encoding(plane->config, val);
	}

	return count;
}

static ssize_t plane_supported_formats_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;

	plane = plane_item_to_vkms_configfs_plane(item);

	page[0] = '\0';

	scoped_guard(mutex, &plane->dev->config->lock) {
		u32 *formats = vkms_config_plane_get_supported_formats(plane->config);

		for (int i = 0;
		     i < vkms_config_plane_get_supported_formats_count(plane->config);
		     i++) {
			char tmp[6] = { 0 };
			u32 format = formats[i];
			const ssize_t ret = snprintf(tmp, ARRAY_SIZE(tmp), "%c%c%c%c\n",
							     (char)(format >> 0), (char)(format >> 8),
							     (char)(format >> 16), (char)(format >> 24));
			if (ret < 0)
				return ret;
			/*
			 * Limitation of ConfigFS attributes: an attribute can't be
			 * bigger than PAGE_SIZE, so bail out with -ENOMEM if this
			 * plane supports too many formats (more than ≈1000).
			 */
			if (ret + strlen(page) > PAGE_SIZE - 1)
				return -ENOMEM;
			strncat(page, tmp, ARRAY_SIZE(tmp));
		}
	}

	return strlen(page);
}

static ssize_t plane_supported_formats_store(struct config_item *item,
					     const char *page, size_t count)
{
	struct vkms_configfs_plane *plane;
	ssize_t ret_count = count;
	int ret = 0;

	plane = plane_item_to_vkms_configfs_plane(item);

	count = strlen(strim((char *)page));

	if (count < 2 || count > 5)
		return -EINVAL;

	if (page[0] != '+' && page[0] != '-')
		return -EINVAL;

	if (page[1] == '*' && count != 2)
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		char fmt[4] = { ' ', ' ', ' ', ' ' };
		u32 fourcc;

		memcpy(fmt, &page[1], min(count - 1, 4));

		fourcc = fourcc_code(fmt[0], fmt[1], fmt[2], fmt[3]);

		if (page[0] == '+' && page[1] == '*')
			ret = vkms_config_plane_add_all_formats(plane->config);
		else if (page[0] == '-' && page[1] == '*')
			vkms_config_plane_remove_all_formats(plane->config);
		else if (page[0] == '+')
			ret = vkms_config_plane_add_format(plane->config, fourcc);
		else if (page[0] == '-')
			vkms_config_plane_remove_format(plane->config, fourcc);

		if (ret)
			return ret;
	}

	return (ssize_t)ret_count;
}

static ssize_t plane_zpos_enabled_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;
	bool enabled;

	plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock)
		enabled = vkms_config_plane_get_zpos_enabled(plane->config);

	return sprintf(page, "%d\n", enabled);
}

static ssize_t plane_zpos_enabled_store(struct config_item *item, const char *page,
					size_t count)
{
	struct vkms_configfs_plane *plane;
	bool enabled;

	plane = plane_item_to_vkms_configfs_plane(item);

	if (kstrtobool(page, &enabled))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_zpos_enabled(plane->config, enabled);
	}

	return (ssize_t)count;
}

static ssize_t plane_zpos_mutable_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;
	bool mutable;

	plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock)
		mutable = vkms_config_plane_get_zpos_mutable(plane->config);

	return sprintf(page, "%d\n", mutable);
}

static ssize_t plane_zpos_mutable_store(struct config_item *item, const char *page,
					size_t count)
{
	struct vkms_configfs_plane *plane;
	bool mutable;

	plane = plane_item_to_vkms_configfs_plane(item);

	if (kstrtobool(page, &mutable))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_zpos_mutable(plane->config, mutable);
	}

	return (ssize_t)count;
}

static ssize_t plane_zpos_initial_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;
	unsigned int initial;

	plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock)
		initial = vkms_config_plane_get_zpos_initial(plane->config);

	return sprintf(page, "%u\n", initial);
}

static ssize_t plane_zpos_initial_store(struct config_item *item, const char *page,
					size_t count)
{
	struct vkms_configfs_plane *plane;
	unsigned int initial;

	plane = plane_item_to_vkms_configfs_plane(item);

	if (kstrtouint(page, 10, &initial))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_zpos_initial(plane->config, initial);
	}

	return (ssize_t)count;
}

static ssize_t plane_zpos_min_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;
	unsigned int min;

	plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock)
		min = vkms_config_plane_get_zpos_min(plane->config);

	return sprintf(page, "%u\n", min);
}

static ssize_t plane_zpos_min_store(struct config_item *item, const char *page,
				    size_t count)
{
	struct vkms_configfs_plane *plane;
	unsigned int min;

	plane = plane_item_to_vkms_configfs_plane(item);

	if (kstrtouint(page, 10, &min))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_zpos_min(plane->config, min);
	}

	return (ssize_t)count;
}

static ssize_t plane_zpos_max_show(struct config_item *item, char *page)
{
	struct vkms_configfs_plane *plane;
	unsigned int max;

	plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock)
		max = vkms_config_plane_get_zpos_max(plane->config);

	return sprintf(page, "%u\n", max);
}

static ssize_t plane_zpos_max_store(struct config_item *item, const char *page,
				    size_t count)
{
	struct vkms_configfs_plane *plane;
	unsigned int max;

	plane = plane_item_to_vkms_configfs_plane(item);

	if (kstrtouint(page, 10, &max))
		return -EINVAL;

	scoped_guard(mutex, &plane->dev->config->lock) {
		if (plane->dev->enabled)
			return -EBUSY;

		vkms_config_plane_set_zpos_max(plane->config, max);
	}

	return (ssize_t)count;
}

CONFIGFS_ATTR(plane_, type);
CONFIGFS_ATTR(plane_, supported_rotations);
CONFIGFS_ATTR(plane_, default_rotation);
CONFIGFS_ATTR(plane_, supported_color_ranges);
CONFIGFS_ATTR(plane_, default_color_range);
CONFIGFS_ATTR(plane_, supported_color_encodings);
CONFIGFS_ATTR(plane_, default_color_encoding);
CONFIGFS_ATTR(plane_, supported_formats);
CONFIGFS_ATTR(plane_, zpos_enabled);
CONFIGFS_ATTR(plane_, zpos_mutable);
CONFIGFS_ATTR(plane_, zpos_initial);
CONFIGFS_ATTR(plane_, zpos_min);
CONFIGFS_ATTR(plane_, zpos_max);

static struct configfs_attribute *plane_item_attrs[] = {
	&plane_attr_type,
	&plane_attr_supported_rotations,
	&plane_attr_default_rotation,
	&plane_attr_supported_color_ranges,
	&plane_attr_default_color_range,
	&plane_attr_supported_color_encodings,
	&plane_attr_default_color_encoding,
	&plane_attr_supported_formats,
	&plane_attr_zpos_enabled,
	&plane_attr_zpos_mutable,
	&plane_attr_zpos_initial,
	&plane_attr_zpos_min,
	&plane_attr_zpos_max,
	NULL,
};

static void plane_release(struct config_item *item)
{
	struct vkms_configfs_plane *plane = plane_item_to_vkms_configfs_plane(item);

	scoped_guard(mutex, &plane->dev->config->lock) {
		vkms_config_destroy_plane(plane->config);
		kfree(plane);
	}
}

static struct configfs_item_operations plane_item_operations = {
	.release	= &plane_release,
};

static const struct config_item_type plane_item_type = {
	.ct_attrs	= plane_item_attrs,
	.ct_item_ops	= &plane_item_operations,
	.ct_owner	= THIS_MODULE,
};

static struct config_group *make_plane_group(struct config_group *group,
					     const char *name)
{
	struct vkms_configfs_device *dev;
	struct vkms_configfs_plane *plane;
	int ret;

	dev = child_group_to_vkms_configfs_device(group);

	scoped_guard(mutex, &dev->config->lock) {
		if (dev->enabled)
			return ERR_PTR(-EBUSY);

		plane = kzalloc_obj(*plane);
		if (!plane)
			return ERR_PTR(-ENOMEM);

		plane->dev = dev;

		plane->config = vkms_config_create_plane(dev->config);
		if (IS_ERR(plane->config)) {
			ret = PTR_ERR(plane->config);
			kfree(plane);
			return ERR_PTR(ret);
		}

		ret = vkms_config_plane_set_name(plane->config, name, strlen(name));
		if (ret) {
			vkms_config_destroy_plane(plane->config);
			kfree(plane);
			return ERR_PTR(ret);
		}

		config_group_init_type_name(&plane->group, name, &plane_item_type);

		config_group_init_type_name(&plane->possible_crtcs_group,
					    "possible_crtcs",
					    &plane_possible_crtcs_group_type);
		configfs_add_default_group(&plane->possible_crtcs_group,
					   &plane->group);
	}

	return &plane->group;
}

static struct configfs_group_operations planes_group_operations = {
	.make_group	= &make_plane_group,
};

static const struct config_item_type plane_group_type = {
	.ct_group_ops	= &planes_group_operations,
	.ct_owner	= THIS_MODULE,
};

static int encoder_possible_crtcs_allow_link(struct config_item *src,
					     struct config_item *target)
{
	struct vkms_configfs_encoder *encoder;
	struct vkms_configfs_crtc *crtc;
	int ret;

	if (target->ci_type != &crtc_item_type)
		return -EINVAL;

	encoder = encoder_possible_crtcs_item_to_vkms_configfs_encoder(src);
	crtc = crtc_item_to_vkms_configfs_crtc(target);

	scoped_guard(mutex, &encoder->dev->config->lock) {
		if (encoder->dev->enabled)
			return -EBUSY;

		ret = vkms_config_encoder_attach_crtc(encoder->config, crtc->config);
	}

	return ret;
}

static void encoder_possible_crtcs_drop_link(struct config_item *src,
					     struct config_item *target)
{
	struct vkms_configfs_encoder *encoder;
	struct vkms_configfs_crtc *crtc;

	encoder = encoder_possible_crtcs_item_to_vkms_configfs_encoder(src);
	crtc = crtc_item_to_vkms_configfs_crtc(target);

	scoped_guard(mutex, &encoder->dev->config->lock)
		vkms_config_encoder_detach_crtc(encoder->config, crtc->config);
}

static struct configfs_item_operations encoder_possible_crtcs_item_operations = {
	.allow_link	= encoder_possible_crtcs_allow_link,
	.drop_link	= encoder_possible_crtcs_drop_link,
};

static const struct config_item_type encoder_possible_crtcs_group_type = {
	.ct_item_ops	= &encoder_possible_crtcs_item_operations,
	.ct_owner	= THIS_MODULE,
};

static void encoder_release(struct config_item *item)
{
	struct vkms_configfs_encoder *encoder;
	struct mutex *lock;

	encoder = encoder_item_to_vkms_configfs_encoder(item);
	lock = &encoder->dev->config->lock;

	scoped_guard(mutex, lock) {
		vkms_config_destroy_encoder(encoder->dev->config, encoder->config);
		kfree(encoder);
	}
}

static struct configfs_item_operations encoder_item_operations = {
	.release	= &encoder_release,
};

static const struct config_item_type encoder_item_type = {
	.ct_item_ops	= &encoder_item_operations,
	.ct_owner	= THIS_MODULE,
};

static struct config_group *make_encoder_group(struct config_group *group,
					       const char *name)
{
	struct vkms_configfs_device *dev;
	struct vkms_configfs_encoder *encoder;
	int ret;

	dev = child_group_to_vkms_configfs_device(group);

	scoped_guard(mutex, &dev->config->lock) {
		if (dev->enabled)
			return ERR_PTR(-EBUSY);

		encoder = kzalloc_obj(*encoder);
		if (!encoder)
			return ERR_PTR(-ENOMEM);

		encoder->dev = dev;

		encoder->config = vkms_config_create_encoder(dev->config);
		if (IS_ERR(encoder->config)) {
			ret = PTR_ERR(encoder->config);
			kfree(encoder);
			return ERR_PTR(ret);
		}

		config_group_init_type_name(&encoder->group, name,
					    &encoder_item_type);

		config_group_init_type_name(&encoder->possible_crtcs_group,
					    "possible_crtcs",
					    &encoder_possible_crtcs_group_type);
		configfs_add_default_group(&encoder->possible_crtcs_group,
					   &encoder->group);
	}

	return &encoder->group;
}

static struct configfs_group_operations encoders_group_operations = {
	.make_group	= &make_encoder_group,
};

static const struct config_item_type encoder_group_type = {
	.ct_group_ops	= &encoders_group_operations,
	.ct_owner	= THIS_MODULE,
};

static ssize_t connector_status_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	enum drm_connector_status status;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock)
		status = vkms_config_connector_get_status(connector->config);

	return sprintf(page, "%u\n", status);
}

static bool connector_is_enabled(struct vkms_config_connector *connector_cfg)
{
	return !connector_cfg->dynamic ||
	       (connector_cfg->dynamic && connector_cfg->enabled);
}

static ssize_t connector_status_store(struct config_item *item,
				      const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	struct vkms_device *vkmsdev;
	enum drm_connector_status status;
	bool trigger_hotplug;

	connector = connector_item_to_vkms_configfs_connector(item);

	if (kstrtouint(page, 10, &status))
		return -EINVAL;

	if (status != connector_status_connected &&
	    status != connector_status_disconnected &&
	    status != connector_status_unknown)
		return -EINVAL;

	scoped_guard(mutex, &connector->dev->config->dev_lock) {
		scoped_guard(mutex, &connector->dev->config->lock) {
			vkms_config_connector_set_status(connector->config, status);

			trigger_hotplug = connector->dev->enabled &&
					  connector_is_enabled(connector->config);
			vkmsdev = connector->dev->config->dev;
		}

		if (trigger_hotplug) {
			if (!vkmsdev)
				return -ENODEV;

			vkms_trigger_connector_hotplug(vkmsdev);
		}
	}

	return (ssize_t)count;
}

static ssize_t connector_type_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	int type;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock) {
		type = vkms_config_connector_get_type(connector->config);
	}

	return sprintf(page, "%u\n", type);
}

static ssize_t connector_type_store(struct config_item *item,
				    const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	int val, ret;

	connector = connector_item_to_vkms_configfs_connector(item);

	ret = kstrtouint(page, 10, &val);

	if (ret)
		return ret;

	switch (val) {
	case DRM_MODE_CONNECTOR_Unknown:
	case DRM_MODE_CONNECTOR_VGA:
	case DRM_MODE_CONNECTOR_DVII:
	case DRM_MODE_CONNECTOR_DVID:
	case DRM_MODE_CONNECTOR_DVIA:
	case DRM_MODE_CONNECTOR_Composite:
	case DRM_MODE_CONNECTOR_SVIDEO:
	case DRM_MODE_CONNECTOR_LVDS:
	case DRM_MODE_CONNECTOR_Component:
	case DRM_MODE_CONNECTOR_9PinDIN:
	case DRM_MODE_CONNECTOR_DisplayPort:
	case DRM_MODE_CONNECTOR_HDMIA:
	case DRM_MODE_CONNECTOR_HDMIB:
	case DRM_MODE_CONNECTOR_TV:
	case DRM_MODE_CONNECTOR_eDP:
	case DRM_MODE_CONNECTOR_VIRTUAL:
	case DRM_MODE_CONNECTOR_DSI:
	case DRM_MODE_CONNECTOR_DPI:
	case DRM_MODE_CONNECTOR_SPI:
	case DRM_MODE_CONNECTOR_USB:
		break;
	default:
		return -EINVAL;
	}

	scoped_guard(mutex, &connector->dev->config->lock) {
		if (connector->dev->enabled && connector_is_enabled(connector->config))
			return -EBUSY;

		vkms_config_connector_set_type(connector->config, val);
	}

	return count;
}

static ssize_t connector_supported_colorspaces_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	int colorspaces;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock)
	colorspaces = vkms_config_connector_get_supported_colorspaces(connector->config);

	return sprintf(page, "%u\n", colorspaces);
}

static ssize_t connector_edid_enabled_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	bool enabled;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock)
		enabled = vkms_config_connector_get_edid_enabled(connector->config);

	return sprintf(page, "%d\n", enabled);
}

static ssize_t connector_edid_enabled_store(struct config_item *item,
					    const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;
	struct vkms_device *vkmsdev;
	bool enabled;
	bool trigger_hotplug;

	connector = connector_item_to_vkms_configfs_connector(item);
	connector_cfg = connector->config;

	if (kstrtobool(page, &enabled))
		return -EINVAL;

	scoped_guard(mutex, &connector->dev->config->dev_lock) {
		scoped_guard(mutex, &connector->dev->config->lock) {
			vkms_config_connector_set_edid_enabled(connector_cfg, enabled);

			trigger_hotplug = connector->dev->enabled &&
				vkms_config_connector_get_status(connector_cfg) !=
				connector_status_disconnected;
			vkmsdev = connector->dev->config->dev;
		}

		if (trigger_hotplug) {
			if (!vkmsdev)
				return -ENODEV;

			vkms_trigger_connector_hotplug(vkmsdev);
		}
	}

	return count;
}

static ssize_t connector_edid_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	ssize_t ret = 0;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock)
	{
		struct vkms_config_edid *edid;
		size_t copy_len;

		/*
		 * Pin the EDID blob while copying it to the userspace page;
		 * the reference keeps the data alive even if it is replaced
		 * concurrently.
		 */
		edid = vkms_config_connector_get_edid(connector->config);
		if (edid && edid->edid_len > 0) {
			copy_len = min_t(size_t, edid->edid_len, PAGE_SIZE);
			memcpy(page, edid->edid, copy_len);
			ret = copy_len;
		}
		vkms_config_edid_put(edid);
	}

	return ret;
}

static ssize_t connector_edid_store(struct config_item *item,
				    const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	struct vkms_device *vkmsdev;
	bool trigger_hotplug = false;
	int ret;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->dev_lock)
	{
		scoped_guard(mutex, &connector->dev->config->lock) {
			ret = vkms_config_connector_set_edid(connector->config, page, count);
			if (ret)
				return ret;

			trigger_hotplug = connector->dev->enabled &&
					  connector_is_enabled(connector->config) &&
					  vkms_config_connector_get_status(connector->config) !=
					  connector_status_disconnected;
			vkmsdev = connector->dev->config->dev;
		}

		if (trigger_hotplug) {
			if (!vkmsdev)
				return -ENODEV;

			vkms_trigger_connector_hotplug(vkmsdev);
		}
	}

	return count;
}

static ssize_t connector_enabled_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	bool enabled;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock)
		enabled = vkms_config_connector_is_enabled(connector->config);

	return sprintf(page, "%d\n", enabled);
}

static ssize_t connector_enabled_store(struct config_item *item,
				       const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;
	struct vkms_device *vkmsdev = NULL;
	struct vkms_config_encoder **encoder_cfgs = NULL;
	unsigned int num_encoders = 0;
	bool enabled, was_enabled;
	struct vkms_connector *to_remove = NULL;

	connector = connector_item_to_vkms_configfs_connector(item);
	connector_cfg = connector->config;

	if (kstrtobool(page, &enabled))
		return -EINVAL;

	scoped_guard(mutex, &connector->dev->config->dev_lock) {
		scoped_guard(mutex, &connector->dev->config->lock) {
			if (!connector->dev->enabled) {
				vkms_config_connector_set_enabled(connector_cfg, enabled);
				return count;
			}

			/* Only dynamic connector can be enabled/disabled at runtime */
			if (!connector_cfg->dynamic)
				return -EBUSY;

			was_enabled = vkms_config_connector_is_enabled(connector_cfg);
			if (was_enabled == enabled)
				return count;

			vkms_config_connector_set_enabled(connector_cfg, enabled);

			if (!vkms_config_is_valid(connector->dev->config)) {
				vkms_config_connector_set_enabled(connector_cfg,
								  was_enabled);
				return -EINVAL;
			}

			if (was_enabled && !enabled) {
				to_remove = connector_cfg->connector;
			} else if (!was_enabled && enabled) {
				/*
				 * Snapshot the possible encoders while still
				 * holding config->lock:
				 * vkms_connector_hot_add() runs without the
				 * lock (it takes mode_config.mutex) and must
				 * not walk the possible_encoders xarray
				 * unlocked, as the configfs link callbacks
				 * mutate it under config->lock.
				 */
				encoder_cfgs = vkms_connector_snapshot_possible_encoders(connector_cfg,
										  &num_encoders);
				if (IS_ERR(encoder_cfgs)) {
					vkms_config_connector_set_enabled(connector_cfg,
									  was_enabled);
					return PTR_ERR(encoder_cfgs);
				}
			}

			vkmsdev = connector->dev->config->dev;
		}

		if (to_remove) {
			if (!vkmsdev)
				return -ENODEV;

			vkms_connector_hot_remove(to_remove);
		} else if (!was_enabled && enabled) {
			struct vkms_connector *conn;

			if (!vkmsdev) {
				scoped_guard(mutex, &connector->dev->config->lock)
					vkms_config_connector_set_enabled(connector_cfg,
									  was_enabled);
				kfree(encoder_cfgs);
				return -ENODEV;
			}

			conn = vkms_connector_hot_add(vkmsdev, connector_cfg,
						      encoder_cfgs, num_encoders);
			kfree(encoder_cfgs);
			if (IS_ERR(conn)) {
				scoped_guard(mutex, &connector->dev->config->lock)
					vkms_config_connector_set_enabled(connector_cfg,
									  was_enabled);
				return PTR_ERR(conn);
			}
			scoped_guard(mutex, &connector->dev->config->lock)
				connector_cfg->connector = conn;
		}
	}

	return count;
}

static ssize_t connector_dynamic_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	bool enabled;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock) {
		enabled = vkms_config_connector_is_dynamic(connector->config);
	}

	return sprintf(page, "%d\n", enabled);
}

static ssize_t connector_dynamic_store(struct config_item *item,
				       const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;
	bool dynamic;

	connector = connector_item_to_vkms_configfs_connector(item);
	connector_cfg = connector->config;

	if (kstrtobool(page, &dynamic))
		return -EINVAL;

	scoped_guard(mutex, &connector->dev->config->lock) {
		// Can't change the dynamic status when the device is activated
		if (connector->dev->enabled)
			return -EBUSY;

		vkms_config_connector_set_dynamic(connector_cfg, dynamic);
	}

	return count;
}

static ssize_t connector_port_id_show(struct config_item *item, char *page)
{
	struct vkms_configfs_connector *connector;
	u8 port_id;

	connector = connector_item_to_vkms_configfs_connector(item);

	scoped_guard(mutex, &connector->dev->config->lock)
		port_id = vkms_config_connector_get_port_id(connector->config);

	return sprintf(page, "%u\n", port_id);
}

static ssize_t connector_port_id_store(struct config_item *item,
				       const char *page, size_t count)
{
	struct vkms_configfs_connector *connector;
	u8 port_id;
	int ret;

	connector = connector_item_to_vkms_configfs_connector(item);

	ret = kstrtou8(page, 10, &port_id);
	if (ret)
		return ret;

	scoped_guard(mutex, &connector->dev->config->lock) {
		if (connector->dev->enabled && connector_is_enabled(connector->config))
			return -EBUSY;

		vkms_config_connector_set_port_id(connector->config, port_id);
	}

	return count;
}

CONFIGFS_ATTR(connector_, status);
CONFIGFS_ATTR(connector_, type);
CONFIGFS_ATTR_RO(connector_, supported_colorspaces);
CONFIGFS_ATTR(connector_, edid_enabled);
CONFIGFS_ATTR(connector_, edid);
CONFIGFS_ATTR(connector_, dynamic);
CONFIGFS_ATTR(connector_, enabled);
CONFIGFS_ATTR(connector_, port_id);

static struct configfs_attribute *connector_item_attrs[] = {
	&connector_attr_status,
	&connector_attr_type,
	&connector_attr_supported_colorspaces,
	&connector_attr_edid_enabled,
	&connector_attr_edid,
	&connector_attr_dynamic,
	&connector_attr_enabled,
	&connector_attr_port_id,
	NULL,
};

static void connector_release(struct config_item *item)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;
	struct vkms_connector *to_remove = NULL;
	struct mutex *lock;
	struct mutex *dev_lock;

	connector = connector_item_to_vkms_configfs_connector(item);
	connector_cfg = connector->config;
	lock = &connector->dev->config->lock;
	dev_lock = &connector->dev->config->dev_lock;

	/*
	 * Hold dev_lock while hot-removing the connector: vkms_destroy() also
	 * takes dev_lock, so the device cannot be torn down (and config->dev
	 * freed) between the check and vkms_connector_hot_remove(). The
	 * hot-remove call stays outside config->lock (it takes
	 * mode_config.mutex). Lock order: dev_lock -> lock.
	 */
	scoped_guard(mutex, dev_lock) {
		scoped_guard(mutex, lock) {
			if (connector->dev->enabled && connector_cfg->dynamic && connector_cfg->enabled)
				to_remove = connector_cfg->connector;

			vkms_config_destroy_connector(connector->dev->config, connector->config);

			kfree(connector);
		}

		if (to_remove)
			vkms_connector_hot_remove(to_remove);
	}
}

static struct configfs_item_operations connector_item_operations = {
	.release	= &connector_release,
};

static const struct config_item_type connector_item_type = {
	.ct_attrs	= connector_item_attrs,
	.ct_item_ops	= &connector_item_operations,
	.ct_owner	= THIS_MODULE,
};

static int connector_possible_encoders_allow_link(struct config_item *src,
						  struct config_item *target)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;
	struct vkms_configfs_encoder *encoder;
	struct vkms_connector *vkms_conn = NULL;
	struct drm_encoder *drm_encoder = NULL;
	int ret;

	if (target->ci_type != &encoder_item_type)
		return -EINVAL;

	connector = connector_possible_encoders_item_to_vkms_configfs_connector(src);
	connector_cfg = connector->config;
	encoder = encoder_item_to_vkms_configfs_encoder(target);

	/*
	 * Take dev_lock around the whole section (mandatory lock order:
	 * dev_lock -> mode_config.mutex -> config->lock, see struct
	 * vkms_config). connector_cfg->connector is only assigned by
	 * connector_enabled_store() after the hot-add, while holding
	 * dev_lock, so holding dev_lock here closes the window where the
	 * connector is enabled but connector->config->connector is still
	 * NULL, and it keeps the connector and the device from being torn
	 * down while the DRM-core attach below runs.
	 */
	scoped_guard(mutex, &connector->dev->config->dev_lock) {
		/* Config-level work: xarray mutation under config->lock. */
		scoped_guard(mutex, &connector->dev->config->lock) {
			ret = vkms_config_connector_attach_encoder(connector->config,
								   encoder->config);
			if (ret)
				return ret;

			if (connector->dev->enabled && connector_cfg->enabled) {
				if (!connector_cfg->dynamic) {
					vkms_config_connector_detach_encoder(connector->config,
									     encoder->config);
					return -EBUSY;
				}

				/*
				 * Defensive: connector->config->connector can be NULL
				 * during the hot-add window of connector_enabled_store()
				 * (that path holds dev_lock, so this cannot happen
				 * here, but never dereference it unchecked).
				 */
				if (!connector->config->connector) {
					vkms_config_connector_detach_encoder(connector->config,
									     encoder->config);
					return -EBUSY;
				}

				vkms_conn = connector->config->connector;
				drm_encoder = encoder->config->encoder;
			}
		}

		/*
		 * config->lock is released: run the DRM-core attach under
		 * mode_config.mutex (taken by vkms_connector_hot_attach_encoder())
		 * so that connector->encoder/possible_encoders are accessed
		 * under the same lock as the atomic path. dev_lock stays held,
		 * so the connector cannot be hot-removed in between; on failure
		 * roll back the config-level attach under config->lock (no other
		 * configfs operation can interleave while dev_lock is held).
		 */
		if (vkms_conn) {
			ret = vkms_connector_hot_attach_encoder(vkms_conn, drm_encoder);
			if (ret) {
				scoped_guard(mutex, &connector->dev->config->lock)
					vkms_config_connector_detach_encoder(connector->config,
									     encoder->config);
				return ret;
			}
		}
	}

	return 0;
}

static void connector_possible_encoders_drop_link(struct config_item *src,
						  struct config_item *target)
{
	struct vkms_configfs_connector *connector;
	struct vkms_configfs_encoder *encoder;
	struct vkms_connector *vkms_conn = NULL;
	struct drm_encoder *drm_encoder = NULL;

	connector = connector_possible_encoders_item_to_vkms_configfs_connector(src);
	encoder = encoder_item_to_vkms_configfs_encoder(target);

	/*
	 * Take dev_lock as well (mandatory lock order: dev_lock ->
	 * mode_config.mutex -> config->lock) so the enabled/connector reads
	 * below cannot race the hot-add/hot-remove window of
	 * connector_enabled_store(), and so the connector and the device
	 * cannot be torn down while the DRM-core detach below runs.
	 */
	scoped_guard(mutex, &connector->dev->config->dev_lock) {
		scoped_guard(mutex, &connector->dev->config->lock) {
			if (connector->dev->enabled && connector->config->dynamic &&
			    connector->config->enabled && connector->config->connector) {
				vkms_conn = connector->config->connector;
				drm_encoder = encoder->config->encoder;
			}

			vkms_config_connector_detach_encoder(connector->config,
							     encoder->config);
		}

		/*
		 * config->lock is released: run the DRM-core detach under
		 * mode_config.mutex (taken by vkms_connector_hot_detach_encoder())
		 * so that connector->encoder/possible_encoders are accessed
		 * under the same lock as the atomic path. dev_lock stays held,
		 * so the connector cannot be hot-removed in between.
		 */
		if (vkms_conn)
			vkms_connector_hot_detach_encoder(vkms_conn, drm_encoder);
	}
}

static struct configfs_item_operations connector_possible_encoders_item_operations = {
	.allow_link	= connector_possible_encoders_allow_link,
	.drop_link	= connector_possible_encoders_drop_link,
};

static const struct config_item_type connector_possible_encoders_group_type = {
	.ct_item_ops	= &connector_possible_encoders_item_operations,
	.ct_owner	= THIS_MODULE,
};

static int connector_parent_connector_allow_link(struct config_item *src,
						 struct config_item *target)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;
	struct vkms_configfs_connector *parent;
	struct vkms_config_connector *parent_cfg;

	if (target->ci_type != &connector_item_type)
		return -EINVAL;

	connector = connector_parent_item_to_vkms_configfs_connector(src);
	connector_cfg = connector->config;
	parent = connector_item_to_vkms_configfs_connector(target);
	parent_cfg = parent->config;

	if (connector->dev != parent->dev)
		return -EINVAL;

	scoped_guard(mutex, &connector->dev->config->dev_lock) {
		scoped_guard(mutex, &connector->dev->config->lock) {
			if (vkms_config_connector_get_parent(connector_cfg))
				return -EMLINK;

			if (connector->dev->enabled && connector_is_enabled(connector_cfg))
				return -EBUSY;

			/*
			 * Reject self-links and parent chains that would form a
			 * loop: vkms_connector_build_path_property() walks the
			 * parent chain and would spin forever on a cycle.
			 */
			if (vkms_config_connector_parent_cycle(connector_cfg, parent_cfg))
				return -EINVAL;

			vkms_config_connector_attach_parent(connector_cfg,
							    parent_cfg);
		}
	}

	return 0;
}

static void connector_parent_connector_drop_link(struct config_item *src,
						 struct config_item *target)
{
	struct vkms_configfs_connector *connector;
	struct vkms_config_connector *connector_cfg;

	connector = connector_parent_item_to_vkms_configfs_connector(src);
	connector_cfg = connector->config;

	/*
	 * Hold dev_lock (lock order: dev_lock -> lock) so the detach cannot
	 * interleave with connector_enabled_store()'s validate-under-lock ->
	 * hot-add-outside-lock window, during which the parent chain is
	 * walked without config->lock.
	 */
	scoped_guard(mutex, &connector->dev->config->dev_lock)
		scoped_guard(mutex, &connector->dev->config->lock)
			vkms_config_connector_attach_parent(connector_cfg, NULL);
}

static struct configfs_item_operations connector_parent_item_operations = {
	.allow_link	= connector_parent_connector_allow_link,
	.drop_link	= connector_parent_connector_drop_link,
};

static const struct config_item_type connector_parent_group_type = {
	.ct_item_ops	= &connector_parent_item_operations,
	.ct_owner	= THIS_MODULE,
};

static struct config_group *make_connector_group(struct config_group *group,
						 const char *name)
{
	struct vkms_configfs_device *dev;
	struct vkms_configfs_connector *connector;
	int ret;

	dev = child_group_to_vkms_configfs_device(group);

	scoped_guard(mutex, &dev->config->lock) {
		connector = kzalloc_obj(*connector);
		if (!connector)
			return ERR_PTR(-ENOMEM);

		connector->dev = dev;

		connector->config = vkms_config_create_connector(dev->config);
		if (IS_ERR(connector->config)) {
			ret = PTR_ERR(connector->config);
			kfree(connector);
			return ERR_PTR(ret);
		}

		vkms_config_connector_set_dynamic(connector->config, connector->dev->enabled);
		vkms_config_connector_set_enabled(connector->config, !connector->dev->enabled);

		config_group_init_type_name(&connector->group, name,
					    &connector_item_type);

		config_group_init_type_name(&connector->possible_encoders_group,
					    "possible_encoders",
					    &connector_possible_encoders_group_type);
		config_group_init_type_name(&connector->parent_group,
					    "parent",
					    &connector_parent_group_type);
		configfs_add_default_group(&connector->parent_group, &connector->group);
		configfs_add_default_group(&connector->possible_encoders_group,
					   &connector->group);
	}

	return &connector->group;
}

static struct configfs_group_operations connectors_group_operations = {
	.make_group	= &make_connector_group,
};

static const struct config_item_type connector_group_type = {
	.ct_group_ops	= &connectors_group_operations,
	.ct_owner	= THIS_MODULE,
};

static ssize_t device_enabled_show(struct config_item *item, char *page)
{
	struct vkms_configfs_device *dev;
	bool enabled;

	dev = device_item_to_vkms_configfs_device(item);

	scoped_guard(mutex, &dev->config->lock)
		enabled = dev->enabled;

	return sprintf(page, "%d\n", enabled);
}

static ssize_t device_enabled_store(struct config_item *item, const char *page,
				    size_t count)
{
	struct vkms_configfs_device *dev;
	bool enabled;
	int ret = 0;

	dev = device_item_to_vkms_configfs_device(item);

	if (kstrtobool(page, &enabled))
		return -EINVAL;

	scoped_guard(mutex, &dev->config->dev_lock) {
		scoped_guard(mutex, &dev->config->lock) {
			if (dev->enabled == enabled)
				return (ssize_t)count;

			if (!dev->enabled && !vkms_config_is_valid(dev->config))
				return -EINVAL;

			dev->enabled = enabled;
		}

		if (enabled) {
			ret = vkms_create_locked(dev->config);
			if (ret) {
				scoped_guard(mutex, &dev->config->lock)
					dev->enabled = false;
				return ret;
			}
		} else {
			vkms_destroy_locked(dev->config);
		}
	}

	return (ssize_t)count;
}

CONFIGFS_ATTR(device_, enabled);

static struct configfs_attribute *device_item_attrs[] = {
	&device_attr_enabled,
	NULL,
};

static void device_release(struct config_item *item)
{
	struct vkms_configfs_device *dev;

	dev = device_item_to_vkms_configfs_device(item);

	if (dev->enabled)
		vkms_destroy(dev->config);

	vkms_config_destroy(dev->config);
	kfree(dev);
}

static struct configfs_item_operations device_item_operations = {
	.release	= &device_release,
};

static const struct config_item_type device_item_type = {
	.ct_attrs	= device_item_attrs,
	.ct_item_ops	= &device_item_operations,
	.ct_owner	= THIS_MODULE,
};

static struct config_group *make_device_group(struct config_group *group,
					      const char *name)
{
	struct vkms_configfs_device *dev;
	int ret;

	if (strcmp(name, DEFAULT_DEVICE_NAME) == 0)
		return ERR_PTR(-EINVAL);

	dev = kzalloc_obj(*dev);
	if (!dev)
		return ERR_PTR(-ENOMEM);

	dev->config = vkms_config_create(name);
	if (IS_ERR(dev->config)) {
		ret = PTR_ERR(dev->config);
		kfree(dev);
		return ERR_PTR(ret);
	}

	config_group_init_type_name(&dev->group, name, &device_item_type);

	config_group_init_type_name(&dev->planes_group, "planes",
				    &plane_group_type);
	configfs_add_default_group(&dev->planes_group, &dev->group);

	config_group_init_type_name(&dev->crtcs_group, "crtcs",
				    &crtc_group_type);
	configfs_add_default_group(&dev->crtcs_group, &dev->group);

	config_group_init_type_name(&dev->encoders_group, "encoders",
				    &encoder_group_type);
	configfs_add_default_group(&dev->encoders_group, &dev->group);

	config_group_init_type_name(&dev->connectors_group, "connectors",
				    &connector_group_type);
	configfs_add_default_group(&dev->connectors_group, &dev->group);

	return &dev->group;
}

static struct configfs_group_operations device_group_ops = {
	.make_group = &make_device_group,
};

static const struct config_item_type device_group_type = {
	.ct_group_ops	= &device_group_ops,
	.ct_owner	= THIS_MODULE,
};

static struct configfs_subsystem vkms_subsys = {
	.su_group = {
		.cg_item = {
			.ci_name = "vkms",
			.ci_type = &device_group_type,
		},
	},
	.su_mutex = __MUTEX_INITIALIZER(vkms_subsys.su_mutex),
};

int vkms_configfs_register(void)
{
	int ret;

	if (is_configfs_registered)
		return 0;

	config_group_init(&vkms_subsys.su_group);
	ret = configfs_register_subsystem(&vkms_subsys);

	is_configfs_registered = ret == 0;

	return ret;
}

void vkms_configfs_unregister(void)
{
	if (is_configfs_registered)
		configfs_unregister_subsystem(&vkms_subsys);
}
