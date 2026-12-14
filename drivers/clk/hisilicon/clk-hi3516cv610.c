// SPDX-License-Identifier: GPL-2.0-only
/*
 * HiSilicon Hi3516CV610 Clock and Reset Generator (CRG) Driver
 *
 * Copyright (c) 2026 Liu Yufei <lyf98405@gmail.com>
 */

#include <dt-bindings/clock/hi3516cv610-clock.h>
#include <linux/cleanup.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/reset-controller.h>
#include <linux/spinlock.h>

#define HI3516CV610_NR_CLKS		(HI3516CV610_TIMER1_CLK + 1)

struct hi3516cv610_clk_mux {
	u32 reg_off;
	struct clk_mux clk;
	int id;
};

struct hi3516cv610_clk_gate {
	u32 reg_off;
	struct clk_gate clk;
	int id;
};

struct hi3516cv610_rst {
	struct reset_controller_dev rcdev;
	void __iomem *base;
	/* Protects concurrent read-modify-write access to CRG registers */
	spinlock_t *lock;
};

struct hi3516cv610_rst_map {
	u32 offset;
	u32 mask;
};

static const struct hi3516cv610_rst_map hi3516cv610_resets[] = {
	[HI3516CV610_RST_CPU0_CORE]	= { 0x204c, BIT(4) },
	[HI3516CV610_RST_CPU1_CORE]	= { 0x204c, BIT(8) },
	[HI3516CV610_RST_EDMAC]		= { 0x2a80, BIT(0) },
	[HI3516CV610_RST_MMC0_CRG]	= { 0x35c0, BIT(16) },
	[HI3516CV610_RST_MMC0_DLL]	= { 0x35c0, BIT(17) },
	[HI3516CV610_RST_MMC0_SAMPLE]	= { 0x35c0, BIT(18) },
	[HI3516CV610_RST_MMC0_CARD]	= { 0x35c4, BIT(1) },
	[HI3516CV610_RST_MMC1_CRG]	= { 0x36c0, BIT(16) },
	[HI3516CV610_RST_MMC1_DLL]	= { 0x36c0, BIT(17) },
	[HI3516CV610_RST_MMC1_SAMPLE]	= { 0x36c0, BIT(18) },
	[HI3516CV610_RST_MMC1_CARD]	= { 0x36c4, BIT(1) },
	[HI3516CV610_RST_ETH0]		= { 0x37cc, BIT(0) },
	[HI3516CV610_RST_FEPHY]		= { 0x37cc, BIT(3) },
	[HI3516CV610_RST_UART0]		= { 0x4180, BIT(0) },
	[HI3516CV610_RST_UART1]		= { 0x4188, BIT(0) },
	[HI3516CV610_RST_UART2]		= { 0x4190, BIT(0) },
	[HI3516CV610_RST_I2C0]		= { 0x4280, BIT(0) },
	[HI3516CV610_RST_I2C1]		= { 0x4288, BIT(0) },
	[HI3516CV610_RST_I2C2]		= { 0x4290, BIT(0) },
	[HI3516CV610_RST_SPI0]		= { 0x4480, BIT(0) },
	[HI3516CV610_RST_SPI1]		= { 0x4488, BIT(0) },
	[HI3516CV610_RST_PWM1]		= { 0x4598, BIT(0) },
	[HI3516CV610_RST_LSADC]		= { 0x46c0, BIT(0) },
};

#define HI3516CV610_FIXED_CLK(_name, _rate)				\
	static struct clk_fixed_rate fixed_##_name = {			\
		.fixed_rate = _rate,					\
		.hw.init = CLK_HW_INIT_NO_PARENT("fixed_" #_name,	\
						 &clk_fixed_rate_ops, 0), \
	}

HI3516CV610_FIXED_CLK(950m, 950000000);
HI3516CV610_FIXED_CLK(792m, 792000000);
HI3516CV610_FIXED_CLK(634m, 634000000);
HI3516CV610_FIXED_CLK(594m, 594000000);
HI3516CV610_FIXED_CLK(475m, 475000000);
HI3516CV610_FIXED_CLK(396m, 396000000);
HI3516CV610_FIXED_CLK(297m, 297000000);
HI3516CV610_FIXED_CLK(264m, 264000000);
HI3516CV610_FIXED_CLK(237p5m, 237500000);
HI3516CV610_FIXED_CLK(200m, 200000000);
HI3516CV610_FIXED_CLK(198m, 198000000);
HI3516CV610_FIXED_CLK(150m, 150000000);
HI3516CV610_FIXED_CLK(148p5m, 148500000);
HI3516CV610_FIXED_CLK(100m, 100000000);
HI3516CV610_FIXED_CLK(61m, 61000000);
HI3516CV610_FIXED_CLK(50m, 50000000);
HI3516CV610_FIXED_CLK(25m, 25000000);
HI3516CV610_FIXED_CLK(24m, 24000000);
HI3516CV610_FIXED_CLK(3m, 3000000);
HI3516CV610_FIXED_CLK(1m, 1000000);
HI3516CV610_FIXED_CLK(400k, 400000);

static struct clk_hw * const hi3516cv610_fixed_clks[] = {
	&fixed_950m.hw,
	&fixed_792m.hw,
	&fixed_634m.hw,
	&fixed_594m.hw,
	&fixed_475m.hw,
	&fixed_396m.hw,
	&fixed_297m.hw,
	&fixed_264m.hw,
	&fixed_237p5m.hw,
	&fixed_200m.hw,
	&fixed_198m.hw,
	&fixed_150m.hw,
	&fixed_148p5m.hw,
	&fixed_100m.hw,
	&fixed_61m.hw,
	&fixed_50m.hw,
	&fixed_25m.hw,
	&fixed_24m.hw,
	&fixed_3m.hw,
	&fixed_1m.hw,
	&fixed_400k.hw,
};

static const struct clk_parent_data cpu_mux_pdata[] = {
	{ .hw = &fixed_24m.hw },
	{ .hw = &fixed_396m.hw },
	{ .hw = &fixed_475m.hw },
	{ .hw = &fixed_594m.hw },
	{ .hw = &fixed_634m.hw },
	{ .hw = &fixed_792m.hw },
	{ .hw = &fixed_950m.hw },
};

static const struct clk_parent_data fmc_mux_pdata[] = {
	{ .hw = &fixed_24m.hw },
	{ .hw = &fixed_100m.hw },
	{ .hw = &fixed_148p5m.hw },
	{ .hw = &fixed_198m.hw },
	{ .hw = &fixed_237p5m.hw },
	{ .hw = &fixed_264m.hw },
	{ .hw = &fixed_297m.hw },
	{ .hw = &fixed_396m.hw },
};

static const struct clk_parent_data mmc_mux_pdata[] = {
	{ .hw = &fixed_400k.hw },
	{ .hw = &fixed_25m.hw },
	{ .hw = &fixed_50m.hw },
	{ .hw = &fixed_100m.hw },
	{ .hw = &fixed_150m.hw },
	{ .hw = &fixed_200m.hw },
};

static const struct clk_parent_data uart_mux_pdata[] = {
	{ .hw = &fixed_100m.hw },
	{ .hw = &fixed_50m.hw },
	{ .hw = &fixed_24m.hw },
	{ .hw = &fixed_3m.hw },
};

static const struct clk_parent_data i2c_mux_pdata[] = {
	{ .hw = &fixed_50m.hw },
	{ .hw = &fixed_100m.hw },
};

static const struct clk_parent_data eth_mux_pdata[] = {
	{ .hw = &fixed_61m.hw },
	{ .hw = &fixed_100m.hw },
};

static const struct clk_parent_data pwm1_mux_pdata[] = {
	{ .hw = &fixed_1m.hw },
	{ .hw = &fixed_24m.hw },
	{ .hw = &fixed_198m.hw },
};

#define HI3516CV610_CLK_MUX(_var, _id, _reg, _shift, _mask, _flags, _pdata) \
	static struct hi3516cv610_clk_mux _var = {			\
		.reg_off = _reg,					\
		.id = _id,						\
		.clk = {						\
			.shift = _shift,				\
			.mask = _mask,					\
			.hw.init = CLK_HW_INIT_PARENTS_DATA(#_var,	\
				   _pdata, &clk_mux_ops, _flags),	\
		},							\
	}

#define HI3516CV610_CLK_GATE(_var, _id, _reg, _bit, _flags, _phw)	\
	static struct hi3516cv610_clk_gate _var = {			\
		.reg_off = _reg,					\
		.id = _id,						\
		.clk = {						\
			.bit_idx = _bit,				\
			.hw.init = CLK_HW_INIT_HW(#_var,		\
				   _phw, &clk_gate_ops, _flags),	\
		},							\
	}

#define HI3516CV610_CLK_GATE_NO_PARENT(_var, _id, _reg, _bit, _flags)	\
	static struct hi3516cv610_clk_gate _var = {			\
		.reg_off = _reg,					\
		.id = _id,						\
		.clk = {						\
			.bit_idx = _bit,				\
			.hw.init = CLK_HW_INIT_NO_PARENT(#_var,		\
				   &clk_gate_ops, _flags),		\
		},							\
	}

/* Muxes */
HI3516CV610_CLK_MUX(cpu_mux, HI3516CV610_CPU_MUX,
		    0x2040, 18, 0x7, CLK_IS_CRITICAL, cpu_mux_pdata);
HI3516CV610_CLK_MUX(fmc_mux, HI3516CV610_FMC_MUX,
		    0x3f40, 12, 0x7, CLK_SET_RATE_PARENT, fmc_mux_pdata);
HI3516CV610_CLK_MUX(mmc0_mux, HI3516CV610_MMC0_MUX,
		    0x35c0, 24, 0x7, CLK_SET_RATE_PARENT, mmc_mux_pdata);
HI3516CV610_CLK_MUX(mmc1_mux, HI3516CV610_MMC1_MUX,
		    0x36c0, 24, 0x7, CLK_SET_RATE_PARENT, mmc_mux_pdata);
HI3516CV610_CLK_MUX(uart0_mux, HI3516CV610_UART0_MUX,
		    0x4180, 12, 0x3, CLK_SET_RATE_PARENT, uart_mux_pdata);
HI3516CV610_CLK_MUX(uart1_mux, HI3516CV610_UART1_MUX,
		    0x4188, 12, 0x3, CLK_SET_RATE_PARENT, uart_mux_pdata);
HI3516CV610_CLK_MUX(uart2_mux, HI3516CV610_UART2_MUX,
		    0x4190, 12, 0x3, CLK_SET_RATE_PARENT, uart_mux_pdata);
HI3516CV610_CLK_MUX(i2c0_mux, HI3516CV610_I2C0_MUX,
		    0x4280, 12, 0x1, CLK_SET_RATE_PARENT, i2c_mux_pdata);
HI3516CV610_CLK_MUX(i2c1_mux, HI3516CV610_I2C1_MUX,
		    0x4288, 12, 0x1, CLK_SET_RATE_PARENT, i2c_mux_pdata);
HI3516CV610_CLK_MUX(i2c2_mux, HI3516CV610_I2C2_MUX,
		    0x4290, 12, 0x1, CLK_SET_RATE_PARENT, i2c_mux_pdata);
HI3516CV610_CLK_MUX(eth_mux, HI3516CV610_ETH_MUX,
		    0x37cc, 7, 0x1, CLK_SET_RATE_PARENT, eth_mux_pdata);
HI3516CV610_CLK_MUX(pwm1_mux, HI3516CV610_PWM1_MUX,
		    0x4598, 12, 0x3, CLK_SET_RATE_PARENT, pwm1_mux_pdata);

/* Gates */
HI3516CV610_CLK_GATE(fmc_clk, HI3516CV610_FMC_CLK,
		     0x3f40, 4, CLK_SET_RATE_PARENT, &fmc_mux.clk.hw);
HI3516CV610_CLK_GATE(mmc0_clk, HI3516CV610_MMC0_CLK,
		     0x35c0, 0, CLK_SET_RATE_PARENT, &mmc0_mux.clk.hw);
HI3516CV610_CLK_GATE(mmc0_hclk, HI3516CV610_MMC0_HCLK,
		     0x35c0, 1, CLK_SET_RATE_PARENT, &mmc0_mux.clk.hw);
HI3516CV610_CLK_GATE(mmc1_clk, HI3516CV610_MMC1_CLK,
		     0x36c0, 0, CLK_SET_RATE_PARENT, &mmc1_mux.clk.hw);
HI3516CV610_CLK_GATE(mmc1_hclk, HI3516CV610_MMC1_HCLK,
		     0x36c0, 1, CLK_SET_RATE_PARENT, &mmc1_mux.clk.hw);
HI3516CV610_CLK_GATE(uart0_clk, HI3516CV610_UART0_CLK,
		     0x4180, 4, CLK_SET_RATE_PARENT, &uart0_mux.clk.hw);
HI3516CV610_CLK_GATE(uart1_clk, HI3516CV610_UART1_CLK,
		     0x4188, 4, CLK_SET_RATE_PARENT, &uart1_mux.clk.hw);
HI3516CV610_CLK_GATE(uart2_clk, HI3516CV610_UART2_CLK,
		     0x4190, 4, CLK_SET_RATE_PARENT, &uart2_mux.clk.hw);
HI3516CV610_CLK_GATE(spi0_clk, HI3516CV610_SPI0_CLK,
		     0x4480, 4, CLK_SET_RATE_PARENT, &fixed_100m.hw);
HI3516CV610_CLK_GATE(spi1_clk, HI3516CV610_SPI1_CLK,
		     0x4488, 4, CLK_SET_RATE_PARENT, &fixed_100m.hw);
HI3516CV610_CLK_GATE(i2c0_clk, HI3516CV610_I2C0_CLK,
		     0x4280, 4, CLK_SET_RATE_PARENT, &i2c0_mux.clk.hw);
HI3516CV610_CLK_GATE(i2c1_clk, HI3516CV610_I2C1_CLK,
		     0x4288, 4, CLK_SET_RATE_PARENT, &i2c1_mux.clk.hw);
HI3516CV610_CLK_GATE(i2c2_clk, HI3516CV610_I2C2_CLK,
		     0x4290, 4, CLK_SET_RATE_PARENT, &i2c2_mux.clk.hw);
HI3516CV610_CLK_GATE(eth0_clk, HI3516CV610_ETH0_CLK,
		     0x37cc, 1, CLK_SET_RATE_PARENT, &eth_mux.clk.hw);
HI3516CV610_CLK_GATE(fephy_clk, HI3516CV610_FEPHY_CLK,
		     0x37cc, 2, CLK_SET_RATE_PARENT, &eth_mux.clk.hw);
HI3516CV610_CLK_GATE(pwm1_clk, HI3516CV610_PWM1_CLK,
		     0x4598, 4, CLK_SET_RATE_PARENT, &pwm1_mux.clk.hw);

HI3516CV610_CLK_GATE_NO_PARENT(edmac_axi_clk, HI3516CV610_EDMAC_AXICLK,
			       0x2a80, 5, 0);
HI3516CV610_CLK_GATE_NO_PARENT(edmac_apb_clk, HI3516CV610_EDMAC_APBCLK,
			       0x2a80, 4, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio0_clk, HI3516CV610_GPIO0_CLK,
			       0x4768, 0, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio1_clk, HI3516CV610_GPIO1_CLK,
			       0x4768, 1, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio2_clk, HI3516CV610_GPIO2_CLK,
			       0x4768, 2, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio3_clk, HI3516CV610_GPIO3_CLK,
			       0x4768, 3, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio4_clk, HI3516CV610_GPIO4_CLK,
			       0x4768, 4, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio5_clk, HI3516CV610_GPIO5_CLK,
			       0x4768, 5, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio6_clk, HI3516CV610_GPIO6_CLK,
			       0x4768, 6, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio7_clk, HI3516CV610_GPIO7_CLK,
			       0x4768, 7, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio8_clk, HI3516CV610_GPIO8_CLK,
			       0x4768, 8, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio9_clk, HI3516CV610_GPIO9_CLK,
			       0x4768, 9, 0);
HI3516CV610_CLK_GATE_NO_PARENT(gpio10_clk, HI3516CV610_GPIO10_CLK,
			       0x4768, 10, 0);
HI3516CV610_CLK_GATE_NO_PARENT(lsadc_clk, HI3516CV610_LSADC_CLK,
			       0x46c0, 4, 0);
HI3516CV610_CLK_GATE_NO_PARENT(timer0_apb_clk, HI3516CV610_TIMER0_APBCLK,
			       0x4750, 0, 0);
HI3516CV610_CLK_GATE_NO_PARENT(timer0_clk, HI3516CV610_TIMER0_CLK,
			       0x4750, 4, 0);
HI3516CV610_CLK_GATE_NO_PARENT(timer1_apb_clk, HI3516CV610_TIMER1_APBCLK,
			       0x4754, 0, 0);
HI3516CV610_CLK_GATE_NO_PARENT(timer1_clk, HI3516CV610_TIMER1_CLK,
			       0x4754, 4, 0);

static struct hi3516cv610_clk_mux * const hi3516cv610_clk_muxs[] = {
	&cpu_mux,
	&fmc_mux,
	&mmc0_mux,
	&mmc1_mux,
	&uart0_mux,
	&uart1_mux,
	&uart2_mux,
	&i2c0_mux,
	&i2c1_mux,
	&i2c2_mux,
	&eth_mux,
	&pwm1_mux,
};

static struct hi3516cv610_clk_gate * const hi3516cv610_clk_gates[] = {
	&fmc_clk,
	&mmc0_clk,
	&mmc0_hclk,
	&mmc1_clk,
	&mmc1_hclk,
	&uart0_clk,
	&uart1_clk,
	&uart2_clk,
	&spi0_clk,
	&spi1_clk,
	&i2c0_clk,
	&i2c1_clk,
	&i2c2_clk,
	&eth0_clk,
	&fephy_clk,
	&pwm1_clk,
	&edmac_axi_clk,
	&edmac_apb_clk,
	&gpio0_clk,
	&gpio1_clk,
	&gpio2_clk,
	&gpio3_clk,
	&gpio4_clk,
	&gpio5_clk,
	&gpio6_clk,
	&gpio7_clk,
	&gpio8_clk,
	&gpio9_clk,
	&gpio10_clk,
	&lsadc_clk,
	&timer0_apb_clk,
	&timer0_clk,
	&timer1_apb_clk,
	&timer1_clk,
};

static int hi3516cv610_clk_init_plls(struct platform_device *pdev)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(hi3516cv610_fixed_clks); i++) {
		ret = devm_clk_hw_register(&pdev->dev, hi3516cv610_fixed_clks[i]);
		if (ret)
			return ret;
	}

	return 0;
}

static int hi3516cv610_clk_init_clks(struct platform_device *pdev,
				     struct clk_hw_onecell_data *hw_data,
				     spinlock_t *lock, void __iomem *base)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(hi3516cv610_clk_muxs); i++) {
		struct hi3516cv610_clk_mux *mux = hi3516cv610_clk_muxs[i];

		mux->clk.reg = base + mux->reg_off;
		mux->clk.lock = lock;

		ret = devm_clk_hw_register(&pdev->dev, &mux->clk.hw);
		if (ret)
			return ret;

		hw_data->hws[mux->id] = &mux->clk.hw;
	}

	for (i = 0; i < ARRAY_SIZE(hi3516cv610_clk_gates); i++) {
		struct hi3516cv610_clk_gate *gate = hi3516cv610_clk_gates[i];

		gate->clk.reg = base + gate->reg_off;
		gate->clk.lock = lock;

		ret = devm_clk_hw_register(&pdev->dev, &gate->clk.hw);
		if (ret)
			return ret;

		hw_data->hws[gate->id] = &gate->clk.hw;
	}

	return 0;
}

static int hi3516cv610_rst_assert(struct reset_controller_dev *rcdev,
				  unsigned long id)
{
	struct hi3516cv610_rst *rstc = container_of(rcdev, struct hi3516cv610_rst, rcdev);
	u32 val;

	guard(spinlock_irqsave)(rstc->lock);
	val = readl(rstc->base + hi3516cv610_resets[id].offset);
	val |= hi3516cv610_resets[id].mask;
	writel(val, rstc->base + hi3516cv610_resets[id].offset);

	return 0;
}

static int hi3516cv610_rst_deassert(struct reset_controller_dev *rcdev,
				    unsigned long id)
{
	struct hi3516cv610_rst *rstc = container_of(rcdev, struct hi3516cv610_rst, rcdev);
	u32 val;

	guard(spinlock_irqsave)(rstc->lock);
	val = readl(rstc->base + hi3516cv610_resets[id].offset);
	val &= ~hi3516cv610_resets[id].mask;
	writel(val, rstc->base + hi3516cv610_resets[id].offset);

	return 0;
}

static int hi3516cv610_rst_reset(struct reset_controller_dev *rcdev,
				 unsigned long id)
{
	int ret;

	ret = hi3516cv610_rst_assert(rcdev, id);
	if (ret)
		return ret;

	usleep_range(10, 20);

	return hi3516cv610_rst_deassert(rcdev, id);
}

static const struct reset_control_ops hi3516cv610_rst_ops = {
	.reset		= hi3516cv610_rst_reset,
	.assert		= hi3516cv610_rst_assert,
	.deassert	= hi3516cv610_rst_deassert,
};

static int hi3516cv610_clk_init_reset(struct platform_device *pdev,
				      spinlock_t *lock, void __iomem *base)
{
	struct device *dev = &pdev->dev;
	struct hi3516cv610_rst *rstc;

	rstc = devm_kzalloc(dev, sizeof(*rstc), GFP_KERNEL);
	if (!rstc)
		return -ENOMEM;

	rstc->rcdev.dev		= dev;
	rstc->rcdev.owner	= THIS_MODULE;
	rstc->rcdev.ops		= &hi3516cv610_rst_ops;
	rstc->rcdev.nr_resets	= ARRAY_SIZE(hi3516cv610_resets);
	rstc->rcdev.of_node	= dev->of_node;
	rstc->lock		= lock;
	rstc->base		= base;

	return devm_reset_controller_register(dev, &rstc->rcdev);
}

static int hi3516cv610_clk_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *hw_data;
	/* Shared lock for clock and reset CRG register access */
	spinlock_t *lock;
	void __iomem *base;
	int i, ret;

	hw_data = devm_kzalloc(&pdev->dev,
			       struct_size(hw_data, hws, HI3516CV610_NR_CLKS),
			       GFP_KERNEL);
	if (!hw_data)
		return -ENOMEM;

	hw_data->num = HI3516CV610_NR_CLKS;
	for (i = 0; i < HI3516CV610_NR_CLKS; i++)
		hw_data->hws[i] = ERR_PTR(-ENOENT);

	lock = devm_kzalloc(&pdev->dev, sizeof(*lock), GFP_KERNEL);
	if (!lock)
		return -ENOMEM;

	spin_lock_init(lock);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	ret = hi3516cv610_clk_init_plls(pdev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "init plls failed\n");

	ret = hi3516cv610_clk_init_clks(pdev, hw_data, lock, base);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "init clks failed\n");

	ret = hi3516cv610_clk_init_reset(pdev, lock, base);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "init resets failed\n");

	return devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_onecell_get, hw_data);
}

static const struct of_device_id hi3516cv610_clk_match[] = {
	{ .compatible = "hisilicon,hi3516cv610-clock" },
	{ }
};
MODULE_DEVICE_TABLE(of, hi3516cv610_clk_match);

static struct platform_driver hi3516cv610_clk_driver = {
	.probe		= hi3516cv610_clk_probe,
	.driver		= {
		.name		= "hi3516cv610-clock",
		.of_match_table	= hi3516cv610_clk_match,
	},
};
module_platform_driver(hi3516cv610_clk_driver);

MODULE_DESCRIPTION("HiSilicon Hi3516CV610 CRG Driver");
MODULE_AUTHOR("Liu Yufei <lyf98405@gmail.com>");
MODULE_LICENSE("GPL");
