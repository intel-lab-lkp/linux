/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _JBD2_TEST_H
#define _JBD2_TEST_H

#include <linux/export.h>

#if IS_ENABLED(CONFIG_JBD2_KUNIT_TESTS)
#define EXPORT_SYMBOL_FOR_JBD2_TEST(sym) \
	EXPORT_SYMBOL_FOR_MODULES(sym, "jbd2-test")
#else
#define EXPORT_SYMBOL_FOR_JBD2_TEST(sym)
#endif

#endif /* _JBD2_TEST_H */
