// SPDX-License-Identifier: GPL-2.0-only
/* Cortina Systems CS7542 strap-selected clocks */

#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include <dt-bindings/clock/cortina,cs7542-clock.h>

#define CS7542_GLOBAL_STRAP	0x0c
#define CS7542_STRAP_SPEED	GENMASK(3, 1)
#define CS7542_NUM_CLKS		3

/* Rates from the GPL vendor kernel's get_platform_clk(). */
static const unsigned long cs7542_rates[][CS7542_NUM_CLKS] = {
	/* APB, CPU, AXI */
	{ 100000000, 400000000, 133333333 },
	{ 100000000, 600000000, 150000000 },
	{ 100000000, 700000000, 140000000 },
	{ 100000000, 800000000, 160000000 },
	{ 100000000, 900000000, 150000000 },
	{ 150000000, 750000000, 150000000 },
	{ 170000000, 850000000, 141666667 },
};

static const char * const cs7542_clock_names[] = {
	[CS7542_CLK_APB] = "cs7542-apb",
	[CS7542_CLK_CPU] = "cs7542-cpu",
	[CS7542_CLK_AXI] = "cs7542-axi",
};

static void __init cs7542_clk_init(struct device_node *np)
{
	struct clk_hw_onecell_data *data;
	struct regmap *map;
	unsigned int strap, speed;
	int i, ret;

	map = syscon_node_to_regmap(np);
	if (IS_ERR(map)) {
		pr_err("%pOF: cannot get global regmap: %ld\n", np, PTR_ERR(map));
		return;
	}

	ret = regmap_read(map, CS7542_GLOBAL_STRAP, &strap);
	if (ret) {
		pr_err("%pOF: cannot read clock strap: %d\n", np, ret);
		return;
	}

	speed = FIELD_GET(CS7542_STRAP_SPEED, strap);
	if (speed >= ARRAY_SIZE(cs7542_rates)) {
		pr_err("%pOF: unsupported clock strap %u\n", np, speed);
		return;
	}

	data = kzalloc_flex(*data, hws, CS7542_NUM_CLKS);
	if (!data)
		return;
	data->num = CS7542_NUM_CLKS;

	for (i = 0; i < CS7542_NUM_CLKS; i++) {
		data->hws[i] = clk_hw_register_fixed_rate(NULL,
							  cs7542_clock_names[i], NULL,
							  0, cs7542_rates[speed][i]);
		if (IS_ERR(data->hws[i])) {
			ret = PTR_ERR(data->hws[i]);
			goto err_unregister;
		}
	}

	ret = of_clk_add_hw_provider(np, of_clk_hw_onecell_get, data);
	if (!ret)
		return;

err_unregister:
	while (i--)
		clk_hw_unregister_fixed_rate(data->hws[i]);
	kfree(data);
	pr_err("%pOF: cannot register clocks: %d\n", np, ret);
}

/* Timers need APB before platform devices, but the pinctrl child must probe. */
CLK_OF_DECLARE_DRIVER(cs7542_clk, "cortina,cs7542-syscon", cs7542_clk_init);
