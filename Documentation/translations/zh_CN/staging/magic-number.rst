.. include:: ../disclaimer-zh_CN.rst

:翻译:

 贾威威 Jia Wei Wei <harryxiyou@gmail.com>

:校译:

 司延腾 Yanteng Si <siyanteng@loongson.cn>

.. _magicnumbers_zh:

Linux 魔术数
============

本文档登记当前使用的魔术数。给结构体添加魔术数时，也应将其登记在这里，
因为不同结构体使用的魔术数最好互不相同。

用魔术数保护内核数据结构是一个 **非常好的主意**。这样可以在运行时检查：
（a）结构体是否被意外覆盖，或（b）是否向函数传入了错误的结构体。后一种情况
尤其常见于通过 ``void *`` 指针传递结构体指针时。例如，tty 代码经常这样
在驱动专用结构体和线路规程专用结构体之间传递指针。

使用魔术值的方法是在结构体的开头声明它们，如下::

        struct tty_ldisc {
	        int	magic;
        	...
        };

今后扩展内核时，请遵循这一做法！它能节省大量调试时间，尤其是在数组越界并
覆盖后续结构体等难以排查的情况下。使用魔术数可以快速、安全地发现这些问题。

变更日志::

					Theodore Ts'o
					31 Mar 94

  此魔术数表已更新至 Linux 2.1.55。

					Michael Chastain
					<mailto:mec@shout.net>
					22 Sep 1997

  此表现在应已更新至 Linux 2.1.112。由于目前处于功能冻结期，在 2.2.x
  发布前不太可能再发生变化。条目按数值字段排序。

					Krzysztof G.Baranowski
					<mailto: kgb@knm.org.pl>
					29 Jul 1998

  将魔术数表更新至 Linux 2.5.45。虽然刚进入功能冻结期，2.6.x 发布前
  仍可能有新的魔术数进入内核。

					Petr Baudis
					<pasky@ucw.cz>
					03 Nov 2002

  更新魔术表到Linux 2.5.74。

					Fabian Frederick
					<ffrederick@users.sourceforge.net>
					09 Jul 2003

===================== ================ ======================== ==========================================
魔术数名              数字             结构                     文件
===================== ================ ======================== ==========================================
PG_MAGIC              'P'              pg_{read,write}_hdr      ``include/uapi/linux/pg.h``
APM_BIOS_MAGIC        0x4101           apm_user                 ``arch/x86/kernel/apm_32.c``
FASYNC_MAGIC          0x4601           fasync_struct            ``include/linux/fs.h``
SLIP_MAGIC            0x5302           slip                     ``drivers/net/slip/slip.h``
KV_MAGIC              0x5f4b565f       kernel_vars_s            ``arch/mips/include/asm/sn/klkernvars.h``
CODA_MAGIC            0xC0DAC0DA       coda_file_info           ``fs/coda/coda_fs_i.h``
CCB_MAGIC             0xf2691ad2       ccb                      ``drivers/scsi/ncr53c8xx.c``
QUEUE_MAGIC_FREE      0xf7e1c9a3       queue_entry              ``drivers/scsi/arm/queue.c``
QUEUE_MAGIC_USED      0xf7e1cc33       queue_entry              ``drivers/scsi/arm/queue.c``
NMI_MAGIC             0x48414d4d455201 nmi_s                    ``arch/mips/include/asm/sn/nmi.h``
===================== ================ ======================== ==========================================
