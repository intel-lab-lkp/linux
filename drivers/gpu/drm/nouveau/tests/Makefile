# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I $(src)/../include
ccflags-y += -I $(src)/../include/nvkm
ccflags-y += -I $(src)/../nvkm
ccflags-y += -I $(src)/..

nouveau_nv50_head_kunit-y := nv50_head_test.o
nouveau_nvkm_pll_kunit-y := nvkm_pll_test.o

obj-$(CONFIG_DRM_NOUVEAU_KUNIT_TEST) += nouveau_nv50_head_kunit.o
obj-$(CONFIG_DRM_NOUVEAU_KUNIT_TEST) += nouveau_nvkm_pll_kunit.o
