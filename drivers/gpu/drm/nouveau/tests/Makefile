# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I $(src)/../include
ccflags-y += -I $(src)/../include/nvkm
ccflags-y += -I $(src)/../nvkm
ccflags-y += -I $(src)/..

nouveau-kunit-tests-y := \
	nv50_head_test.o \
	nvkm_pll_test.o

obj-$(CONFIG_DRM_NOUVEAU_KUNIT_TEST) += nouveau-kunit-tests.o
