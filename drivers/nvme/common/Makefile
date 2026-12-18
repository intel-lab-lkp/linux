# SPDX-License-Identifier: GPL-2.0

ccflags-y			+= -I$(src)

obj-$(CONFIG_NVME_AUTH)		+= nvme-auth.o
obj-$(CONFIG_NVME_KEYTYPE_PSK)	+= nvme-keytype-psk.o
obj-$(CONFIG_NVME_KEYTYPE_DHCHAP) += nvme-keytype-dhchap.o
obj-$(CONFIG_NVME_KEYRING)	+= nvme-keyring.o

nvme-auth-y			+= auth.o
nvme-keytype-psk-y		+= keytype-psk.o
nvme-keytype-dhchap-y		+= keytype-dhchap.o
nvme-keyring-y			+= keyring.o

obj-$(CONFIG_NVME_AUTH_KUNIT_TEST) += tests/auth_kunit.o
