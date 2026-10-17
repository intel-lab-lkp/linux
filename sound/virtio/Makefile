# SPDX-License-Identifier: GPL-2.0+

obj-$(CONFIG_SND_VIRTIO) += virtio_snd.o

CFLAGS_virtio_ctl_msg.o := -I$(src)

virtio_snd-y := \
	virtio_card.o \
	virtio_chmap.o \
	virtio_ctl_msg.o \
	virtio_jack.o \
	virtio_kctl.o \
	virtio_pcm.o \
	virtio_pcm_msg.o \
	virtio_pcm_ops.o

