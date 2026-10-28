#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(dirname "$0")/functions.sh"

setup_tree

add_file drivers/foo/old.c <<'EOT'
int old(void)
{
	return 0;
}
EOT

# - created and deleted files are diffed against /dev/null, and a created
#   file gets no #line directive since it has no original line numbers

start_test "created and deleted files"

add_patch 0001-new-and-old.patch <<'EOT'
--- /dev/null
+++ b/drivers/foo/new.c
@@ -0,0 +1,4 @@
+int new(void)
+{
+	return 1;
+}
--- a/drivers/foo/old.c
+++ /dev/null
@@ -1,4 +0,0 @@
-int old(void)
-{
-	return 0;
-}
EOT

run_klp_prepare_patch 0001-new-and-old.patch

expect_patch <<'EOT'
--- /dev/null
+++ b/drivers/foo/new.c
@@ -0,0 +1,4 @@
+int new(void)
+{
+	return 1;
+}
--- a/drivers/foo/old.c
+++ /dev/null
@@ -1,4 +0,0 @@
-int old(void)
-{
-	return 0;
-}
EOT

# - a file created by one patch and changed by the next is a new file in the
#   combined patch

start_test "created file changed by a later patch"

add_patch 0001-new.patch <<'EOT'
--- /dev/null
+++ b/drivers/foo/new.c
@@ -0,0 +1,4 @@
+int new(void)
+{
+	return 1;
+}
EOT

add_patch 0002-new-again.patch <<'EOT'
--- a/drivers/foo/new.c
+++ b/drivers/foo/new.c
@@ -1,4 +1,4 @@
 int new(void)
 {
-	return 1;
+	return 2;
 }
EOT

run_klp_prepare_patch 0001-new.patch 0002-new-again.patch

expect_patch <<'EOT'
--- /dev/null
+++ b/drivers/foo/new.c
@@ -0,0 +1,4 @@
+int new(void)
+{
+	return 2;
+}
EOT

exit 0
