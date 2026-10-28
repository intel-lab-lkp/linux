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

int baz(int x)
{
	if (x > 100)
		return 100;
	return x;
}
EOT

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

add_patch 0002-revert-foo.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -1,8 +1,6 @@
 int foo(int x)
 {
-	if (!x)
-		return 0;
 	if (x < 0)
 		return -1;
 	return x;
 }
EOT

add_patch 0003-baz.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -12,7 +12,7 @@ int bar(void)

 int baz(int x)
 {
-	if (x > 100)
-		return 100;
+	if (x > 1000)
+		return 1000;
 	return x;
 }
EOT

# - a patch and its revert leave nothing to build

start_test "patch and its revert"

run_klp_prepare_patch 0001-foo.patch 0002-revert-foo.patch

expect_error "no changes detected"

# - with another patch after them, only that patch's change is left

start_test "patch and its revert, then another patch"

run_klp_prepare_patch 0001-foo.patch 0002-revert-foo.patch 0003-baz.patch

expect_patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -12,7 +12,8 @@ int bar(void)

 int baz(int x)
 {
-	if (x > 100)
-		return 100;
+	if (x > 1000)
+		return 1000;
+#line 17
 	return x;
 }
EOT

exit 0
