# SPDX-License-Identifier: GPL-2.0

kho-y :=								\
		kho_core.o					\
		kho_block.o

kho-$(CONFIG_KEXEC_HANDOVER_DEBUGFS) += kho_debugfs.o
kho-$(CONFIG_SYSFS)			+= kho_sysfs.o

obj-$(CONFIG_KEXEC_HANDOVER)		+= kho.o

luo-y :=								\
		luo_core.o						\
		luo_file.o						\
		luo_flb.o						\
		luo_session.o

luo-$(CONFIG_SYSFS)			+= luo_sysfs.o

obj-$(CONFIG_LIVEUPDATE)		+= luo.o
