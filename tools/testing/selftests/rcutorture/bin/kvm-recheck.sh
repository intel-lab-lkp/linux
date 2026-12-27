#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
#
# Given the results directories for previous KVM-based torture runs,
# check the build and console output for errors.  Given a directory
# containing results directories, this recursively checks them all.
#
# Usage: kvm-recheck.sh resdir ...
#
# Returns status reflecting the success or not of the last run specified.
#
# Copyright (C) IBM Corporation, 2011
#
# Authors: Paul E. McKenney <paulmck@linux.ibm.com>

if test "$#" -eq 0
then
	echo "Usage: $0 resdir ..." >&2
	exit 1
fi

T=$(mktemp "${TMPDIR-/tmp}/kvm-recheck.sh.XXXXXX") || exit 1
trap 'rm -f "$T"' 0 2

set -o pipefail
declare -A runs

PATH=`pwd`/tools/testing/selftests/rcutorture/bin:$PATH; export PATH
. functions.sh

read_suite ()
{
	if test -f "$1/torture_suite"
	then
		cat "$1/torture_suite"
	elif test -f "$1/TORTURE_SUITE"
	then
		cat "$1/TORTURE_SUITE"
	fi
}

for rd in "$@"
do
	# Only the last argument determines the exit status.
	runs=()
	ret=0
	configerrors=0
	buildfailed=
	if ! test -d "$rd"
	then
		echo "$0: No results directory: $rd" >&2
		ret=1
		continue
	fi
	# Find the parent run even when given a symlink or scenario/.
	arg=$rd
	rd=$(CDPATH= cd -P -- "$arg" && pwd -P) || { ret=1; continue; }
	dirs=$(kvm_result_dirs "$rd" | sort -u) || { ret=1; continue; }
	for i in $dirs
	do
		resdir=${i%/*}
		TORTURE_SUITE=$(read_suite "$resdir") || { ret=1; continue; }
		export TORTURE_SUITE
		if ! test -f "$i/Make.defconfig.out" && ! test -f "$i/kvm-test-1-run.sh.out"
		then
			# A failed build can leave only a log or its make status.
			if test -f "$i/Make.out" || test -f "$i/Make.exitcode"
			then
				runs[$resdir]=1
			fi
			continue
		fi
		if test -z "${runs[$resdir]}"
		then
			runs[$resdir]=1
			head -1 "$resdir/log"
		fi
		configfile=`echo $i | sed -e 's,^.*/,,'`
		rm -f $i/console.log.*.diags $i/ConfigFragment.diags
		case "${TORTURE_SUITE}" in
		X*)
			;;
		*)
			if test -f tools/testing/selftests/rcutorture/bin/kvm-recheck-${TORTURE_SUITE}.sh
			then
				kvm-recheck-${TORTURE_SUITE}.sh $i
			else
				echo No kvm-recheck-${TORTURE_SUITE}.sh, so no ${TORTURE_SUITE}-specific analysis.
			fi
		esac
		# kvm-find-errors.sh checks for missing local build logs.
		if test -f "$i/Make.out"
		then
			parse-build.sh "$i/Make.out" "$configfile" || buildfailed=1
		fi
		if test -f "$i/qemu-retval" && test "`cat $i/qemu-retval`" -ne 0 && test "`cat $i/qemu-retval`" -ne 137
		then
			echo QEMU error, output:
			cat $i/qemu-output
		elif test -f "$i/console.log"
		then
			if test -f "$i/qemu-retval" && test "`cat $i/qemu-retval`" -eq 137
			then
				echo "Summary: Potential hang (QEMU killed)"
			fi
			if test -f "$i/ConfigFragment" || test -f "$i/Make.defconfig.out" ||
			   test -f "$i/Make.out" || test -f "$i/kvm-test-1-run.sh.out"
			then
				configcheck.sh "$i/.config" "$i/ConfigFragment" \
					> "$i/ConfigFragment.diags" 2>&1
			fi
			if grep -qs '^CONFIG_KCSAN=y$' "$i/ConfigFragment.input"
			then
				# KCSAN forces a number of Kconfig options, so remove
				# complaints about those Kconfig options in KCSAN runs.
				mv $i/ConfigFragment.diags $i/ConfigFragment.diags.kcsan
				grep -v -E 'CONFIG_PROVE_RCU|CONFIG_PREEMPT_COUNT' $i/ConfigFragment.diags.kcsan > $i/ConfigFragment.diags
			fi
			if test -s $i/ConfigFragment.diags
			then
				cat $i/ConfigFragment.diags
				configerrors=$((configerrors+1))
			else
				rm -f "$i/ConfigFragment.diags"
			fi
			if test -r $i/Make.oldconfig.err
			then
				cat $i/Make.oldconfig.err
			fi
			parse-console.sh $i/console.log $configfile
			if test -r $i/Warnings
			then
				cat $i/Warnings
			fi
		else
			if test -f "$i/buildonly"
			then
				echo Build-only run, no boot/test
				configcheck.sh $i/.config $i/ConfigFragment > $i/ConfigFragment.diags 2>&1
				if test -s $i/ConfigFragment.diags
				then
					cat $i/ConfigFragment.diags
					configerrors=$((configerrors+1))
				else
					rm $i/ConfigFragment.diags
				fi
			elif test -f "$i/qemu-cmd"
			then
				print_bug qemu failed
				echo "   $i"
			else
				print_bug Build failed
				buildfailed=1
				echo "   $i"
			fi
		fi
	done
	if test "${#runs[@]}" -eq 0
	then
		echo "$0: No results found in $arg" >&2
		ret=1
		continue
	fi
	if test -f "$rd/kcsan.sum"
	then
		if ! test -f $i/ConfigFragment.diags
		then
			:
		elif grep -q CONFIG_KCSAN=y $i/ConfigFragment.diags
		then
			echo "Compiler or architecture does not support KCSAN!"
			echo Did you forget to switch your compiler with '--kmake-arg CC=<cc-that-supports-kcsan>'?
		elif test -s "$rd/kcsan.sum"
		then
			echo KCSAN summary in $rd/kcsan.sum
		else
			echo Clean KCSAN run in $rd
		fi
	fi
done

if test "$configerrors" -gt 0
then
	echo $configerrors runs with .config errors.
	ret=1
fi
# kvm-find-errors.sh takes one run directory, not a tree of runs.
for resdir in "${!runs[@]}"
do
	# A single scenario must not pick up its siblings' diagnostics.
	if test "${rd%/*}" = "$resdir"
	then
		EDITOR=echo kvm-find-errors.sh "$resdir" "${rd##*/}"
	else
		EDITOR=echo kvm-find-errors.sh "$resdir"
	fi
done > "$T" 2>&1
builderrors="`tr ' ' '\012' < $T | grep -c '/Make.out.diags'`"
if test "$builderrors" -gt 0
then
	echo $builderrors runs with build errors.
	buildfailed=1
fi
if test -n "$buildfailed"
then
	ret=2
fi
runerrors="`tr ' ' '\012' < $T | grep -c '/console.log.diags'`"
if test "$runerrors" -gt 0
then
	echo $runerrors runs with runtime errors.
	ret=3
fi
exit $ret
