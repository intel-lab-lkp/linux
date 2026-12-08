// SPDX-License-Identifier: GPL-2.0-only
/* Cortina Systems CS7542 global clocks. */

#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/regmap.h>
#include <linux/smp.h>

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

struct cs7542_clocks {
	struct clk_hw *hws[CS7542_NUM_CLKS];
	struct device_node *np;
	unsigned int speed;
	bool late_ready;
};

/* The clocks are fixed SoC resources and share the early timer lifetime. */
static struct cs7542_clocks cs7542_clk_data;

static struct clk_hw *cs7542_clk_get(struct of_phandle_args *spec, void *data)
{
	struct cs7542_clocks *ctl = data;
	unsigned int id;

	if (spec->args_count != 1)
		return ERR_PTR(-EINVAL);
	id = spec->args[0];
	if (id >= ARRAY_SIZE(ctl->hws))
		return ERR_PTR(-EINVAL);
	/* Pair with publication of the complete late clock set in probe. */
	if (id != CS7542_CLK_APB && !smp_load_acquire(&ctl->late_ready))
		return ERR_PTR(-EPROBE_DEFER);

	return ctl->hws[id];
}

static void __init cs7542_clk_init(struct device_node *np)
{
	struct cs7542_clocks *ctl = &cs7542_clk_data;
	struct device_node *parent __free(device_node) = of_get_parent(np);
	unsigned int strap, speed;
	struct regmap *map;
	struct clk_hw *apb;
	int ret;

	if (ctl->np)
		return;
	if (!parent) {
		pr_err("%pOF: missing parent syscon\n", np);
		return;
	}

	map = syscon_node_to_regmap(parent);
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

	apb = clk_hw_register_fixed_rate(NULL, cs7542_clock_names[CS7542_CLK_APB],
					 NULL, 0, cs7542_rates[speed][CS7542_CLK_APB]);
	if (IS_ERR(apb)) {
		pr_err("%pOF: cannot register APB clock: %ld\n", np, PTR_ERR(apb));
		return;
	}

	ctl->hws[CS7542_CLK_APB] = apb;
	ret = of_clk_add_hw_provider(np, cs7542_clk_get, ctl);
	if (ret) {
		clk_hw_unregister_fixed_rate(apb);
		ctl->hws[CS7542_CLK_APB] = NULL;
		pr_err("%pOF: cannot register clock provider: %d\n", np, ret);
		return;
	}

	ctl->speed = speed;
	ctl->np = np;
}

CLK_OF_DECLARE_DRIVER(cs7542_clk, "cortina,cs7542-clock", cs7542_clk_init);

static int cs7542_clk_probe(struct platform_device *pdev)
{
	struct cs7542_clocks *ctl = &cs7542_clk_data;
	struct device *dev = &pdev->dev;
	int i, ret;

	if (!ctl->np || dev->of_node != ctl->np)
		return dev_err_probe(dev, -ENODEV, "missing early APB provider\n");
	if (READ_ONCE(ctl->late_ready))
		return 0;

	for (i = CS7542_CLK_CPU; i < CS7542_NUM_CLKS; i++) {
		struct clk_hw *hw;

		hw = clk_hw_register_fixed_rate(NULL, cs7542_clock_names[i], NULL,
						0, cs7542_rates[ctl->speed][i]);
		if (IS_ERR(hw)) {
			ret = PTR_ERR(hw);
			goto err_unregister_rates;
		}
		ctl->hws[i] = hw;
	}

	/* Make the completed set visible to concurrent clock consumers. */
	smp_store_release(&ctl->late_ready, true);

	return 0;

err_unregister_rates:
	while (i-- > CS7542_CLK_CPU) {
		clk_hw_unregister_fixed_rate(ctl->hws[i]);
		ctl->hws[i] = NULL;
	}

	return dev_err_probe(dev, ret, "cannot register late clocks\n");
}

static const struct of_device_id cs7542_clk_of_match[] = {
	{ .compatible = "cortina,cs7542-clock" },
	{ }
};

static struct platform_driver cs7542_clk_driver = {
	.probe = cs7542_clk_probe,
	.driver = {
		.name = "cs7542-clock",
		.of_match_table = cs7542_clk_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(cs7542_clk_driver);
