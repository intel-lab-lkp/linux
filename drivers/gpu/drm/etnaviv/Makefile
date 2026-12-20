# SPDX-License-Identifier: GPL-2.0
etnaviv-y := \
	etnaviv_buffer.o \
	etnaviv_cmd_parser.o \
	etnaviv_cmdbuf.o \
	etnaviv_drv.o \
	etnaviv_dump.o \
	etnaviv_gem_prime.o \
	etnaviv_gem_submit.o \
	etnaviv_gem.o \
	etnaviv_gpu.o \
	etnaviv_hwdb.o \
	etnaviv_job_history.o \
	etnaviv_iommu_v2.o \
	etnaviv_iommu.o \
	etnaviv_mmu.o \
	etnaviv_perfmon.o \
	etnaviv_flop_reset.o \
	etnaviv_sched.o \
	etnaviv_trace_points.o

obj-$(CONFIG_DRM_ETNAVIV)	+= etnaviv.o

CFLAGS_etnaviv_trace_points.o := -I$(src)
