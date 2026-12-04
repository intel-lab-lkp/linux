// SPDX-License-Identifier: GPL-2.0
// LPC-style host command protocol for ChromeOS Embedded Controllers.
// Copyright (C) 2012-2015 Google, Inc

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/export.h>
#include <linux/platform_data/cros_ec_commands.h>
#include <linux/platform_data/cros_ec_proto.h>

#include "cros_ec_lpc_proto.h"

static int ec_response_timed_out(struct cros_ec_device *ec,
				 const struct cros_ec_lpc_io *io)
{
	unsigned long timeout = jiffies + (io->response_timeout_ms ?
		msecs_to_jiffies(io->response_timeout_ms) : HZ);
	u8 data;
	int ret;

	usleep_range(200, 300);
	do {
		ret = io->read(ec, EC_LPC_ADDR_HOST_CMD, 1, &data);
		if (ret < 0)
			return ret;
		if (!(data & EC_LPC_STATUS_BUSY_MASK))
			return 0;
		usleep_range(100, 200);
	} while (time_before(jiffies, timeout));

	return 1;
}

int cros_ec_lpc_pkt_xfer(struct cros_ec_device *ec,
			 const struct cros_ec_lpc_io *io,
			 struct cros_ec_command *msg)
{
	struct ec_host_response response;
	u8 sum;
	int ret = 0;
	u8 *dout;

	ret = cros_ec_prepare_tx(ec, msg);
	if (ret < 0)
		goto done;

	/* Write buffer */
	ret = io->write(ec, EC_LPC_ADDR_HOST_PACKET, ret, ec->dout);
	if (ret < 0)
		goto done;

	/* Here we go */
	sum = EC_COMMAND_PROTOCOL_3;
	ret = io->write(ec, EC_LPC_ADDR_HOST_CMD, 1, &sum);
	if (ret < 0)
		goto done;

	ret = ec_response_timed_out(ec, io);
	if (ret < 0)
		goto done;
	if (ret) {
		dev_warn(ec->dev, "EC response timed out\n");
		ret = io->timeout_error ?: -EIO;
		goto done;
	}

	/* Check result */
	ret = io->read(ec, EC_LPC_ADDR_HOST_DATA, 1, &sum);
	if (ret < 0)
		goto done;
	msg->result = ret;
	ret = cros_ec_check_result(ec, msg);
	if (ret)
		goto done;

	/* Read back response */
	dout = (u8 *)&response;
	ret = io->read(ec, EC_LPC_ADDR_HOST_PACKET, sizeof(response), dout);
	if (ret < 0)
		goto done;
	sum = ret;

	msg->result = response.result;

	if (response.data_len > msg->insize) {
		dev_err(ec->dev,
			"packet too long (%d bytes, expected %d)",
			response.data_len, msg->insize);
		ret = -EMSGSIZE;
		goto done;
	}

	/* Read response and process checksum */
	ret = io->read(ec, EC_LPC_ADDR_HOST_PACKET + sizeof(response),
		       response.data_len, msg->data);
	if (ret < 0)
		goto done;
	sum += ret;

	if (sum) {
		dev_err(ec->dev,
			"bad packet checksum %02x\n",
			response.checksum);
		ret = -EBADMSG;
		goto done;
	}

	/* Return actual amount of data received */
	ret = response.data_len;
done:
	return ret;
}
EXPORT_SYMBOL_GPL(cros_ec_lpc_pkt_xfer);

int cros_ec_lpc_cmd_xfer(struct cros_ec_device *ec,
			 const struct cros_ec_lpc_io *io,
			 struct cros_ec_command *msg)
{
	struct ec_lpc_host_args args;
	u8 sum;
	int ret = 0;

	if (msg->outsize > EC_PROTO2_MAX_PARAM_SIZE ||
	    msg->insize > EC_PROTO2_MAX_PARAM_SIZE) {
		dev_err(ec->dev,
			"invalid buffer sizes (out %d, in %d)\n",
			msg->outsize, msg->insize);
		return -EINVAL;
	}

	/* Now actually send the command to the EC and get the result */
	args.flags = EC_HOST_ARGS_FLAG_FROM_HOST;
	args.command_version = msg->version;
	args.data_size = msg->outsize;

	/* Initialize checksum */
	sum = msg->command + args.flags + args.command_version + args.data_size;

	/* Copy data and update checksum */
	ret = io->write(ec, EC_LPC_ADDR_HOST_PARAM, msg->outsize, msg->data);
	if (ret < 0)
		goto done;
	sum += ret;

	/* Finalize checksum and write args */
	args.checksum = sum;
	ret = io->write(ec, EC_LPC_ADDR_HOST_ARGS, sizeof(args), (u8 *)&args);
	if (ret < 0)
		goto done;

	/* Here we go */
	sum = msg->command;
	ret = io->write(ec, EC_LPC_ADDR_HOST_CMD, 1, &sum);
	if (ret < 0)
		goto done;

	ret = ec_response_timed_out(ec, io);
	if (ret < 0)
		goto done;
	if (ret) {
		dev_warn(ec->dev, "EC response timed out\n");
		ret = io->timeout_error ?: -EIO;
		goto done;
	}

	/* Check result */
	ret = io->read(ec, EC_LPC_ADDR_HOST_DATA, 1, &sum);
	if (ret < 0)
		goto done;
	msg->result = ret;
	ret = cros_ec_check_result(ec, msg);
	if (ret)
		goto done;

	/* Read back args */
	ret = io->read(ec, EC_LPC_ADDR_HOST_ARGS, sizeof(args), (u8 *)&args);
	if (ret < 0)
		goto done;

	if (args.data_size > msg->insize) {
		dev_err(ec->dev,
			"packet too long (%d bytes, expected %d)",
			args.data_size, msg->insize);
		ret = -ENOSPC;
		goto done;
	}

	/* Start calculating response checksum */
	sum = msg->command + args.flags + args.command_version + args.data_size;

	/* Read response and update checksum */
	ret = io->read(ec, EC_LPC_ADDR_HOST_PARAM, args.data_size, msg->data);
	if (ret < 0)
		goto done;
	sum += ret;

	/* Verify checksum */
	if (args.checksum != sum) {
		dev_err(ec->dev,
			"bad packet checksum, expected %02x, got %02x\n",
			args.checksum, sum);
		ret = -EBADMSG;
		goto done;
	}

	/* Return actual amount of data received */
	ret = args.data_size;
done:
	return ret;
}
EXPORT_SYMBOL_GPL(cros_ec_lpc_cmd_xfer);

/* Returns num bytes read, or negative on error. Doesn't need locking. */
int cros_ec_lpc_readmem(struct cros_ec_device *ec,
			const struct cros_ec_lpc_io *io, unsigned int memmap_base,
			unsigned int offset, unsigned int bytes, void *dest)
{
	int i = offset;
	char *s = dest;
	int cnt = 0;
	int ret;

	if (offset >= EC_MEMMAP_SIZE || bytes > EC_MEMMAP_SIZE - offset)
		return -EINVAL;

	/* fixed length */
	if (bytes) {
		ret = io->read(ec, memmap_base + offset, bytes, s);
		if (ret < 0)
			return ret;
		return bytes;
	}

	/* string */
	for (; i < EC_MEMMAP_SIZE; i++, s++) {
		ret = io->read(ec, memmap_base + i, 1, s);
		if (ret < 0)
			return ret;
		cnt++;
		if (!*s)
			break;
	}

	return cnt;
}
EXPORT_SYMBOL_GPL(cros_ec_lpc_readmem);
