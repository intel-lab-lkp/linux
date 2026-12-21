# SPDX-License-Identifier: GPL-2.0

ccflags-y			+= -I$(src)

obj-$(CONFIG_NVME_AUTH)		+= nvme-auth.o
obj-$(CONFIG_NVME_PSK_KEY)	+= nvme-psk-key.o
obj-$(CONFIG_NVME_KEYRING)	+= nvme-keyring.o

nvme-auth-y			+= auth.o
nvme-psk-key-y			+= psk_key.o
nvme-keyring-y			+= keyring.o

obj-$(CONFIG_NVME_AUTH_KUNIT_TEST) += tests/auth_kunit.o
