// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>
#include <linux/in.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/user_namespace.h>
#include <net/inet_connection_sock.h>
#include <net/inet_hashtables.h>
#include <net/net_namespace.h>

struct inet_csk_fastreuse_param {
	const char *name;
	bool reuseaddr;
	bool reuseport;
	u16 port;
	int fastreuse;
	int fastreuseport;
};

struct inet_csk_fastreuse_cache {
	int tb_fastreuse;
	int tb_fastreuseport;
	int tb2_fastreuse;
	int tb2_fastreuseport;
};

static const struct inet_csk_fastreuse_param inet_csk_fastreuse_params[] = {
	{
		.name = "reuseaddr_only",
		.reuseaddr = true,
		.reuseport = false,
		.port = 40000,
		.fastreuse = 1,
		.fastreuseport = 0,
	},
	{
		.name = "reuseport_only",
		.reuseaddr = false,
		.reuseport = true,
		.port = 40000,
		.fastreuse = 0,
		.fastreuseport = FASTREUSEPORT_ANY,
	},
	{
		.name = "reuseaddr_and_reuseport",
		.reuseaddr = true,
		.reuseport = true,
		.port = 40000,
		.fastreuse = 1,
		.fastreuseport = FASTREUSEPORT_ANY,
	},
	{
		.name = "reuseaddr_only_port_zero",
		.reuseaddr = true,
		.reuseport = false,
		.port = 0,
		.fastreuse = 1,
		.fastreuseport = 0,
	},
	{
		.name = "reuseport_only_port_zero",
		.reuseaddr = false,
		.reuseport = true,
		.port = 0,
		.fastreuse = 0,
		.fastreuseport = FASTREUSEPORT_ANY,
	},
	{
		.name = "reuseaddr_and_reuseport_port_zero",
		.reuseaddr = true,
		.reuseport = true,
		.port = 0,
		.fastreuse = 1,
		.fastreuseport = FASTREUSEPORT_ANY,
	},
};

static void
inet_csk_fastreuse_get_desc(const struct inet_csk_fastreuse_param *param,
			    char *desc)
{
	strscpy(desc, param->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(inet_csk_fastreuse, inet_csk_fastreuse_params,
		  inet_csk_fastreuse_get_desc);

static void inet_csk_test_put_net(void *data)
{
	put_net(data);
}

static void inet_csk_test_release_socket(void *data)
{
	sock_release(data);
}

static struct net *inet_csk_test_create_net(struct kunit *test)
{
	struct net *net;
	int ret;

	net = copy_net_ns(CLONE_NEWNET, &init_user_ns, &init_net);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, net);

	ret = kunit_add_action_or_reset(test, inet_csk_test_put_net, net);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return net;
}

static struct socket *
inet_csk_test_create_socket(struct kunit *test, struct net *net)
{
	struct socket *sock;
	int ret;

	ret = sock_create_kern(net, AF_INET, SOCK_STREAM, IPPROTO_TCP, &sock);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Close all sockets before the namespace cleanup action runs. */
	ret = kunit_add_action_or_reset(test, inet_csk_test_release_socket,
					sock);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return sock;
}

static int inet_csk_test_bind(struct socket *sock, u32 address, u16 port)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(address),
		.sin_port = htons(port),
	};

	return kernel_bind(sock, (struct sockaddr_unsized *)&addr, sizeof(addr));
}

static struct inet_csk_fastreuse_cache
inet_csk_test_read_cache(struct kunit *test, struct sock *sk)
{
	struct inet_bind_hashbucket *head, *head2;
	struct inet_csk_fastreuse_cache cache;
	struct inet_bind2_bucket *tb2;
	struct inet_bind_bucket *tb;
	struct inet_hashinfo *hinfo;
	struct net *net = sock_net(sk);

	tb = inet_csk(sk)->icsk_bind_hash;
	tb2 = inet_csk(sk)->icsk_bind2_hash;
	KUNIT_ASSERT_NOT_NULL(test, tb);
	KUNIT_ASSERT_NOT_NULL(test, tb2);

	hinfo = tcp_get_hashinfo(sk);
	head = &hinfo->bhash[inet_bhashfn(net, inet_sk(sk)->inet_num,
					  hinfo->bhash_size)];
	head2 = inet_bhashfn_portaddr(hinfo, sk, net, inet_sk(sk)->inet_num);
	spin_lock_bh(&head->lock);
	spin_lock(&head2->lock);
	cache.tb_fastreuse = tb->fastreuse;
	cache.tb_fastreuseport = tb->fastreuseport;
	cache.tb2_fastreuse = tb2->fastreuse;
	cache.tb2_fastreuseport = tb2->fastreuseport;
	spin_unlock(&head2->lock);
	spin_unlock_bh(&head->lock);

	return cache;
}

static void inet_csk_fastreuse_first_bind(struct kunit *test)
{
	const struct inet_csk_fastreuse_param *param = test->param_value;
	struct inet_csk_fastreuse_cache cache;
	struct sockaddr_in bound = {};
	struct socket *sock;
	struct net *net;
	int ret;

	net = inet_csk_test_create_net(test);
	sock = inet_csk_test_create_socket(test, net);
	if (param->reuseaddr)
		sock_set_reuseaddr(sock->sk);
	if (param->reuseport)
		sock_set_reuseport(sock->sk);

	ret = inet_csk_test_bind(sock, INADDR_ANY, param->port);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = kernel_getsockname(sock, (struct sockaddr *)&bound);
	KUNIT_ASSERT_EQ(test, ret, (int)sizeof(bound));
	if (param->port)
		KUNIT_EXPECT_EQ(test, ntohs(bound.sin_port), param->port);
	else
		KUNIT_EXPECT_NE(test, ntohs(bound.sin_port), 0);

	cache = inet_csk_test_read_cache(test, sock->sk);
	KUNIT_EXPECT_EQ(test, cache.tb_fastreuse, param->fastreuse);
	KUNIT_EXPECT_EQ(test, cache.tb_fastreuseport, param->fastreuseport);
	KUNIT_EXPECT_EQ(test, cache.tb2_fastreuse, param->fastreuse);
	KUNIT_EXPECT_EQ(test, cache.tb2_fastreuseport, param->fastreuseport);
}

static void inet_csk_fastreuse_existing_owner(struct kunit *test)
{
	struct inet_csk_fastreuse_cache cache;
	struct socket *sock_a, *sock_b, *sock_c;
	struct net *net;
	int ret;

	net = inet_csk_test_create_net(test);
	sock_a = inet_csk_test_create_socket(test, net);
	sock_set_reuseport(sock_a->sk);
	ret = inet_csk_test_bind(sock_a, INADDR_ANY, 40000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	sock_b = inet_csk_test_create_socket(test, net);
	sock_set_reuseaddr(sock_b->sk);
	sock_set_reuseport(sock_b->sk);
	ret = inet_csk_test_bind(sock_b, INADDR_ANY, 40000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	KUNIT_ASSERT_PTR_EQ(test, inet_csk(sock_a->sk)->icsk_bind_hash,
			    inet_csk(sock_b->sk)->icsk_bind_hash);
	KUNIT_ASSERT_PTR_EQ(test, inet_csk(sock_a->sk)->icsk_bind2_hash,
			    inet_csk(sock_b->sk)->icsk_bind2_hash);

	/* The sole address bucket already owns A, which has no SO_REUSEADDR. */
	cache = inet_csk_test_read_cache(test, sock_b->sk);
	KUNIT_EXPECT_EQ(test, cache.tb_fastreuse, 0);
	KUNIT_EXPECT_EQ(test, cache.tb2_fastreuse, 0);

	/* An incorrect reset to fastreuse=1 would bypass the conflict with A. */
	sock_c = inet_csk_test_create_socket(test, net);
	sock_set_reuseaddr(sock_c->sk);
	ret = inet_csk_test_bind(sock_c, INADDR_ANY, 40000);
	KUNIT_EXPECT_EQ(test, ret, -EADDRINUSE);
}

static void inet_csk_fastreuse_new_address(struct kunit *test)
{
	struct inet_csk_fastreuse_cache cache;
	struct socket *sock_a, *sock_b, *sock_c;
	struct net *net;
	int ret;

	net = inet_csk_test_create_net(test);
	/* Make both 127.0.0.1 and 127.0.0.2 local to this test namespace. */
	rtnl_lock();
	ret = dev_open(net->loopback_dev, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);

	sock_a = inet_csk_test_create_socket(test, net);
	ret = inet_csk_test_bind(sock_a, INADDR_LOOPBACK, 40000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	sock_b = inet_csk_test_create_socket(test, net);
	sock_set_reuseport(sock_b->sk);
	ret = inet_csk_test_bind(sock_b, INADDR_LOOPBACK + 1, 40000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	KUNIT_ASSERT_PTR_EQ(test, inet_csk(sock_a->sk)->icsk_bind_hash,
			    inet_csk(sock_b->sk)->icsk_bind_hash);
	KUNIT_ASSERT_PTR_NE(test, inet_csk(sock_a->sk)->icsk_bind2_hash,
			    inet_csk(sock_b->sk)->icsk_bind2_hash);

	/* B creates an empty address bucket, but A still owns the port. */
	cache = inet_csk_test_read_cache(test, sock_b->sk);
	KUNIT_EXPECT_EQ(test, cache.tb_fastreuse, 0);
	KUNIT_EXPECT_EQ(test, cache.tb_fastreuseport, FASTREUSEPORT_STRICT);
	KUNIT_EXPECT_EQ(test, cache.tb2_fastreuse, 0);
	KUNIT_EXPECT_EQ(test, cache.tb2_fastreuseport, FASTREUSEPORT_STRICT);

	/* ANY would wrongly admit C despite A not having SO_REUSEPORT. */
	sock_c = inet_csk_test_create_socket(test, net);
	sock_set_reuseport(sock_c->sk);
	ret = inet_csk_test_bind(sock_c, INADDR_LOOPBACK, 40000);
	KUNIT_EXPECT_EQ(test, ret, -EADDRINUSE);
}

static struct kunit_case inet_csk_fastreuse_cases[] = {
	KUNIT_CASE_PARAM(inet_csk_fastreuse_first_bind,
			 inet_csk_fastreuse_gen_params),
	KUNIT_CASE(inet_csk_fastreuse_existing_owner),
	KUNIT_CASE(inet_csk_fastreuse_new_address),
	{}
};

static struct kunit_suite inet_csk_fastreuse_suite = {
	.name = "inet_csk_fastreuse",
	.test_cases = inet_csk_fastreuse_cases,
};

kunit_test_suite(inet_csk_fastreuse_suite);

MODULE_DESCRIPTION("KUnit tests for INET bind reuse caching");
MODULE_LICENSE("GPL");
