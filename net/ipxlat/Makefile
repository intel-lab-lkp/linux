# SPDX-License-Identifier: GPL-2.0
#
# IPXLAT - Stateless IP/ICMP Translation (SIIT) engine and LWT attachment

obj-$(CONFIG_NET_IPXLAT) += ipxlat.o
obj-$(CONFIG_NET_IPXLAT_LWT) += ipxlat_lwt.o

ipxlat-objs += config.o
ipxlat-objs += core.o
ipxlat-objs += address.o
ipxlat-objs += packet4.o
ipxlat-objs += packet6.o
ipxlat-objs += transport.o
ipxlat-objs += translate_46.o
ipxlat-objs += translate_64.o
ipxlat-objs += icmp_46.o
ipxlat-objs += icmp_64.o

ipxlat_lwt-objs += lwt.o
