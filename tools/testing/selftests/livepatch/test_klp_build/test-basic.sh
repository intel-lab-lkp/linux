#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(dirname "$0")/functions.sh"

setup_tree

add_file drivers/foo/foo.c <<'EOT'
int foo(int x)
{
	if (x < 0)
		return -1;
	return x;
}

int bar(void)
{
	return __LINE__;
}
EOT

# - a patch which adds lines to foo() gets a #line directive after them, so
#   bar() still sees its original __LINE__

start_test "single patch"

add_patch 0001-foo.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -1,6 +1,8 @@
 int foo(int x)
 {
+	if (!x)
+		return 0;
 	if (x < 0)
 		return -1;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-foo.patch

expect_patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -1,5 +1,8 @@
 int foo(int x)
 {
+	if (!x)
+		return 0;
+#line 3
 	if (x < 0)
 		return -1;
 	return x;
EOT

# - a patch which changes lines added by an earlier patch doesn't apply to the
#   original source on its own, but the combined patch does

start_test "patch which depends on an earlier one"

add_patch 0002-foo-again.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -1,8 +1,8 @@
 int foo(int x)
 {
 	if (!x)
-		return 0;
+		return 1;
 	if (x < 0)
 		return -1;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-foo.patch 0002-foo-again.patch

expect_patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -1,5 +1,8 @@
 int foo(int x)
 {
+	if (!x)
+		return 1;
+#line 3
 	if (x < 0)
 		return -1;
 	return x;
EOT

exit 0
