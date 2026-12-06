#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only

# bootconfig utility functions

XBC_TMPFILE=
XBC_BASEDIR=`dirname $0`
BOOTCONFIG=${BOOTCONFIG:=$XBC_BASEDIR/../bootconfig}
if [ ! -x "$BOOTCONFIG" ]; then
	BOOTCONFIG=`which bootconfig`
	if [ -z "$BOOTCONFIG" ]; then
		echo "Erorr: bootconfig command is not found" 1>&2
		exit 1
	fi
fi

xbc_cleanup() {
	if [ "$XBC_TMPFILE" ]; then
		rm -f "$XBC_TMPFILE"
	fi
}

xbc_init() { # bootconfig-file
	xbc_cleanup
	XBC_TMPFILE=`mktemp bconf-XXXX`
	trap xbc_cleanup EXIT TERM

	$BOOTCONFIG -l $1 > $XBC_TMPFILE || exit 1
}

nr_args() { # args
	echo $#
}

xbc_read_values() { # key
	awk -v key="$1" '$1 == key && $2 == "="' "$XBC_TMPFILE" | cut -d= -f2- | \
		sed -e 's/", /" /g' -e "s/',/' /g" | \
		xargs -n 1 echo
}

xbc_get_val() { # key [maxnum]
	if [ -z "$2" ]; then
		xbc_read_values "$1"
		return
	fi

	# Keep trailing newlines, which may represent empty array elements.
	__values=$(xbc_read_values "$1" && printf .) || return
	printf '%s' "${__values%.}" | head -n "$2"
}

xbc_has_key() { # key
	awk -v key="$1" '$1 == key && $2 == "=" { found = 1 }
		END { exit !found }' "$XBC_TMPFILE"
}

xbc_has_branch() { # prefix-key
	awk -v key="$1" '$1 == key || index($1, key ".") == 1 { found = 1 }
		END { exit !found }' "$XBC_TMPFILE"
}

xbc_subkeys() { # prefix-key depth [subkey-pattern]
	__keys=`echo $1 | sed "s/\./ /g"`
	__s=`nr_args $__keys`
	awk -v key="$1" -v pattern="$3" '
		index($1, key ".") == 1 &&
		substr($1, length(key) + 1) ~ ("^" pattern) { print $1 }
	' "$XBC_TMPFILE" | cut -d. -f$((__s + 1))-$((__s + $2)) | uniq
}
