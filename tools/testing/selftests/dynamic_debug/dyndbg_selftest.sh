#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Kselftest for core dynamic_debug query parsing and control-file updates.
#
# Checks semantic invariants directly:
# - Valid queries succeed (write returns 0).
# - Invalid queries fail (write returns non-zero) and emit the expected
#   pr_err() substring to dmesg (when /dev/kmsg is writable).
# - Basic queries on built-in kernel/params.c update only the targeted
#   slice of control and restore the original flags on exit.
# - Numeric classmap module tests (test_dynamic_debug) verify class
#   flags in control and runtime pr_debug() output via do_prints.
#
# Exit codes follow kselftest conventions: 0=PASS, 1=FAIL, 4=SKIP.

set -u

KSFT_PASS=0
KSFT_FAIL=1
KSFT_SKIP=4

DD_VERBOSE="${DD_VERBOSE:-0}"
case "$DD_VERBOSE" in
	''|*[!0-9]*) DD_VERBOSE=0 ;;
esac
VERBOSE_PARAM="/sys/module/dynamic_debug/parameters/verbose"

if [ -t 1 ] && [ -t 2 ]; then
	GREEN='\033[0;32m'
	RED='\033[0;31m'
	YELLOW='\033[0;33m'
	NC='\033[0m'
else
	GREEN=''
	RED=''
	YELLOW=''
	NC=''
fi

PASS_CT=0
FAIL_CT=0
SKIP_CT=0
SEQ_CT=0
CAN_MARK_KMSG=0
CONTROL_FILE=""
LOADED_TEST_MOD=0
MOD_PARAMS_DIR="/sys/module/test_dynamic_debug/parameters"
ORIG_BITS=""
ORIG_LEVEL=""
ORIG_VERBOSE=""
SAVED_PARAMS=""
SAVED_TEST_MOD=""
TMPDIR_DD=""

restore_saved_flags() {
	local file="$1"
	local loc flags

	[ -n "$file" ] && [ -f "$file" ] && \
	[ -n "$CONTROL_FILE" ] && [ -w "$CONTROL_FILE" ] || return 0

	while read -r loc flags; do
		[ -n "$loc" ] && [ -n "$flags" ] || continue
		printf 'file %s =%s\n' "$loc" "$flags" \
			> "$CONTROL_FILE" 2>/dev/null || true
	done < "$file"
}

cleanup() {
	trap '' HUP INT TERM

	if [ "$LOADED_TEST_MOD" -eq 1 ] && \
	   [ -e /sys/module/test_dynamic_debug/refcnt ]; then
		rmmod test_dynamic_debug 2>/dev/null || true
	else
		if [ -n "$ORIG_BITS" ] && \
		   [ -w "$MOD_PARAMS_DIR/p_disjoint_bits" ]; then
			printf '%s\n' "$ORIG_BITS" \
				> "$MOD_PARAMS_DIR/p_disjoint_bits" 2>/dev/null || true
		fi
		if [ -n "$ORIG_LEVEL" ] && \
		   [ -w "$MOD_PARAMS_DIR/p_level_num" ]; then
			printf '%s\n' "$ORIG_LEVEL" \
				> "$MOD_PARAMS_DIR/p_level_num" 2>/dev/null || true
		fi
		restore_saved_flags "$SAVED_TEST_MOD"
	fi
	restore_saved_flags "$SAVED_PARAMS"
	if [ -n "$ORIG_VERBOSE" ] && [ -w "$VERBOSE_PARAM" ]; then
		printf '%s\n' "$ORIG_VERBOSE" > "$VERBOSE_PARAM" 2>/dev/null || true
	fi
	if [ -n "$TMPDIR_DD" ] && [ -d "$TMPDIR_DD" ]; then
		rm -rf "$TMPDIR_DD"
	fi
}

pass() {
	PASS_CT=$((PASS_CT + 1))
	if [ "$DD_VERBOSE" -ge 1 ]; then
		printf "${GREEN}PASS${NC}: %s\n" "$1"
	fi
}

fail() {
	FAIL_CT=$((FAIL_CT + 1))
	printf "${RED}FAIL${NC}: %s\n" "$1" >&2
}

skip() {
	SKIP_CT=$((SKIP_CT + 1))
	printf "${YELLOW}SKIP${NC}: %s\n" "$1"
}

check_prereqs() {
	local tool

	for tool in awk diff dmesg grep mktemp mv rm sort tr; do
		if ! command -v "$tool" >/dev/null 2>&1; then
			echo "SKIP: missing required tool '$tool'"
			exit "$KSFT_SKIP"
		fi
	done

	if [ -e /proc/dynamic_debug/control ]; then
		CONTROL_FILE="/proc/dynamic_debug/control"
	elif [ -e /sys/kernel/debug/dynamic_debug/control ]; then
		CONTROL_FILE="/sys/kernel/debug/dynamic_debug/control"
	else
		echo "SKIP: dynamic_debug control file not found"
		exit "$KSFT_SKIP"
	fi

	if [ ! -r "$CONTROL_FILE" ] || [ ! -w "$CONTROL_FILE" ]; then
		echo "SKIP: $CONTROL_FILE is not readable/writable (need root?)"
		exit "$KSFT_SKIP"
	fi

	if ! dmesg >/dev/null 2>&1; then
		echo "SKIP: dmesg is not readable (dmesg_restrict?)"
		exit "$KSFT_SKIP"
	fi

	trap cleanup EXIT
	trap 'exit 129' HUP
	trap 'exit 130' INT
	trap 'exit 143' TERM
	TMPDIR_DD=$(mktemp -d) || {
		echo "FAIL: mktemp -d failed" >&2
		exit "$KSFT_FAIL"
	}

	# devkmsg_open() returns -EPERM when printk.devkmsg=off (and
	# /proc/sys/kernel/printk_devkmsg may be absent), so probe directly.
	if [ -w /dev/kmsg ] && \
	   printf '<6>DYNDBG_TEST_PROBE_%s\n' "$$" > /dev/kmsg 2>/dev/null; then
		CAN_MARK_KMSG=1
	fi

	if [ -r "$VERBOSE_PARAM" ] && [ -w "$VERBOSE_PARAM" ]; then
		ORIG_VERBOSE=$(<"$VERBOSE_PARAM")
	fi
}

write_query() {
	printf '%s\n' "$1" > "$CONTROL_FILE" 2>/dev/null
}

# Verify a valid query writes cleanly (exit 0).
dd_ok() {
	local query="$1"
	local label="${2:-$query}"

	if write_query "$query"; then
		pass "ok: $label"
	else
		fail "ok: expected success for '$query'"
	fi
}

# Emit dmesg lines strictly between start and end markers.
# Returns non-zero if either marker is missing (e.g. ring buffer wrapped).
dmesg_slice() {
	local start_mark="$1"
	local end_mark="$2"
	local filt="${3:-}"

	dmesg | awk -v s="$start_mark" -v e="$end_mark" -v f="$filt" '
		index($0, s) { on = 1; seen_s = 1; next }
		index($0, e) { on = 0; seen_e = 1; next }
		on && (f == "" || index($0, f)) { print }
		END { exit !(seen_s && seen_e) }
	'
}

# Verify an invalid query fails and emits the expected pr_err() substring.
dd_err() {
	local query="$1"
	local expect="$2"
	local start_mark end_mark slice rc mark_ok=0

	SEQ_CT=$((SEQ_CT + 1))
	start_mark="DYNDBG_TEST_START_${$}_${SEQ_CT}"
	end_mark="DYNDBG_TEST_END_${$}_${SEQ_CT}"

	if [ "$CAN_MARK_KMSG" -eq 1 ] && \
	   printf '<6>%s\n' "$start_mark" > /dev/kmsg 2>/dev/null; then
		mark_ok=1
	fi

	write_query "$query"
	rc=$?

	if [ "$rc" -eq 0 ]; then
		if [ "$mark_ok" -eq 1 ]; then
			printf '<6>%s\n' "$end_mark" > /dev/kmsg 2>/dev/null || true
		fi
		fail "err: expected failure for '$query' (got exit 0)"
		return
	fi

	if [ "$mark_ok" -ne 1 ] || \
	   ! printf '<6>%s\n' "$end_mark" > /dev/kmsg 2>/dev/null; then
		skip "err(no-kmsg): $expect"
		return
	fi
	if ! slice=$(dmesg_slice "$start_mark" "$end_mark" "dyndbg:"); then
		skip "err(lost-kmsg-marker): $expect"
		return
	fi

	if printf '%s\n' "$slice" | grep -Fq -- "$expect"; then
		pass "err: '$expect'"
	else
		fail "err: '$query' missing '$expect' in dmesg (got: $slice)"
	fi
}

ft_grammar_ok() {
	dd_ok "module foo +_" "module keyword"
	dd_ok "func bar +_" "func keyword"
	dd_ok "file baz.c +_" "file keyword"
	dd_ok "format \"hello world\" +_" "quoted format"
	dd_ok "line 10-20 +_" "line range"
	dd_ok "file foo.c:10 +_" "file:line spec"
	dd_ok "file foo.c:10-20 +_" "file:line-range spec"
	dd_ok "file foo.c:bar +_" "file:func spec"
	dd_ok "module foo file bar.c func baz +_" "combined specifiers"
}

ft_grammar_errs() {
	# Keep verbose quiet during expected errors; pr_err() still fires.
	if [ -n "$ORIG_VERBOSE" ] && [ -w "$VERBOSE_PARAM" ]; then
		printf '0\n' > "$VERBOSE_PARAM" 2>/dev/null || true
	fi

	dd_err 'module foo format "unclosed +p' "unclosed quote"
	dd_err "module foo unknown_kw val +p" "unknown keyword"
	dd_err "module foo %pm" "bad flag-op %"
	dd_err "module foo +pfmH" "unknown flag 'H'"
	dd_err "module foo +x" "unknown flag 'x'"
	dd_err "w1 w2 w3 w4 w5 w6 w7 w8 w9 w10" "too many words"
	dd_err "func w2 w3 w4 +p" "unknown keyword"
	dd_err "module foo line =_" "expecting pairs"
	dd_err "func foo func bar =_" "overridden by bar"
	dd_err "file foo.c file bar.c =_" "overridden by bar.c"
	dd_err "module foo module baz =_" "overridden by baz"
	dd_err "format foo format bar =_" "overridden by bar"
	dd_err "line 10 line 20 +l" "line used 2x"
	dd_err "line 10a +pl" "bad line-number: 10a"
	dd_err "line 100-10 +pf" "last-line:10 < 1st-line:100"
	dd_err "func foo file bar.c:f_bar =_" "overridden by f_bar"
	dd_err "file bar.c:100-10 +pf" "last-line:10 < 1st-line:100"
	dd_err "file bar.c:10a +pl" "bad line-number: 10a"
	dd_err "line 10-20 file bar.c:30 +pl" "line used 2x"

	if [ -n "$ORIG_VERBOSE" ] && [ -w "$VERBOSE_PARAM" ]; then
		printf '%s\n' "$ORIG_VERBOSE" > "$VERBOSE_PARAM" 2>/dev/null || true
	fi
}

check_flags() {
	local label="$1"
	local expect="$2"
	local actual

	actual=$(awk -F' ' '$1 ~ /^kernel\/params\.c:/ {
		print $3
	}' "$CONTROL_FILE" | sort -u | tr '\n' ' ')
	if [ "$actual" = "$expect " ]; then
		pass "flags: $label ($expect)"
	else
		fail "flags: $label expected '$expect', got '${actual% }'"
	fi
}

check_outside_unchanged() {
	local before="$1"
	local after="$2"
	local label="$3"
	local diff_out

	if diff_out=$(diff -u "$before" "$after"); then
		pass "isolated: $label"
	else
		fail "isolated: $label modified sites outside kernel/params.c"
		printf '%s\n' "$diff_out" >&2
	fi
}

ft_builtin_queries() {
	local out_before out_after

	if ! grep -q '^kernel/params\.c:' "$CONTROL_FILE"; then
		skip "ft_builtin_queries (no built-in kernel/params.c sites)"
		return
	fi

	local saved_tmp="$TMPDIR_DD/saved_params.tmp"
	if ! awk '{
		if ($1 ~ /^kernel\/params\.c:/) {
			sub(/^=/, "", $3)
			print $1, $3
		}
	}' "$CONTROL_FILE" > "$saved_tmp" || \
	   ! mv "$saved_tmp" "$TMPDIR_DD/saved_params" || \
	   [ ! -s "$TMPDIR_DD/saved_params" ]; then
		fail "ft_builtin_queries: failed to back up kernel/params.c flags"
		return
	fi
	SAVED_PARAMS="$TMPDIR_DD/saved_params"

	out_before="$TMPDIR_DD/outside_before"
	out_after="$TMPDIR_DD/outside_after"
	if ! awk '$1 !~ /^kernel\/params\.c:/' "$CONTROL_FILE" > "$out_before"; then
		fail "ft_builtin_queries: failed to snapshot control before test"
		return
	fi

	dd_ok "file kernel/params.c =_" "clear kernel/params.c"
	check_flags "cleared" "=_"

	dd_ok "file kernel/params.c =p" "set =p"
	check_flags "=p" "=p"

	dd_ok "file kernel/params.c +lfmt" "add +lfmt"
	check_flags "+lfmt" "=pmflt"

	dd_ok "file kernel/params.c -lfmt" "remove -lfmt"
	check_flags "-lfmt" "=p"

	dd_ok "file kernel/params.c =_" "reset =_"
	check_flags "reset" "=_"

	if ! awk '$1 !~ /^kernel\/params\.c:/' "$CONTROL_FILE" > "$out_after"; then
		fail "ft_builtin_queries: failed to snapshot control after test"
		return
	fi
	check_outside_unchanged "$out_before" "$out_after" "kernel/params.c"
}

check_class_flags() {
	local cls="$1"
	local expect="$2"
	local actual

	actual=$(awk -v c="class:$cls" '
		$2 ~ /^\[test_dynamic_debug\]/ && $NF == c { print $3 }
	' "$CONTROL_FILE" | sort -u | tr '\n' ' ')
	if [ "$actual" = "$expect " ]; then
		pass "class $cls flags ($expect)"
	else
		fail "class $cls expected '$expect', got '${actual% }'"
	fi
}

check_do_prints() {
	local params_dir="$1"
	local label="$2"
	local expect_on="$3"
	local expect_off="$4"
	local start_mark end_mark slice msg

	if [ "$CAN_MARK_KMSG" -ne 1 ] || [ ! -w "$params_dir/do_prints" ]; then
		skip "do_prints: $label (/dev/kmsg or do_prints unavailable)"
		return
	fi

	SEQ_CT=$((SEQ_CT + 1))
	start_mark="DYNDBG_TEST_START_${$}_${SEQ_CT}"
	end_mark="DYNDBG_TEST_END_${$}_${SEQ_CT}"

	if ! printf '<6>%s\n' "$start_mark" > /dev/kmsg 2>/dev/null; then
		skip "do_prints: $label (/dev/kmsg write failed)"
		return
	fi

	if ! printf '1\n' > "$params_dir/do_prints" 2>/dev/null; then
		fail "do_prints ($label): write failed"
		return
	fi

	if ! printf '<6>%s\n' "$end_mark" > /dev/kmsg 2>/dev/null; then
		skip "do_prints: $label (/dev/kmsg end marker failed)"
		return
	fi

	if ! slice=$(dmesg_slice "$start_mark" "$end_mark"); then
		skip "do_prints: $label (lost kmsg markers)"
		return
	fi

	for msg in $expect_on; do
		if printf '%s\n' "$slice" | grep -F -- "test_dd:" | \
		   grep -Fq -- "$msg msg"; then
			pass "pr_debug on ($label): $msg"
		else
			fail "pr_debug on ($label): missing '$msg msg'"
		fi
	done

	for msg in $expect_off; do
		if printf '%s\n' "$slice" | grep -F -- "test_dd:" | \
		   grep -Fq -- "$msg msg"; then
			fail "pr_debug off ($label): unexpected '$msg msg'"
		else
			pass "pr_debug off ($label): $msg"
		fi
	done
}

ft_test_module() {
	if [ ! -d "$MOD_PARAMS_DIR" ]; then
		if [ ! -e /proc/modules ] || \
		   ! command -v modprobe >/dev/null 2>&1 || \
		   ! command -v rmmod >/dev/null 2>&1; then
			skip "ft_test_module (no module support)"
			return
		fi
		trap '' HUP INT TERM
		if ! modprobe -q test_dynamic_debug 2>/dev/null; then
			trap 'exit 129' HUP
			trap 'exit 130' INT
			trap 'exit 143' TERM
			skip "ft_test_module (test_dynamic_debug unavailable)"
			return
		fi
		if [ -e /sys/module/test_dynamic_debug/refcnt ]; then
			LOADED_TEST_MOD=1
		fi
		trap 'exit 129' HUP
		trap 'exit 130' INT
		trap 'exit 143' TERM
	fi

	if [ ! -w "$MOD_PARAMS_DIR/p_disjoint_bits" ] || \
	   [ ! -w "$MOD_PARAMS_DIR/p_level_num" ]; then
		skip "ft_test_module (numeric classmap params missing)"
		return
	fi

	if [ "$LOADED_TEST_MOD" -eq 0 ]; then
		local saved_tmp="$TMPDIR_DD/saved_test_mod.tmp"
		[ -r "$MOD_PARAMS_DIR/p_disjoint_bits" ] && \
			ORIG_BITS=$(<"$MOD_PARAMS_DIR/p_disjoint_bits")
		[ -r "$MOD_PARAMS_DIR/p_level_num" ] && \
			ORIG_LEVEL=$(<"$MOD_PARAMS_DIR/p_level_num")
		if awk '$2 ~ /^\[test_dynamic_debug\]/ &&
			$NF ~ /^class:(D2_CORE|D2_DRIVER|D2_KMS|V1|V2|V3)$/ {
			sub(/^=/, "", $3)
			print $1, $3
		}' "$CONTROL_FILE" > "$saved_tmp" && \
		   mv "$saved_tmp" "$TMPDIR_DD/saved_test_mod"; then
			SAVED_TEST_MOD="$TMPDIR_DD/saved_test_mod"
		fi
	fi

	if ! printf '0x3\n' > "$MOD_PARAMS_DIR/p_disjoint_bits" 2>/dev/null; then
		fail "write p_disjoint_bits=0x3 failed"
		return
	fi
	check_class_flags "D2_CORE" "=p"
	check_class_flags "D2_DRIVER" "=p"
	check_class_flags "D2_KMS" "=_"
	check_do_prints "$MOD_PARAMS_DIR" "bits=0x3" "D2_CORE D2_DRIVER" "D2_KMS"

	if ! printf '0\n' > "$MOD_PARAMS_DIR/p_disjoint_bits" 2>/dev/null; then
		fail "write p_disjoint_bits=0 failed"
		return
	fi
	check_class_flags "D2_CORE" "=_"
	check_class_flags "D2_DRIVER" "=_"

	if ! printf '3\n' > "$MOD_PARAMS_DIR/p_level_num" 2>/dev/null; then
		fail "write p_level_num=3 failed"
		return
	fi
	check_class_flags "V1" "=p"
	check_class_flags "V2" "=p"
	check_class_flags "V3" "=_"
	check_do_prints "$MOD_PARAMS_DIR" "level=3" "V1 V2" "V3"

	if ! printf '0\n' > "$MOD_PARAMS_DIR/p_level_num" 2>/dev/null; then
		fail "write p_level_num=0 failed"
		return
	fi
	check_class_flags "V1" "=_"
	check_class_flags "V2" "=_"
}

check_prereqs
ft_grammar_ok
ft_grammar_errs
ft_builtin_queries
ft_test_module

echo "dynamic_debug selftest: pass=$PASS_CT fail=$FAIL_CT skip=$SKIP_CT"
if [ "$FAIL_CT" -ne 0 ]; then
	exit "$KSFT_FAIL"
fi
if [ "$PASS_CT" -eq 0 ] && [ "$SKIP_CT" -ne 0 ]; then
	exit "$KSFT_SKIP"
fi
exit "$KSFT_PASS"
