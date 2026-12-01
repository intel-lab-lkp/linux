#!/bin/sh
# SPDX-License-Identifier: GPL-2.0

ksft_skip=4

command -v python3 >/dev/null 2>&1 || exit $ksft_skip
python3 -c 'import ctypes, sys; sys.exit(sys.version_info < (3, 11))' \
	2>/dev/null || exit $ksft_skip

DIR="$(dirname "$(readlink -f "$0")")"
exec python3 "$DIR/selftest.py" --ktap "$@"
