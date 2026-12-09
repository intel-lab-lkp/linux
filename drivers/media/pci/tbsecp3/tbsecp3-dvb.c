// SPDX-License-Identifier: GPL-2.0-only
/*
 * TBS ECP3 FPGA based PCIe cards driver: DVB adapters
 *
 * Based on the out-of-tree tbsecp3 driver by Luis Alves and Turbosight
 * Technologies, and the TBS6812 driver by otya.
 */

#include <linux/delay.h>

#include "tbsecp3.h"
#include "cxd2857er.h"

DVB_DEFINE_MOD_OPT_ADAPTER_NR(adapter_nr);

/* EEPROM holding the MAC addresses, on the I2C bus 0 */
#define TBSECP3_EEPROM_ADDR	0x50
#define TBSECP3_EEPROM_MAC	0xa0

static const struct cxd2857er_config tbs6812_cfg[TBSECP3_ADAPTERS] = {
	{
		.addr_slvt = 0x64,
		.xtal = CXD2857ER_XTAL_24000_KHZ,
		.tuner_addr = 0x60,
		.tuner_xtal = CXD2857ER_TUNER_XTAL_24000_KHZ,
		.tuner_index = 1,
	},
	{
		.addr_slvt = 0x64,
		.xtal = CXD2857ER_XTAL_24000_KHZ,
		.tuner_addr = 0x61,
		.tuner_xtal = CXD2857ER_TUNER_XTAL_24000_KHZ,
		.tuner_index = 2,
	},
};

static void tbsecp3_read_mac_address(struct tbsecp3_adapter *adap)
{
	struct tbsecp3_dev *dev = adap->dev;
	struct i2c_adapter *i2c = &dev->i2c_bus[0].i2c_adap;
	u8 eep_addr = TBSECP3_EEPROM_MAC + 0x10 * adap->nr;
	struct i2c_msg msg[] = {
		{
			.addr = TBSECP3_EEPROM_ADDR,
			.flags = 0,
			.buf = &eep_addr,
			.len = 1,
		}, {
			.addr = TBSECP3_EEPROM_ADDR,
			.flags = I2C_M_RD,
			.buf = adap->dvb_adapter.proposed_mac,
			.len = 6,
		},
	};
	int ret;

	/* The original driver reads the EEPROM twice and uses the second read */
	i2c_transfer(i2c, msg, ARRAY_SIZE(msg));
	ret = i2c_transfer(i2c, msg, ARRAY_SIZE(msg));
	if (ret != ARRAY_SIZE(msg))
		dev_warn(&dev->pci_dev->dev,
			 "error reading MAC address for adapter %u\n", adap->nr);
	else
		dev_dbg(&dev->pci_dev->dev, "adapter %u MAC address %pM\n",
			adap->nr, adap->dvb_adapter.proposed_mac);
}

void tbsecp3_reset_demod(struct tbsecp3_adapter *adap)
{
	struct tbsecp3_dev *dev = adap->dev;
	u32 reg = 4 * adap->nr;
	u32 tmp;

	tmp = tbsecp3_read(dev, TBSECP3_GPIO_BASE, reg);
	tmp &= ~BIT(0);
	tbsecp3_write(dev, TBSECP3_GPIO_BASE, reg, tmp);
	msleep(50);
	tmp |= BIT(0);
	tbsecp3_write(dev, TBSECP3_GPIO_BASE, reg, tmp);
	msleep(50);
}

static int tbsecp3_frontend_attach(struct tbsecp3_adapter *adap)
{
	struct dvb_frontend *fe;
	int ret;

	tbsecp3_reset_demod(adap);
	tbsecp3_read_mac_address(adap);

	fe = dvb_attach(cxd2857er_attach, &tbs6812_cfg[adap->nr],
			&adap->i2c->i2c_adap);
	if (!fe)
		return -ENODEV;
	adap->fe = fe;

	strscpy(fe->ops.info.name, TBSECP3_NAME);

	/*
	 * The tuner of adapter 1 takes its reference clock from the REFOUT
	 * output of the tuner of adapter 0, which is only enabled by the init
	 * of the first frontend. Initialize it now, before adapter 1 is set
	 * up, rather than when an application first opens it: the init only
	 * runs once, and leaves the demodulator asleep. The adapters are set
	 * up and resumed in order, so adapter 0 always comes first.
	 */
	if (tbs6812_cfg[adap->nr].tuner_index == 1) {
		ret = fe->ops.init(fe);
		if (ret) {
			dvb_frontend_detach(fe);
			adap->fe = NULL;
			return ret;
		}
	}

	return 0;
}

static int tbsecp3_start_feed(struct dvb_demux_feed *feed)
{
	struct tbsecp3_adapter *adap = feed->demux->priv;

	if (!adap->feeds)
		tbsecp3_dma_enable(adap);

	return ++adap->feeds;
}

static int tbsecp3_stop_feed(struct dvb_demux_feed *feed)
{
	struct tbsecp3_adapter *adap = feed->demux->priv;

	if (--adap->feeds)
		return adap->feeds;

	tbsecp3_dma_disable(adap);

	return 0;
}

int tbsecp3_dvb_init(struct tbsecp3_adapter *adap)
{
	struct tbsecp3_dev *dev = adap->dev;
	struct device *pdev = &dev->pci_dev->dev;
	struct dvb_adapter *dvb_adap = &adap->dvb_adapter;
	struct dvb_demux *demux = &adap->demux;
	struct dmxdev *dmxdev = &adap->dmxdev;
	int ret;

	ret = dvb_register_adapter(dvb_adap, TBSECP3_NAME, THIS_MODULE,
				   pdev, adapter_nr);
	if (ret < 0) {
		dev_err(pdev, "error registering adapter %u\n", adap->nr);
		return ret;
	}
	dvb_adap->priv = adap;

	/* The DMA handler reads the frontend: attach it before the demux */
	ret = tbsecp3_frontend_attach(adap);
	if (ret) {
		dev_err(pdev, "frontend %u attach failed\n", adap->nr);
		goto err_unregister_adapter;
	}

	demux->priv = adap;
	demux->filternum = 256;
	demux->feednum = 256;
	demux->start_feed = tbsecp3_start_feed;
	demux->stop_feed = tbsecp3_stop_feed;
	demux->dmx.capabilities = DMX_TS_FILTERING | DMX_SECTION_FILTERING |
				  DMX_MEMORY_BASED_FILTERING;
	ret = dvb_dmx_init(demux);
	if (ret < 0)
		goto err_detach_frontend;

	dmxdev->filternum = 256;
	dmxdev->demux = &demux->dmx;
	dmxdev->capabilities = 0;
	ret = dvb_dmxdev_init(dmxdev, dvb_adap);
	if (ret < 0)
		goto err_release_dmx;

	adap->fe_hw.source = DMX_FRONTEND_0;
	ret = demux->dmx.add_frontend(&demux->dmx, &adap->fe_hw);
	if (ret < 0)
		goto err_release_dmxdev;

	adap->fe_mem.source = DMX_MEMORY_FE;
	ret = demux->dmx.add_frontend(&demux->dmx, &adap->fe_mem);
	if (ret < 0)
		goto err_remove_fe_hw;

	ret = demux->dmx.connect_frontend(&demux->dmx, &adap->fe_hw);
	if (ret < 0)
		goto err_remove_fe_mem;

	ret = dvb_net_init(dvb_adap, &adap->dvbnet, &demux->dmx);
	if (ret < 0)
		goto err_disconnect_fe;

	ret = dvb_register_frontend(dvb_adap, adap->fe);
	if (ret < 0) {
		dev_err(pdev, "frontend %u register failed\n", adap->nr);
		goto err_release_net;
	}

	return 0;

err_release_net:
	dvb_net_release(&adap->dvbnet);
err_disconnect_fe:
	demux->dmx.disconnect_frontend(&demux->dmx);
err_remove_fe_mem:
	demux->dmx.remove_frontend(&demux->dmx, &adap->fe_mem);
err_remove_fe_hw:
	demux->dmx.remove_frontend(&demux->dmx, &adap->fe_hw);
err_release_dmxdev:
	dvb_dmxdev_release(dmxdev);
err_release_dmx:
	dvb_dmx_release(demux);
err_detach_frontend:
	dvb_frontend_detach(adap->fe);
	adap->fe = NULL;
err_unregister_adapter:
	dvb_unregister_adapter(dvb_adap);
	return ret;
}

void tbsecp3_dvb_exit(struct tbsecp3_adapter *adap)
{
	struct dvb_demux *demux = &adap->demux;

	dvb_unregister_frontend(adap->fe);
	dvb_net_release(&adap->dvbnet);
	demux->dmx.close(&demux->dmx);
	demux->dmx.remove_frontend(&demux->dmx, &adap->fe_mem);
	demux->dmx.remove_frontend(&demux->dmx, &adap->fe_hw);
	dvb_dmxdev_release(&adap->dmxdev);
	dvb_dmx_release(demux);
	dvb_frontend_detach(adap->fe);
	adap->fe = NULL;
	dvb_unregister_adapter(&adap->dvb_adapter);
}
