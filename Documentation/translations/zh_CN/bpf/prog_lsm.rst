.. SPDX-License-Identifier: GPL-2.0+
.. Copyright (C) 2020 Google LLC.

.. include:: ../disclaimer-zh_CN.rst

:Original: Documentation/bpf/prog_lsm.rst

============
LSM BPF 程序
============

特权用户可以用这类 eBPF 程序在运行时对 Linux 安全模块
（LSM）的钩子进行插桩，以实施系统级强制访问控制（MAC）
和审计策略。

结构
----

本例中的 eBPF 程序可以挂载到 LSM 钩子
``file_mprotect`` 上。该钩子的原型如下：

.. c:namespace-push:: zh_CN

.. c:function:: int file_mprotect(struct vm_area_struct *vma, unsigned long reqprot, unsigned long prot);

.. c:namespace-pop::

其他可插桩的 LSM 钩子见 ``security/security.c`` 。

借助 :doc:`BTF </bpf/btf>` ，挂载后的 eBPF 程序
无需包含内核头文件即可访问自身的上下文信息。只需在程序中
声明相应的结构体，并列出需要访问的字段。

.. code-block:: c

	struct mm_struct {
		unsigned long start_brk, brk, start_stack;
	} __attribute__((preserve_access_index));

	struct vm_area_struct {
		unsigned long start_brk, brk, start_stack;
		unsigned long vm_start, vm_end;
		struct mm_struct *vm_mm;
	} __attribute__((preserve_access_index));

.. note:: 字段的声明顺序无关紧要。

如果在构建时能获取 BTF 信息，还可以用以下命令生成
``vmlinux.h`` ，进一步简化上述步骤：

.. code-block:: console

	# bpftool btf dump file <path-to-btf-vmlinux> format c > vmlinux.h

.. note:: 如果构建环境与 BPF 程序的部署环境相同，
          可将 ``path-to-btf-vmlinux`` 替换为
          ``/sys/kernel/btf/vmlinux`` 。

在 BPF 程序中包含 ``vmlinux.h`` 后，
就无需自行定义这些类型。

使用 `tools/lib/bpf/bpf_tracing.h`_
中定义的 ``BPF_PROG`` 宏声明 eBPF 程序。在本例中：

* ``"lsm/file_mprotect"`` 指定程序必须挂载到
  哪个 LSM 钩子。
* ``mprotect_audit`` 是 eBPF 程序的名称。

.. code-block:: c

	SEC("lsm/file_mprotect")
	int BPF_PROG(mprotect_audit, struct vm_area_struct *vma,
		     unsigned long reqprot, unsigned long prot, int ret)
	{
		/* ret is the return value from the previous BPF program
		 * or 0 if it's the first hook.
		 */
		if (ret != 0)
			return ret;

		int is_heap;

		is_heap = (vma->vm_start >= vma->vm_mm->start_brk &&
			   vma->vm_end <= vma->vm_mm->brk);

		/* Return an -EPERM or write information to the perf events buffer
		 * for auditing
		 */
		if (is_heap)
			return -EPERM;
	}

``__attribute__((preserve_access_index))``
是 Clang 的一项特性，允许 BPF 验证器在运行时根据
:doc:`BTF </bpf/btf>` 信息更新字段的访问偏移量。
BPF 验证器还会利用类型信息，检查 eBPF 程序对各种
类型的访问是否合法。

加载
----

通过 :manpage:`bpf(2)` 系统调用的
``BPF_PROG_LOAD`` 操作加载 eBPF 程序：

.. code-block:: c

	struct bpf_object *obj;

	obj = bpf_object__open("./my_prog.o");
	bpf_object__load(obj);

使用 ``bpftool`` 生成的骨架头文件可以简化加载过程：

.. code-block:: console

	# bpftool gen skeleton my_prog.o > my_prog.skel.h

包含 ``my_prog.skel.h`` 后，调用自动生成的辅助函数
``my_prog__open_and_load`` 即可加载程序。

挂载到 LSM 钩子
---------------

可以通过 :manpage:`bpf(2)` 系统调用的
``BPF_RAW_TRACEPOINT_OPEN`` 操作将 eBPF 程序
挂载到 LSM 钩子上。更简单的做法是使用 libbpf
提供的辅助函数
``bpf_program__attach_lsm`` 。

调用 ``bpf_link__destroy`` *销毁*
``bpf_program__attach_lsm`` 返回的
``link`` ，即可解除程序与 LSM 钩子之间的挂载关系。

也可以使用 ``my_prog.skel.h`` 中自动生成的辅助函数：
用 ``my_prog__attach`` 挂载程序，
用 ``my_prog__destroy`` 清理资源。

示例
----

eBPF 示例程序见
`tools/testing/selftests/bpf/progs/lsm.c`_ ，
对应的用户空间代码见
`tools/testing/selftests/bpf/prog_tests/test_lsm.c`_ 。

.. Links
.. _tools/lib/bpf/bpf_tracing.h:
   https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/tools/lib/bpf/bpf_tracing.h
.. _tools/testing/selftests/bpf/progs/lsm.c:
   https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/tools/testing/selftests/bpf/progs/lsm.c
.. _tools/testing/selftests/bpf/prog_tests/test_lsm.c:
   https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/tools/testing/selftests/bpf/prog_tests/test_lsm.c
