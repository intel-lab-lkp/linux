# SPDX-License-Identifier: GPL-2.0
#
# Copyright (c) 2010-2011 Samsung Electronics Co., Ltd.
#		http://www.samsung.com/

obj-$(CONFIG_ARCH_EXYNOS)	+= exynos.o exynos-smc.o firmware.o

obj-$(CONFIG_EXYNOS_CPU_SUSPEND) += pm.o sleep.o
obj-$(CONFIG_PM_SLEEP)		+= suspend.o

# exynos_wfi_finisher() in pm.c runs with the data cache and coherency
# disabled, so it must not be instrumented, as that might access memory
# (including by using exclusive load/stores).
KCOV_INSTRUMENT_pm.o		:= n
GCOV_PROFILE_pm.o		:= n
KASAN_SANITIZE_pm.o		:= n
KCSAN_SANITIZE_pm.o		:= n
UBSAN_SANITIZE_pm.o		:= n
CFLAGS_REMOVE_pm.o		= $(CC_FLAGS_FTRACE)

obj-$(CONFIG_SMP)		+= platsmp.o headsmp.o

# exynos_cpu_die() runs with the data cache and coherency disabled, so it
# must not be instrumented, as that might access memory (including by using
# exclusive load/stores).
KCOV_INSTRUMENT_platsmp.o	:= n
GCOV_PROFILE_platsmp.o		:= n
KASAN_SANITIZE_platsmp.o	:= n
KCSAN_SANITIZE_platsmp.o	:= n
UBSAN_SANITIZE_platsmp.o	:= n
CFLAGS_REMOVE_platsmp.o		= $(CC_FLAGS_FTRACE)

obj-$(CONFIG_EXYNOS_MCPM)	+= mcpm-exynos.o
CFLAGS_mcpm-exynos.o		+= -march=armv7-a

# exynos_cpu_cache_disable() and exynos_cluster_cache_disable() run with the
# data cache and coherency disabled, so they must not be instrumented, as that
# might access memory (including by using exclusive load/stores).
KCOV_INSTRUMENT_mcpm-exynos.o	:= n
GCOV_PROFILE_mcpm-exynos.o	:= n
KASAN_SANITIZE_mcpm-exynos.o	:= n
KCSAN_SANITIZE_mcpm-exynos.o	:= n
UBSAN_SANITIZE_mcpm-exynos.o	:= n
CFLAGS_REMOVE_mcpm-exynos.o	= $(CC_FLAGS_FTRACE)
