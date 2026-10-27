.. SPDX-License-Identifier: GPL-2.0

.. include:: ../../disclaimer-zh_CN.rst


========================
Linux 内核开发者调试指南
========================

通用指南
--------

.. toctree::
   :maxdepth: 1

   gdb-kernel-debugging

待译文档：

* driver_development_debugging_guide
* kgdb
* userspace_debugging_guide

针对特定子系统的指南
--------------------

待译文档：

* media_specific_debugging_guide

一般调试建议
============

根据遇到的问题，可以使用不同的工具追踪问题，甚至判断问题是否确实存在。

首先要弄清楚需要调试哪一类问题。不同的问题可能需要不同的方法和工具。

是否只能有限地访问系统？
------------------------

如果只能有限地访问机器，或者无法停止正在运行的程序，调试能力就取决于发行版内核
内置的调试支持。有关这种情况下可用工具的简要介绍，请参阅
``Documentation/process/debugging/userspace_debugging_guide.rst``。多数情况下，
可以查看 ``/boot`` 目录中的内核配置文件，确认内核提供了哪些调试支持。

是否拥有系统的 root 权限？
--------------------------

如果能够轻松地更换模块或安装新内核，可用的调试手段就多得多。详情请参阅
``Documentation/process/debugging/driver_development_debugging_guide.rst``。

时间因素是否相关？
------------------

需要判断问题是稳定复现的（即相同输入总会得到相同的错误结果），还是偶发的。
如果问题偶发，就可能受到时间因素影响。如果插入延迟会改变问题的表现，那么时间
因素很可能起了作用。

当时间因素会影响结果时，使用简单的 ``printk()`` 调试可能不起作用。可以改用
``trace_printk()``，将消息写入跟踪文件，而不是内核日志。

**Copyright** ©2024 : Collabora
