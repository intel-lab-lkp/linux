#!/bin/bash
# SPDX-License-Identifier: GPL-2.0+
#
# Run and check the intentional KASAN callback enqueue-stack tests.
#
# Authors: Kunwu Chan <kunwu.chan@gmail.com>

scriptname=$0
RCUTORTURE="$(pwd)/tools/testing/selftests/rcutorture"; export RCUTORTURE
PATH=${RCUTORTURE}/bin:$PATH; export PATH
. functions.sh

usage () {
	echo "Usage: $scriptname [ --datestamp string ] [ --duration time ]"
	echo "       [ --configs \"existing scenario list\" ]"
	echo "       $scriptname --check results-directory"
	exit 1
}

ds="$(date +%Y.%m.%d-%H.%M.%S)-kasan-aux"
duration=30s
configs="TREE03 TASKS01 TRACE01 SRCU-P"
if test "$(uname -m)" != aarch64
then
	configs="$configs TINY01 SRCU-T"
fi
checkdir=
while test $# -gt 0
do
	case "$1" in
	--check)
		checkarg --check "(results directory)" "$#" "$2" '.' '^--'
		checkdir=$2
		shift
		;;
	--configs)
		checkarg --configs "(scenario list)" "$#" "$2" '^[^/.a-z]\+$' '^--'
		configs=$2
		shift
		;;
	--datestamp)
		checkarg --datestamp "(relative pathname)" "$#" "$2" '^[a-zA-Z0-9._/-]*$' '^--'
		ds=$2
		shift
		;;
	--duration)
		checkarg --duration "(time)" "$#" "$2" '^[0-9][0-9]*[smhd]\?$' '^--'
		duration=$2
		shift
		;;
	"")
		;;
	*)
		usage
		;;
	esac
	shift
done

T="$(mktemp -d "${TMPDIR-/tmp}/kasan-aux.sh.XXXXXX")" || exit 1
trap 'rm -rf "$T"' EXIT
nsupported=0

# Keep raw logs intact and let the ordinary recheck handle the verified output.
check_results () {
	local rundir config dir copy flavor f configs
	local work="$T/results"

	rundir=$(cd "$1" && pwd) || return 1
	if ! test -s "$rundir/batches" || ! test -r "$rundir/log"
	then
		echo "$rundir: missing batches or log"
		return 1
	fi
	configs=$(awk '!/^#/ { print $2 }' "$rundir/batches")
	if test -z "$configs"
	then
		echo "$rundir: empty scenario list"
		return 1
	fi
	mkdir "$work" || return 1
	ln -s "$rundir/log" "$work/log" || return 1
	echo rcu > "$work/torture_suite"
	if test -f "$rundir/re-run"
	then
		ln -s "$rundir/re-run" "$work/re-run" || return 1
	fi
	for config in $configs
	do
		dir="$rundir/$config"
		copy="$work/$config"
		mkdir "$copy" || return 1
		# Link inputs only, so recheck cannot overwrite saved diagnostics.
		for f in .config ConfigFragment ConfigFragment.input Make.defconfig.out Make.out qemu-cmd qemu-retval
		do
			if ! test -r "$dir/$f"
			then
				echo "$config: missing $f"
				return 1
			fi
			ln -s "$dir/$f" "$copy/$f" || return 1
		done
		for f in Make.oldconfig.err Warnings vmlinux vmlinux.xz
		do
			ln -s "$dir/$f" "$copy/$f" || return 1
		done
		if ! grep -q '^CONFIG_KASAN_GENERIC=y$' "$dir/.config" ||
		   test "$(cat "$dir/qemu-retval")" != 0
		then
			echo "$config: Generic KASAN required and QEMU must exit normally"
			return 1
		fi
		# kvm.sh saves a single QEMU command with a double-quoted -append string.
		# Read it once, retaining the last flavor parameter, as the kernel does.
		if ! flavor=$(awk '
			BEGIN { flavor = "rcu"; }
			/^[[:space:]]*(#|$)/ { next; }
			{
				if (++commands != 1 ||
				    !match($0, /(^|[[:space:]])-append[[:space:]]+"/))
					exit 1;
				args = substr($0, RSTART + RLENGTH);
				if (!sub(/"[^"]*$/, "", args))
					exit 1;
				# Only the plain kvm.sh-generated format is supported.
				if (args ~ /\\/)
					exit 1;
				# Keep quoted kernel parameter values together.
				while (args ~ /[^[:space:]]/) {
					sub(/^[[:space:]]+/, "", args);
					if (!match(args, /^([^"[:space:]]|"[^"]*")+/))
						exit 1;
					word = substr(args, 1, RLENGTH);
					args = substr(args, RLENGTH + 1);
					if (args !~ /^([[:space:]]|$)/)
						exit 1;
					whole_quote = sub(/^"/, "", word);
					equals = index(word, "=");
					param = equals ? substr(word, 1, equals - 1) : word;
					value = equals ? substr(word, equals + 1) : "";
					value_quote = sub(/^"/, "", value);
					if (whole_quote || value_quote) {
						if (equals)
							sub(/"$/, "", value);
						else
							sub(/"$/, "", param);
					}
					if (param == "--" && !equals)
						break;
					gsub(/-/, "_", param);
					if (param == "rcutorture.torture_type")
						flavor = value;
					if (param == "kasan_multi_shot")
						multi_shot = 1;
				}
				valid = 1;
			}
		END {
			if (!valid || commands != 1 || !multi_shot ||
			    (flavor !~ /^(rcu|srcu|srcud|tasks|tasks-tracing)$/ &&
			     flavor !~ /^(tasks-rude|busted|trivial(-preempt)?)$/))
				exit 1;
			print flavor;
		}' "$dir/qemu-cmd")
		then
			echo "$config: invalid saved boot arguments or missing kasan_multi_shot"
			return 1
		fi
		case "$flavor" in
		rcu|srcu|srcud|tasks|tasks-tracing)
			nsupported=$((nsupported+1))
			;;
		esac
		if ! TMPDIR="$T" kasan-aux-check.sh "$dir/console.log" "$flavor" > "$copy/console.log"
		then
			return 1
		fi
		# kvm-recheck.sh does not propagate parse-build.sh exit status.
		TMPDIR="$T" parse-build.sh "$dir/Make.out" "$config" || return 1
	done
	if ! TMPDIR="$T" kvm-recheck.sh "$work" 2> "$T/recheck.err" || test -s "$T/recheck.err"
	then
		cat "$T/recheck.err"
		return 1
	fi
	echo "Summary: KASAN aux-stack checks passed"
}

if test -n "$checkdir"
then
	check_results "$checkdir"
	exit $?
fi

rundir="$RCUTORTURE/res/$ds"
if test -e "$rundir"
then
	echo "Results directory already exists: $rundir"
	exit 1
fi
kvm.sh --allcpus --kasan --kconfig "CONFIG_KASAN_GENERIC=y" \
	--configs "$configs" --duration "$duration" --trust-make \
	--bootargs "rcutorture.kasan_debug=1 rcutorture.object_debug=0 kasan_multi_shot" \
	--datestamp "$ds"
ret=$?
err=0
if ! check_results "$rundir" > "$T/check.out" 2>&1
then
	err=1
fi
# Scenarios with callback operations produce the intentional reports, so
# kvm.sh must report them as runtime errors.  Skip-only selections exit 0.
if test "$nsupported" -gt 0
then
	expected=3
else
	expected=0
fi
if test "$ret" -ne "$expected"
then
	echo "Expected kvm.sh exit status $expected, got $ret"
	err=1
fi
cat "$T/check.out"
if test -d "$rundir"
then
	cat "$T/check.out" >> "$rundir/log"
fi
exit "$err"
