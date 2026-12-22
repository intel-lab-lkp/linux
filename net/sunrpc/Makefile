# SPDX-License-Identifier: GPL-2.0
#
# Makefile for Linux kernel SUN RPC
#


obj-$(CONFIG_SUNRPC) += sunrpc.o
obj-$(CONFIG_SUNRPC_GSS) += auth_gss/
obj-$(CONFIG_SUNRPC_XPRT_RDMA) += xprtrdma/

sunrpc-y := clnt.o xprt.o socklib.o xprtsock.o sched.o \
	    auth.o auth_null.o auth_tls.o auth_unix.o \
	    svc.o svcsock.o svcauth.o svcauth_unix.o \
	    addr.o rpcb_clnt.o timer.o xdr.o \
	    sunrpc_syms.o cache.o rpc_pipe.o sysfs.o \
	    svc_xprt.o \
	    xprtmultipath.o netlink.o
sunrpc-$(CONFIG_SUNRPC_DEBUG) += debugfs.o
sunrpc-$(CONFIG_SUNRPC_BACKCHANNEL) += backchannel_rqst.o
sunrpc-$(CONFIG_PROC_FS) += stats.o
sunrpc-$(CONFIG_SYSCTL) += sysctl.o

obj-$(CONFIG_SUNRPC_KUNIT_TEST) += sunrpc_kunit.o
sunrpc_kunit-y := tests/xdr_kunit.o
obj-$(CONFIG_SUNRPC_GSS_KUNIT_TEST) += svcauth_gss_kunit.o
svcauth_gss_kunit-y := tests/svcauth_gss_kunit.o
obj-$(CONFIG_SUNRPC_GSS_KRB5_KUNIT_TEST) += gss_krb5_kunit.o
gss_krb5_kunit-y := tests/gss_krb5_kunit.o
