.. include:: ../disclaimer-zh_CN.rst

:Translator: 赵军奎 Bernard Zhao <bernard@vivo.com>

============
内核开发工具
============

本文档收集了用于内核开发的工具文档。目前这些文档只是汇集在一起，尚未充分整理成一份连贯的指南；欢迎提交补丁！

测试工具的简要概述见 ``Documentation/dev-tools/testing-overview.rst``。

调试专用工具见 ``Documentation/process/debugging/index.rst``。

.. toctree::
   :caption: 目录
   :maxdepth: 2

   testing-overview
   sparse
   kcov
   gcov
   kasan
   kmsan
   ubsan
   kmemleak
   kcsan

Todolist:

* checkpatch
* clang-format
* coccinelle
* context-analysis
* lkmm/index
* kfence
* kselftest
* kunit/index
* ktap
* checkuapi
* gpio-sloppy-logic-analyzer
* autofdo
* propeller
* container
