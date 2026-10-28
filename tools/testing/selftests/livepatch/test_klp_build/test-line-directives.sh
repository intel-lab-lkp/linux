#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(dirname "$0")/functions.sh"

setup_tree

# - each group of changed lines in a hunk gets its own #line directive

start_test "two groups of changes in one hunk"

add_file drivers/foo/groups.c <<'EOT'
int foo(int x)
{
	int y = 0;

	if (x < 0)
		y = -1;
	if (x > 100)
		y = 100;
	return y;
}
EOT

add_patch 0001-groups.patch <<'EOT'
--- a/drivers/foo/groups.c
+++ b/drivers/foo/groups.c
@@ -1,9 +1,11 @@
 int foo(int x)
 {
-	int y = 0;
+	int y = x;

 	if (x < 0)
 		y = -1;
+	else if (!x)
+		y = 1;
 	if (x > 100)
 		y = 100;
 	return y;
EOT

run_klp_prepare_patch 0001-groups.patch

expect_patch <<'EOT'
--- a/drivers/foo/groups.c
+++ b/drivers/foo/groups.c
@@ -1,9 +1,13 @@
 int foo(int x)
 {
-	int y = 0;
+	int y = x;
+#line 4

 	if (x < 0)
 		y = -1;
+	else if (!x)
+		y = 1;
+#line 7
 	if (x > 100)
 		y = 100;
 	return y;
EOT

# - after removed lines, the #line directive skips over them

start_test "removed lines"

add_file drivers/foo/remove.c <<'EOT'
int foo(int x)
{
	if (x < 0)
		return -1;
	return x;
}
EOT

add_patch 0001-remove.patch <<'EOT'
--- a/drivers/foo/remove.c
+++ b/drivers/foo/remove.c
@@ -1,6 +1,4 @@
 int foo(int x)
 {
-	if (x < 0)
-		return -1;
 	return x;
 }
EOT

run_klp_prepare_patch 0001-remove.patch

expect_patch <<'EOT'
--- a/drivers/foo/remove.c
+++ b/drivers/foo/remove.c
@@ -1,6 +1,5 @@
 int foo(int x)
 {
-	if (x < 0)
-		return -1;
+#line 5
 	return x;
 }
EOT

# - only C sources and headers get #line directives

start_test "change to a Makefile"

add_file drivers/foo/Makefile <<'EOT'
obj-y += foo.o
obj-y += groups.o
EOT

add_patch 0001-makefile.patch <<'EOT'
--- a/drivers/foo/Makefile
+++ b/drivers/foo/Makefile
@@ -1,2 +1,3 @@
 obj-y += foo.o
+obj-y += new.o
 obj-y += groups.o
EOT

run_klp_prepare_patch 0001-makefile.patch

expect_patch <<'EOT'
--- a/drivers/foo/Makefile
+++ b/drivers/foo/Makefile
@@ -1,2 +1,3 @@
 obj-y += foo.o
+obj-y += new.o
 obj-y += groups.o
EOT

# - lines added at the end of a file have nothing after them to renumber

start_test "lines added at the end of a file"

add_file drivers/foo/tail.c <<'EOT'
int foo(void)
{
	return 0;
}
EOT

add_patch 0001-tail.patch <<'EOT'
--- a/drivers/foo/tail.c
+++ b/drivers/foo/tail.c
@@ -2,3 +2,8 @@ int foo(void)
 {
 	return 0;
 }
+
+int bar(void)
+{
+	return 1;
+}
EOT

run_klp_prepare_patch 0001-tail.patch

expect_patch <<'EOT'
--- a/drivers/foo/tail.c
+++ b/drivers/foo/tail.c
@@ -2,3 +2,8 @@ int foo(void)
 {
 	return 0;
 }
+
+int bar(void)
+{
+	return 1;
+}
EOT

exit 0
