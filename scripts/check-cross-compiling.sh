#!/bin/sh
# SPDX-License-Identifier: GPL-2.0

HOSTCC="$1"
CC="$2"

get_target() {
    "$@" -v 2>&1 | grep -o 'Target: \([^-]\+\)'
}

if ! hostcc_target=$(get_target $HOSTCC); then
    echo >&2 "$0: Could not get target for HOSTCC!"
    exit 1
fi

if ! cc_target=$(get_target $CC); then
    echo >&2 "$0: Could not get target for CC!"
    exit 1
fi

echo "HOSTCC: '$hostcc_target'"
echo "CC: '$cc_target'"

if [ "$hostcc_target" = "$cc_target" ]; then
    exit 1
fi
