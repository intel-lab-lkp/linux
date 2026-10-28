#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(dirname "$0")/functions.sh"

# expect_warning(msg) - check that klp-prepare-patch warned, and drop the
# warning so expect_patch() doesn't complain about it
#	msg - the warning, without the "warning: klp-prepare-patch: " prefix
function expect_warning() {
	local line="warning: klp-prepare-patch: $1"

	grep -qxF "$line" "$WORK_DIR/stderr" ||
		not_ok "klp-prepare-patch didn't warn \"$1\":" "$WORK_DIR/stderr"

	grep -vxF "$line" "$WORK_DIR/stderr" > "$WORK_DIR/stderr.rest"
	mv "$WORK_DIR/stderr.rest" "$WORK_DIR/stderr"
}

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

# - a patch made against a source with fewer lines applies at an offset, and
#   the combined patch has the real line numbers

start_test "patch with an offset"

add_patch 0001-offset.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -9,7 +9,7 @@

 int baz(int x)
 {
-	if (x > 100)
-		return 100;
+	if (x > 1000)
+		return 1000;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-offset.patch

expect_warning "$PATCH_DIR/0001-offset.patch applied with fuzz"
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

# - a patch whose context differs from the source applies with fuzz, and the
#   combined patch has the real context

start_test "patch with fuzz"

add_patch 0001-fuzz.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -12,7 +12,7 @@
 /* clamp x */
 int baz(int x)
 {
-	if (x > 100)
-		return 100;
+	if (x > 1000)
+		return 1000;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-fuzz.patch

expect_warning "$PATCH_DIR/0001-fuzz.patch applied with fuzz"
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
