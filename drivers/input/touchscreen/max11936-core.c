// SPDX-License-Identifier: GPL-2.0-only
/*
 * Maxim MAX11936 touchscreen controller (Maxim SmartTouch family), as used
 * in the NVIDIA Tegra Note 7; NVIDIA calls the touch processing on the SoC
 * "DirectTouch".
 *
 * The controller scans the panel and hands out raw frames; it does not find
 * touches itself. On Android a daemon (touch_fusion) evaluated the frames and
 * passed the touches back to the kernel over netlink. This driver does it in
 * the kernel (max11936-algo.c) and needs neither the daemon nor a firmware
 * file: the controller runs from the firmware in its own flash, and the two
 * tables it needs before scanning are generated here from a few constants.
 *
 * The start, idle and wake sequences and the register values below were
 * observed while the vendor daemon (touch_fusion 1.2.0, "fw v33.2") ran
 * against a capturing kernel module on a Tegra Note 7. The format on the
 * wire (command header, mailbox, pages) follows NVIDIA's maxim_sti driver
 * in the Android kernel for the tablet (branch rel-tegranote-r8); no code
 * was taken from it. Register names are ours, the meaning of some values
 * is not known.
 *
 * Frames are read through the "legacy acceleration" mailbox at 0x0000, in
 * pages of up to 250 words. The controller holds its interrupt line low
 * while a frame is ready; a level-triggered threaded interrupt reads one
 * frame per run and is run again by the core while the line stays low.
 * After a while without a contact the controller is put into its idle mode:
 * it scans slowly, compares against a reference frame and raises the line
 * only on a touch.
 *
 * The controller is powered and set up at probe and stays powered while the
 * driver is bound; open() and close() only start and stop scanning. System
 * suspend powers it off, resume sets it up again, as NVIDIA's driver did.
 */

#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/cache.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#include <asm/byteorder.h>

#include "max11936.h"

#define MAX11936_NAME		"max11936"

/* registers */
#define REG_MAILBOX		0x0000	/* method 2 requests, legacy frame pages */
#define REG_LEGACY		0x0003	/* 0xbeef on, 0xdead off, answers 0xabcd */
#define REG_DATA		0x0004	/* method 2 data */
#define REG_STATUS		0x1381
#define REG_MEAS_A		0x1387
#define REG_MEAS_B		0x1388
#define REG_ENABLE		0x1389
#define REG_SCAN		0x138a
#define REG_PERIOD		0x138b
#define REG_MODE		0x138c
#define REG_WAKE_A		0x138d
#define REG_WAKE_B		0x138e
#define REG_WAKE_LIM		0x138f	/* four words */
#define REG_ID0			0x1393
#define REG_ID1			0x1394
#define REG_LEGACY_MODE		0x1397
#define REG_DRIVE_CODE		0x2040
#define REG_LINES		0x2300

#define MB_REQUEST		0xfedc
#define MB_DONE			0xabcd
#define LEGACY_ON		0xbeef
#define LEGACY_OFF		0xdead
#define PAGE_DATA		0x8070
#define PAGE_NOT_READY		0x6060
#define PAGE_NOT_LEGACY		0xbabe

#define STATUS_BAD_FRAME	0x0004	/* frame disturbed, see max11936_service() */

#define MAX11936_BUF_SIZE	1024
#define MAX11936_PAGE_WORDS	250
/*
 * A mailbox poll is one 4-byte transfer, some 10-20 us at 12 MHz; NVIDIA
 * gave up after 200 of them.
 */
#define MAX11936_POLL_US	10000
#define MAX11936_MAX_FAILS	200	/* unreadable frames in a row */
#define MAX11936_SPURIOUS	50	/* idle interrupts without a wake-up */
#define MAX11936_DMAX		160	/* largest move per frame, pixels */

/*
 * The controller needs a pause between two legacy pages: without it, it
 * answers "not ready" in most frames; 50 us were enough in all tests,
 * NVIDIA waited 310-335 us.
 */
#define MAX11936_PAGE_DELAY_US	100
#define MAX11936_RESET_DELAY_MS	200
#define MAX11936_STOP_DELAY_US	15000
#define MAX11936_IDLE_MS	10000

#define MAX11936_IRQ_ON		0	/* bit in max11936.flags */

struct max11936_reg {
	u16 reg;
	u16 value;
};

/**
 * struct max11936_data - per device data
 * @panel: panel, tuning and mapping
 * @rx_a: per sense line value in the line table
 * @rx_b: second per sense line value
 * @tail: last bytes of the line table
 * @tail_len: length of @tail
 * @buf0: address of the first frame buffer
 * @buf1: address of the second frame buffer
 * @buf_ref: address of the reference frame of the idle mode
 * @wake_mask: status bits of a wake-up in idle mode
 * @pre: registers before the tables
 * @n_pre: number of @pre
 * @post: registers after the tables
 * @n_post: number of @post
 * @idle_pre: registers to enter the idle mode, before the reference frame
 * @n_idle_pre: number of @idle_pre
 * @idle_post: registers to enter the idle mode, after the reference frame
 * @n_idle_post: number of @idle_post
 * @active: registers to leave the idle mode
 * @n_active: number of @active
 */
struct max11936_data {
	const struct max11936_panel *panel;
	u8 rx_a, rx_b;
	const u8 *tail;
	unsigned int tail_len;
	u16 buf0, buf1, buf_ref;
	u16 wake_mask;
	const struct max11936_reg *pre, *post, *idle_pre, *idle_post, *active;
	unsigned int n_pre, n_post, n_idle_pre, n_idle_post, n_active;
};

/*
 * Tegra Note 7. REG_PERIOD 0x03c1 gives 224 frames/s; without REG_MEAS_A/B
 * the raw frame changes, without REG_LEGACY_MODE no frames come.
 */
static const struct max11936_reg tegratab_pre[] = {
	{ REG_MEAS_A, 0x0b01 },
	{ REG_MEAS_B, 0x0b69 },
	{ REG_PERIOD, 0x03c1 },
};

static const struct max11936_reg tegratab_post[] = {
	{ REG_MODE, 0x0040 },
	{ REG_ENABLE, 0x0001 },
	{ REG_LEGACY_MODE, 0x0001 },
};

/* wake limits, wake mode, period 0x208d (about 26 Hz), scanning on */
static const struct max11936_reg tegratab_idle_pre[] = {
	{ REG_WAKE_LIM, 0x005a },
	{ REG_WAKE_LIM + 1, 0xffa6 },
	{ REG_WAKE_LIM + 2, 0x7fff },
	{ REG_WAKE_LIM + 3, 0x8000 },
};

static const struct max11936_reg tegratab_idle_post[] = {
	{ REG_MODE, 0x0020 },
	{ REG_WAKE_A, 0x00c5 },
	{ REG_WAKE_B, 0x000a },
	{ REG_PERIOD, 0x208d },
	{ REG_SCAN, 0x0081 },
};

static const struct max11936_reg tegratab_active[] = {
	{ REG_SCAN, 0x0000 },
	{ REG_STATUS, 0xffff },
	{ REG_MODE, 0x0040 },
	{ REG_WAKE_A, 0x0000 },
	{ REG_PERIOD, 0x03c1 },
	{ REG_LEGACY_MODE, 0x0001 },
};

static const u8 tegratab_tail[] = {
	0x00, 0xff, 0xff, 0xfe, 0xfe, 0xdc, 0xdc, 0x00, 0x55,
	0x00, 0x01, 0x01, 0x1f, 0x00, 0x00, 0x20, 0x20,
};

static const struct max11936_data max11936_tegratab_data = {
	.panel = &max11936_tegratab,
	.rx_a = 15,
	.rx_b = 4,
	.tail = tegratab_tail,
	.tail_len = sizeof(tegratab_tail),
	.buf0 = 0x3000,
	.buf1 = 0x33d8,
	.buf_ref = 0x37b0,
	.wake_mask = 0x01c0,
	.pre = tegratab_pre,
	.n_pre = ARRAY_SIZE(tegratab_pre),
	.post = tegratab_post,
	.n_post = ARRAY_SIZE(tegratab_post),
	.idle_pre = tegratab_idle_pre,
	.n_idle_pre = ARRAY_SIZE(tegratab_idle_pre),
	.idle_post = tegratab_idle_post,
	.n_idle_post = ARRAY_SIZE(tegratab_idle_post),
	.active = tegratab_active,
	.n_active = ARRAY_SIZE(tegratab_active),
};

struct max11936 {
	struct spi_device *spi;
	const struct max11936_data *data;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset;
	struct regulator *avdd;
	struct regulator *dvdd;

	/*
	 * Protects the controller (SPI, power, mode) and the evaluation state;
	 * taken by the interrupt thread. Start and stop run under the input
	 * device mutex. Stop disables the interrupt, waiting for a running
	 * thread, before it takes the lock. MAX11936_IRQ_ON in @flags is set
	 * while the interrupt is enabled; whoever clears it (stop, or the
	 * thread giving up on a fault) disables the interrupt, so each enable
	 * is matched by exactly one disable.
	 */
	struct mutex lock;
	unsigned long flags;
	bool running;
	bool powered;
	bool legacy;
	bool idle;
	unsigned int fails;
	unsigned int spurious;
	ktime_t last_touch;

	u8 *drive_code;
	u8 *lines;
	unsigned int drive_code_len, lines_len;
	unsigned int raw_words, frame_words;
	u16 *frame;		/* raw frame, status copy, one more word */
	__le16 *ref;		/* reference frame for the idle mode */
	struct max11936_algo *algo;
	struct max11936_slot slots[MAX11936_MAX_CONTACTS];
	u8 req[8 + 2 * MAX11936_PAGE_WORDS];
	u16 page[4 + MAX11936_PAGE_WORDS];	/* legacy page, method 2 data */

	/* DMA safe, not shared with the fields above */
	u8 tx[MAX11936_BUF_SIZE] __aligned(ARCH_DMA_MINALIGN);
	u8 rx[MAX11936_BUF_SIZE] __aligned(ARCH_DMA_MINALIGN);
};

/*
 * Drive code table: 256 bytes per 8 steps. In each block, drive line s has
 * two bytes, two bits per step from the least significant end (01: +,
 * 10: -). Step k drives line s with symbol (s + k) % n_tx of the code.
 */
static void max11936_gen_drive_code(const struct max11936_data *d, u8 *t)
{
	int n = d->panel->n_tx;

	for (int k = 0; k < n; k++) {
		for (int s = 0; s < n; s++) {
			int i = (s + k) % n;
			bool plus = (d->panel->code >> (n - 1 - i)) & 1;

			t[256 * (k / 8) + 2 * s + (k % 8) / 4] |=
				(plus ? 1 : 2) << (2 * (k % 4));
		}
	}
}

/*
 * Line table: numbers of drive and sense lines, drive lines in order, sense
 * lines reversed, two words per sense line, then fixed bytes.
 */
static void max11936_gen_lines(const struct max11936_data *d, u8 *t)
{
	int nt = d->panel->n_tx, nr = d->panel->n_rx, p = 0;

	t[p++] = nt;
	t[p++] = nr;
	for (int i = 0; i < nt; i++)
		t[p++] = i;
	for (int i = 0; i < nr; i++)
		t[p++] = nr - 1 - i;
	for (int i = 0; i < nr; i++) {
		t[p++] = d->rx_a;
		t[p++] = 0;
	}
	for (int i = 0; i < nr; i++) {
		t[p++] = d->rx_b;
		t[p++] = 0;
	}
	memcpy(t + p, d->tail, d->tail_len);
}

/*
 * One SPI transfer: address << 1 (bit 0 set for a read), then 16-bit words,
 * all big endian. max11936_read() returns the words in CPU order. Data for
 * max11936_write() are byte streams of little endian words (as the tables
 * are laid out) and go out swapped word by word; an odd last byte goes out
 * as it is.
 */
static int max11936_read(struct max11936 *ts, u16 addr, u16 *buf,
			 unsigned int words)
{
	struct spi_transfer t = {
		.tx_buf = ts->tx,
		.rx_buf = ts->rx,
		.len = 2 + 2 * words,
	};
	int error;

	if (t.len > MAX11936_BUF_SIZE)
		return -EINVAL;

	memset(ts->tx, 0xff, t.len);
	put_unaligned_be16(addr << 1 | 1, ts->tx);
	error = spi_sync_transfer(ts->spi, &t, 1);
	if (error)
		return error;

	for (unsigned int i = 0; i < words; i++)
		buf[i] = get_unaligned_be16(ts->rx + 2 + 2 * i);

	return 0;
}

static int max11936_write(struct max11936 *ts, u16 addr, const u8 *bytes,
			  unsigned int len)
{
	unsigned int i;

	if (2 + len > MAX11936_BUF_SIZE)
		return -EINVAL;

	put_unaligned_be16(addr << 1, ts->tx);
	for (i = 0; i + 1 < len; i += 2)
		put_unaligned_be16(get_unaligned_le16(bytes + i), ts->tx + 2 + i);
	if (len & 1)
		ts->tx[2 + i] = bytes[i];

	return spi_write(ts->spi, ts->tx, 2 + len);
}

static int max11936_write_word(struct max11936 *ts, u16 addr, u16 value)
{
	__le16 v = cpu_to_le16(value);

	return max11936_write(ts, addr, (const u8 *)&v, sizeof(v));
}

/* one word, or a negative error */
static int max11936_read_word(struct max11936 *ts, u16 addr)
{
	u16 value;
	int error;

	error = max11936_read(ts, addr, &value, 1);
	if (error)
		return error;

	return value;
}

/* reads the word at @addr until it is MB_DONE, without a pause */
static int max11936_poll(struct max11936 *ts, u16 addr)
{
	int error, status;

	error = read_poll_timeout(max11936_read_word, status,
				  status < 0 || status == MB_DONE,
				  0, MAX11936_POLL_US, false, ts, addr);
	if (error)
		return error;

	return status < 0 ? status : 0;
}

static int max11936_legacy(struct max11936 *ts, bool on)
{
	int error;

	error = max11936_write_word(ts, REG_LEGACY, on ? LEGACY_ON : LEGACY_OFF);
	usleep_range(100, 120);
	if (error || on)
		return error;

	return max11936_poll(ts, REG_LEGACY);
}

/*
 * Method 2: request in the mailbox, wait for it, data at REG_DATA. @bytes
 * are little endian words both ways.
 */
static int max11936_page(struct max11936 *ts, u16 addr, u8 *bytes,
			 unsigned int len, bool write)
{
	unsigned int words = len / 2;
	u8 *req = ts->req;
	int error;

	put_unaligned_le16(MB_REQUEST, req);
	put_unaligned_le16(write ? addr << 1 : addr << 1 | 1, req + 2);
	put_unaligned_le16(words, req + 4);

	if (write) {
		put_unaligned_le16(0, req + 6);
		memcpy(req + 8, bytes, len);
		error = max11936_write(ts, REG_MAILBOX, req, 8 + len);
		if (error)
			return error;

		return max11936_poll(ts, REG_MAILBOX);
	}

	error = max11936_write(ts, REG_MAILBOX, req, 6);
	if (error)
		return error;

	error = max11936_poll(ts, REG_MAILBOX);
	if (error)
		return error;

	error = max11936_read(ts, REG_DATA, ts->page, words);
	if (error)
		return error;

	for (unsigned int i = 0; i < words; i++)
		put_unaligned_le16(ts->page[i], bytes + 2 * i);

	return 0;
}

/*
 * While legacy frames are on, every request is wrapped in off and on. As
 * in NVIDIA's driver, a failed off is not an error of its own: the request
 * then fails, or the controller has answered it anyway.
 */
static int max11936_access(struct max11936 *ts, u16 addr, u8 *bytes,
			   unsigned int len, bool write)
{
	int error, legacy_error;

	for (unsigned int off = 0; off < len; ) {
		unsigned int n = min(len - off, 2 * MAX11936_PAGE_WORDS);

		if (ts->legacy)
			max11936_legacy(ts, false);

		error = max11936_page(ts, addr + off / 2, bytes + off, n, write);
		if (ts->legacy) {
			legacy_error = max11936_legacy(ts, true);
			if (!error)
				error = legacy_error;
		}
		if (error)
			return error;

		off += n;
	}

	return 0;
}

static int max11936_write_reg(struct max11936 *ts, u16 reg, u16 value)
{
	__le16 v = cpu_to_le16(value);

	return max11936_access(ts, reg, (u8 *)&v, sizeof(v), true);
}

static int max11936_write_regs(struct max11936 *ts,
			       const struct max11936_reg *r, unsigned int n)
{
	int error;

	for (unsigned int i = 0; i < n; i++) {
		error = max11936_write_reg(ts, r[i].reg, r[i].value);
		if (error)
			return error;
	}

	return 0;
}

static int max11936_read_reg(struct max11936 *ts, u16 reg, u16 *value)
{
	__le16 v;
	int error;

	error = max11936_access(ts, reg, (u8 *)&v, sizeof(v), false);
	if (error)
		return error;

	*value = le16_to_cpu(v);
	return 0;
}

static int max11936_power_on(struct max11936 *ts)
{
	int error;

	gpiod_set_value_cansleep(ts->reset, 1);
	usleep_range(4000, 4800);
	error = regulator_enable(ts->avdd);
	if (error)
		return error;
	usleep_range(100, 300);
	error = regulator_enable(ts->dvdd);
	if (error) {
		regulator_disable(ts->avdd);
		return error;
	}
	usleep_range(300, 400);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(MAX11936_RESET_DELAY_MS);
	ts->powered = true;

	/* the controller expects this first, meaning not known */
	return max11936_write_reg(ts, REG_STATUS, 0x8000);
}

static void max11936_power_off(struct max11936 *ts)
{
	if (!ts->powered)
		return;

	gpiod_set_value_cansleep(ts->reset, 1);
	usleep_range(100, 120);
	regulator_disable(ts->dvdd);
	usleep_range(3000, 3800);
	regulator_disable(ts->avdd);
	ts->powered = false;
	ts->legacy = false;
}

static int max11936_read_id(struct max11936 *ts)
{
	u16 id[2];
	int error;

	error = max11936_read_reg(ts, REG_ID0, &id[0]);
	if (error)
		return error;

	error = max11936_read_reg(ts, REG_ID1, &id[1]);
	if (error)
		return error;

	/* the bus answers, but nothing drives it */
	if ((!id[0] && !id[1]) || (id[0] == 0xffff && id[1] == 0xffff))
		return -ENODEV;

	dev_dbg(&ts->spi->dev, "controller id %04x %04x\n", id[0], id[1]);
	return 0;
}

static int max11936_init_chip(struct max11936 *ts)
{
	const struct max11936_data *d = ts->data;
	int error;

	error = max11936_write_regs(ts, d->pre, d->n_pre);
	if (error)
		return error;

	error = max11936_access(ts, REG_DRIVE_CODE, ts->drive_code,
				ts->drive_code_len, true);
	if (error)
		return error;

	error = max11936_access(ts, REG_LINES, ts->lines, ts->lines_len, true);
	if (error)
		return error;

	error = max11936_write_regs(ts, d->post, d->n_post);
	if (error)
		return error;

	error = max11936_legacy(ts, true);
	if (error)
		return error;

	ts->legacy = true;
	return 0;
}

static void max11936_stop_scan(struct max11936 *ts)
{
	if (!ts->powered)
		return;

	if (ts->legacy) {
		max11936_legacy(ts, false);
		ts->legacy = false;
	}
	max11936_write_reg(ts, REG_LEGACY_MODE, 0);
	max11936_write_reg(ts, REG_SCAN, 0);
	max11936_write_reg(ts, REG_STATUS, 0xffff);
	usleep_range(MAX11936_STOP_DELAY_US, MAX11936_STOP_DELAY_US + 1000);
	max11936_write_reg(ts, REG_STATUS, 0xffff);
}

/*
 * Power, reset and the start sequence as the vendor daemon ran it at start
 * and resume (id, tables, registers), then scanning off. About 250 ms.
 * Under ts->lock.
 */
static int max11936_power_up(struct max11936 *ts)
{
	int error;

	error = max11936_power_on(ts);
	if (error)
		goto err_power_off;

	error = max11936_read_id(ts);
	if (error)
		goto err_power_off;

	error = max11936_init_chip(ts);
	if (error)
		goto err_power_off;

	max11936_stop_scan(ts);
	return 0;

err_power_off:
	max11936_power_off(ts);
	return error;
}

/* scanning on: the sequence the vendor daemon used to leave the idle mode */
static int max11936_scan_on(struct max11936 *ts)
{
	const struct max11936_data *d = ts->data;
	int error;

	error = max11936_write_regs(ts, d->active, d->n_active);
	if (error)
		return error;

	error = max11936_legacy(ts, true);
	if (error)
		return error;

	ts->legacy = true;
	return 0;
}

/*
 * A legacy page: [0] PAGE_DATA (PAGE_NOT_READY: no frame), [1] chip address
 * of the page, [2] words, [3] MB_REQUEST (PAGE_NOT_LEGACY: legacy mode got
 * lost), then the data. The word after the raw frame is a copy of the
 * status register.
 */
static int max11936_read_frame(struct max11936 *ts)
{
	u16 *page = ts->page;
	unsigned int len = ts->frame_words, off = 0;
	u16 base = 0;
	int error;

	while (off < len) {
		unsigned int n = min(len - off, MAX11936_PAGE_WORDS);

		error = max11936_read(ts, REG_MAILBOX, page, n + 4);
		if (error)
			return error;

		if (page[3] == PAGE_NOT_LEGACY) {
			max11936_write_reg(ts, REG_LEGACY_MODE, 1);
			max11936_legacy(ts, true);
			return -EAGAIN;
		}

		usleep_range(MAX11936_PAGE_DELAY_US, MAX11936_PAGE_DELAY_US + 25);

		if (page[0] != PAGE_DATA) {
			max11936_write_reg(ts, REG_LEGACY_MODE, 1);
			return -EAGAIN;
		}
		if (!off && (page[1] == ts->data->buf0 || page[1] == ts->data->buf1))
			base = page[1];
		if (page[1] != base + off) {
			max11936_write_reg(ts, REG_LEGACY_MODE, 1);
			return -EAGAIN;
		}

		memcpy(ts->frame + off, page + 4, 2 * n);
		off += n;
	}

	return 0;
}

static void max11936_release_all(struct max11936 *ts)
{
	struct input_dev *input = ts->input;

	for (int i = 0; i < MAX11936_MAX_CONTACTS; i++) {
		if (ts->slots[i].active && ts->slots[i].reported) {
			input_mt_slot(input, i);
			input_mt_report_slot_inactive(input);
		}
	}
	memset(ts->slots, 0, sizeof(ts->slots));
	input_mt_sync_frame(input);
	input_sync(input);
}

static void max11936_report(struct max11936 *ts,
			    const struct max11936_contact *c, int n)
{
	struct input_mt_pos pos[MAX11936_MAX_CONTACTS];
	int slot[MAX11936_MAX_CONTACTS];
	struct input_dev *input = ts->input;
	int error;

	for (int i = 0; i < n; i++)
		touchscreen_set_mt_pos(&pos[i], &ts->prop, c[i].x, c[i].y);

	error = input_mt_assign_slots(input, slot, pos, n, MAX11936_DMAX);
	if (error) {
		dev_err_ratelimited(&ts->spi->dev, "slot assignment failed: %d\n",
				    error);
		return;
	}
	max11936_slots_match(ts->slots, MAX11936_MAX_CONTACTS, c, slot, n,
			     MAX11936_DMAX);
	max11936_slots_update(ts->data->panel, ts->slots, MAX11936_MAX_CONTACTS,
			      c, slot, n);

	for (int i = 0; i < MAX11936_MAX_CONTACTS; i++) {
		const struct max11936_slot *s = &ts->slots[i];

		if (!s->active || !s->reported)
			continue;
		input_mt_slot(input, i);
		input_mt_report_slot_state(input, s->pen ? MT_TOOL_PEN :
						      MT_TOOL_FINGER, true);
		touchscreen_report_pos(input, &ts->prop, s->x, s->y, true);
	}
	input_mt_sync_frame(input);
	input_sync(input);
}

static int max11936_enter_idle(struct max11936 *ts)
{
	const struct max11936_data *d = ts->data;
	int error;

	max11936_release_all(ts);
	max11936_stop_scan(ts);

	error = max11936_write_regs(ts, d->idle_pre, d->n_idle_pre);
	if (error)
		return error;

	/* the last frame without a contact is the reference */
	for (unsigned int i = 0; i < ts->raw_words; i++)
		ts->ref[i] = cpu_to_le16(ts->frame[i]);
	error = max11936_access(ts, d->buf_ref, (u8 *)ts->ref,
				2 * ts->raw_words, true);
	if (error)
		return error;

	error = max11936_write_regs(ts, d->idle_post, d->n_idle_post);
	if (error)
		return error;

	ts->idle = true;
	ts->spurious = 0;
	return 0;
}

static int max11936_wake(struct max11936 *ts)
{
	const struct max11936_data *d = ts->data;
	u16 status = 0;
	int error;

	error = max11936_read_reg(ts, REG_STATUS, &status);
	if (!error && !(status & d->wake_mask) &&
	    ++ts->spurious < MAX11936_SPURIOUS) {
		usleep_range(1000, 2000);
		return 0;
	}

	error = max11936_scan_on(ts);
	if (error)
		return error;

	ts->idle = false;
	ts->last_touch = ktime_get();
	return 0;
}

/* gives up until the next open: stops and powers off the controller */
static void max11936_fault(struct max11936 *ts, const char *why, int error)
{
	dev_err(&ts->spi->dev, "%s: %d, touchscreen off until reopened\n",
		why, error);
	/* a level interrupt would fire for ever while the line stays low */
	if (test_and_clear_bit(MAX11936_IRQ_ON, &ts->flags))
		disable_irq_nosync(ts->spi->irq);
	max11936_release_all(ts);
	max11936_stop_scan(ts);
	max11936_power_off(ts);
	ts->running = false;
	ts->idle = false;
}

static void max11936_service(struct max11936 *ts)
{
	struct max11936_contact c[MAX11936_MAX_CONTACTS];
	int error, n;

	error = max11936_read_frame(ts);
	if (error) {
		if (++ts->fails >= MAX11936_MAX_FAILS)
			max11936_fault(ts, "no frames", error);
		else
			usleep_range(1000, 2000);
		return;
	}
	ts->fails = 0;

	/*
	 * Status bit 0x04 marks a disturbed frame. With avdd at 3.0 V it was
	 * set in 24 of about 60000 frames, all during pen strokes; one of them
	 * had the pen column smeared over all drive lines, which decodes to a
	 * line of false contacts. With avdd at 2.85 V it was set in about 11 %
	 * of the frames, mostly without a touch. Keep the contacts of the
	 * previous frame.
	 */
	if (ts->frame[ts->raw_words] & STATUS_BAD_FRAME)
		return;

	n = max11936_algo_frame(ts->algo, (const s16 *)ts->frame, ts->slots,
				MAX11936_MAX_CONTACTS, c);
	max11936_report(ts, c, n);

	if (n) {
		ts->last_touch = ktime_get();
		return;
	}

	if (ktime_ms_delta(ktime_get(), ts->last_touch) <= MAX11936_IDLE_MS)
		return;

	error = max11936_enter_idle(ts);
	if (error)
		max11936_fault(ts, "entering idle mode failed", error);
}

static irqreturn_t max11936_irq(int irq, void *dev_id)
{
	struct max11936 *ts = dev_id;
	int error;

	guard(mutex)(&ts->lock);

	if (!ts->running)
		return IRQ_HANDLED;

	if (ts->idle) {
		error = max11936_wake(ts);
		if (error)
			max11936_fault(ts, "leaving idle mode failed", error);
	} else {
		max11936_service(ts);
	}

	return IRQ_HANDLED;
}

static void max11936_stop(struct max11936 *ts)
{
	if (test_and_clear_bit(MAX11936_IRQ_ON, &ts->flags))
		disable_irq(ts->spi->irq);

	guard(mutex)(&ts->lock);
	if (ts->running) {
		max11936_release_all(ts);
		max11936_stop_scan(ts);
	}
	ts->running = false;
	ts->idle = false;
}

/*
 * Starts scanning; sets the controller up again first if it was powered
 * off by suspend or after a fault. Under ts->lock.
 */
static int max11936_start_chip(struct max11936 *ts)
{
	int error;

	if (!ts->powered) {
		error = max11936_power_up(ts);
		if (error)
			return error;
	}

	error = max11936_scan_on(ts);
	if (error) {
		/* set up from scratch on the next start */
		max11936_power_off(ts);
		return error;
	}

	max11936_algo_reset(ts->algo, ts->data->panel);
	memset(ts->slots, 0, sizeof(ts->slots));
	ts->fails = 0;
	ts->idle = false;
	ts->last_touch = ktime_get();
	ts->running = true;
	return 0;
}

static int max11936_start(struct max11936 *ts)
{
	int error;

	scoped_guard(mutex, &ts->lock) {
		error = max11936_start_chip(ts);
		if (error)
			return error;
	}

	set_bit(MAX11936_IRQ_ON, &ts->flags);
	enable_irq(ts->spi->irq);
	return 0;
}

static int max11936_open(struct input_dev *input)
{
	struct max11936 *ts = input_get_drvdata(input);
	int error;

	error = max11936_start(ts);
	if (error) {
		dev_err(&ts->spi->dev, "failed to start: %d\n", error);
		return error;
	}

	return 0;
}

static void max11936_close(struct input_dev *input)
{
	struct max11936 *ts = input_get_drvdata(input);

	max11936_stop(ts);
}

static void max11936_power_down(void *data)
{
	struct max11936 *ts = data;

	guard(mutex)(&ts->lock);
	max11936_power_off(ts);
}

static int max11936_setup(struct max11936 *ts)
{
	struct device *dev = &ts->spi->dev;
	int error;

	scoped_guard(mutex, &ts->lock)
		error = max11936_power_up(ts);
	if (error)
		return dev_err_probe(dev, error, "failed to set up the controller\n");

	return devm_add_action_or_reset(dev, max11936_power_down, ts);
}

static int max11936_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	const struct max11936_data *d;
	const struct max11936_panel *p;
	struct input_dev *input;
	struct max11936 *ts;
	int error;

	d = spi_get_device_match_data(spi);
	if (!d)
		return -ENODEV;
	p = d->panel;

	if (!spi->irq)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->spi = spi;
	ts->data = d;
	ts->raw_words = (p->n_tx + 1) * p->n_rx;
	ts->frame_words = ts->raw_words + 2;
	ts->drive_code_len = 256 * DIV_ROUND_UP(p->n_tx, 8);
	ts->lines_len = 2 + p->n_tx + 5 * p->n_rx + d->tail_len;
	spi_set_drvdata(spi, ts);

	error = devm_mutex_init(dev, &ts->lock);
	if (error)
		return error;

	ts->frame = devm_kcalloc(dev, ts->frame_words, sizeof(*ts->frame),
				 GFP_KERNEL);
	ts->drive_code = devm_kzalloc(dev, ts->drive_code_len, GFP_KERNEL);
	ts->ref = devm_kcalloc(dev, ts->raw_words, sizeof(*ts->ref), GFP_KERNEL);
	ts->lines = devm_kzalloc(dev, ts->lines_len, GFP_KERNEL);
	ts->algo = devm_kzalloc(dev, sizeof(*ts->algo), GFP_KERNEL);
	if (!ts->frame || !ts->ref || !ts->drive_code || !ts->lines || !ts->algo)
		return -ENOMEM;

	error = max11936_panel_check(p);
	if (error)
		return error;
	max11936_algo_reset(ts->algo, p);
	max11936_gen_drive_code(d, ts->drive_code);
	max11936_gen_lines(d, ts->lines);

	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset),
				     "failed to get reset gpio\n");

	ts->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(ts->avdd))
		return dev_err_probe(dev, PTR_ERR(ts->avdd),
				     "failed to get avdd supply\n");

	ts->dvdd = devm_regulator_get(dev, "dvdd");
	if (IS_ERR(ts->dvdd))
		return dev_err_probe(dev, PTR_ERR(ts->dvdd),
				     "failed to get dvdd supply\n");

	error = max11936_setup(ts);
	if (error)
		return error;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	ts->input = input;
	input->name = "MAX11936 touchscreen";
	input->id.bustype = BUS_SPI;
	input->open = max11936_open;
	input->close = max11936_close;
	input_set_drvdata(input, ts);

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, p->x_max, p->fuzz, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, p->y_max, p->fuzz, 0);
	input_set_abs_params(input, ABS_MT_TOOL_TYPE, 0, MT_TOOL_MAX, 0, 0);
	touchscreen_parse_properties(input, true, &ts->prop);

	error = input_mt_init_slots(input, MAX11936_MAX_CONTACTS,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED |
				    INPUT_MT_TRACK);
	if (error)
		return error;

	error = devm_request_threaded_irq(dev, spi->irq, NULL, max11936_irq,
					  IRQF_ONESHOT | IRQF_NO_AUTOEN,
					  MAX11936_NAME, ts);
	if (error)
		return dev_err_probe(dev, error, "failed to request irq\n");

	error = input_register_device(input);
	if (error)
		return dev_err_probe(dev, error, "failed to register input device\n");

	return 0;
}

static int max11936_suspend(struct device *dev)
{
	struct max11936 *ts = dev_get_drvdata(dev);

	guard(mutex)(&ts->input->mutex);
	if (input_device_enabled(ts->input))
		max11936_stop(ts);

	guard(mutex)(&ts->lock);
	max11936_power_off(ts);
	return 0;
}

static int max11936_resume(struct device *dev)
{
	struct max11936 *ts = dev_get_drvdata(dev);

	guard(mutex)(&ts->input->mutex);
	if (input_device_enabled(ts->input))
		return max11936_start(ts);

	guard(mutex)(&ts->lock);
	return max11936_power_up(ts);
}

static DEFINE_SIMPLE_DEV_PM_OPS(max11936_pm, max11936_suspend, max11936_resume);

static const struct of_device_id max11936_of_match[] = {
	{ .compatible = "maxim,max11936", .data = &max11936_tegratab_data },
	{ }
};
MODULE_DEVICE_TABLE(of, max11936_of_match);

static const struct spi_device_id max11936_spi_ids[] = {
	{ "max11936", (kernel_ulong_t)&max11936_tegratab_data },
	{ }
};
MODULE_DEVICE_TABLE(spi, max11936_spi_ids);

static struct spi_driver max11936_driver = {
	.driver = {
		.name = MAX11936_NAME,
		.of_match_table = max11936_of_match,
		.pm = pm_sleep_ptr(&max11936_pm),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = max11936_probe,
	.id_table = max11936_spi_ids,
};
module_spi_driver(max11936_driver);

MODULE_AUTHOR("Patrick Fischer <admin@tsv-stahl-riesa.de>");
MODULE_DESCRIPTION("Maxim MAX11936 touchscreen driver");
MODULE_LICENSE("GPL");
