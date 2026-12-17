# SPDX-License-Identifier: GPL-2.0
CFLAGS += $(KHDR_INCLUDES) -Wall

TEST_GEN_PROGS := nfsd_netlink_listener
TEST_GEN_PROGS += nfsd_netlink_filehandle
TEST_GEN_PROGS += nfsd_lockd_netlink
TEST_GEN_PROGS += nfsd_netns_isolation
TEST_GEN_PROGS += nfsd_netns_stress

TEST_PROGS := nfsd_deleg_times.sh
TEST_INCLUDES := ../kselftest/ktap_helpers.sh

include ../lib.mk
