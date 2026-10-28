#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(dirname "$0")/functions.sh"

setup_tree

# - patches to lib/, the vDSO, real mode code and assembly are rejected

for file in lib/string.c \
	    arch/x86/entry/vdso/vma.c \
	    arch/x86/realmode/rm/video-mode.c \
	    arch/x86/kernel/head_64.S; do

	start_test "patch to $file"

	add_patch unsupported.patch <<EOT
--- a/$file
+++ b/$file
@@ -1 +1 @@
-int x;
+int y;
EOT

	run_klp_prepare_patch unsupported.patch

	expect_error "$PATCH_DIR/unsupported.patch: unsupported patch to $file"
done

exit 0
