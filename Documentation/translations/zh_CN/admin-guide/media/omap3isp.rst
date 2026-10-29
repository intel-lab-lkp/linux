.. SPDX-License-Identifier: GPL-2.0

.. include:: ../../disclaimer-zh_CN.rst
.. include:: <isonum.txt>

:翻译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

:校译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

OMAP 3 图像信号处理器 (ISP) 驱动
================================

Copyright |copy| 2010 Nokia Corporation

Copyright |copy| 2009 Texas Instruments, Inc.

联系人：Laurent Pinchart <laurent.pinchart@ideasonboard.com>、
Sakari Ailus <sakari.ailus@iki.fi>、David Cohen <dacohen@gmail.com>


简介
----

本文档介绍位于 ``drivers/media/platform/ti/omap3isp`` 的德州仪器
OMAP 3 图像信号处理器（ISP）驱动。原始驱动由德州仪器编写，此后在
诺基亚经过两次重写。

该驱动已成功用于以下 OMAP 3 版本：

- 3430
- 3530
- 3630

该驱动实现 V4L2、媒体控制器和 v4l2_subdev 接口，并支持内核中使用
v4l2_subdev 接口的传感器、镜头及闪光灯驱动。


拆分为子设备
------------

OMAP 3 ISP 被拆分为多个 V4L2 子设备。ISP 内部每个模块均由一个子设备
表示，每个子设备都向用户空间提供 V4L2 子设备接口。

- OMAP3 ISP CCP2
- OMAP3 ISP CSI2a
- OMAP3 ISP CCDC
- OMAP3 ISP preview
- OMAP3 ISP resizer
- OMAP3 ISP AEWB
- OMAP3 ISP AF
- OMAP3 ISP histogram

ISP 中每条可能的连接都由媒体控制器接口中的一条连接表示。示例程序参见 [#]_。


控制 OMAP 3 ISP
---------------

通常，对 OMAP 3 ISP 所做的设置会在下一帧开始时生效：传感器的垂直消隐期间，
模块进入空闲状态，此时应用这些设置。在内存到内存的运行模式下，处理管线每次
运行一帧，设置在两帧之间应用。

除 CSI-2 及可能的 CCP2 接收器外，ISP 中所有模块都要求接收完整的帧。
因此，传感器绝不能向 ISP 发送不完整的帧。

至少在 3430 上，某些 ISP 模块的自动空闲功能存在问题。仅当 ``omap3isp``
模块参数 ``autoidle`` 非零时，才会在 3630 上启用自动空闲功能。


技术参考手册（TRM）及其他文档
--------------------------------

OMAP 3430 TRM：
<URL:http://focus.ti.com/pdfs/wtbu/OMAP34xx_ES3.1.x_PUBLIC_TRM_vZM.zip>
引用日期：2011-03-05。

OMAP 35xx TRM：
<URL:http://www.ti.com/litv/pdf/spruf98o> 引用日期：2011-03-05。

OMAP 3630 TRM：
<URL:http://focus.ti.com/pdfs/wtbu/OMAP36xx_ES1.x_PUBLIC_TRM_vQ.zip>
引用日期：2011-03-05。

DM 3730 TRM：
<URL:http://www.ti.com/litv/pdf/sprugn4h> 引用日期：2011-03-06。


参考资料
--------

.. [#] http://git.ideasonboard.org/?p=media-ctl.git;a=summary
