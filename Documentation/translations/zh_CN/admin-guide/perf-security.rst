.. SPDX-License-Identifier: GPL-2.0
.. include:: ../disclaimer-zh_CN.rst

:Original: Documentation/admin-guide/perf-security.rst

.. _cn_perf_security:

Perf 事件与工具安全性
=====================

概述
----

使用 Linux 性能计数器（perf_events） [1]_ 、
[2]_ 、 [3]_ ，可能导致被监控进程所访问的敏感数据泄露，该操作风险较高。
无论是直接使用 perf_events 系统调用 API [2]_ ，
还是通过 Perf 用户态工具（Perf） [3]_ 、
[4]_ 生成的数据文件都可能导致此类数据泄露。具体取决于
perf_events 性能监控单元（PMU） [2]_ 和 Perf
为性能分析采集并提供的数据类型。采集到的系统和性能数据可分为以下几个类：

1. 系统软硬件的配置信息，例如：CPU 型号及其缓存配置、
   可用内存及拓扑结构、内核和 Perf 版本，性能监控设置（实验时间、
   事件配置、Perf 命令行参数）等。

2. 用户态模块和内核模块的路径、加载地址及大小，进程名、线程名及其
   PID 和 TID，以及捕获到的硬件和软件事件的时间戳。

3. 内核软件计数器（例如上下文切换、缺页异常、CPU 迁移）、
   架构硬件性能计数器（PMC） [8]_ 和机器专用寄存器（MSR）
   [9]_ 的内容。它们用于提供系统中各个被监控组件的执行指标（例如
   内存控制器（IMC）、互连总线（QPI/UPI）或外设（PCIe）的
   uncore 计数器），这些指标与任何特定的执行上下文状态
   都没有直接的对应关系。

4. 架构执行上下文寄存器（例如 x86_64 上的 RIP、
   RSP、RBP）的内容、进程的用户空间和内核空间内存地址及数据，
   以及捕获此类数据的各类架构 MSR 的内容。

第四类数据可能包含进程的敏感数据。如果 PMU
在某些监控模式下捕获了执行上下文寄存器的值或进程内存中的数据，
就必须妥善控制监控模式对这些寄存器的访问。因此，perf_events
的性能监控和可观测性操作需要安全访问控制管理 [5]_ 的约束。

perf_events 访问控制
--------------------

为了进行安全检查，Linux 将进程分为两类 [6]_ ：
特权进程（有效用户 ID 为 0， 即超级用户或 root），和
非特权进程（有效 UID 非零）。特权进程会绕过所有内
核安全权限检查因此，特权进程可以使用 perf_events
的全部性能监控功能，不受访问权限、监控范围和资源限制。

非特权进程则需要基于进程凭证 [5]_ （通常包括：有效 UID、
有效 GID 和附加组列表）接受完整的安全权限检查。

Linux 将传统上与属于超级用户关联的特权划分为若干独立单元，
称为能力（capabilities） [6]_ ，
可以为非特权用户的进程和文件设置这些能力，并在线程级别独立启用或禁用各项能力。

启用了 CAP_PERFMON 能力的非特权进程在执行 perf_events
性能监控和可观测性操作时，会被视作特权进程，从而跳过内核对 *监控范围*
的权限检查。CAP_PERFMON 为内核中的性能监控和可观测性
操作实现了最小权限原则 [13]_ （POSIX 1003.1e:
2.2.2.39），并为系统的性能监控与可观测性提供了一种安全的方法。

为向后兼容，具有 CAP_SYS_ADMIN 的进程也可以执行
perf_events 监控和观测操作；但在注重安全的场景下，
相比于 CAP_PERFMON，不推荐使用 CAP_SYS_ADMIN。 如果某个进程使用
perf_events 系统调用 API 时，进程在系统审计记录 [14]_
中同时出现了拒绝 CAP_PERFMON 和 CAP_SYS_ADMIN的记录，
建议仅向该进程授予 CAP_PERFMON 能力，
这样可以安全的避免产生两条访问拒绝记录。

在 Linux v5.9 之前，使用 perf_events 系统调用的
非特权进程还必须经过 PTRACE_MODE_READ_REALCREDS
ptrace 访问模式检查 [7]_ ，该检查的结果决定了是否允许监控。因此，
具有 CAP_SYS_PTRACE 能力的非特权进程可以通过此项检查。
从 Linux v5.9 开始，不再需要 CAP_SYS_PTRACE
能力，只需为进程授予 CAP_PERFMON 即可执行性能监控和可观测性操作。

授予非特权进程其他能力，还可以让它采集更多数据，
供后续对被监控进程或系统进行性能分析。例如，CAP_SYSLOG
能力允许从 /proc/kallsyms 文件中读取内核空间内存地址。

Perf 特权用户组
---------------

借助能力机制、不感知能力的特权可执行文件（privileged
capability-dumb files） [6]_ 、文件系统
ACL [10]_ 以及 sudo [15]_ 工具，可以创建专门的
Perf 特权用户组，允许组内成员不受限制地执行性能监控和可观测性操作。
创建流程如下。

1. 创建名为 perf_users 的 Perf 特权用户组，
   将 Perf 可执行文件的所属组改为 perf_users，
   并限制其他用户访问该文件：

::

   # groupadd perf_users
   # ls -alhF
   -rwxr-xr-x  2 root root  11M Oct 19 15:12 perf
   # chgrp perf_users perf
   # ls -alhF
   -rwxr-xr-x  2 root perf_users  11M Oct 19 15:12 perf
   # chmod o-rwx perf
   # ls -alhF
   -rwxr-x---  2 root perf_users  11M Oct 19 15:12 perf

2. 为 Perf 可执行文件分配所需的能力，使 perf_users
   组成员具备监控和可观测性权限 [6]_ ：

::

   # setcap "cap_perfmon,cap_sys_ptrace,cap_syslog=ep" perf
   # setcap -v "cap_perfmon,cap_sys_ptrace,cap_syslog=ep" perf
   perf: OK
   # getcap perf
   perf = cap_sys_ptrace,cap_syslog,cap_perfmon+ep

如果已安装的 libcap [16]_ 尚未支持 "cap_perfmon"，
改用 "38"代替，即：

::

   # setcap "38,cap_ipc_lock,cap_sys_ptrace,cap_syslog=ep" perf

注意，使用 ``perf top`` 等工具时，可能还需要添加
``cap_ipc_lock`` 能力，或使用 ``perf top -m N``
来减少 perf 环形缓冲区（ring buffer）占用的内存，
详见下文的内存分配章节。

使用不支持 CAP_PERFMON 的 libcap 会导致
cap_get_flag(caps, 38, CAP_EFFECTIVE,
&val) 失败，进而使默认事件回退为 'cycles:u'。
可以显式指定 'cycles' 事件来解决此问题，即：

::

  # perf top -e cycles

以便在仅具备 CAP_PERFMON 的 perf
二进制文件下同时获取内核态和用户态采样。

这样，perf_users 组的成员就可以使用配置好的 Perf
工具可执行文件开展性能监控和可观测性工作，该工具在执行时能够通过
perf_events 子系统的范围检查。

如果无法为 Perf 可执行文件添加所需能力（如文件系统挂载了
nosuid 选项，或文件系统不支持扩展属性），
则可以创建一个具备能力特权的环境（通常是一个 shell）。
该 shell 会向其子进程传递 CAP_PERFMON 及其他所需能力，
这样性能监控和可观测性操作在该环境中即可使用。可通过 sudo
工具仅向 perf_users 组成员开放对该环境的访问。按以下步骤创建该环境：

1. 创建一个 shell 脚本，使用 capsh 工具 [16]_
   将 CAP_PERFMON 及其他所需能力添加到 shell
   进程的环境能力集（ambient capability set）中，在启用
   SECBIT_NO_SETUID_FIXUP、SECBIT_NOROOT
   和 SECBIT_NO_CAP_AMBIENT_RAISE
   位后锁定进程安全位，然后将进程身份切换为通过 sudo
   调用该脚本的用户（该用户本质上应为 perf_users 组成员）：

::

   # ls -alh /usr/local/bin/perf.shell
   -rwxr-xr-x. 1 root root 83 Oct 13 23:57 /usr/local/bin/perf.shell
   # cat /usr/local/bin/perf.shell
   exec /usr/sbin/capsh --iab=^cap_perfmon --secbits=239 --user=$SUDO_USER -- -l

2. 在 /etc/sudoers 文件中为 perf_users
   组扩展一条 sudo 策略规则：

::

   # grep perf_users /etc/sudoers
   %perf_users    ALL=/usr/local/bin/perf.shell

3. 检查 perf_users 组成员是否能够访问该特权
   shell，并确认子进程的允许集（permitted）、
   有效集（effective）和环境集（ambient）中均已启用
   CAP_PERFMON 及其他所需能力：

::

  $ id
  uid=1003(capsh_test) gid=1004(capsh_test) groups=1004(capsh_test),1000(perf_users) context=unconfined_u:unconfined_r:unconfined_t:s0-s0:c0.c1023
  $ sudo perf.shell
  [sudo] password for capsh_test:
  $ grep Cap /proc/self/status
  CapInh:        0000004000000000
  CapPrm:        0000004000000000
  CapEff:        0000004000000000
  CapBnd:        000000ffffffffff
  CapAmb:        0000004000000000
  $ capsh --decode=0000004000000000
  0x0000004000000000=cap_perfmon

完成后，perf_users 组的成员即可访问该特权环境，并在其中使用受
CAP_PERFMON Linux 能力管控的性能监控相关 API 工具。

上述特定的访问控制管理仅对超级用户或拥有 CAP_SETPCAP、
CAP_SETFCAP [6]_ 能力的 root 进程有效。

非特权用户
----------

perf_events 对非特权进程的 *范围* 和 *访问*
控制由 perf_event_paranoid [2]_ 设置决定：

-1:
     对使用 perf_events 进行性能监控不施加任何 *范围*
     和 *访问* 限制。在分配用于存储性能数据的内存缓冲区时，
     将忽略每用户每 CPU 的 perf_event_mlock_kb
     [2]_ 锁定内存限制。这是安全性最低的模式，
     因为允许监控的 *范围* 最大，且不对性能监控分配的
     *资源* 施加任何 perf_events 专属限制。

>=0:
     *范围* 涵盖单进程和系统级性能监控，但不包括原始
     tracepoints 和 ftrace 函数 tracepoints
     监控。无论在用户空间还是内核空间执行时发生的 CPU 和系统事件，
     均可被监控并捕获以供后续分析。受每用户每 CPU 的
     perf_event_mlock_kb 锁定限制约束，但对拥有
     CAP_IPC_LOCK [6]_ 能力的非特权进程忽略此限制。

>=1:
     *范围* 仅涵盖单进程性能监控，不包括系统级性能监控。
     无论在用户空间还是内核空间执行时发生的 CPU 和系统事件，
     均可被监控并捕获以供后续分析。受每用户每 CPU 的
     perf_event_mlock_kb 锁定限制约束，
     但对拥有 CAP_IPC_LOCK 能力的非特权进程忽略此限制。

>=2:
     *范围* 仅涵盖单进程性能监控。仅可监控并捕获在用户空间执行时发生的
     CPU 和系统事件以供后续分析。受每用户每 CPU 的
     perf_event_mlock_kb 锁定限制约束，
     但对拥有 CAP_IPC_LOCK 能力的非特权进程忽略此限制。

资源控制
--------

打开文件描述符
++++++++++++++

perf_events 系统调用 API [2]_ 会为每一个已配置的
PMU 事件分配文件描述符。打开文件描述符是一种按进程计量的资源，
受 RLIMIT_NOFILE [11]_ 限制（ulimit -n）约束，
该限制通常继承自登录 shell 进程。在大型服务器系统上为大量事件配置
Perf 采集时，很容易触及此上限，从而导致无法完成所需的监控配置。
可以通过修改 limits.conf [12]_ 文件按用户提高
RLIMIT_NOFILE 限制。通常情况下，一次 Perf
采样会话（perf record）所需的打开 perf_event
文件描述符数量不少于“被监控事件数 × 被监控 CPU 数”。

内存分配
++++++++

用户进程可用于捕获性能监控数据的内存量由 perf_event_mlock_kb
[2]_ 设置控制。perf_event 专属资源设置
定义了用户进程在执行性能监控时允许映射的每 CPU 内存总量上限。
该设置本质上扩展了 RLIMIT_MEMLOCK [11]_ 限制，
但仅适用于专门为捕获被监控性能事件及相关数据而映射的内存区域。

假设一台机器有 8 个核心，且 perf_event_mlock_kb
限制设为 516 KiB，那么用户进程在 RLIMIT_MEMLOCK
限制（ulimit -l）之外，还可获得 516 KiB * 8 =
4128 KiB 的内存用于 perf_event mmap 缓冲区。
需要注意的是，如果希望同时启动两个或更多性能监控进程，
就必须手动将这 4128 KiB 可用内存分配给各个监控进程（例如使用
perf record 模式的 --mmap-pages 选项）。
否则，最先启动的性能监控进程会分配全部可用的 4128 KiB，
其他进程将因内存不足而无法继续执行。

拥有 CAP_IPC_LOCK 能力的进程，RLIMIT_MEMLOCK
和 perf_event_mlock_kb 资源约束会被忽略。因此，
只需为 Perf 可执行文件授予 CAP_IPC_LOCK 能力，就能让
perf_events/Perf 特权用户在性能监控时使用超出上述限制的内存。

参考资料
--------

.. [1] `<https://lwn.net/Articles/337493/>`_
.. [2] `<http://man7.org/linux/man-pages/man2/perf_event_open.2.html>`_
.. [3] `<http://web.eece.maine.edu/~vweaver/projects/perf_events/>`_
.. [4] `<https://perf.wiki.kernel.org/index.php/Main_Page>`_
.. [5] `<https://www.kernel.org/doc/html/latest/security/credentials.html>`_
.. [6] `<http://man7.org/linux/man-pages/man7/capabilities.7.html>`_
.. [7] `<http://man7.org/linux/man-pages/man2/ptrace.2.html>`_
.. [8] `<https://en.wikipedia.org/wiki/Hardware_performance_counter>`_
.. [9] `<https://en.wikipedia.org/wiki/Model-specific_register>`_
.. [10] `<http://man7.org/linux/man-pages/man5/acl.5.html>`_
.. [11] `<http://man7.org/linux/man-pages/man2/getrlimit.2.html>`_
.. [12] `<http://man7.org/linux/man-pages/man5/limits.conf.5.html>`_
.. [13] `<https://sites.google.com/site/fullycapable>`_
.. [14] `<http://man7.org/linux/man-pages/man8/auditd.8.html>`_
.. [15] `<https://man7.org/linux/man-pages/man8/sudo.8.html>`_
.. [16] `<https://git.kernel.org/pub/scm/libs/libcap/libcap.git/>`_
