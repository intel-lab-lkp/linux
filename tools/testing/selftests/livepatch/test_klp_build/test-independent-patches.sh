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

add_file include/linux/foo.h <<'EOT'
#ifndef _LINUX_FOO_H
#define _LINUX_FOO_H

int foo(int x);
int bar(void);

#endif
EOT

# - patches to different parts of a file are combined into one patch, with
#   #line numbers from the original file even where an earlier patch moved
#   the lines down

start_test "patches to different functions of a file"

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

add_patch 0002-baz.patch <<'EOT'
--- a/drivers/foo/foo.c
+++ b/drivers/foo/foo.c
@@ -14,7 +14,7 @@ int bar(void)

 int baz(int x)
 {
-	if (x > 100)
-		return 100;
+	if (x > FOO_MAX)
+		return FOO_MAX;
 	return x;
 }
--- a/include/linux/foo.h
+++ b/include/linux/foo.h
@@ -1,6 +1,8 @@
 #ifndef _LINUX_FOO_H
 #define _LINUX_FOO_H

+#define FOO_MAX 100
+
 int foo(int x);
 int bar(void);

EOT

run_klp_prepare_patch 0001-foo.patch 0002-baz.patch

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
@@ -12,7 +15,8 @@ int bar(void)

 int baz(int x)
 {
-	if (x > 100)
-		return 100;
+	if (x > FOO_MAX)
+		return FOO_MAX;
+#line 17
 	return x;
 }
--- a/include/linux/foo.h
+++ b/include/linux/foo.h
@@ -1,6 +1,9 @@
 #ifndef _LINUX_FOO_H
 #define _LINUX_FOO_H

+#define FOO_MAX 100
+
+#line 4
 int foo(int x);
 int bar(void);

EOT

exit 0
