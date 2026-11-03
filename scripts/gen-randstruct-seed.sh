#!/bin/sh
# SPDX-License-Identifier: GPL-2.0

set -e

SEED=$(od -A n -t x8 -N 32 /dev/urandom)
SEED=$(printf '%s' "$SEED" | tr -d ' \n')
HASH=$(printf '%s' "$SEED" | sha256sum)
HASH=${HASH%% *}

echo "$SEED" > "$1"
echo "#define RANDSTRUCT_HASHED_SEED \"$HASH\"" > "$2"
