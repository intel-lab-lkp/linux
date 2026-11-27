// SPDX-License-Identifier: GPL-2.0-only
/* Cortina Systems CS7542 global clocks. */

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
#define CS7542_NUM_FIXED_CLKS	3
#define CS7542_NUM_CLKS		6

/* Rates from the GPL vendor kernel's get_platform_clk(). */
static const unsigned long cs7542_rates[][CS7542_NUM_FIXED_CLKS] = {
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
	[CS7542_CLK_PCIE0] = "cs7542-pcie0",
	[CS7542_CLK_PCIE1] = "cs7542-pcie1",
	[CS7542_CLK_PCIE2] = "cs7542-pcie2",
};

#define CS7542_PORTS	3
#define GLOBAL_CONFIG	0x10

struct cs7542_gate {
	struct clk_hw hw;
	struct regmap *map;
	u32 mask;
};

struct cs7542_clocks {
	struct cs7542_gate gates[CS7542_PORTS];
	struct clk_hw_onecell_data *clks;
};

static int cs7542_gate_prepare(struct clk_hw *hw)
{
	struct cs7542_gate *gate = container_of(hw, struct cs7542_gate, hw);

	return regmap_update_bits(gate->map, GLOBAL_CONFIG, gate->mask, gate->mask);
}

static void cs7542_gate_unprepare(struct clk_hw *hw)
{
	struct cs7542_gate *gate = container_of(hw, struct cs7542_gate, hw);

	regmap_update_bits(gate->map, GLOBAL_CONFIG, gate->mask, 0);
}

static int cs7542_gate_is_prepared(struct clk_hw *hw)
{
	struct cs7542_gate *gate = container_of(hw, struct cs7542_gate, hw);

	return regmap_test_bits(gate->map, GLOBAL_CONFIG, gate->mask) > 0;
}

static const struct clk_ops cs7542_gate_ops = {
	.prepare = cs7542_gate_prepare,
	.unprepare = cs7542_gate_unprepare,
	.is_prepared = cs7542_gate_is_prepared,
};

static void __init cs7542_clk_init(struct device_node *np)
{
	struct cs7542_clocks *ctl;
	struct regmap *map;
	unsigned int strap, speed;
	int i, j, ret;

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

	ctl = kzalloc(sizeof(*ctl), GFP_KERNEL);
	if (!ctl)
		return;
	ctl->clks = kzalloc_flex(*ctl->clks, hws, CS7542_NUM_CLKS);
	if (!ctl->clks) {
		kfree(ctl);
		return;
	}
	ctl->clks->num = CS7542_NUM_CLKS;

	for (i = 0; i < CS7542_NUM_FIXED_CLKS; i++) {
		ctl->clks->hws[i] = clk_hw_register_fixed_rate(NULL,
							       cs7542_clock_names[i], NULL,
							       0, cs7542_rates[speed][i]);
		if (IS_ERR(ctl->clks->hws[i])) {
			ret = PTR_ERR(ctl->clks->hws[i]);
			goto err_unregister_fixed;
		}
	}

	for (j = 0; j < CS7542_PORTS; j++) {
		struct cs7542_gate *gate = &ctl->gates[j];
		struct clk_init_data init = {
			.name = cs7542_clock_names[CS7542_CLK_PCIE0 + j],
			.ops = &cs7542_gate_ops,
		};

		/* Gate-only controls: no source frequency is assumed. */
		gate->map = map;
		gate->mask = BIT(10 + 2 * j);
		gate->hw.init = &init;
		ret = clk_hw_register(NULL, &gate->hw);
		if (ret)
			goto err_unregister_gates;
		ctl->clks->hws[CS7542_CLK_PCIE0 + j] = &gate->hw;
	}

	ret = of_clk_add_hw_provider(np, of_clk_hw_onecell_get, ctl->clks);
	if (!ret)
		return;

err_unregister_gates:
	while (j--)
		clk_hw_unregister(&ctl->gates[j].hw);
err_unregister_fixed:
	while (i--)
		clk_hw_unregister_fixed_rate(ctl->clks->hws[i]);
	kfree(ctl->clks);
	kfree(ctl);
	pr_err("%pOF: cannot register clocks: %d\n", np, ret);
}

/* Timers need APB before platform devices, but the pinctrl child must probe. */
CLK_OF_DECLARE_DRIVER(cs7542_clk, "cortina,cs7542-syscon", cs7542_clk_init);
