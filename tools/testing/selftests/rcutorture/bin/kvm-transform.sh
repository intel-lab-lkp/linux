#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
#
# Transform a qemu-cmd file to allow reuse.
#
# Usage: kvm-transform.sh bzImage console.log jitter_dir seconds [ bootargs ] < qemu-cmd-in > qemu-cmd-out
#        kvm-transform.sh --shutdown-secs module < qemu-cmd
#
#	bzImage: Kernel and initrd from the same prior kvm.sh run.
#	console.log: File into which to place console output.
#	jitter_dir: Jitter directory for TORTURE_JITTER_START and
#		TORTURE_JITTER_STOP environment variables.
#	seconds: Run duration for *.shutdown_secs module parameter.
#	bootargs: New kernel boot parameters.  These override seconds.
#	--shutdown-secs: Print the effective positive timeout for recheck.
#
# The original qemu-cmd file is provided on standard input.
# The transformed qemu-cmd file is on standard output.
# The transformation assumes that the qemu command is confined to a
# single line.  It also assumes no whitespace in filenames.
#
# Copyright (C) 2020 Facebook, Inc.
#
# Authors: Paul E. McKenney <paulmck@kernel.org>

# Read qemu-cmd as data, including when rechecking an old run.
parse_qemu_cmd ()
{
	awk "$@" '
# A whole kernel argument can be quoted, including the name and "=".
# Plain quotes are removed by Bash and escaped quotes by next_arg().
function unquote(arg)
{
	if (arg ~ /^".*"$/)
		return substr(arg, 2, length(arg) - 2);
	if (arg ~ /^\\".*\\"$/)
		return substr(arg, 3, length(arg) - 4);
	return arg;
}

# The kernel treats dashes and underscores alike in parameter names.
function param(arg)
{
	sub(/=.*/, "", arg);
	gsub(/-/, "_", arg);
	return arg;
}

# Split the QEMU command at shell word boundaries.  Within -append,
# \" quotes a kernel parameter value, possibly containing spaces or --.
function words(s, a, shell,    i, start, n, quoted, c)
{
	for (i = 1; i <= length(s); i++) {
		c = substr(s, i, 1);
		if (!quoted && c ~ /[[:space:]]/) {
			if (start)
				a[++n] = substr(s, start, i - start);
			start = 0;
			continue;
		}
		if (!start)
			start = i;
		if (shell && c == "\\")
			i++;
		else if (c == "\"")
			quoted = !quoted;
	}
	if (quoted) {
		print "kvm-transform.sh: Unmatched double quote" > "/dev/stderr";
		exit 1;
	}
	if (start)
		a[++n] = substr(s, start);
	return n;
}

BEGIN {
	nboot = words(ENVIRON["KVM_BOOTARGS"], bootarg, 0);
	# Keep multiword values inside the quoted -append argument.
	for (j = 1; j <= nboot; j++)
		if (bootarg[j] ~ /[[:space:]]/ && bootarg[j] !~ /\\"/)
			gsub(/"/, "\\\"", bootarg[j]);
	for (j = 1; j <= nboot && unquote(bootarg[j]) != "--"; j++) {
		replace[param(unquote(bootarg[j]))] = 1;
		extra = extra " " bootarg[j];
	}
	for (j = j + 1; j <= nboot; j++)
		extra_init = extra_init " " bootarg[j];
}

query != "" && /^[[:space:]]*(#|$)/ {
	next;
}

/^# seconds=/ {
	if (seconds == "")
		print $0;
	else
		print "# seconds=" seconds;
	next;
}

/^# TORTURE_JITTER_START=/ {
	$5 = jitter_dir;
	if (seconds != "")
		$6 = seconds;
	print;
	next;
}

/^# TORTURE_JITTER_STOP=/ {
	print "# TORTURE_JITTER_STOP=\". jitterstop.sh " " " jitter_dir " " $5;
	next;
}

/^#/ {
	print $0;
	next;
}

{
	n = words($0, cmd, 1);
	for (i = 1; i <= n; i++) {
		if (cmd[i] == "-serial") {
			cmd[++i] = "file:" consolelog;
		} else if (cmd[i] == "-kernel") {
			cmd[++i] = image;
		} else if (cmd[i] == "-append") {
			args = initargs = "";
			s = cmd[++i];
			sub(/^"/, "", s);
			sub(/"$/, "", s);
			argc = words(s, argv, 0);
			for (j = 1; j <= argc; j++) {
				arg = argv[j];
				word = unquote(arg);
				if (word == "--" || initargs != "") {
					initargs = initargs " " arg;
					continue;
				}
				par = param(word);
				if (query != "" && par == query)
					dur = word;
				if (seconds != "" && par ~ /\.shutdown_secs$/ &&
				    sub(/=.*/, "=" seconds, word))
					arg = word;
				if (!(par in replace))
					args = args " " arg;
			}
			if (initargs == "" && extra_init != "")
				initargs = " --";
			cmd[i] = "\"" substr(args extra initargs extra_init, 2) "\"";
		}
	}
	if (query != "") {
		sub(/^[^=]*=/, "", dur);
		gsub(/\\?"/, "", dur);
		print dur;
		exit;
	}
	for (i = 1; i <= n; i++)
		printf "%s%s", cmd[i], i == n ? "\n" : " ";
}'
}

if test "$1" = --shutdown-secs
then
	dur=$(KVM_BOOTARGS= parse_qemu_cmd -v query="$2.shutdown_secs") || exit 1
	# Integer module parameters also accept octal and hexadecimal.
	if [[ $dur =~ ^[+]?(0[xX][[:xdigit:]]+|0[0-7]*|[1-9][0-9]*)$ ]] &&
	   printf -v dur '%d' "$dur" && test "$dur" -gt 0
	then
		echo "$dur"
	fi
	exit 0
fi

image="$1"
if test -z "$image"
then
	echo Need kernel image file.
	exit 1
fi
consolelog="$2"
if test -z "$consolelog"
then
	echo "Need console log file name."
	exit 1
fi
jitter_dir="$3"
if test -z "$jitter_dir" || ! test -d "$jitter_dir"
then
	echo "Need valid jitter directory: '$jitter_dir'"
	exit 1
fi
seconds="$4"
if test -n "$seconds" && echo $seconds | grep -q '[^0-9]'
then
	echo "Invalid duration, should be numeric in seconds: '$seconds'"
	exit 1
fi
KVM_BOOTARGS="$5" parse_qemu_cmd -v image="$image" -v consolelog="$consolelog" \
	-v jitter_dir="$jitter_dir" -v seconds="$seconds"
