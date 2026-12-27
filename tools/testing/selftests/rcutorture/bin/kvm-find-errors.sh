#!/bin/sh
# SPDX-License-Identifier: GPL-2.0+
#
# Invoke a text editor on all console.log files for all runs with diagnostics,
# that is, on all such files having a console.log.diags counterpart.
# Note that both console.log.diags and console.log are passed to the
# editor (currently defaulting to "vi"), allowing the user to get an
# idea of what to search for in the console.log file.
#
# Usage: kvm-find-errors.sh directory [scenario]
#
# The "directory" above should end with the date/time directory, for example,
# "tools/testing/selftests/rcutorture/res/2018.02.25-14:27:27".
# Specify a scenario name to check only that directory within the run.
# Returns error status reflecting the success (or not) of the specified run.
#
# Copyright (C) IBM Corporation, 2018
#
# Author: Paul E. McKenney <paulmck@linux.ibm.com>

rundir="${1}"
if test -z "$rundir" -o ! -d "$rundir"
then
	echo Directory "$rundir" not found.
	echo "Usage: $0 directory [scenario]"
	exit 1
fi
editor=${EDITOR-vi}

if test -n "$2"
then
	set -- "$rundir/$2"
else
	set -- "$rundir"/*
fi

# Find builds with errors
files=
for scenariodir
do
	i="$scenariodir/Make.out"
	if ! test -f "$i"
	then
		# A missing build log must not hide the saved make status.
		if test "${scenariodir##*/}" = allmodconfig && test -f "$scenariodir/Make.exitcode"
		then
			echo "Missing allmodconfig build log" > "$i.diags"
			files="$files $i.diags $scenariodir/Make.exitcode"
		elif test -f "$scenariodir/Make.defconfig.out" ||
		     test -f "$scenariodir/builtkernel" ||
		     test -f "$scenariodir/kvm-test-1-run.sh.out"
		then
			# A console imported without build records needs no build log.
			echo "Missing build log" > "$i.diags"
			files="$files $i.diags"
		fi
		continue
	fi
	scenariobasedir="`echo ${scenariodir} | sed -e 's/\.[0-9]*$//'`"
	pattern='error:|warning:|^ld: .*undefined reference to'
	if test "${scenariodir##*/}" = allmodconfig
	then
		pattern="$pattern|Stop|ERROR|Error"
	fi
	# Only grep status 1 means that the whole log was clean.
	if grep -E "$pattern" "$i" > /dev/null
	then
		grep -E "$pattern" "$i" > "$i.diags"
		files="$files $i.diags $i"
	elif test "$?" -ne 1
	then
		echo "Cannot read build log" > "$i.diags"
		files="$files $i.diags"
	elif test "${scenariodir##*/}" = allmodconfig
	then
		# torture.sh records the make status without copying vmlinux.
		if test -s "$i" && test -f "$scenariodir/Make.exitcode" &&
		   awk 'END { exit (NR != 1 || $0 != "0") }' "$scenariodir/Make.exitcode"
		then
			continue
		fi
		echo "allmodconfig build failed or incomplete" > "$i.diags"
		files="$files $i.diags $i"
	elif ! test -f ${scenariobasedir}/vmlinux && ! test -f ${scenariobasedir}/vmlinux.xz && ! test -f "${rundir}/re-run"
	then
		echo No ${scenariobasedir}/vmlinux file > $i.diags
		files="$files $i.diags $i"
	fi
done
if test -n "$files"
then
	$editor $files
	editorret=1
else
	echo No build errors.
fi
# In-place reruns can leave new console logs under an old --buildonly log.
files=
have_console=
for scenariodir
do
	i="$scenariodir/console.log"
	test -f "$i" || continue
	have_console=1
	if test -r "$i.diags"
	then
		files="$files $i.diags $i"
	fi
done
if test -n "$files"
then
	$editor $files
	exit 1
elif test -z "$have_console" &&
     grep -q -e "--build-\?only" < "$rundir/log" && ! test -f "$rundir/remote-log"
then
	echo Build-only run, no console logs to check.
	exit $editorret
else
	echo No errors in console logs.
	if test -n "$editorret"
	then
		exit $editorret
	else
		exit 0
	fi
fi
