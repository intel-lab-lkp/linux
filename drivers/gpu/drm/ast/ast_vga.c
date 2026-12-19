// SPDX-License-Identifier: MIT

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>

#include "ast_ddc.h"
#include "ast_drv.h"

/*
 * ITE IT66121 HDMI transmitter
 *
 * Some boards, such as the Raptor Blackbird, feed the VGA output into an
 * IT66121 and have an HDMI connector instead of a VGA one. The monitor's DDC
 * lines then end at the transmitter, and the transmitter's own control
 * interface sits on what would be the VGA DDC bus. Firmware sets the
 * transmitter up; all that is needed here is to ask it for the hotplug state
 * and to read the EDID through its DDC master.
 */

#define AST_IT66121_I2C_ADDR		0x4c
#define AST_IT66121_NUM_TRIES		5
#define AST_IT66121_DDC_TIMEOUT_MS	200

#define AST_IT66121_REG_VENDOR_ID0	0x00
#define AST_IT66121_REG_SYS_STATUS	0x0e
#define AST_IT66121_SYS_STATUS_HPD	BIT(6)
#define AST_IT66121_REG_MASTER_SEL	0x10
#define AST_IT66121_MASTER_SEL_HOST	BIT(0)
#define AST_IT66121_REG_DDC_HEADER	0x11
#define AST_IT66121_DDC_HEADER_EDID	0xa0
#define AST_IT66121_REG_DDC_OFFSET	0x12
#define AST_IT66121_REG_DDC_BYTE	0x13
#define AST_IT66121_REG_DDC_SEGMENT	0x14
#define AST_IT66121_REG_DDC_COMMAND	0x15
#define AST_IT66121_DDC_COMMAND_EDID	0x03
#define AST_IT66121_DDC_COMMAND_CLR	0x09
#define AST_IT66121_DDC_COMMAND_PULSE	0x0a
#define AST_IT66121_DDC_COMMAND_ABORT	0x0f
#define AST_IT66121_REG_DDC_STATUS	0x16
#define AST_IT66121_DDC_STATUS_DONE	BIT(7)
#define AST_IT66121_DDC_STATUS_ERROR	(BIT(5) | BIT(4) | BIT(3))
#define AST_IT66121_REG_DDC_FIFO	0x17
#define AST_IT66121_DDC_FIFO_SIZE	32

static int ast_it66121_read(struct i2c_adapter *ddc, u8 reg, u8 *buf, u16 len)
{
	struct i2c_msg msgs[] = {
		{ .addr = AST_IT66121_I2C_ADDR, .len = 1, .buf = &reg },
		{ .addr = AST_IT66121_I2C_ADDR, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	ret = i2c_transfer(ddc, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;

	return ret == ARRAY_SIZE(msgs) ? 0 : -EIO;
}

static int ast_it66121_write(struct i2c_adapter *ddc, u8 reg, u8 val)
{
	u8 buf[] = { reg, val };
	struct i2c_msg msg = { .addr = AST_IT66121_I2C_ADDR, .len = sizeof(buf), .buf = buf };
	int ret;

	ret = i2c_transfer(ddc, &msg, 1);
	if (ret < 0)
		return ret;

	return ret == 1 ? 0 : -EIO;
}

/*
 * Bit-banged transfers can fail spuriously on a loaded machine, which is why
 * drm_do_probe_ddc_edid() tries several times. Do the same here, unless
 * nothing answers at the transmitter's address.
 */
static int ast_it66121_read_retry(struct i2c_adapter *ddc, u8 reg, u8 *buf, u16 len)
{
	unsigned int i;
	int ret;

	for (i = 0; i < AST_IT66121_NUM_TRIES; ++i) {
		ret = ast_it66121_read(ddc, reg, buf, len);
		if (!ret || ret == -ENXIO)
			break;
	}

	return ret;
}

static bool ast_it66121_probe(struct i2c_adapter *ddc)
{
	u8 id[4];

	if (ast_it66121_read_retry(ddc, AST_IT66121_REG_VENDOR_ID0, id, sizeof(id)))
		return false;

	/* vendor 0x4954, device 0x612 */
	return id[0] == 0x54 && id[1] == 0x49 && id[2] == 0x12 && (id[3] & 0x0f) == 0x06;
}

static enum drm_connector_status
ast_it66121_detect(struct i2c_adapter *ddc, enum drm_connector_status last_status)
{
	u8 status;

	/* Without an answer, there is no reason to assume a change. */
	if (ast_it66121_read_retry(ddc, AST_IT66121_REG_SYS_STATUS, &status, 1))
		return last_status;

	return status & AST_IT66121_SYS_STATUS_HPD ?
	       connector_status_connected : connector_status_disconnected;
}

static int ast_it66121_ddc_wait(struct i2c_adapter *ddc)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(AST_IT66121_DDC_TIMEOUT_MS);
	bool expired;
	u8 status;
	int ret;

	for (;;) {
		expired = time_after(jiffies, timeout);

		ret = ast_it66121_read_retry(ddc, AST_IT66121_REG_DDC_STATUS, &status, 1);
		if (ret)
			return ret;
		if (status & AST_IT66121_DDC_STATUS_ERROR)
			return -EIO;
		if (status & AST_IT66121_DDC_STATUS_DONE)
			return 0;
		if (expired)
			return -ETIMEDOUT;

		usleep_range(1000, 2000);
	}
}

/*
 * Get the DDC master ready for the next command after a failure. It keeps its
 * error state, and ignores commands, until the failed command has been aborted.
 * An abort that arrives while a command is still running leaves it busy for
 * good. Clock pulses on the monitor's bus and another abort end that state.
 */
static void ast_it66121_ddc_recover(struct i2c_adapter *ddc)
{
	ast_it66121_ddc_wait(ddc);

	ast_it66121_write(ddc, AST_IT66121_REG_MASTER_SEL, AST_IT66121_MASTER_SEL_HOST);
	ast_it66121_write(ddc, AST_IT66121_REG_DDC_COMMAND, AST_IT66121_DDC_COMMAND_ABORT);
	if (ast_it66121_ddc_wait(ddc) != -ETIMEDOUT)
		return;

	ast_it66121_write(ddc, AST_IT66121_REG_DDC_COMMAND, AST_IT66121_DDC_COMMAND_PULSE);
	ast_it66121_ddc_wait(ddc);
	ast_it66121_write(ddc, AST_IT66121_REG_DDC_COMMAND, AST_IT66121_DDC_COMMAND_ABORT);
	ast_it66121_ddc_wait(ddc);
}

static int ast_it66121_read_edid_block(struct i2c_adapter *ddc, u8 *buf, unsigned int block,
				       size_t len)
{
	unsigned int offset = (block % 2) * len;
	unsigned int segment = block / 2;
	size_t remain = len;
	size_t cnt;
	int ret;

	ret = ast_it66121_write(ddc, AST_IT66121_REG_MASTER_SEL, AST_IT66121_MASTER_SEL_HOST);
	if (ret)
		return ret;
	ret = ast_it66121_write(ddc, AST_IT66121_REG_DDC_HEADER, AST_IT66121_DDC_HEADER_EDID);
	if (ret)
		return ret;

	while (remain) {
		cnt = min_t(size_t, remain, AST_IT66121_DDC_FIFO_SIZE);

		ret = ast_it66121_write(ddc, AST_IT66121_REG_DDC_COMMAND,
					AST_IT66121_DDC_COMMAND_CLR);
		if (ret)
			return ret;
		ret = ast_it66121_ddc_wait(ddc);
		if (ret)
			return ret;

		ret = ast_it66121_write(ddc, AST_IT66121_REG_DDC_OFFSET, offset);
		if (ret)
			return ret;
		ret = ast_it66121_write(ddc, AST_IT66121_REG_DDC_BYTE, cnt);
		if (ret)
			return ret;
		ret = ast_it66121_write(ddc, AST_IT66121_REG_DDC_SEGMENT, segment);
		if (ret)
			return ret;
		ret = ast_it66121_write(ddc, AST_IT66121_REG_DDC_COMMAND,
					AST_IT66121_DDC_COMMAND_EDID);
		if (ret)
			return ret;
		ret = ast_it66121_ddc_wait(ddc);
		if (ret)
			return ret;

		/* The FIFO register does not advance the register address. */
		ret = ast_it66121_read(ddc, AST_IT66121_REG_DDC_FIFO, buf, cnt);
		if (ret)
			return ret;

		buf += cnt;
		offset += cnt;
		remain -= cnt;
	}

	return 0;
}

static int ast_it66121_get_edid_block(void *context, u8 *buf, unsigned int block, size_t len)
{
	struct i2c_adapter *ddc = context;
	unsigned int i;
	int ret;

	/* The EDID core does not call again after an error, so retry here. */
	for (i = 0; i < AST_IT66121_NUM_TRIES; ++i) {
		ret = ast_it66121_read_edid_block(ddc, buf, block, len);
		if (!ret || ret == -ENXIO)
			break;

		ast_it66121_ddc_recover(ddc);
	}

	return ret;
}

/*
 * Encoder
 */

static const struct drm_encoder_funcs ast_vga_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

/*
 * Connector
 */

static int ast_vga_connector_helper_get_modes(struct drm_connector *connector)
{
	struct ast_connector *ast_connector = to_ast_connector(connector);
	int count;

	if (ast_connector->physical_status == connector_status_connected &&
	    ast_connector->has_it66121) {
		const struct drm_edid *drm_edid;

		drm_edid = drm_edid_read_custom(connector, ast_it66121_get_edid_block,
						connector->ddc);
		drm_edid_connector_update(connector, drm_edid);
		count = drm_edid_connector_add_modes(connector);
		drm_edid_free(drm_edid);
	} else if (ast_connector->physical_status == connector_status_connected) {
		count = drm_connector_helper_get_modes(connector);
	} else {
		drm_edid_connector_update(connector, NULL);

		/*
		 * There's no EDID data without a connected monitor. Set BMC-
		 * compatible modes in this case. The XGA default resolution
		 * should work well for all BMCs.
		 */
		count = drm_add_modes_noedid(connector, 4096, 4096);
		if (count)
			drm_set_preferred_mode(connector, 1024, 768);
	}

	return count;
}

static int ast_vga_connector_helper_detect_ctx(struct drm_connector *connector,
					       struct drm_modeset_acquire_ctx *ctx,
					       bool force)
{
	struct ast_connector *ast_connector = to_ast_connector(connector);
	enum drm_connector_status status;

	if (ast_connector->has_it66121)
		status = ast_it66121_detect(connector->ddc, ast_connector->physical_status);
	else
		status = drm_connector_helper_detect_from_ddc(connector, ctx, force);

	if (status != ast_connector->physical_status)
		++connector->epoch_counter;
	ast_connector->physical_status = status;

	return connector_status_connected;
}

static const struct drm_connector_helper_funcs ast_vga_connector_helper_funcs = {
	.get_modes = ast_vga_connector_helper_get_modes,
	.detect_ctx = ast_vga_connector_helper_detect_ctx,
};

static const struct drm_connector_funcs ast_vga_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/*
 * Output
 */

int ast_vga_output_init(struct ast_device *ast)
{
	struct drm_device *dev = &ast->base;
	struct drm_crtc *crtc = &ast->crtc;
	struct i2c_adapter *ddc;
	struct drm_encoder *encoder;
	struct ast_connector *ast_connector;
	struct drm_connector *connector;
	int ret;

	/* DDC */

	ddc = ast_ddc_create(ast);
	if (IS_ERR(ddc))
		return PTR_ERR(ddc);

	/* encoder */

	encoder = &ast->output.vga.encoder;
	ret = drm_encoder_init(dev, encoder, &ast_vga_encoder_funcs,
			       DRM_MODE_ENCODER_DAC, NULL);
	if (ret)
		return ret;
	encoder->possible_crtcs = drm_crtc_mask(crtc);

	/* connector */

	ast_connector = &ast->output.vga.connector;
	connector = &ast_connector->base;
	ret = drm_connector_init_with_ddc(dev, connector, &ast_vga_connector_funcs,
					  DRM_MODE_CONNECTOR_VGA, ddc);
	if (ret)
		return ret;
	drm_connector_helper_add(connector, &ast_vga_connector_helper_funcs);

	connector->interlace_allowed = 0;
	connector->doublescan_allowed = 0;
	connector->polled = DRM_CONNECTOR_POLL_CONNECT | DRM_CONNECTOR_POLL_DISCONNECT;

	ast_connector->physical_status = connector->status;

	ast_connector->has_it66121 = ast_it66121_probe(ddc);
	if (ast_connector->has_it66121)
		drm_info(dev, "Using ITE IT66121 HDMI transmitter on the DDC bus\n");

	ret = drm_connector_attach_encoder(connector, encoder);
	if (ret)
		return ret;

	return 0;
}
