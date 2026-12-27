# SPDX-License-Identifier: GPL-2.0-only
#
# Build temporary torture results and check script output without a guest.
# Usage: Source from the KVM test scripts, from the kernel root.
#
# Author: Kunwu Chan <kunwu.chan@gmail.com>

export LC_ALL=C
bin=tools/testing/selftests/rcutorture/bin
tmp=$(mktemp -d)
export TMPDIR="$tmp"
trap 'rm -rf "$tmp"' EXIT
ok='hazptr-torture:--- End of test: SUCCESS: nreaders=4 nwriters=1'
n=0
failed=0

# Run the real scripts with selected tools replaced in a private tree.
setup_tree ()
{
	testbin="$tmp/$bin"
	mkdir -p "$testbin"
	cp "$bin"/*.sh "$testbin/"
	ln -s "$PWD/$bin/../configs" "$testbin/../configs"
}

# Use "success" for a valid console and "-" to omit a status or console.
scenario ()
{
	local rd="$tmp/$1" d="$tmp/$1/PREEMPT" flag

	mkdir -p "$d"
	echo 'kvm.sh --torture hazptr' > "$rd/log"
	echo hazptr > "$rd/torture_suite"
	echo '1. PREEMPT' > "$rd/scenarios"
	touch "$d"/{Make.defconfig.out,.config,ConfigFragment,ConfigFragment.input}
	touch "$d"/{builtkernel,vmlinux,bzImage,qemu-output}
	echo ' CC kernel/rcu/hazptrtorture.o' > "$d/Make.out"
	echo 'qemu-system-x86_64 -kernel bzImage -serial file:console.log -append "quiet"' \
		> "$d/qemu-cmd"
	test "$2" = - || echo "$2" > "$d/qemu-retval"
	case "$3" in
	-) ;;
	success) echo "$ok" > "$d/console.log" ;;
	*) printf '%s' "$3" > "$d/console.log" ;;
	esac
	shift 3
	for flag
	do
		case "$flag" in
		buildonly)
			echo 'kvm.sh --torture hazptr --buildonly' > "$rd/log"
			touch "$d/buildonly"
			;;
		rerun) touch "$rd/re-run" ;;
		nocmd) rm "$d/qemu-cmd" ;;
		*) touch "$d/$flag" ;;
		esac
	done
}

# Record a failure without skipping the remaining checks.
expect ()
{
	local title="$1"

	shift
	n=$((n + 1))
	if "$@"
	then
		echo "ok $n - $title"
	else
		echo "not ok $n - $title"
		failed=1
	fi
}

check_status ()
{
	local title="$1" want="$2" rc=0

	shift 2
	"$@" > "$tmp/check.log" 2>&1 || rc=$?
	if test "$rc" = 3 && test "$1" = "$bin/kvm-recheck.sh" &&
	   ! grep -q 'Summary: ' "$tmp/check.log"
	then
		rc="3 without a summary"
	fi
	expect "$title" test "$rc" = "$want"
	if test "$rc" != "$want"
	then
		echo "# Expected $want, got $rc"
		sed 's/^/# /' "$tmp/check.log"
	fi
}

check ()
{
	check_status "$1" "$2" "$bin/kvm-recheck.sh" "${@:3}"
}

check_scale ()
{
	local p99

	check "$1 exit status" "$2" "$4"
	p99=$(sed -n 's/^99th percentile grace-period duration: //p' "$tmp/check.log")
	expect "$1 percentiles" test "$p99" = "$3"
}

finish ()
{
	echo "1..$n"
	exit "$failed"
}
