#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
#
# Rerun a series of tests under KVM.
#
# Usage: kvm-again.sh /path/to/old/run [ options ]
#
# Copyright (C) 2021 Facebook, Inc.
#
# Authors: Paul E. McKenney <paulmck@kernel.org>

scriptname=$0
args="$*"

T=$(mktemp -d "${TMPDIR-/tmp}/kvm-again.sh.XXXXXX") || exit 1
qemu_cmd_tmp=
trap 'rm -rf "$T"; test -z "$qemu_cmd_tmp" || rm -f "$qemu_cmd_tmp"' 0

if ! test -d tools/testing/selftests/rcutorture/bin
then
	echo $scriptname must be run from top-level directory of kernel source tree.
	exit 1
fi

oldrun=$1
shift
if ! test -d "$oldrun"
then
	echo "Usage: $scriptname /path/to/old/run [ options ]"
	exit 1
fi
# Keep paths valid after changing directories. Copy a directory, even
# when the caller supplied a symlink such as res/latest.
oldrun=$(CDPATH= cd -P -- "$oldrun" && pwd -P) || exit 1
if test -f "$oldrun/torture_suite"
then
	torture_suite="`cat $oldrun/torture_suite`"
elif test -f "$oldrun/TORTURE_SUITE"
then
	torture_suite="`cat $oldrun/TORTURE_SUITE`"
else
	echo "Prior run torture_suite file does not exist: $oldrun/{torture_suite,TORTURE_SUITE}"
	exit 1
fi

RCUTORTURE="`pwd`/tools/testing/selftests/rcutorture"; export RCUTORTURE
PATH=${RCUTORTURE}/bin:$PATH; export PATH
. functions.sh

bootargs=
dryrun=
dur=
default_link="cp -R"
resdir="`pwd`/tools/testing/selftests/rcutorture/res"
rundir="$resdir/`date +%Y.%m.%d-%H.%M.%S-again`"
got_datestamp=
got_rundir=

startdate="`date`"
starttime="`get_starttime`"

usage () {
	echo "Usage: $scriptname $oldrun [ arguments ]:"
	echo "       --bootargs kernel-boot-arguments"
	echo "       --datestamp string"
	echo "       --dryrun"
	echo "       --duration minutes | <seconds>s | <hours>h | <days>d"
	echo "       --link hard|soft|copy|inplace|inplace-force"
	echo "       --remote"
	echo "       --rundir /new/res/path"
	echo "Command line: $scriptname $args"
	exit 1
}

while test $# -gt 0
do
	case "$1" in
	--bootargs|--bootarg)
		checkarg --bootargs "(list of kernel boot arguments)" "$#" "$2" '.*' '^--'
		bootargs="$bootargs $2"
		shift
		;;
	--datestamp)
		checkarg --datestamp "(relative pathname)" "$#" "$2" '^[a-zA-Z0-9._/-]*$' '^--'
		if test -n "$got_rundir" || test -n "$got_datestamp"
		then
			echo Only one of --datestamp or --rundir may be specified
			usage
		fi
		got_datestamp=y
		ds=$2
		rundir="$resdir/$ds"
		shift
		;;
	--dryrun)
		dryrun=1
		;;
	--duration)
		checkarg --duration "(minutes)" $# "$2" '^[0-9][0-9]*\(s\|m\|h\|d\|\)$' '^error'
		mult=60
		if echo "$2" | grep -q 's$'
		then
			mult=1
		elif echo "$2" | grep -q 'h$'
		then
			mult=3600
		elif echo "$2" | grep -q 'd$'
		then
			mult=86400
		fi
		ts=`echo $2 | sed -e 's/[smhd]$//'`
		dur=$(($ts*mult))
		shift
		;;
	--link)
		checkarg --link "hard|soft|copy|inplace|inplace-force" "$#" "$2" 'hard\|soft\|copy\|inplace\|inplace-force' '^--'
		case "$2" in
		copy)
			arg_link="cp -R"
			;;
		hard)
			arg_link="cp -Rl"
			;;
		soft)
			arg_link="cp -Rs"
			;;
		inplace|inplace-force)
			arg_link="$2"
			;;
		*)
			usage
			;;
		esac
		shift
		;;
	--remote)
		arg_remote=1
		default_link="cp -as"
		;;
	--rundir)
		checkarg --rundir "(absolute pathname)" "$#" "$2" '^/' '^error'
		if test -n "$got_rundir" || test -n "$got_datestamp"
		then
			echo Only one of --datestamp or --rundir may be specified
			usage
		fi
		got_rundir=y
		rundir=$2
		shift
		;;
	*)
		if test -n "$1"
		then
			echo Unknown argument $1
			usage
		fi
		;;
	esac
	shift
done
if test -z "$arg_link"
then
	arg_link="$default_link"
fi

case "$arg_link" in
inplace|inplace-force)
	if test -n "$got_rundir$got_datestamp"
	then
		echo "An in-place rerun cannot specify a new results directory." >&2
		usage
	fi
	inplace=1
	rundir="$oldrun"
	;;
*)	inplace= ;;
esac

echo ---- Re-run results directory: $rundir

# Both cleanup and command rewriting follow directory symlinks.
for dir in "$oldrun"/*
do
	if test -L "$dir" && test -d "$dir"
	then
		echo "$scriptname: Cannot rerun linked directory: $dir" >&2
		exit 2
	fi
done

qemu_binary="$(find "$oldrun" -maxdepth 2 -name 'qemu-cmd' -type f 2>/dev/null | head -1 | xargs -r grep -v '^#' 2>/dev/null | awk 'NF { print $1; exit }')"
boot_image="`identify_boot_image "$qemu_binary"`"

if test -n "$inplace"
then
	# Check for a run having already happened.
	find "$rundir" -name console.log -print > $T/oldrun-console.log
	if test -s $T/oldrun-console.log
	then
		echo Run already took place in $rundir
		if test "$arg_link" = inplace
		then
			usage
		fi
	fi
	# Even a missing plan must invalidate the previous result.
	if test -z "$dryrun"
	then
		touch "$rundir/kvm-again.run" || exit 1
	fi
fi

if ! test -f "$oldrun/scenarios"
then
	echo "Prior run scenarios file does not exist: $oldrun/scenarios" >&2
	exit 1
fi

# Use one validated list for local batches and for a remote copy.
awk -v plan="$oldrun/scenarios" -v names="$T/planned" '
{ sub(/(^|[[:space:]])#.*/, ""); }
NF == 0 { next; }
$1 !~ /^[0-9]+\.$/ || NF < 2 {
	printf "%s:%d: expected a numbered batch with at least one scenario\n",
	       plan, NR > "/dev/stderr";
	exit 2;
}
{
	for (i = 2; i <= NF; i++) {
		if ($i !~ /^[A-Z0-9_+-]+(\.[0-9]+)?$/) {
			printf "%s:%d: invalid scenario %s\n",
			       plan, NR, $i > "/dev/stderr";
			exit 2;
		}
		if (seen[$i]++) {
			printf "%s:%d: duplicate scenario %s\n",
			       plan, NR, $i > "/dev/stderr";
			exit 2;
		}
		print $i > names;
	}
	$1 = ++batch ".";
	print;
}' "$oldrun/scenarios" > "$T/scenarios" || exit $?
if ! test -s "$T/scenarios"
then
	echo "$scriptname: No scenarios to run in $oldrun/scenarios" >&2
	exit 2
fi

# Recheck also sees results from any scenario omitted from the plan.
(CDPATH= cd -- "$oldrun" && kvm_result_dirs . -mindepth 2) > "$T/results" || exit 1
sort -u "$T/results" > "$T/dirs" || exit 1
while IFS= read -r dir
do
	scenario=${dir#./}
	if ! grep -Fxq -- "$scenario" "$T/planned"
	then
		echo "$scriptname: Scenario missing from plan: $scenario" >&2
		exit 2
	fi
done < "$T/dirs"

# Check every batch before rewriting any commands or starting a guest.
while read -r scenario
do
	dir="$oldrun/$scenario"
	if ! test -d "$dir"
	then
		echo "$scriptname: Missing scenario directory: $scenario" >&2
		exit 2
	fi
	if ! test -f "$dir/qemu-cmd" ||
	   ! grep -q '^[[:space:]]*[^#[:space:]]' "$dir/qemu-cmd"
	then
		echo "$scriptname: No QEMU command for scenario: $scenario" >&2
		exit 3
	fi
done < "$T/planned"

if test -z "$inplace"
then
	# A failed recursive copy would leave a pending run in the source.
	dest=$(realpath -m -- "$rundir") || exit 1
	case "$dest" in
	"$oldrun"/*)
		echo "$scriptname: Cannot copy a run into itself: $rundir" >&2
		exit 1
		;;
	esac
	kvm_create_run_dir "$rundir" || exit 1
	# Even an interrupted copy can contain a complete set of old results.
	touch "$rundir/kvm-again.run" || exit 1
	if ! $arg_link -n "$oldrun/." "$rundir"
	then
		echo "Cannot copy from $oldrun to $rundir."
		usage
	fi
	rm -f "$rundir/scenarios" "$rundir/re-run" || exit 1
	cp "$T/scenarios" "$rundir/scenarios" || exit 1
	rm -f "$rundir"/*/{console.log,console.log.diags,console.log.ftrace,Warnings} \
		"$rundir"/*/{qemu_pid,qemu-pid,qemu-retval,qemu-affinity,Make.out.diags} \
		"$rundir"/*/{kvm-test-1-run.sh.out,kvm-test-1-run-qemu.sh.out} \
		"$rundir"/*/build.run "$rundir"/{log,remote-log,kcsan.sum,STOP.1} || exit 1
	touch "$rundir/log"
	echo $scriptname $args | tee -a "$rundir/log"
	printf '%s\n' "$oldrun" > "$rundir/re-run" || exit 1
	# Older builds recorded -s only in the original top-level log.
	if test -f "$oldrun/log" && kvm_silent_make "$oldrun/log"
	then
		echo "Silent kernel build" >> "$rundir/log" || exit 1
	fi
	# An old run can be several levels below res/.
	if test -n "$arg_remote" && ! test -d "$rundir/../../bin"
	then
		$arg_link "$RCUTORTURE/bin" "$rundir/../.." || exit 1
	fi
	if test "`basename "$boot_image"`" != vmlinux
	then
		rm -f "$rundir"/*/vmlinux
	fi
fi

# A copied qemu-cmd may still link to the source run.
while read -r scenario
do
	qemu_cmd_dir="$rundir/$scenario"
	i="$qemu_cmd_dir/qemu-cmd"
	kernel_dir=$(printf '%s\n' "$qemu_cmd_dir" | sed -e 's/\.[0-9]\+$//')
	jitter_dir=$(dirname "$kernel_dir")
	qemu_cmd_tmp=$(mktemp "$qemu_cmd_dir/.qemu-cmd.XXXXXX") || exit 1
	kvm-transform.sh "$kernel_dir/$(basename "$boot_image")" \
		"$qemu_cmd_dir/console.log" "$jitter_dir" "$dur" "$bootargs" \
		< "$i" > "$qemu_cmd_tmp" || exit $?
	if test -n "$arg_remote"
	then
		echo "# TORTURE_KCONFIG_GDB_ARG=''" >> "$qemu_cmd_tmp" || exit 1
	fi
	# Recheck uses qemu-cmd to identify the test that produced the log.
	# An in-place dry run must not relabel an earlier measurement.
	if test -n "$dryrun" && test -n "$inplace" && test -f "$qemu_cmd_dir/console.log"
	then
		cat "$qemu_cmd_tmp" || exit 1
		rm -f "$qemu_cmd_tmp" || exit 1
		qemu_cmd_tmp=
		continue
	fi
	chmod --reference="$i" "$qemu_cmd_tmp" || exit 1
	mv -f "$qemu_cmd_tmp" "$i" || exit 1
	qemu_cmd_tmp=
done < "$T/planned"

awk '
{
	curbatch = "";
	for (i = 2; i <= NF; i++)
		curbatch = curbatch " " $i;
	print "kvm-test-1-run-batch.sh" curbatch;
}' "$T/scenarios" > "$T/runbatches.sh" || exit $?

if test -z "$dryrun"
then
	# Preserve a failed batch's status across later batches and tee.
	set -o pipefail
	( cd "$rundir" && sh -e "$T/runbatches.sh" ) | tee -a "$rundir/log" || exit $?
fi
# An in-place preview must keep any existing pending marker.
if test -z "$inplace" || test -z "$dryrun"
then
	rm -f "$rundir/kvm-again.run" || exit 1
fi
if test -n "$dryrun"
then
	echo ---- Dryrun complete, directory: $rundir | tee -a "$rundir/log"
else
	kvm-end-run-stats.sh "$rundir" "$starttime"
fi
