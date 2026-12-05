#!/bin/sh
# SPDX-License-Identifier: GPL-2.0

ret=0

./mmap_default || ret=1

# An unlimited stack selects the bottom-up mmap layout at exec.
if ulimit -s unlimited; then
	./mmap_bottomup || ret=1
elif [ "$ret" -eq 0 ]; then
	ret=4 # KSFT_SKIP
fi

exit "$ret"
