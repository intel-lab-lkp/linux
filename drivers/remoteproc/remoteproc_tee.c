// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) STMicroelectronics 2025
 * Author: Arnaud Pouliquen <arnaud.pouliquen@foss.st.com>
 */

#include <linux/export.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/remoteproc.h>
#include <linux/remoteproc_tee.h>
#include <linux/slab.h>
#include <linux/tee_drv.h>

#include "remoteproc_internal.h"

#define MAX_TEE_PARAM_ARRAY_MEMBER	4

/*
 * Authentication and load of the firmware image in the remote processor
 * memories by the TEE. After this step the firmware is installed in destination
 * memories, which can then be locked to prevent access by Linux.
 *
 * [in]  params[0].value.a: remote processor identifier
 * [in]  params[1].memref:  buffer containing a temporary copy of the signed
 *			    image to load.
 */
#define TA_RPROC_CMD_LOAD_FW		1
#define TA_RPROC_CMD_LOAD_FW_N_PARAMS	2

/*
 * Start the remote processor by the TEE
 *
 * [in]  params[0].value.a: remote processor identifier
 */
#define TA_RPROC_CMD_START		2
#define TA_RPROC_CMD_START_N_PARAMS	1
/*
 * Stop the remote processor by the TEE
 *
 * [in]  params[0].value.a: remote processor identifier
 */
#define TA_RPROC_CMD_STOP		3
#define TA_RPROC_CMD_STOP_N_PARAMS	1

/*
 * Return the address of the resource table, or 0 if not found.
 *
 * [in]  params[0].value.a: remote processor identifier
 * [out] params[1].value.a: 32bit LSB resource table memory address
 * [out] params[1].value.b: 32bit MSB resource table memory address
 * [out] params[2].value.a: 32bit LSB resource table memory size
 * [out] params[2].value.b: 32bit MSB resource table memory size
 */
#define TA_RPROC_CMD_GET_RSC_TABLE		4
#define TA_RPROC_CMD_GET_RSC_TABLE_N_PARAMS	3
/*
 * Release remote processor firmware images and associated resources.
 * This command should be used in case an error occurs between the loading of
 * the firmware images (TA_RPROC_CMD_LOAD_FW) and the starting of the remote
 * processor (TA_RPROC_CMD_START) or after stopping the remote processor
 * to release associated resources (TA_RPROC_CMD_STOP).
 *
 * [in]  params[0].value.a: remote processor identifier
 */
#define TA_RPROC_CMD_RELEASE_FW			6
#define TA_RPROC_CMD_RELEASE_FW_N_PARAMS	1

/**
 * struct rproc_tee_context - Global TEE backend context
 * @rproc_list: List of registered TEE-backed remoteprocs
 * @tee_ctx:    TEE context handle
 * @dev:        TEE client device
 */
struct rproc_tee_context {
	struct list_head	rproc_list;
	struct tee_context	*tee_ctx;
	struct device		*dev;
};

/**
 * struct rproc_tee_interface - TEE remoteproc structure
 * @node:       Reference in global list
 * @rproc:      Remoteproc reference
 * @rproc_id:   remote processor identifier
 * @session_id: TEE session identifier
 */
struct rproc_tee_interface {
	struct list_head node;
	struct rproc *rproc;
	u32 rproc_id;
	u32 session_id;
};

static struct rproc_tee_context rproc_tee_ctx = {
	.rproc_list = LIST_HEAD_INIT(rproc_tee_ctx.rproc_list),
};

static DEFINE_MUTEX(ctx_lock); /* Protects concurrent manipulations of the rproc_tee_ctx*/

static struct rproc_tee_interface *rproc_to_trproc(struct rproc *rproc)
{
	struct rproc_tee_interface *trproc;

	lockdep_assert_held(&ctx_lock);

	list_for_each_entry(trproc, &rproc_tee_ctx.rproc_list, node) {
		if (trproc->rproc == rproc)
			return trproc;
	}

	return NULL;
}

static int rproc_tee_invoke(struct rproc *rproc, u32 cmd,
			    struct tee_param *param, unsigned int num_params)
{
	struct tee_ioctl_invoke_arg arg = {};
	struct rproc_tee_interface *trproc;
	int ret;

	lockdep_assert_held(&ctx_lock);

	if (!rproc_tee_ctx.dev)
		return -ENODEV;

	trproc = rproc_to_trproc(rproc);
	if (!trproc)
		return -EINVAL;

	arg.func = cmd;
	arg.session = trproc->session_id;
	arg.num_params = num_params;
	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	param[0].u.value.a = trproc->rproc_id;

	ret = tee_client_invoke_func(rproc_tee_ctx.tee_ctx, &arg, param);
	if (ret < 0 || arg.ret) {
		dev_err(rproc_tee_ctx.dev, "TA cmd %u failed, TEE err: %#x, ret: %d\n",
			cmd, arg.ret, ret);
		return ret ?: -EIO;
	}

	return 0;
}

static int rproc_tee_sanity_check(const struct device_node *tee_np)
{
	lockdep_assert_held(&ctx_lock);

	/* Only OP-TEE implements the remoteproc TA today */
	if (!of_device_is_compatible(tee_np, "linaro,optee-tz"))
		return -EINVAL;

	/* Backend not probed yet */
	if (!rproc_tee_ctx.dev)
		return -EPROBE_DEFER;

	return 0;
}

/**
 * rproc_tee_release_fw() - Release the firmware for a TEE-based remote processor
 * @rproc: Pointer to the struct rproc representing the remote processor
 *
 * This function invokes the TA_RPROC_CMD_RELEASE_FW TEE client function to
 * release the firmware. It should only be called when the remoteproc state is
 * RPROC_OFFLINE or RPROC_DETACHED. The function requests the TEE remoteproc
 * application to release the firmware loaded by rproc_tee_load_fw().
 * If the firmware release is skipped, the TA would keep the previous firmware
 * loaded.
 *
 * The request is ignored if the rproc state is RPROC_DETACHED as the remote
 * processor is still running.
 */
void rproc_tee_release_fw(struct rproc *rproc)
{
	struct tee_param param[TA_RPROC_CMD_RELEASE_FW_N_PARAMS] = {};

	guard(mutex)(&ctx_lock);

	if (!rproc_tee_ctx.dev) {
		dev_err(&rproc->dev, "no device available\n");
		return;
	}

	/*
	 * If the remote processor state is RPROC_DETACHED, just ignore the
	 * request, as the remote processor is still running.
	 */
	if (rproc->state == RPROC_DETACHED)
		return;

	if (rproc->state != RPROC_OFFLINE) {
		dev_err(rproc_tee_ctx.dev, "unexpected rproc state: %d\n",
			rproc->state);
		return;
	}
	rproc_tee_invoke(rproc, TA_RPROC_CMD_RELEASE_FW, param,
			 TA_RPROC_CMD_RELEASE_FW_N_PARAMS);
}
EXPORT_SYMBOL_GPL(rproc_tee_release_fw);

/**
 * rproc_tee_load_fw() - Load firmware from TEE application
 * @rproc: Pointer to the struct rproc representing the remote processor
 * @fw: Pointer to the firmware structure containing the firmware data and size
 *
 * This function invokes the TA_RPROC_CMD_LOAD_FW TEE client function to load
 * the firmware. It registers the fw->data as a shared memory region with the
 * TEE, and requests the TEE to load the firmware. This function can be called
 * twice during the remote processor boot: first by rproc_tee_parse_fw() to
 * access the resource table, then through the rproc load() operation. The
 * TEE application ignores the second request if the firmware is already
 * loaded.
 *
 * Return: 0 on success, or an error code on failure
 */
int rproc_tee_load_fw(struct rproc *rproc, const struct firmware *fw)
{
	struct tee_param param[TA_RPROC_CMD_LOAD_FW_N_PARAMS] = {};
	struct tee_shm *fw_shm;
	int ret;

	guard(mutex)(&ctx_lock);

	if (!rproc_tee_ctx.dev)
		return -ENODEV;

	fw_shm = tee_shm_register_kernel_buf(rproc_tee_ctx.tee_ctx,
					     (void *)fw->data, fw->size);
	if (IS_ERR(fw_shm))
		return PTR_ERR(fw_shm);

	/* Provide the address of the firmware image */
	param[1] = (struct tee_param) {
		.attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT,
		.u.memref = {
			.shm = fw_shm,
			.size = fw->size,
			.shm_offs = 0,
		},
	};

	ret = rproc_tee_invoke(rproc, TA_RPROC_CMD_LOAD_FW, param,
			       TA_RPROC_CMD_LOAD_FW_N_PARAMS);

	tee_shm_free(fw_shm);

	return ret;
}
EXPORT_SYMBOL_GPL(rproc_tee_load_fw);

static int rproc_tee_get_loaded_rsc_table(struct rproc *rproc,
					  phys_addr_t *rsc_pa, size_t *table_sz)
{
	struct tee_param param[TA_RPROC_CMD_GET_RSC_TABLE_N_PARAMS] = {};
	u64 pa, size;
	int ret;

	guard(mutex)(&ctx_lock);

	param[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
	param[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;

	ret = rproc_tee_invoke(rproc, TA_RPROC_CMD_GET_RSC_TABLE, param,
			       TA_RPROC_CMD_GET_RSC_TABLE_N_PARAMS);
	if (ret < 0)
		return ret;

	/* The TA returns each value as two 32-bit words (LSB in a, MSB in b) */
	pa = (param[1].u.value.b << 32) | lower_32_bits(param[1].u.value.a);
	size = (param[2].u.value.b << 32) | lower_32_bits(param[2].u.value.a);

	if (!size) {
		*rsc_pa = 0;
		*table_sz = 0;
		return 0;
	}

	/*
	 * Reject values the kernel cannot represent instead of truncating them,
	 * a table ending beyond the physical address space, and a table too
	 * small to hold its header.
	 */
	if (!rproc_u64_fit_in_size_t(size) || pa > PHYS_ADDR_MAX ||
	    size - 1 > PHYS_ADDR_MAX - pa ||
	    size < sizeof(struct resource_table)) {
		dev_err(rproc_tee_ctx.dev,
			"invalid resource table %#llx+%#llx\n", pa, size);
		return -EINVAL;
	}

	*rsc_pa = pa;
	*table_sz = size;

	return 0;
}

/**
 * rproc_tee_parse_fw() - Get the resource table from TEE application
 * @rproc: Pointer to the struct rproc representing the remote processor
 * @fw: Pointer to the firmware structure containing the firmware data and size
 *
 * This function retrieves the loaded resource table and creates a cached_table
 * copy. Since the firmware image is signed and potentially encrypted, the
 * firmware must be loaded first to access the loaded resource table.
 *
 * Return: 0 on success, or an error code on failure
 */
int rproc_tee_parse_fw(struct rproc *rproc, const struct firmware *fw)
{
	struct resource_table *table;
	phys_addr_t rsc_table;
	void *rsc_va;
	size_t table_sz;
	int ret;

	if (!rproc)
		return -EINVAL;

	/* We need first to Load the firmware, to be able to get the resource table. */
	ret = rproc_tee_load_fw(rproc, fw);
	if (ret)
		return ret;

	ret = rproc_tee_get_loaded_rsc_table(rproc, &rsc_table, &table_sz);
	if (ret)
		goto release_fw;

	/* A missing resource table is valid for some firmware images. */
	if (!table_sz) {
		rproc->table_ptr = NULL;
		rproc->table_sz = 0;
		return 0;
	}

	/*
	 * We assume here that the memory mapping is the same between the TEE
	 * and Linux kernel contexts. Else a new TEE remoteproc service could be
	 * needed to get a copy of the resource table.
	 */
	rsc_va = memremap(rsc_table, table_sz, MEMREMAP_WC);
	if (!rsc_va) {
		dev_err(&rproc->dev, "Unable to map memory region: %pa+%zx\n",
			&rsc_table, table_sz);
		ret = -ENOMEM;
		goto release_fw;
	}

	/*
	 * Create a copy of the resource table to have the same behavior as the
	 * ELF loader. This cached table will be used by the remoteproc core
	 * after the remoteproc stops to free resources and for crash recovery
	 * to reapply the settings.
	 * The cached table will be freed by the remoteproc core.
	 */
	table = kmemdup(rsc_va, table_sz, GFP_KERNEL);
	memunmap(rsc_va);

	if (!table) {
		ret = -ENOMEM;
		goto release_fw;
	}

	/* Make sure the offsets array isn't truncated */
	if (struct_size(table, offset, table->num) > table_sz) {
		dev_err(&rproc->dev, "resource table incomplete\n");
		kfree(table);
		ret = -EINVAL;
		goto release_fw;
	}

	rproc->cached_table = table;
	rproc->table_ptr = rproc->cached_table;
	rproc->table_sz = table_sz;

	return 0;

release_fw:
	rproc_tee_release_fw(rproc);
	return ret;
}
EXPORT_SYMBOL_GPL(rproc_tee_parse_fw);

/**
 * rproc_tee_find_loaded_rsc_table() - Find the loaded resource table loaded by
 *				       the TEE application
 * @rproc: Pointer to the struct rproc representing the remote processor
 * @fw: Pointer to the firmware structure containing the firmware data and size
 *
 * This function retrieves the physical address and size of the resource table
 * loaded by the TEE application.
 *
 * Return: pointer to the resource table if found, or NULL if not found, if its
 * size is 0 or if it differs from the size retrieved by rproc_tee_parse_fw()
 */
struct resource_table *rproc_tee_find_loaded_rsc_table(struct rproc *rproc,
						       const struct firmware *fw)
{
	phys_addr_t rsc_table;
	size_t table_sz;
	int ret;

	ret = rproc_tee_get_loaded_rsc_table(rproc, &rsc_table, &table_sz);
	if (ret || !table_sz)
		return NULL;

	/* rproc_start() copies rproc->table_sz bytes of the cached table here */
	if (table_sz != rproc->table_sz) {
		dev_err(&rproc->dev, "resource table size mismatch: %zu != %zu\n",
			table_sz, rproc->table_sz);
		return NULL;
	}

	/*
	 * At this step the memory area that contains the resource table should
	 * have been registered by the remote proc platform driver and allocated
	 * by rproc_alloc_registered_carveouts().
	 */
	return rproc_pa_to_va(rproc, rsc_table, table_sz, NULL);
}
EXPORT_SYMBOL_GPL(rproc_tee_find_loaded_rsc_table);

/**
 * rproc_tee_start() - Request the TEE application to start the remote processor
 * @rproc: Pointer to the struct rproc representing the remote processor
 *
 * This function invokes the TA_RPROC_CMD_START command to start the remote
 * processor.
 *
 * Return: 0 on success, negative errno on failure
 */
int rproc_tee_start(struct rproc *rproc)
{
	struct tee_param param[TA_RPROC_CMD_START_N_PARAMS] = {};

	guard(mutex)(&ctx_lock);

	return rproc_tee_invoke(rproc, TA_RPROC_CMD_START, param,
				TA_RPROC_CMD_START_N_PARAMS);
}
EXPORT_SYMBOL_GPL(rproc_tee_start);

/**
 * rproc_tee_stop() - Request the TEE application to stop the remote processor
 * @rproc: Pointer to the struct rproc representing the remote processor
 *
 * This function invokes the TA_RPROC_CMD_STOP command to stop the remote
 * processor.
 *
 * Return: 0 on success, negative errno on failure
 */
int rproc_tee_stop(struct rproc *rproc)
{
	struct tee_param param[TA_RPROC_CMD_STOP_N_PARAMS] = {};

	guard(mutex)(&ctx_lock);

	return rproc_tee_invoke(rproc, TA_RPROC_CMD_STOP, param,
				TA_RPROC_CMD_STOP_N_PARAMS);
}
EXPORT_SYMBOL_GPL(rproc_tee_stop);

/**
 * rproc_tee_get_device() - Get the TEE backend device
 * @tee_np: TEE firmware node referenced by the remote processor
 *
 * Intended to be called from the probe of a client rproc driver, which links
 * its device to the returned one so that the driver core unbinds it before the
 * TEE backend. The caller must release the reference with put_device().
 *
 * Return: the backend device on success, ERR_PTR(-EPROBE_DEFER) if the backend
 * is not probed yet, or another ERR_PTR() on failure.
 */
struct device *rproc_tee_get_device(const struct device_node *tee_np)
{
	int ret;

	guard(mutex)(&ctx_lock);

	ret = rproc_tee_sanity_check(tee_np);
	if (ret)
		return ERR_PTR(ret);

	/* The backend may unbind as soon as ctx_lock is released */
	return get_device(rproc_tee_ctx.dev);
}
EXPORT_SYMBOL_GPL(rproc_tee_get_device);

/**
 * rproc_tee_open_session() - Open the TEE session to control the remote
 *			      processor
 * @rproc: Pointer to the struct rproc representing the remote processor
 * @tee_phandle: Backend phandle args (np + 1 cell: rproc_id)
 *
 * The phandle must point to the TEE firmware node. This function registers
 * @rproc to the TEE backend until rproc_tee_close_session() is called. It is
 * intended to be called from the rproc prepare() operation.
 *
 * Return: 0 on success or a negative error code.
 */
int rproc_tee_open_session(struct rproc *rproc,
			   const struct of_phandle_args *tee_phandle)
{
	struct tee_param param[MAX_TEE_PARAM_ARRAY_MEMBER];
	struct tee_ioctl_open_session_arg sess_arg = {};
	struct tee_client_device *tee_device;
	struct rproc_tee_interface *trproc;
	int ret;

	if (!tee_phandle || !tee_phandle->np || tee_phandle->args_count < 1)
		return -EINVAL;

	guard(mutex)(&ctx_lock);

	ret = rproc_tee_sanity_check(tee_phandle->np);
	if (ret)
		return ret;

	if (rproc_to_trproc(rproc))
		return -EBUSY;

	trproc = kzalloc_obj(*trproc);
	if (!trproc)
		return -ENOMEM;

	tee_device = to_tee_client_device(rproc_tee_ctx.dev);
	memcpy(sess_arg.uuid, tee_device->id.uuid.b, TEE_IOCTL_UUID_LEN);

	sess_arg.clnt_login = TEE_IOCTL_LOGIN_REE_KERNEL;
	sess_arg.num_params = 1;

	param[0] = (struct tee_param) {
		.attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT,
		.u.value.a = tee_phandle->args[0],
	};

	ret = tee_client_open_session(rproc_tee_ctx.tee_ctx, &sess_arg, param);
	if (ret < 0 || sess_arg.ret != 0) {
		dev_err(&rproc->dev, "tee_client_open_session failed, err: %#x\n",
			sess_arg.ret);
		kfree(trproc);
		return ret ?: -EINVAL;
	}

	trproc->rproc_id = tee_phandle->args[0];
	trproc->session_id = sess_arg.session;
	trproc->rproc = rproc;
	list_add(&trproc->node, &rproc_tee_ctx.rproc_list);

	return 0;
}
EXPORT_SYMBOL_GPL(rproc_tee_open_session);

static int rproc_tee_release_session(struct rproc_tee_interface *trproc)
{
	int ret;

	lockdep_assert_held(&ctx_lock);

	ret = tee_client_close_session(rproc_tee_ctx.tee_ctx,
				       trproc->session_id);
	list_del(&trproc->node);
	kfree(trproc);

	return ret;
}

/**
 * rproc_tee_close_session() - Close the TEE session opened with
 *			       rproc_tee_open_session()
 * @rproc: Pointer to the struct rproc representing the remote processor
 *
 * This function unregisters @rproc from the TEE backend. It is intended to be
 * called from the rproc unprepare() operation.
 *
 * Return: 0 on success, or an error code on failure
 */
int rproc_tee_close_session(struct rproc *rproc)
{
	struct rproc_tee_interface *trproc;
	int ret;

	guard(mutex)(&ctx_lock);

	trproc = rproc_to_trproc(rproc);
	if (!trproc)
		return -EINVAL;

	ret = rproc_tee_release_session(trproc);
	if (ret < 0)
		dev_err(&rproc->dev, "rproc tee close session fails, err: %d\n",
			ret);

	return ret;
}
EXPORT_SYMBOL_GPL(rproc_tee_close_session);

static int rproc_tee_ctx_match(struct tee_ioctl_version_data *ver,
			       const void *data)
{
	/* Today we support only OP-TEE; could be extended to other TEEs */
	return ver->impl_id == TEE_IMPL_ID_OPTEE;
}

static const struct tee_client_device_id rproc_tee_id_table[] = {
	{UUID_INIT(0x80a4c275, 0x0a47, 0x4905, 0x82, 0x85, 0x14, 0x86, 0xa9,
		   0x77, 0x1a, 0x08)},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(tee, rproc_tee_id_table);

static int rproc_tee_probe(struct tee_client_device *tee_dev)
{
	struct tee_context *tee_ctx;

	/* Open context with TEE driver */
	tee_ctx = tee_client_open_context(NULL, rproc_tee_ctx_match, NULL, NULL);
	if (IS_ERR(tee_ctx))
		return PTR_ERR(tee_ctx);

	guard(mutex)(&ctx_lock);

	rproc_tee_ctx.dev = &tee_dev->dev;
	rproc_tee_ctx.tee_ctx = tee_ctx;

	return 0;
}

static void rproc_tee_remove(struct tee_client_device *tee_dev)
{
	struct rproc_tee_interface *trproc, *tmp;

	guard(mutex)(&ctx_lock);
	/*
	 * The device link created by the client rproc driver unbinds it, and
	 * so closes its session, before the TEE device: the list is expected to
	 * be empty here. A session can only remain if its client was bound
	 * while the TEE device was already unbinding.
	 */
	list_for_each_entry_safe(trproc, tmp, &rproc_tee_ctx.rproc_list, node) {
		dev_warn(&tee_dev->dev, "rproc %u session still open\n",
			 trproc->rproc_id);
		rproc_tee_release_session(trproc);
	}
	rproc_tee_ctx.dev = NULL;
	tee_client_close_context(rproc_tee_ctx.tee_ctx);
	rproc_tee_ctx.tee_ctx = NULL;
}

static struct tee_client_driver rproc_tee_fw_driver = {
	.id_table	= rproc_tee_id_table,
	.probe		= rproc_tee_probe,
	.remove		= rproc_tee_remove,
	.driver		= {
		.name		= KBUILD_MODNAME,
	},
};

module_tee_client_driver(rproc_tee_fw_driver);

MODULE_DESCRIPTION("remote processor TEE module");
MODULE_LICENSE("GPL");
