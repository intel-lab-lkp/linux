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
EOT

# - a patch which doesn't match the source is rejected

start_test "patch which doesn't apply"

add_patch 0001-bad.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -1,6 +1,6 @@
 int foo(int x)
 {
-	if (x > 0)
+	if (x >= 0)
 		return -1;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-bad.patch

expect_error "$PATCH_DIR/0001-bad.patch did not apply"

# - when a later patch doesn't apply, the earlier ones are reverted

start_test "series whose second patch doesn't apply"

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

add_patch 0002-bad.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -3,6 +3,6 @@
 	if (!x)
 		return 0;
-	if (x > 0)
+	if (x >= 0)
 		return -1;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-foo.patch 0002-bad.patch

expect_error "$PATCH_DIR/0002-bad.patch did not apply"

exit 0
