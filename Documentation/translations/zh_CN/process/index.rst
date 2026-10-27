.. raw:: latex

	\renewcommand\thesection*
	\renewcommand\thesubsection*

.. include:: ../disclaimer-zh_CN.rst

:翻译:

 Alex Shi <alex.shi@linux.alibaba.com>

.. _process_index_zh:

========================
与Linux 内核社区一起工作
========================

你想成为 Linux 内核开发者吗？欢迎！除了要学习大量内核技术知识，了解社区的工作方式
也很重要。阅读这些文档可以帮助你更顺利地将改动合入内核。

内核开发流程简介
----------------

请先阅读这些文档：理解其中的内容有助于你加入内核社区。

.. toctree::
   :maxdepth: 1

   howto
   development-process
   submitting-patches
   submit-checklist

内核开发者的工具和技术指南
--------------------------

内核开发者应当熟悉以下资料。

.. toctree::
   :maxdepth: 1

   programming-language
   coding-style
   maintainer-pgp-guide
   email-clients
   applying-patches
   volatile-considered-harmful

Todolist:

* changes
* backporting
* adding-syscalls
* botching-up-ioctls

政策指南与开发者声明
--------------------

这些是内核社区及其他相关领域努力遵守的规则。

.. toctree::
   :maxdepth: 1

   license-rules
   code-of-conduct
   code-of-conduct-interpretation
   kernel-enforcement-statement
   kernel-driver-statement
   stable-api-nonsense
   stable-kernel-rules
   management-style
   researcher-guidelines

Todolist:

* contribution-maturity-model
* generated-content
* coding-assistants
* conclave

处理缺陷
--------

缺陷不可避免，妥善处理很重要。以下文档提供一般的调试建议，并介绍
如何处理两类特殊缺陷——回归问题和安全问题。

.. toctree::
   :maxdepth: 1

   debugging/index
   security-bugs
   cve
   embargoed-hardware-issues

Todolist:

* handling-regressions
* threat-model

维护者信息
----------

这些文档介绍如何找到能够接受你提交的补丁的人。

Todolist:

* maintainer-handbooks
* maintainers

其他资料
--------

以下社区指南也与大多数开发者有关。

Todolist:

* kernel-docs
* deprecated

.. only::  subproject and html

   目录
   ====

   * :ref:`genindex`
