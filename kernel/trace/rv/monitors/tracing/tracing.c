// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/rv.h>

#define MODULE_NAME "tracing"

#include "tracing.h"

struct rv_monitor rv_tracing = {
	.name = "tracing",
	.description = "container for tracing subsystem monitor specifications.",
	.enable = NULL,
	.disable = NULL,
	.reset = NULL,
	.enabled = 0,
};

static int __init register_tracing(void)
{
	return rv_register_monitor(&rv_tracing, NULL);
}

static void __exit unregister_tracing(void)
{
	rv_unregister_monitor(&rv_tracing);
}

module_init(register_tracing);
module_exit(unregister_tracing);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("tracing: container for tracing subsystem monitor specifications.");
