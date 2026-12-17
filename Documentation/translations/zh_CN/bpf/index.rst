.. SPDX-License-Identifier: GPL-2.0
.. include:: ../disclaimer-zh_CN.rst

:Original: Documentation/bpf/index.rst

========
BPF 文档
========

本目录收录了 BPF（伯克利包过滤器）的相关文档，
重点介绍扩展 BPF（eBPF）。

内核侧的 BPF 文档仍在完善中。Cilium 项目也维护着一份
`BPF 和 XDP 参考指南`_ ，其中深入介绍了 BPF 的架构。

.. toctree::
   :maxdepth: 1

   programs

TODOList:

* verifier
* libbpf/index
* standardization/index
* btf
* faq
* syscall_api
* helpers
* kfuncs
* cpumasks
* fs_kfuncs
* maps
* bpf_prog_run
* classic_vs_extended.rst
* bpf_iterators
* bpf_licensing
* signing
* test_debug
* clang-notes
* linux-notes
* other
* redirect

.. _BPF 和 XDP 参考指南:
   https://docs.cilium.io/en/latest/bpf/
