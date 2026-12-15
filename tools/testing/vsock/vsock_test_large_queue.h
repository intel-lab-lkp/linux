/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VSOCK_TEST_LARGE_QUEUE_H
#define VSOCK_TEST_LARGE_QUEUE_H

#include <stdbool.h>

struct test_opts;

bool test_stream_large_queue(const struct test_opts *opts);

#endif /* VSOCK_TEST_LARGE_QUEUE_H */
