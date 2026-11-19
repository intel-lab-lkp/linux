// SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause)
/*
 * Wave6 series multi-standard codec IP - wave6 driver
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/property.h>
#include <linux/of_irq.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/pm_domain.h>
#include <linux/dma-mapping.h>
#include <linux/iopoll.h>
#include <linux/genalloc.h>

#include "wave6-vpuconfig.h"
#include "wave6-regdefine.h"
#include "wave6-vpu.h"

static const struct wave6_vpu_resource wave633c_data = {
	.fw_name = "cnm/wave633c_imx9_codec_fw.bin",
	/* For HEVC, AVC, 4096x4096, 8bit */
	.sram_size = 0x14800,
};

static const struct wave6_vpu_core_resource wave633c_core_data = {
	.codec_types = WAVE633_CODEC_TYPE,
	.compatible_fw_version = WAVE633_COMPATIBLE_FW_VERSION,
};

static const char *wave6_vpu_state_name(enum wave6_vpu_state state)
{
	switch (state) {
	case WAVE6_VPU_STATE_OFF:
		return "off";
	case WAVE6_VPU_STATE_PREPARE:
		return "prepare";
	case WAVE6_VPU_STATE_ON:
		return "on";
	case WAVE6_VPU_STATE_SLEEP:
		return "sleep";
	default:
		return "unknown";
	}
}

static bool wave6_vpu_valid_transition(struct wave6_vpu_device *vpu,
				       enum wave6_vpu_state next)
{
	switch (vpu->state) {
	case WAVE6_VPU_STATE_OFF:
		/* to PREPARE: first boot attempt */
		/* to ON: already booted before, skipping boot */
		if (next == WAVE6_VPU_STATE_PREPARE ||
		    next == WAVE6_VPU_STATE_ON)
			return true;
		break;
	case WAVE6_VPU_STATE_PREPARE:
		/* to OFF: boot failed */
		/* to ON: boot successful */
		if (next == WAVE6_VPU_STATE_OFF ||
		    next == WAVE6_VPU_STATE_ON)
			return true;
		break;
	case WAVE6_VPU_STATE_ON:
		/* to OFF: sleep failed */
		/* to SLEEP: sleep successful */
		if (next == WAVE6_VPU_STATE_OFF ||
		    next == WAVE6_VPU_STATE_SLEEP)
			return true;
		break;
	case WAVE6_VPU_STATE_SLEEP:
		/* to OFF: resume failed */
		/* to ON: resume successful */
		if (next == WAVE6_VPU_STATE_OFF ||
		    next == WAVE6_VPU_STATE_ON)
			return true;
		break;
	}

	dev_err(vpu->dev, "invalid transition: %s -> %s\n",
		wave6_vpu_state_name(vpu->state), wave6_vpu_state_name(next));

	return false;
}

static void wave6_vpu_set_state(struct wave6_vpu_device *vpu,
				enum wave6_vpu_state state)
{
	if (!wave6_vpu_valid_transition(vpu, state))
		return;

	dev_dbg(vpu->dev, "set state: %s -> %s\n",
		wave6_vpu_state_name(vpu->state), wave6_vpu_state_name(state));

	vpu->state = state;
}

static int wave6_vpu_wait_busy(void __iomem *core_base)
{
	u32 val;

	return read_poll_timeout(wave6_vdi_readl, val, !val,
				 W6_VPU_POLL_DELAY_US, W6_VPU_POLL_TIMEOUT,
				 false, core_base, W6_VPU_BUSY_STATUS);
}

static int wave6_vpu_check_result(void __iomem *core_base)
{
	if (wave6_vdi_readl(core_base, W6_RET_SUCCESS))
		return 0;

	return wave6_vdi_readl(core_base, W6_RET_FAIL_REASON);
}

static u32 wave6_vpu_get_code_buf_size(struct wave6_vpu_device *vpu)
{
	return min_t(u32, vpu->code_buf.size, W6_MAX_CODE_BUF_SIZE);
}

static void wave6_vpu_remap_code_buf(struct wave6_vpu_device *vpu)
{
	dma_addr_t code_base = vpu->code_buf.dma_addr;
	u32 reg_val;

	for (u32 i = 0; i < wave6_vpu_get_code_buf_size(vpu) / W6_MAX_REMAP_PAGE_SIZE; i++) {
		reg_val = REMAP_CTRL_ON |
			  REMAP_CTRL_INDEX(i) |
			  REMAP_CTRL_PAGE_SIZE_ON |
			  REMAP_CTRL_PAGE_SIZE(W6_MAX_REMAP_PAGE_SIZE);
		wave6_vdi_writel(vpu->reg_base, W6_VPU_REMAP_CTRL_GB, reg_val);
		wave6_vdi_writel(vpu->reg_base, W6_VPU_REMAP_VADDR_GB,
				 i * W6_MAX_REMAP_PAGE_SIZE);
		wave6_vdi_writel(vpu->reg_base, W6_VPU_REMAP_PADDR_GB,
				 code_base + i * W6_MAX_REMAP_PAGE_SIZE);
	}
}

static int wave6_vpu_init_code_buf(struct wave6_vpu_device *vpu)
{
	void *vaddr;

	if (vpu->code_buf.size < W6_CODE_BUF_SIZE)
		return dev_err_probe(vpu->dev, -EINVAL,
				     "code buf size (%zu) is too small\n",
				     vpu->code_buf.size);

	vaddr = devm_memremap(vpu->dev,
			      vpu->code_buf.phys_addr,
			      vpu->code_buf.size,
			      MEMREMAP_WC);
	if (IS_ERR(vaddr))
		return dev_err_probe(vpu->dev, PTR_ERR(vaddr),
				     "failed to map code buf\n");

	vpu->code_buf.dma_addr = dma_map_phys(vpu->dev,
					      vpu->code_buf.phys_addr,
					      vpu->code_buf.size,
					      DMA_BIDIRECTIONAL,
					      DMA_ATTR_SKIP_CPU_SYNC);
	if (dma_mapping_error(vpu->dev, vpu->code_buf.dma_addr))
		return dev_err_probe(vpu->dev, -ENOMEM,
				     "failed to DMA map code buf\n");

	vpu->code_buf.vaddr = vaddr;

	return 0;
}

static void wave6_vpu_allocate_work_buffers(struct wave6_vpu_device *vpu)
{
	struct vpu_buf *buf;

	for (int i = 0; i < MAX_NUM_INSTANCE; i++) {
		buf = &vpu->work_buffers[i];
		buf->size = W637DEC_WORKBUF_SIZE_FOR_CQ;

		if (wave6_vdi_alloc_dma(vpu->dev, buf)) {
			dev_warn(vpu->dev, "Failed to allocate work_buffers\n");
			return;
		}

		vpu->work_buffers_alloc++;
	}
}

static void wave6_vpu_free_work_buffers(struct wave6_vpu_device *vpu)
{
	for (int i = 0; i < vpu->work_buffers_alloc; i++)
		wave6_vdi_free_dma(&vpu->work_buffers[i]);

	vpu->work_buffers_alloc = 0;
	vpu->work_buffers_avail = 0;
}

static int wave6_vpu_init_work_buf(struct wave6_vpu_device *vpu,
				   void __iomem *core_base)
{
	int ret;

	lockdep_assert_held(&vpu->lock);

	wave6_vdi_writel(core_base, W6_VPU_BUSY_STATUS, BUSY_STATUS_SET);
	wave6_vdi_writel(core_base, W6_COMMAND, W6_CMD_INIT_WORK_BUF);
	wave6_vdi_writel(core_base, W6_VPU_HOST_INT_REQ, HOST_INT_REQ_ON);

	ret = wave6_vpu_wait_busy(core_base);
	if (ret) {
		dev_err(vpu->dev, "init work buf failed\n");
		return -EINVAL;
	}

	ret = wave6_vpu_check_result(core_base);
	if (ret) {
		dev_err(vpu->dev, "init work buf failed, reason 0x%x\n", ret);
		return -EIO;
	}

	vpu->work_buffers_avail = vpu->work_buffers_alloc;

	return 0;
}

static int wave6_vpu_init_vpu(struct wave6_vpu_device *vpu,
			      void __iomem *core_base)
{
	int ret;

	lockdep_assert_held(&vpu->lock);

	/* try init directly as firmware is running */
	if (wave6_vdi_readl(core_base, W6_VPU_VCPU_CUR_PC))
		goto init_done;

	wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_PREPARE);

	wave6_vpu_remap_code_buf(vpu);

	wave6_vdi_writel(core_base, W6_VPU_BUSY_STATUS, BUSY_STATUS_SET);
	wave6_vdi_writel(core_base, W6_CMD_INIT_VPU_SEC_AXI_BASE_CORE0,
			 vpu->sram_buf.dma_addr);
	wave6_vdi_writel(core_base, W6_CMD_INIT_VPU_SEC_AXI_SIZE_CORE0,
			 vpu->sram_buf.size);
	wave6_vdi_writel(vpu->reg_base, W6_COMMAND_GB, W6_CMD_INIT_VPU);
	wave6_vdi_writel(vpu->reg_base, W6_VPU_REMAP_CORE_START_GB,
			 REMAP_CORE_START_ON);

	ret = wave6_vpu_wait_busy(core_base);
	if (ret) {
		dev_err(vpu->dev, "init vpu timeout\n");
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return -EINVAL;
	}

	ret = wave6_vpu_check_result(core_base);
	if (ret) {
		dev_err(vpu->dev, "init vpu fail, reason 0x%x\n", ret);
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return -EIO;
	}

init_done:
	ret = wave6_vpu_init_work_buf(vpu, core_base);
	if (ret)
		return ret;

	wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_ON);

	return 0;
}

static int wave6_vpu_sleep(struct wave6_vpu_device *vpu,
			   void __iomem *core_base)
{
	int ret;

	lockdep_assert_held(&vpu->lock);

	if (!wave6_vdi_readl(core_base, W6_VPU_VCPU_CUR_PC)) {
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return 0;
	}

	wave6_vdi_writel(core_base, W6_VPU_BUSY_STATUS, BUSY_STATUS_SET);
	wave6_vdi_writel(core_base, W6_COMMAND, W6_CMD_SLEEP_VPU);
	wave6_vdi_writel(core_base, W6_VPU_HOST_INT_REQ, HOST_INT_REQ_ON);

	ret = wave6_vpu_wait_busy(core_base);
	if (ret) {
		dev_err(vpu->dev, "sleep vpu timeout\n");
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return -EINVAL;
	}

	ret = wave6_vpu_check_result(core_base);
	if (ret) {
		dev_err(vpu->dev, "sleep vpu fail, reason 0x%x\n", ret);
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return -EIO;
	}

	wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_SLEEP);

	return 0;
}

static int wave6_vpu_wakeup(struct wave6_vpu_device *vpu,
			    void __iomem *core_base)
{
	int ret;

	lockdep_assert_held(&vpu->lock);

	/* try wakeup directly as firmware is running */
	if (wave6_vdi_readl(core_base, W6_VPU_VCPU_CUR_PC))
		goto wakeup_done;

	wave6_vpu_remap_code_buf(vpu);

	wave6_vdi_writel(core_base, W6_VPU_BUSY_STATUS, BUSY_STATUS_SET);
	wave6_vdi_writel(core_base, W6_CMD_INIT_VPU_SEC_AXI_BASE_CORE0,
			 vpu->sram_buf.dma_addr);
	wave6_vdi_writel(core_base, W6_CMD_INIT_VPU_SEC_AXI_SIZE_CORE0,
			 vpu->sram_buf.size);
	wave6_vdi_writel(vpu->reg_base, W6_COMMAND_GB, W6_CMD_WAKEUP_VPU);
	wave6_vdi_writel(vpu->reg_base, W6_VPU_REMAP_CORE_START_GB,
			 REMAP_CORE_START_ON);

	ret = wave6_vpu_wait_busy(core_base);
	if (ret) {
		dev_err(vpu->dev, "wakeup vpu timeout\n");
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return -EINVAL;
	}

	ret = wave6_vpu_check_result(core_base);
	if (ret) {
		dev_err(vpu->dev, "wakeup vpu fail, reason 0x%x\n", ret);
		wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_OFF);
		return -EIO;
	}

wakeup_done:
	wave6_vpu_set_state(vpu, WAVE6_VPU_STATE_ON);

	return 0;
}

static int wave6_vpu_try_boot(struct wave6_vpu_device *vpu,
			      void __iomem *core_base)
{
	u32 product_code;
	int ret;

	lockdep_assert_held(&vpu->lock);

	if (vpu->state != WAVE6_VPU_STATE_OFF && vpu->state != WAVE6_VPU_STATE_SLEEP)
		return 0;

	product_code = wave6_vdi_readl(core_base, W6_VPU_RET_PRODUCT_CODE);
	if (!wave6_is_product_w_series(product_code)) {
		dev_err(vpu->dev, "unknown product : %08x\n", product_code);
		return -EINVAL;
	}

	if (vpu->state == WAVE6_VPU_STATE_SLEEP) {
		ret = wave6_vpu_wakeup(vpu, core_base);
		return ret;
	}

	ret = wave6_vpu_init_vpu(vpu, core_base);

	return ret;
}

int wave6_vpu_get(struct wave6_vpu_device *vpu, void __iomem *core_base)
{
	int ret;

	guard(mutex)(&vpu->lock);

	/* Only the first core executes boot; others return */
	if (atomic_inc_return(&vpu->core_count) > 1)
		return 0;

	ret = pm_runtime_resume_and_get(vpu->dev);
	if (ret)
		goto error_pm;

	ret = wave6_vpu_try_boot(vpu, core_base);
	if (ret)
		goto error_boot;

	return 0;

error_boot:
	pm_runtime_put_sync(vpu->dev);
error_pm:
	atomic_dec(&vpu->core_count);

	return ret;
}

void wave6_vpu_put(struct wave6_vpu_device *vpu, void __iomem *core_base)
{
	guard(mutex)(&vpu->lock);

	/* Only the last core executes sleep; others return */
	if (atomic_dec_return(&vpu->core_count) > 0)
		return;

	wave6_vpu_sleep(vpu, core_base);

	pm_runtime_put_sync(vpu->dev);
}

void wave6_vpu_require_work_buffer(struct wave6_vpu_device *vpu,
				   void __iomem *core_base)
{
	struct vpu_buf *vb;
	u32 size;

	size = wave6_vdi_readl(core_base, W6_CMD_SET_WORK_BUF_SIZE);
	if (!size)
		return;

	if (WARN_ON(size > W637DEC_WORKBUF_SIZE_FOR_CQ))
		goto exit;

	if (WARN_ON(vpu->work_buffers_avail == 0))
		goto exit;

	vpu->work_buffers_avail--;
	vb = &vpu->work_buffers[vpu->work_buffers_avail];

	wave6_vdi_writel(core_base, W6_CMD_SET_WORK_BUF_ADDR, vb->daddr);

exit:
	wave6_vdi_writel(core_base, W6_CMD_SET_WORK_BUF_SIZE, SET_WORK_BUF_SIZE_ACK);
}

static int wave6_vpu_create_cores(struct wave6_vpu_device *vpu)
{
	struct device_node *child;
	int num_cores = 0;

	for_each_available_child_of_node(vpu->dev->of_node, child) {
		struct platform_device_info info = {};
		struct platform_device *pdev;
		struct resource res[2];
		int irq;

		if (num_cores >= W6_VPU_MAX_NUM_CORE) {
			of_node_put(child);
			break;
		}

		if (of_address_to_resource(child, 0, &res[0])) {
			dev_warn(vpu->dev, "%pOF: missing reg property\n", child);
			continue;
		}

		irq = of_irq_get(child, 0);
		if (irq < 0) {
			dev_warn(vpu->dev, "%pOF: missing interrupts property\n", child);
			continue;
		}
		res[1] = DEFINE_RES_IRQ(irq);

		info.fwnode = of_fwnode_handle(child);
		info.parent = vpu->dev;
		info.name = WAVE6_VPU_CORE_PLATFORM_DRIVER_NAME;
		info.id = num_cores;
		info.dma_mask = DMA_BIT_MASK(32);
		info.res = res;
		info.num_res = ARRAY_SIZE(res);
		info.data = &wave633c_core_data;
		info.size_data = sizeof(wave633c_core_data);

		pdev = platform_device_register_full(&info);
		if (IS_ERR(pdev)) {
			dev_err(vpu->dev, "Failed to register core %d\n",
				num_cores);
			continue;
		}

		vpu->core_pdevs[num_cores] = pdev;
		num_cores++;
	}

	return num_cores;
}

static void wave6_vpu_destroy_cores(struct wave6_vpu_device *vpu)
{
	for (int i = 0; i < W6_VPU_MAX_NUM_CORE; i++) {
		struct platform_device *pdev = vpu->core_pdevs[i];

		if (!pdev)
			continue;

		platform_device_unregister(pdev);
		vpu->core_pdevs[i] = NULL;
	}
}

static void wave6_vpu_release(struct wave6_vpu_device *vpu)
{
	guard(mutex)(&vpu->lock);

	wave6_vpu_destroy_cores(vpu);
	wave6_vpu_free_work_buffers(vpu);
	if (vpu->sram_pool && vpu->sram_buf.vaddr) {
		dma_unmap_resource(vpu->dev,
				   vpu->sram_buf.dma_addr,
				   vpu->sram_buf.size,
				   DMA_BIDIRECTIONAL,
				   0);
		gen_pool_free(vpu->sram_pool,
			      (unsigned long)vpu->sram_buf.vaddr,
			      vpu->sram_buf.size);
	}
	if (vpu->code_buf.dma_addr)
		dma_unmap_phys(vpu->dev,
			       vpu->code_buf.dma_addr,
			       vpu->code_buf.size,
			       DMA_BIDIRECTIONAL,
			       DMA_ATTR_SKIP_CPU_SYNC);
}

static void wave6_vpu_init_firmware(struct wave6_vpu_device *vpu,
				    const struct firmware *fw)
{
	guard(mutex)(&vpu->lock);

	if (!fw || !fw->data) {
		dev_err(vpu->dev, "No firmware.\n");
		return;
	}

	if (fw->size + W6_EXTRA_CODE_BUF_SIZE > wave6_vpu_get_code_buf_size(vpu)) {
		dev_err(vpu->dev, "firmware size (%zd > %zd) is too big\n",
			fw->size, vpu->code_buf.size);
		return;
	}

	memcpy(vpu->code_buf.vaddr, fw->data, fw->size);

	if (!wave6_vpu_create_cores(vpu))
		dev_err(vpu->dev, "Failed to create VPU cores\n");
}

static void wave6_vpu_load_firmware(const struct firmware *fw, void *context)
{
	struct wave6_vpu_device *vpu = context;

	wave6_vpu_init_firmware(vpu, fw);
	release_firmware(fw);
	complete_all(&vpu->fw_done);
}

static void wave6_vpu_detach_pm_domains(struct wave6_vpu_device *vpu)
{
	if (!vpu->num_pm_domains)
		return;

	for (int i = 0; i < vpu->num_pm_domains; i++) {
		struct device *pd_dev = vpu->pd_list->pd_devs[i];

		if (!IS_ERR_OR_NULL(pd_dev) && !pm_runtime_suspended(pd_dev))
			pm_runtime_force_suspend(pd_dev);
	}

	dev_pm_domain_detach_list(vpu->pd_list);
	vpu->pd_list = NULL;
	vpu->num_pm_domains = 0;
}

static int wave6_vpu_attach_pm_domains(struct wave6_vpu_device *vpu)
{
	int ret;

	vpu->num_pm_domains = of_count_phandle_with_args(vpu->dev->of_node,
							 "power-domains",
							 "#power-domain-cells");
	if (vpu->num_pm_domains < 0) {
		dev_err(vpu->dev, "No power domains defined for vpu node\n");
		return vpu->num_pm_domains;
	}

	if (vpu->num_pm_domains == 1) {
		/* genpd_dev_pm_attach() attach automatically if count is 1 */
		vpu->num_pm_domains = 0;
		return 0;
	}

	ret = dev_pm_domain_attach_list(vpu->dev, NULL, &vpu->pd_list);
	if (ret < 0) {
		dev_err(vpu->dev, "Can't attach pm domains, ret = %d\n", ret);
		return ret;
	}

	vpu->num_pm_domains = ret;

	return 0;
}

static struct device *wave6_vpu_get_performance_dev(struct wave6_vpu_device *vpu)
{
	int index;

	if (!vpu->num_pm_domains)
		return vpu->dev;

	index = of_property_match_string(vpu->dev->of_node,
					 "power-domain-names", "perf");
	if (index < 0 || index >= vpu->num_pm_domains)
		return NULL;

	return vpu->pd_list->pd_devs[index];
}

static int wave6_vpu_probe(struct platform_device *pdev)
{
	struct device_node *np;
	struct wave6_vpu_device *vpu;
	const struct wave6_vpu_resource *res;
	int ret;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret < 0) {
		dev_err(&pdev->dev, "failed to set DMA mask: %d\n", ret);
		return ret;
	}

	res = device_get_match_data(&pdev->dev);
	if (!res)
		return -ENODEV;

	vpu = devm_kzalloc(&pdev->dev, sizeof(*vpu), GFP_KERNEL);
	if (!vpu)
		return -ENOMEM;

	ret = devm_mutex_init(&pdev->dev, &vpu->lock);
	if (ret)
		return ret;

	atomic_set(&vpu->core_count, 0);
	dev_set_drvdata(&pdev->dev, vpu);
	vpu->dev = &pdev->dev;
	vpu->res = res;
	vpu->reg_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vpu->reg_base))
		return PTR_ERR(vpu->reg_base);

	ret = devm_clk_bulk_get_all(&pdev->dev, &vpu->clks);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret, "failed to get clocks\n");

	vpu->num_clks = ret;

	ret = wave6_vpu_attach_pm_domains(vpu);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed to attach pm domains\n");

	np = of_parse_phandle(pdev->dev.of_node, "memory-region", 0);
	if (np) {
		struct resource mem;

		ret = of_address_to_resource(np, 0, &mem);
		of_node_put(np);
		if (!ret) {
			vpu->code_buf.phys_addr = mem.start;
			vpu->code_buf.size = resource_size(&mem);
			ret = wave6_vpu_init_code_buf(vpu);
			if (ret)
				goto error_detach_pm_domains;
		} else {
			dev_warn(&pdev->dev, "memory-region is not available.\n");
		}
	}

	vpu->sram_pool = of_gen_pool_get(pdev->dev.of_node, "sram", 0);
	if (vpu->sram_pool) {
		vpu->sram_buf.size = vpu->res->sram_size;
		vpu->sram_buf.vaddr = gen_pool_dma_alloc(vpu->sram_pool,
							 vpu->sram_buf.size,
							 &vpu->sram_buf.phys_addr);
		if (!vpu->sram_buf.vaddr) {
			vpu->sram_buf.size = 0;
		} else {
			vpu->sram_buf.dma_addr = dma_map_resource(&pdev->dev,
								  vpu->sram_buf.phys_addr,
								  vpu->sram_buf.size,
								  DMA_BIDIRECTIONAL,
								  0);
			if (dma_mapping_error(&pdev->dev, vpu->sram_buf.dma_addr)) {
				gen_pool_free(vpu->sram_pool,
					      (unsigned long)vpu->sram_buf.vaddr,
					      vpu->sram_buf.size);
				memset(&vpu->sram_buf, 0, sizeof(vpu->sram_buf));
			}
		}
	}

	vpu->thermal.dev = wave6_vpu_get_performance_dev(vpu);
	if (vpu->thermal.dev) {
		ret = wave6_vpu_cooling_init(vpu->dev, &vpu->thermal);
		if (ret)
			dev_err(&pdev->dev, "failed to initialize thermal cooling, %d\n", ret);
	}

	wave6_vpu_allocate_work_buffers(vpu);

	pm_runtime_enable(&pdev->dev);

	init_completion(&vpu->fw_done);
	ret = firmware_request_nowait_nowarn(THIS_MODULE,
					     vpu->res->fw_name,
					     &pdev->dev,
					     GFP_KERNEL,
					     vpu,
					     wave6_vpu_load_firmware);
	if (ret) {
		dev_err(&pdev->dev, "request firmware fail, ret = %d\n", ret);
		goto error;
	}

	return 0;

error:
	wave6_vpu_release(vpu);
	pm_runtime_disable(&pdev->dev);
error_detach_pm_domains:
	wave6_vpu_detach_pm_domains(vpu);

	return ret;
}

static void wave6_vpu_remove(struct platform_device *pdev)
{
	struct wave6_vpu_device *vpu = dev_get_drvdata(&pdev->dev);

	wait_for_completion(&vpu->fw_done);
	wave6_vpu_release(vpu);
	pm_runtime_disable(vpu->dev);
	wave6_vpu_detach_pm_domains(vpu);
}

static int wave6_vpu_runtime_suspend(struct device *dev)
{
	struct wave6_vpu_device *vpu = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(vpu->num_clks, vpu->clks);

	return 0;
}

static int wave6_vpu_runtime_resume(struct device *dev)
{
	struct wave6_vpu_device *vpu = dev_get_drvdata(dev);

	return clk_bulk_prepare_enable(vpu->num_clks, vpu->clks);
}

static const struct dev_pm_ops wave6_vpu_pm_ops = {
	RUNTIME_PM_OPS(wave6_vpu_runtime_suspend,
		       wave6_vpu_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
			    pm_runtime_force_resume)
};

static const struct of_device_id wave6_vpu_ids[] = {
	{ .compatible = "nxp,imx95-vpu", .data = &wave633c_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, wave6_vpu_ids);

static struct platform_driver wave6_vpu_driver = {
	.driver = {
		.name = WAVE6_VPU_PLATFORM_DRIVER_NAME,
		.of_match_table = wave6_vpu_ids,
		.pm = pm_ptr(&wave6_vpu_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = wave6_vpu_probe,
	.remove = wave6_vpu_remove,
};

static int __init wave6_vpu_init(void)
{
	int ret;

	ret = wave6_vpu_core_register_driver();
	if (ret)
		return ret;

	ret = platform_driver_register(&wave6_vpu_driver);
	if (ret)
		wave6_vpu_core_unregister_driver();

	return ret;
}
module_init(wave6_vpu_init);

static void __exit wave6_vpu_exit(void)
{
	platform_driver_unregister(&wave6_vpu_driver);
	wave6_vpu_core_unregister_driver();
}
module_exit(wave6_vpu_exit);

MODULE_DESCRIPTION("chips&media Wave6 VPU driver");
MODULE_AUTHOR("CHIPS&MEDIA INC");
MODULE_FIRMWARE("cnm/wave633c_imx9_codec_fw.bin");
MODULE_LICENSE("Dual BSD/GPL");
