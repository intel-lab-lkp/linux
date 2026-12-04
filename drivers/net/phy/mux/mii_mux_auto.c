// SPDX-License-Identifier: GPL-2.0+

#include <linux/module.h>
#include <linux/phy_mux.h>
#include <linux/platform_device.h>
#include <linux/property.h>

static int mii_mux_auto_init_port(struct phy_mux_port *port,
				  struct fwnode_handle *child)
{
	port->has_precedence = fwnode_property_read_bool(child,
							 "takes-precedence");

	return 0;
}

static int mii_mux_auto_check_ports(struct fwnode_handle *fwnode)
{
	struct fwnode_handle *child;
	int n_sfp = 0, n_phy = 0, n_prec = 0, n_sfp_prec = 0;

	fwnode_for_each_available_child_node(fwnode, child) {
		if (fwnode_property_read_bool(child, "takes-precedence"))
			n_prec++;

		if (!fwnode_property_present(child, "sfp")) {
			n_phy++;
			continue;
		}

		n_sfp++;
		if (fwnode_property_read_bool(child, "takes-precedence"))
			n_sfp_prec++;
	}

	if (n_sfp != 1 || n_phy != 1 || n_prec != 1 || n_sfp_prec != 1)
		return -EOPNOTSUPP;

	return 0;
}

static int mii_mux_auto_probe(struct platform_device *pdev)
{
	struct fwnode_handle *fwnode = dev_fwnode(&pdev->dev);
	struct phy_mux *mux;
	int ret;

	ret = mii_mux_auto_check_ports(fwnode);
	if (ret)
		return ret;

	mux = phy_mux_alloc(&pdev->dev, 2);
	if (IS_ERR(mux))
		return PTR_ERR(mux);

	ret = phy_mux_fwnode_add_ports(mux, fwnode, mii_mux_auto_init_port);
	if (ret)
		goto err_free;

	ret = phy_mux_register(mux);
	if (ret)
		goto err_free;

	platform_set_drvdata(pdev, mux);

	return 0;

err_free:
	phy_mux_free(mux);
	return ret;
}

static void mii_mux_auto_remove(struct platform_device *pdev)
{
	struct phy_mux *mux = platform_get_drvdata(pdev);

	phy_mux_unregister(mux);
	phy_mux_free(mux);
}

static const struct of_device_id mii_mux_auto_of_match[] = {
	{ .compatible = "mii-mux-auto" },
	{ }
};
MODULE_DEVICE_TABLE(of, mii_mux_auto_of_match);

static struct platform_driver mii_mux_auto_driver = {
	.probe = mii_mux_auto_probe,
	.remove = mii_mux_auto_remove,
	.driver = {
		.name = "mii-mux-auto",
		.of_match_table = mii_mux_auto_of_match,
	},
};
module_platform_driver(mii_mux_auto_driver);

MODULE_DESCRIPTION("Ethernet MII multiplexer switched by the hardware");
MODULE_AUTHOR("Maxime Chevallier <maxime.chevallier@bootlin.com>");
MODULE_LICENSE("GPL");
