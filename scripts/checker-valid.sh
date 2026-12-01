#!/bin/sh -eu
# SPDX-License-Identifier: GPL-2.0

[ ! -x "$(command -v "$1")" ] && exit 1

tmp_file=$(mktemp)
trap "rm -f $tmp_file" EXIT

cat << EOF >$tmp_file
static inline int u(const int *q)
{
	__typeof_unqual__(*q) v = *q;
	return v;
}
EOF

# Reject a failed checker invocation even if it prints no error.
# sparse may also exit with 0 on error, so inspect its output.
if output=$("$@" "$tmp_file" 2>&1); then
	printf '%s\n' "$output" | awk -v c=1 '/error/{c=0}END{print c}'
else
	echo 0
fi
