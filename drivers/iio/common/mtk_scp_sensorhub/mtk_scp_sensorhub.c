// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek SCP sensor hub (vendor "sensorhub 2.0" protocol).
 *
 * The physical sensors are owned by the SCP firmware.  The AP talks to it over
 * two IPI channel pairs: control commands (acked) and notifications.  Sample
 * data, the sensor list and other payloads go through ring buffers in a
 * shared DRAM carve-out whose addresses the AP hands to the firmware.
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/kfifo_buf.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/soc/mediatek/mtk-tinysys-scp.h>
#include <linux/workqueue.h>

/* control commands */
enum {
	SHUB_CTRL_DISABLE,
	SHUB_CTRL_ENABLE,
	SHUB_CTRL_FLUSH,
	SHUB_CTRL_CALI,
	SHUB_CTRL_CONFIG,
	SHUB_CTRL_SELF_TEST,
	SHUB_CTRL_ENABLE_RAW,
	SHUB_CTRL_DISABLE_RAW,
	SHUB_CTRL_MASK_NOTIFY,
	SHUB_CTRL_UNMASK_NOTIFY,
	SHUB_CTRL_TIMESYNC,
	SHUB_CTRL_SHARE_MEMORY,
	SHUB_CTRL_DEBUG,
	SHUB_CTRL_SET_ALS_PARAM,	/* vendor: display brightness + colour */
};

/* notification commands */
enum {
	SHUB_NOTIFY_DATA,
	SHUB_NOTIFY_FULL,
	SHUB_NOTIFY_SUPER_DATA,
	SHUB_NOTIFY_SUPER_FULL,
	SHUB_NOTIFY_READY,
	SHUB_NOTIFY_LIST,
	SHUB_NOTIFY_DEBUG,
	SHUB_NOTIFY_CUSTOM,
	SHUB_NOTIFY_FAST_CUST,
};

/* shared memory payload types */
enum {
	SHUB_SHM_DATA,
	SHUB_SHM_SUPER_DATA,
	SHUB_SHM_LIST,
	SHUB_SHM_DEBUG,
	SHUB_SHM_CUSTOM_W,
	SHUB_SHM_CUSTOM_R,
	SHUB_SHM_NUM,
};

/* sample actions */
enum {
	SHUB_ACTION_DATA,
	SHUB_ACTION_FLUSH,
};

/* Android sensor types */
#define SHUB_TYPE_ACCEL		1
#define SHUB_TYPE_MAGN		2
#define SHUB_TYPE_GYRO		4
#define SHUB_TYPE_LIGHT		5
#define SHUB_TYPE_PRESSURE	6
#define SHUB_TYPE_PROXIMITY	8
#define SHUB_TYPE_FRONT_CCT	95
#define SHUB_TYPE_COUNT		(U8_MAX + 1)

struct shub_ctrl {
	u8 sequence;
	u8 sensor_type;
	u8 command;
	u8 length;
	u8 crc8;
	u8 pad[3];
	u8 data[56];
} __packed;

struct shub_ack {
	u8 sequence;
	u8 sensor_type;
	u8 command;
	s8 ret_val;
	u8 crc8;
	u8 pad[3];
} __packed;

struct shub_notify {
	u8 sequence;
	u8 sensor_type;
	u8 command;
	u8 length;
	u8 crc8;
	u8 pad[3];
	s32 value[5];
} __packed;

struct shub_batch {
	s64 delay;
	s64 latency;
} __packed;

/* the firmware places base_info[] right after available_num (offset 1) */
struct shub_shm_cfg {
	u8 available_num;
	struct {
		u8 payload_type;
		u8 pad[3];
		u32 payload_base;
	} __packed base_info[4];
} __packed __aligned(4);	/* 36 bytes, checked by the firmware */

struct shub_shm_base {
	u32 rp;
	u32 wp;
	u32 buffer_size;
	u32 item_size;
	u8 data[];
} __packed;

struct shub_data {
	u8 sensor_type;
	u8 action;
	u8 accuracy;
	u8 pad;
	s64 timestamp;
	s32 value[6];
} __packed;

struct shub_super_data {
	struct shub_data data;
	s32 extra[10];
} __packed;

struct shub_info {
	u8 sensor_type;
	u8 pad[3];
	u32 gain;
	char name[16];
	char vendor[16];
} __packed;

struct shub_debug {
	u8 sensor_type;
	u8 pad[3];
	u32 written;
	u8 buffer[4032];
} __packed;

struct shub_cmd {
	u8 command;
	u8 tx_len;
	u8 rx_len;
	u8 pad;
	s32 data[15];
} __packed;

struct shub_ring {
	struct shub_shm_base *base;
	phys_addr_t phys;
	u32 size;
	u32 item_size;
	u32 wp;		/* last write position reported by the SCP */
};

struct shub_data_pos {
	u32 wp;
	u8 ring;
};

/* Placement of the shared buffers inside the scp_share carve-out */
struct shub_layout {
	u32 ofs[SHUB_SHM_NUM];
	u32 size[SHUB_SHM_NUM];
};

static const struct shub_layout mt6983_layout = {
	.ofs  = { 0x44a700, 0x706700, 0x716700, 0x717700, 0x719700, 0x719800 },
	.size = { 0x100000, 0x10000,  0x1000,   0x2000,   0x100,    0x100 },
};

static const u32 shub_item_size[SHUB_SHM_NUM] = {
	sizeof(struct shub_data), sizeof(struct shub_super_data),
	sizeof(struct shub_info), sizeof(struct shub_debug),
	sizeof(struct shub_cmd), sizeof(struct shub_cmd),
};

struct shub;

struct shub_sensor {
	struct shub *hub;
	struct iio_dev *indio;
	u8 type;
	u32 gain;
	char name[17];
	char vendor[17];
	struct mutex lock;	/* enable state */
	bool buffer_on;
	bool raw_on;
	u32 period_us;
	s32 last[6];
	bool have_sample;
	struct completion sample;
	struct delayed_work idle_work;
	struct iio_mount_matrix mount;
};

struct shub {
	const struct shub_layout *layout;
	struct device *dev;
	struct mtk_tinysys_scp *scp;
	void *shm;
	phys_addr_t shm_phys;
	resource_size_t shm_size;
	struct shub_ring ring[SHUB_SHM_NUM];

	struct mutex comm_lock;	/* one control transaction at a time */
	u8 seq;
	struct completion ack_done;
	struct shub_ack ack;
	struct completion ready_done;
	struct completion list_done;
	u32 list_wp;

	struct notifier_block nb;
	struct work_struct boot_work;
	struct work_struct data_work;
	DECLARE_KFIFO(wp_fifo, struct shub_data_pos, 64);
	spinlock_t fifo_lock;	/* WP FIFO and data_ready */
	bool data_ready;
	bool booted;

	struct shub_sensor *sensor[SHUB_TYPE_COUNT];
};

static u8 shub_crc8(const u8 *p, unsigned int len)
{
	static const u8 tbl[32] = {
		0x00, 0x5e, 0xbc, 0xe2, 0x61, 0x3f, 0xdd, 0x83,
		0xc2, 0x9c, 0x7e, 0x20, 0xa3, 0xfd, 0x1f, 0x41,
		0x00, 0x9d, 0x23, 0xbe, 0x46, 0xdb, 0x65, 0xf8,
		0x8c, 0x11, 0xaf, 0x32, 0xca, 0x57, 0xe9, 0x74,
	};
	u8 crc = 0;

	while (len--) {
		crc ^= *p++;
		crc = tbl[crc & 0xf] ^ tbl[16 + (crc >> 4)];
	}
	return crc;
}

static int shub_notify(struct shub *hub, u8 type, u8 cmd, s32 value,
		       u8 length)
{
	struct shub_notify n = {
		.sensor_type = type,
		.command = cmd,
		.length = length,
		.value[0] = value,
	};
	int ret;

	mutex_lock(&hub->comm_lock);
	n.sequence = hub->seq;
	n.crc8 = shub_crc8((u8 *)&n, 4);
	ret = mtk_tinysys_scp_ipi_send(hub->scp, MTK_SCP_IPI_OUT_SENSOR_NOTIFY,
				       &n, sizeof(n));
	if (!ret)
		hub->seq++;
	mutex_unlock(&hub->comm_lock);
	return ret;
}

static int shub_ctrl(struct shub *hub, u8 type, u8 cmd, const void *data,
		     u8 length)
{
	struct shub_ctrl c = {
		.sensor_type = type,
		.command = cmd,
		.length = length,
	};
	int ret, retry;

	if (length > sizeof(c.data))
		return -EINVAL;
	memcpy(c.data, data, length);

	mutex_lock(&hub->comm_lock);
	for (retry = 0; retry < 3; retry++) {
		c.sequence = hub->seq++;
		c.crc8 = shub_crc8((u8 *)&c, 4);
		reinit_completion(&hub->ack_done);
		ret = mtk_tinysys_scp_ipi_send(hub->scp,
					       MTK_SCP_IPI_OUT_SENSOR_CTRL,
					       &c, 8 + length);
		if (ret)
			continue;
		if (!wait_for_completion_timeout(&hub->ack_done,
						 msecs_to_jiffies(200))) {
			ret = -ETIMEDOUT;
			continue;
		}
		if (hub->ack.sequence != c.sequence ||
		    hub->ack.sensor_type != type || hub->ack.command != cmd) {
			ret = -EPROTO;
			continue;
		}
		ret = hub->ack.ret_val < 0 ? -EREMOTEIO : 0;
		break;
	}
	mutex_unlock(&hub->comm_lock);

	if (ret)
		dev_err(hub->dev, "ctrl type %u cmd %u failed: %d\n",
			type, cmd, ret);
	return ret;
}

static void shub_ring_init(struct shub *hub, struct shub_ring *r, u32 ofs,
			   u32 size, u32 item_size)
{
	r->base = hub->shm + ofs;
	r->phys = hub->shm_phys + ofs;
	r->size = size;
	r->item_size = item_size;
	r->wp = 0;
	WRITE_ONCE(r->base->wp, 0);
	WRITE_ONCE(r->base->rp, 0);
	WRITE_ONCE(r->base->item_size, item_size);
	WRITE_ONCE(r->base->buffer_size,
		   (size - sizeof(*r->base)) / item_size * item_size);
	/* Publish the empty ring before the SCP is told where it is */
	wmb();
}

static bool shub_rings_configured(struct shub *hub)
{
	const struct shub_layout *layout = hub->layout;
	unsigned int i;

	for (i = 0; i < SHUB_SHM_NUM; i++) {
		struct shub_shm_base *base = hub->shm + layout->ofs[i];
		u32 item_size = shub_item_size[i];
		u32 capacity = rounddown(layout->size[i] - sizeof(*base), item_size);

		if (READ_ONCE(base->item_size) != item_size ||
		    READ_ONCE(base->buffer_size) != capacity)
			return false;
	}
	return true;
}

/* Read up to @count bytes of whole items between rp and the reported wp. */
static int shub_ring_read(struct shub_ring *r, void *buf, u32 count)
{
	u32 rp = READ_ONCE(r->base->rp);
	u32 size = READ_ONCE(r->base->buffer_size);
	u32 wp = r->wp, first, second;

	if (wp == rp || size > r->size - sizeof(*r->base) ||
	    rp >= size || wp >= size ||
	    rp % r->item_size || wp % r->item_size)
		return 0;
	/* Read the items only after the write pointer that covers them */
	rmb();
	if (wp > rp) {
		first = wp - rp;
		second = 0;
	} else {
		first = size - rp;
		second = wp;
	}
	first = min(first, count);
	second = min(count - first, second);
	memcpy(buf, r->base->data + rp, first);
	memcpy(buf + first, r->base->data, second);
	/* Finish reading the items before the SCP may overwrite them */
	mb();
	WRITE_ONCE(r->base->rp, (rp + first + second) % size);
	return first + second;
}

static void shub_handle_ack(void *priv, const void *data, unsigned int len)
{
	struct shub *hub = priv;
	const struct shub_ack *ack = data;

	if (ack->crc8 != shub_crc8(data, 4)) {
		dev_err(hub->dev, "bad ack crc\n");
		return;
	}
	hub->ack = *ack;
	complete(&hub->ack_done);
}

static void shub_handle_notify(void *priv, const void *data, unsigned int len)
{
	struct shub *hub = priv;
	const struct shub_notify *n = data;
	struct shub_data_pos pos;
	unsigned long flags;

	if (n->crc8 != shub_crc8(data, 4)) {
		dev_err_ratelimited(hub->dev, "bad notify crc\n");
		return;
	}

	switch (n->command) {
	case SHUB_NOTIFY_READY:
		complete(&hub->ready_done);
		break;
	case SHUB_NOTIFY_LIST:
		hub->list_wp = n->value[0];
		complete(&hub->list_done);
		break;
	case SHUB_NOTIFY_DATA:
	case SHUB_NOTIFY_FULL:
	case SHUB_NOTIFY_SUPER_DATA:
	case SHUB_NOTIFY_SUPER_FULL:
		pos.wp = n->value[0];
		pos.ring = n->command >= SHUB_NOTIFY_SUPER_DATA ?
			   SHUB_SHM_SUPER_DATA : SHUB_SHM_DATA;
		spin_lock_irqsave(&hub->fifo_lock, flags);
		if (hub->data_ready && kfifo_put(&hub->wp_fifo, pos))
			schedule_work(&hub->data_work);
		spin_unlock_irqrestore(&hub->fifo_lock, flags);
		break;
	default:
		dev_dbg(hub->dev, "notify cmd %u type %u\n", n->command,
			n->sensor_type);
		break;
	}
}

static void shub_report(struct shub *hub, const struct shub_data *d)
{
	struct shub_sensor *s;
	struct {
		s32 v[ARRAY_SIZE(d->value)];
		aligned_s64 ts;
	} scan = {};
	int n;

	if (d->action != SHUB_ACTION_DATA)
		return;
	s = hub->sensor[d->sensor_type];
	if (!s)
		return;

	memcpy(s->last, d->value, sizeof(s->last));
	WRITE_ONCE(s->have_sample, true);
	complete_all(&s->sample);

	if (READ_ONCE(s->buffer_on)) {
		n = s->indio->num_channels - 1;
		memcpy(scan.v, d->value, n * sizeof(s32));
		iio_push_to_buffers_with_ts(s->indio, &scan, sizeof(scan),
					    iio_get_time_ns(s->indio));
	}
}

static void shub_data_work(struct work_struct *work)
{
	struct shub *hub = container_of(work, struct shub, data_work);
	u8 buf[16 * sizeof(struct shub_data)] __aligned(4);
	struct shub_data_pos pos;
	struct shub_ring *ring;
	unsigned int batch;
	unsigned long flags;
	int ret, i;

	for (;;) {
		spin_lock_irqsave(&hub->fifo_lock, flags);
		ret = kfifo_get(&hub->wp_fifo, &pos);
		spin_unlock_irqrestore(&hub->fifo_lock, flags);
		if (!ret)
			break;
		ring = &hub->ring[pos.ring];
		ring->wp = pos.wp;
		batch = rounddown(sizeof(buf), ring->item_size);
		/* Extended samples begin with the same data as ordinary samples. */
		while ((ret = shub_ring_read(ring, buf, batch)) > 0)
			for (i = 0; i < ret; i += ring->item_size)
				shub_report(hub, (struct shub_data *)(buf + i));
	}
}

static int shub_sensor_set(struct shub_sensor *s, bool on)
{
	struct shub_batch b = {
		.delay = (s64)s->period_us * NSEC_PER_USEC,
		.latency = 0,
	};

	if (!on)
		return shub_ctrl(s->hub, s->type, SHUB_CTRL_DISABLE, NULL, 0);
	reinit_completion(&s->sample);
	return shub_ctrl(s->hub, s->type, SHUB_CTRL_ENABLE, &b, sizeof(b));
}

static void shub_idle_work(struct work_struct *work)
{
	struct shub_sensor *s = container_of(to_delayed_work(work),
					     struct shub_sensor, idle_work);

	mutex_lock(&s->lock);
	if (s->raw_on && !s->buffer_on)
		shub_sensor_set(s, false);
	s->raw_on = false;
	mutex_unlock(&s->lock);
}

static int shub_read_sample(struct shub_sensor *s, int index, int *val)
{
	int ret = 0;

	mutex_lock(&s->lock);
	if (!s->raw_on && !s->buffer_on) {
		WRITE_ONCE(s->have_sample, false);
		ret = shub_sensor_set(s, true);
		if (ret)
			goto out;
		s->raw_on = true;
	}
	s->raw_on = true;
	mod_delayed_work(system_dfl_wq, &s->idle_work, msecs_to_jiffies(5000));
	mutex_unlock(&s->lock);

	if (!READ_ONCE(s->have_sample) &&
	    !wait_for_completion_timeout(&s->sample, msecs_to_jiffies(1500)))
		return -ETIMEDOUT;
	*val = s->last[index];
	return IIO_VAL_INT;
out:
	mutex_unlock(&s->lock);
	return ret;
}

static int shub_read_raw(struct iio_dev *indio, struct iio_chan_spec const *ch,
			 int *val, int *val2, long mask)
{
	struct shub_sensor *s = iio_priv(indio);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		return shub_read_sample(s, ch->scan_index, val);
	case IIO_CHAN_INFO_SCALE:
		*val = 1;
		*val2 = s->gain;
		switch (s->type) {
		case SHUB_TYPE_MAGN:		/* uT -> Gauss */
			*val2 *= 100;
			break;
		case SHUB_TYPE_PRESSURE:	/* hPa -> kPa */
			*val2 *= 10;
			break;
		}
		return IIO_VAL_FRACTIONAL;
	case IIO_CHAN_INFO_SAMP_FREQ:
		*val = USEC_PER_SEC / s->period_us;
		*val2 = 0;
		return IIO_VAL_INT;
	default:
		return -EINVAL;
	}
}

static int shub_write_raw(struct iio_dev *indio, struct iio_chan_spec const *ch,
			  int val, int val2, long mask)
{
	struct shub_sensor *s = iio_priv(indio);
	int ret = 0;

	if (mask != IIO_CHAN_INFO_SAMP_FREQ || val <= 0 || val > 500)
		return -EINVAL;

	mutex_lock(&s->lock);
	s->period_us = USEC_PER_SEC / val;
	if (s->raw_on || s->buffer_on)
		ret = shub_sensor_set(s, true);
	mutex_unlock(&s->lock);
	return ret;
}

static const struct iio_info shub_iio_info = {
	.read_raw = shub_read_raw,
	.write_raw = shub_write_raw,
};

static int shub_buffer_postenable(struct iio_dev *indio)
{
	struct shub_sensor *s = iio_priv(indio);
	int ret = 0;

	mutex_lock(&s->lock);
	if (!s->raw_on)
		ret = shub_sensor_set(s, true);
	if (!ret)
		WRITE_ONCE(s->buffer_on, true);
	mutex_unlock(&s->lock);
	return ret;
}

static int shub_buffer_predisable(struct iio_dev *indio)
{
	struct shub_sensor *s = iio_priv(indio);
	int ret = 0;

	mutex_lock(&s->lock);
	WRITE_ONCE(s->buffer_on, false);
	if (!s->raw_on)
		ret = shub_sensor_set(s, false);
	mutex_unlock(&s->lock);
	return ret;
}

static const struct iio_buffer_setup_ops shub_buffer_ops = {
	.postenable = shub_buffer_postenable,
	.predisable = shub_buffer_predisable,
};

static const struct iio_mount_matrix *
shub_get_mount_matrix(const struct iio_dev *indio,
		      const struct iio_chan_spec *chan)
{
	struct shub_sensor *s = iio_priv(indio);

	return &s->mount;
}

static const struct iio_chan_spec_ext_info shub_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_TYPE, shub_get_mount_matrix),
	{ }
};

/*
 * Under-display light sensor: the firmware subtracts the panel's own light
 * given the backlight level and the colour of the pixels above the sensor
 * (vendor kernel: every 440 ms). Write "<brightness> <r> <g> <b>".
 */
struct shub_als_param {
	s16 brightness;
	u8 pad[2];
	s16 rgb[3];
	u8 pad2[2];
} __packed;

static ssize_t shub_write_display(struct iio_dev *indio, uintptr_t priv,
				  const struct iio_chan_spec *chan,
				  const char *buf, size_t len)
{
	struct shub_sensor *s = iio_priv(indio);
	struct shub_als_param p = {};
	int b, r, g, bl, ret;

	if (sscanf(buf, "%d %d %d %d", &bl, &r, &g, &b) != 4)
		return -EINVAL;
	p.brightness = bl;
	p.rgb[0] = r;
	p.rgb[1] = g;
	p.rgb[2] = b;
	ret = shub_ctrl(s->hub, s->type, SHUB_CTRL_SET_ALS_PARAM, &p,
			sizeof(p));
	return ret ?: len;
}

static const struct iio_chan_spec_ext_info shub_light_ext_info[] = {
	{
		.name = "display",
		.shared = IIO_SEPARATE,
		.write = shub_write_display,
	},
	{ }
};

#define SHUB_CHAN(_type, _mod, _idx) {					\
	.type = _type,							\
	.modified = (_mod) != 0,					\
	.channel2 = _mod,						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.scan_index = _idx,						\
	.ext_info = (_mod) ? shub_ext_info :				\
		    (_type) == IIO_LIGHT ? shub_light_ext_info : NULL,	\
	.scan_type = {							\
		.sign = 's',						\
		.realbits = 32,						\
		.storagebits = 32,					\
		.endianness = IIO_CPU,					\
	},								\
}

#define SHUB_XYZ(_type) {						\
	SHUB_CHAN(_type, IIO_MOD_X, 0),					\
	SHUB_CHAN(_type, IIO_MOD_Y, 1),					\
	SHUB_CHAN(_type, IIO_MOD_Z, 2),					\
	IIO_CHAN_SOFT_TIMESTAMP(3),					\
}

static const struct iio_chan_spec shub_accel_chans[] = SHUB_XYZ(IIO_ACCEL);
static const struct iio_chan_spec shub_gyro_chans[] = SHUB_XYZ(IIO_ANGL_VEL);
static const struct iio_chan_spec shub_magn_chans[] = SHUB_XYZ(IIO_MAGN);
static const struct iio_chan_spec shub_light_chans[] = {
	SHUB_CHAN(IIO_LIGHT, 0, 0), IIO_CHAN_SOFT_TIMESTAMP(1),
};

static const struct iio_chan_spec shub_pressure_chans[] = {
	SHUB_CHAN(IIO_PRESSURE, 0, 0), IIO_CHAN_SOFT_TIMESTAMP(1),
};

static const struct iio_chan_spec shub_prox_chans[] = {
	SHUB_CHAN(IIO_PROXIMITY, 0, 0), IIO_CHAN_SOFT_TIMESTAMP(1),
};

/* The TCS3408 color data contains red, green, blue, clear and wideband counts. */
static const struct iio_chan_spec shub_color_chans[] = {
	SHUB_CHAN(IIO_INTENSITY, IIO_MOD_LIGHT_RED, 0),
	SHUB_CHAN(IIO_INTENSITY, IIO_MOD_LIGHT_GREEN, 1),
	SHUB_CHAN(IIO_INTENSITY, IIO_MOD_LIGHT_BLUE, 2),
	SHUB_CHAN(IIO_INTENSITY, IIO_MOD_LIGHT_CLEAR, 3),
	SHUB_CHAN(IIO_INTENSITY, IIO_MOD_LIGHT_BOTH, 4),
	IIO_CHAN_SOFT_TIMESTAMP(5),
};

/* The SCP always reports all channels in a sample. */
static const unsigned long shub_scan_masks[][2] = {
	[1] = { BIT(0), 0 },
	[3] = { GENMASK(2, 0), 0 },
	[5] = { GENMASK(4, 0), 0 },
};

static const struct {
	u8 type;
	const struct iio_chan_spec *chans;
	unsigned int num;
	u32 period_us;
	const char *suffix;
} shub_types[] = {
	{ SHUB_TYPE_ACCEL, shub_accel_chans, ARRAY_SIZE(shub_accel_chans), 20000, "accel" },
	{ SHUB_TYPE_GYRO, shub_gyro_chans, ARRAY_SIZE(shub_gyro_chans), 20000, "gyro" },
	{ SHUB_TYPE_MAGN, shub_magn_chans, ARRAY_SIZE(shub_magn_chans), 20000, "magn" },
	{ SHUB_TYPE_LIGHT, shub_light_chans, ARRAY_SIZE(shub_light_chans), 200000, "light" },
	{ SHUB_TYPE_PRESSURE, shub_pressure_chans, ARRAY_SIZE(shub_pressure_chans), 200000,
	  "pressure" },
	{ SHUB_TYPE_PROXIMITY, shub_prox_chans, ARRAY_SIZE(shub_prox_chans), 200000, "proximity" },
	{ SHUB_TYPE_FRONT_CCT, shub_color_chans, ARRAY_SIZE(shub_color_chans), 200000, "color" },
};

static int shub_add_sensor(struct shub *hub, const struct shub_info *info)
{
	struct iio_dev *indio;
	struct shub_sensor *s;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(shub_types); i++)
		if (shub_types[i].type == info->sensor_type)
			break;
	if (i == ARRAY_SIZE(shub_types) || hub->sensor[info->sensor_type])
		return 0;

	indio = devm_iio_device_alloc(hub->dev, sizeof(*s));
	if (!indio)
		return -ENOMEM;

	s = iio_priv(indio);
	s->hub = hub;
	s->indio = indio;
	s->type = info->sensor_type;
	s->gain = info->gain ?: 1;
	s->period_us = shub_types[i].period_us;
	strscpy(s->name, info->name, sizeof(s->name));
	strscpy(s->vendor, info->vendor, sizeof(s->vendor));
	mutex_init(&s->lock);
	init_completion(&s->sample);
	INIT_DELAYED_WORK(&s->idle_work, shub_idle_work);

	/*
	 * "<suffix>-mount-matrix" on the sensor hub node; the firmware reports
	 * in the Android frame, which needs a rotation for Linux userspace.
	 */
	{
		char prop[32];

		snprintf(prop, sizeof(prop), "%s-mount-matrix",
			 shub_types[i].suffix);
		ret = device_property_read_string_array(hub->dev, prop,
							s->mount.rotation,
							ARRAY_SIZE(s->mount.rotation));
		if (ret != ARRAY_SIZE(s->mount.rotation)) {
			static const char * const id[] = {
				"1", "0", "0", "0", "1", "0", "0", "0", "1" };

			memcpy(s->mount.rotation, id, sizeof(id));
		}
	}

	indio->name = devm_kasprintf(hub->dev, GFP_KERNEL, "scp-%s",
				     shub_types[i].suffix);
	indio->label = devm_kasprintf(hub->dev, GFP_KERNEL, "%s %s",
				      s->vendor, s->name);
	indio->info = &shub_iio_info;
	indio->channels = shub_types[i].chans;
	indio->num_channels = shub_types[i].num;
	indio->modes = INDIO_DIRECT_MODE;
	indio->available_scan_masks = shub_scan_masks[indio->num_channels - 1];

	ret = devm_iio_kfifo_buffer_setup(hub->dev, indio, &shub_buffer_ops);
	if (ret)
		return ret;

	ret = devm_iio_device_register(hub->dev, indio);
	if (ret)
		return ret;

	hub->sensor[s->type] = s;
	return 0;
}

static int shub_get_list(struct shub *hub)
{
	struct shub_info info;
	int ret, n = 0;

	WRITE_ONCE(hub->ring[SHUB_SHM_LIST].base->rp, 0);
	reinit_completion(&hub->list_done);
	ret = shub_notify(hub, 0, SHUB_NOTIFY_LIST, 0, 0);
	if (ret)
		return ret;
	if (!wait_for_completion_timeout(&hub->list_done,
					 msecs_to_jiffies(500)))
		return -ETIMEDOUT;

	hub->ring[SHUB_SHM_LIST].wp = hub->list_wp;
	while (shub_ring_read(&hub->ring[SHUB_SHM_LIST], &info, sizeof(info)) == sizeof(info)) {
		if (!info.sensor_type || !info.gain)
			continue;
		info.name[15] = 0;
		info.vendor[15] = 0;
		dev_dbg(hub->dev, "sensor type %u: %s %s gain %u\n",
			info.sensor_type, info.vendor, info.name, info.gain);
		ret = shub_add_sensor(hub, &info);
		if (ret)
			dev_err(hub->dev, "type %u: %d\n", info.sensor_type, ret);
		n++;
	}
	return n;
}

/* like the vendor driver: up to 4 payloads per message, in type order */
static int shub_send_shm_config(struct shub *hub)
{
	struct shub_shm_cfg cfg = {};
	unsigned int i;
	int ret;

	for (i = 0; i < SHUB_SHM_NUM; i++) {
		cfg.base_info[cfg.available_num].payload_type = i;
		cfg.base_info[cfg.available_num].payload_base =
			hub->ring[i].phys;
		cfg.available_num++;
		if (cfg.available_num == ARRAY_SIZE(cfg.base_info) ||
		    i == SHUB_SHM_NUM - 1) {
			ret = shub_ctrl(hub, 0, SHUB_CTRL_SHARE_MEMORY, &cfg,
					sizeof(cfg));
			if (ret)
				return ret;
			memset(&cfg, 0, sizeof(cfg));
		}
	}
	return 0;
}

static void shub_boot_work(struct work_struct *work)
{
	struct shub *hub = container_of(work, struct shub, boot_work);
	const struct shub_layout *l = hub->layout;
	unsigned long flags;
	unsigned int i;
	int ret, try;

	/* The SCP can still send data notifications while the AP rebinds. */
	spin_lock_irqsave(&hub->fifo_lock, flags);
	hub->data_ready = false;
	kfifo_reset(&hub->wp_fifo);
	spin_unlock_irqrestore(&hub->fifo_lock, flags);
	cancel_work_sync(&hub->data_work);

	for (try = 0; try < 10; try++) {
		reinit_completion(&hub->ready_done);
		ret = shub_notify(hub, 0, SHUB_NOTIFY_READY, 0, 0);
		if (!ret && wait_for_completion_timeout(&hub->ready_done,
							msecs_to_jiffies(500)))
			break;
		ret = ret ?: -ETIMEDOUT;
	}
	if (ret && !(ret == -ETIMEDOUT && shub_rings_configured(hub))) {
		dev_err(hub->dev, "no ready reply from sensor hub: %d\n", ret);
		return;
	}
	if (ret)
		dev_dbg(hub->dev, "reconnecting to the running sensor hub\n");

	for (i = 0; i < SHUB_SHM_NUM; i++)
		shub_ring_init(hub, &hub->ring[i], l->ofs[i], l->size[i],
			       shub_item_size[i]);

	ret = shub_send_shm_config(hub);
	if (ret)
		return;

	if (!hub->booted) {
		ret = shub_get_list(hub);
		if (ret < 0) {
			dev_err(hub->dev, "sensor list: %d\n", ret);
			return;
		}
		dev_dbg(hub->dev, "%d sensors\n", ret);
		hub->booted = true;
	}

	spin_lock_irqsave(&hub->fifo_lock, flags);
	hub->data_ready = true;
	spin_unlock_irqrestore(&hub->fifo_lock, flags);
}

static int shub_scp_event(struct notifier_block *nb, unsigned long event,
			  void *data)
{
	struct shub *hub = container_of(nb, struct shub, nb);

	if (event == MTK_SCP_EVENT_READY)
		schedule_work(&hub->boot_work);
	return NOTIFY_DONE;
}

static int shub_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct shub_layout *l = device_get_match_data(dev);
	struct resource res;
	struct shub *hub;
	int ret;

	hub = devm_kzalloc(dev, sizeof(*hub), GFP_KERNEL);
	if (!hub)
		return -ENOMEM;
	hub->dev = dev;
	hub->layout = l;

	hub->scp = mtk_tinysys_scp_get(dev);
	if (IS_ERR(hub->scp))
		return dev_err_probe(dev, PTR_ERR(hub->scp), "no SCP\n");

	ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &res);
	if (ret)
		return dev_err_probe(dev, ret, "no memory-region\n");
	hub->shm_phys = res.start;
	hub->shm_size = resource_size(&res);
	if (hub->shm_size < l->ofs[SHUB_SHM_NUM - 1] + l->size[SHUB_SHM_NUM - 1])
		return dev_err_probe(dev, -EINVAL, "memory-region too small\n");
	hub->shm = devm_memremap(dev, res.start, hub->shm_size, MEMREMAP_WC);
	if (IS_ERR(hub->shm))
		return PTR_ERR(hub->shm);

	mutex_init(&hub->comm_lock);
	init_completion(&hub->ack_done);
	init_completion(&hub->ready_done);
	init_completion(&hub->list_done);
	spin_lock_init(&hub->fifo_lock);
	INIT_KFIFO(hub->wp_fifo);
	INIT_WORK(&hub->boot_work, shub_boot_work);
	INIT_WORK(&hub->data_work, shub_data_work);
	platform_set_drvdata(pdev, hub);

	ret = mtk_tinysys_scp_ipi_register(hub->scp, MTK_SCP_IPI_IN_SENSOR_CTRL,
					   shub_handle_ack, hub);
	if (ret)
		return ret;
	ret = mtk_tinysys_scp_ipi_register(hub->scp,
					   MTK_SCP_IPI_IN_SENSOR_NOTIFY,
					   shub_handle_notify, hub);
	if (ret)
		goto unregister_ctrl;

	hub->nb.notifier_call = shub_scp_event;
	ret = mtk_tinysys_scp_register_notifier(hub->scp, &hub->nb);
	if (!ret)
		return 0;

	mtk_tinysys_scp_ipi_unregister(hub->scp, MTK_SCP_IPI_IN_SENSOR_NOTIFY);
unregister_ctrl:
	mtk_tinysys_scp_ipi_unregister(hub->scp, MTK_SCP_IPI_IN_SENSOR_CTRL);
	cancel_work_sync(&hub->data_work);
	return ret;
}

static void shub_remove(struct platform_device *pdev)
{
	struct shub *hub = platform_get_drvdata(pdev);
	unsigned int i;

	mtk_tinysys_scp_unregister_notifier(hub->scp, &hub->nb);
	mtk_tinysys_scp_ipi_unregister(hub->scp, MTK_SCP_IPI_IN_SENSOR_NOTIFY);
	mtk_tinysys_scp_ipi_unregister(hub->scp, MTK_SCP_IPI_IN_SENSOR_CTRL);
	cancel_work_sync(&hub->boot_work);
	cancel_work_sync(&hub->data_work);
	for (i = 0; i < SHUB_TYPE_COUNT; i++)
		if (hub->sensor[i])
			cancel_delayed_work_sync(&hub->sensor[i]->idle_work);
}

static const struct of_device_id shub_of_match[] = {
	{ .compatible = "mediatek,mt6983-scp-sensorhub", .data = &mt6983_layout },
	{ }
};
MODULE_DEVICE_TABLE(of, shub_of_match);

static struct platform_driver shub_driver = {
	.probe = shub_probe,
	.remove = shub_remove,
	.driver = {
		.name = "mtk-scp-sensorhub",
		.of_match_table = shub_of_match,
	},
};
module_platform_driver(shub_driver);

MODULE_DESCRIPTION("MediaTek SCP sensor hub IIO driver");
MODULE_LICENSE("GPL");
