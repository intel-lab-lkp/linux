#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. $(dirname $0)/functions.sh

MOD_LIVEPATCH=test_klp_livepatch
MOD_RESCHED=test_klp_cond_resched
SUBTEST="${1:-all}"

case "$SUBTEST" in
	all|kthread|usertask|try_to_freeze|kthread_freezable) ;;
	*)
		echo "Usage: $0 [all|kthread|usertask|try_to_freeze|kthread_freezable]" >&2
		exit 1
		;;
esac

setup_config

if ! command -v taskset >/dev/null 2>&1; then
	skip "taskset is not available"
fi

if uname -v | grep -qw PREEMPT_RT ||
   [[ "$(cat /sys/kernel/realtime 2>/dev/null)" == "1" ]]; then
	skip "PREEMPT_RT threaded ktimers preempt SCHED_FIFO spinner"
fi

if grep -qw threadirqs /proc/cmdline 2>/dev/null; then
	skip "threadirqs threaded IRQ handlers preempt SCHED_FIFO spinner"
fi

if [[ -r /sys/module/rcutree/parameters/use_softirq ]]; then
	rcu_softirq=$(cat /sys/module/rcutree/parameters/use_softirq)
	if [[ "$rcu_softirq" == "0" || "$rcu_softirq" == "N" ]]; then
		skip "rcutree.use_softirq=0 wakes per-CPU rcuc kthreads"
	fi
fi

function expand_cpulist() {
	local list="$1" range start end c
	local -a ranges

	[[ -z "$list" ]] && return 0
	IFS=',' read -ra ranges <<< "$list"
	for range in "${ranges[@]}"; do
		start=${range%-*}
		end=${range#*-}
		for ((c = start; c <= end; c++)); do
			echo "$c"
		done
	done
}

USABLE_CPUS=()
affinity_list=$(taskset -cp $$ | awk -F': ' '{print $NF}')
for c in $(expand_cpulist "$affinity_list"); do
	if [[ ! -e "/sys/devices/system/cpu/cpu$c/online" ||
	      "$(cat "/sys/devices/system/cpu/cpu$c/online")" == "1" ]]; then
		USABLE_CPUS+=("$c")
	fi
done

if [[ ${#USABLE_CPUS[@]} -lt 2 ]]; then
	skip "test-cond-resched requires at least 2 online CPUs in affinity mask"
fi

# Pin the test runner (and a userspace busy-loop so global timers such as
# klp_transition_work stay on RUNNER_CPU) to a timer-housekeeping RUNNER_CPU,
# and disable RT bandwidth throttling, the lockup and workqueue watchdogs, and
# the DL fair_server on TARGET_CPU so our SCHED_FIFO spinner remains the sole
# runnable task until klp_send_signals() fires at SIGNALS_TIMEOUT (15s).
RUNNER_CPU=""
TARGET_CPU=""
HK_LIST=""
if [[ -r /sys/devices/system/cpu/housekeeping ]]; then
	HK_LIST=$(tr -d '[:space:]' < /sys/devices/system/cpu/housekeeping)
fi
if [[ -n "$HK_LIST" ]]; then
	declare -A IS_HK=()
	for c in $(expand_cpulist "$HK_LIST"); do
		IS_HK[$c]=1
	done
	for c in "${USABLE_CPUS[@]}"; do
		if [[ -n "${IS_HK[$c]:-}" ]]; then
			RUNNER_CPU=$c
			break
		fi
	done
	if [[ -z "$RUNNER_CPU" ]]; then
		skip "no online housekeeping CPU in affinity mask"
	fi
	for ((i = ${#USABLE_CPUS[@]} - 1; i >= 0; i--)); do
		c=${USABLE_CPUS[$i]}
		if [[ "$c" != "$RUNNER_CPU" ]]; then
			if [[ -z "$TARGET_CPU" || -z "${IS_HK[$c]:-}" ]]; then
				TARGET_CPU=$c
			fi
			[[ -z "${IS_HK[$c]:-}" ]] && break
		fi
	done
else
	RUNNER_CPU=${USABLE_CPUS[0]}
	TARGET_CPU=${USABLE_CPUS[${#USABLE_CPUS[@]}-1]}
fi
FAIR_RUNTIME_FILE="$SYSFS_DEBUG_DIR/sched/fair_server/cpu$TARGET_CPU/runtime"
if [[ ! -w "$FAIR_RUNTIME_FILE" ]]; then
	skip "fair_server debugfs control ($FAIR_RUNTIME_FILE) not available"
fi

taskset -cp "$RUNNER_CPU" $$ >/dev/null

ORIG_RT_RUNTIME=$(sysctl -n kernel.sched_rt_runtime_us)
ORIG_FAIR_RUNTIME=$(cat "$FAIR_RUNTIME_FILE")
ORIG_WATCHDOG=""
if [[ -w /proc/sys/kernel/watchdog ]]; then
	ORIG_WATCHDOG=$(sysctl -n kernel.watchdog)
fi
WQ_WATCHDOG_FILE="/sys/module/workqueue/parameters/watchdog_thresh"
ORIG_WQ_WATCHDOG=""
if [[ -w "$WQ_WATCHDOG_FILE" ]]; then
	ORIG_WQ_WATCHDOG=$(cat "$WQ_WATCHDOG_FILE")
fi
RV_DIR="$SYSFS_TRACING_DIR/rv"
ENABLED_OPID=0
CHANGED_OPID_REACTOR=0
ORIG_OPID_REACTOR=""
USER_SPIN_PID=""
BG_BUSY_PID=""

function cleanup_cond_resched() {
	if [[ -e /proc/test_klp_cond_resched ]]; then
		echo 1 > /proc/test_klp_cond_resched 2>/dev/null || true
	fi
	if [[ -n "$USER_SPIN_PID" ]]; then
		kill "$USER_SPIN_PID" 2>/dev/null || true
		wait "$USER_SPIN_PID" 2>/dev/null || true
	fi
	if [[ -n "$BG_BUSY_PID" ]]; then
		kill "$BG_BUSY_PID" 2>/dev/null || true
		wait "$BG_BUSY_PID" 2>/dev/null || true
	fi
	rmmod $MOD_RESCHED 2>/dev/null || true
	if [[ -e "$SYSFS_KLP_DIR/$MOD_LIVEPATCH" ]]; then
		echo 0 > "$SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled" 2>/dev/null || true
		loop_until '[[ ! -e "$SYSFS_KLP_DIR/$MOD_LIVEPATCH" ]]' || true
	fi
	if [[ -e "/sys/module/$MOD_LIVEPATCH" ]]; then
		loop_until '[[ ! -e "/sys/module/$MOD_LIVEPATCH" ||
			       $(cat "/sys/module/$MOD_LIVEPATCH/refcnt") == "0" ]]' || true
		rmmod $MOD_LIVEPATCH 2>/dev/null || true
	fi
	if [[ "$ENABLED_OPID" -eq 1 ]]; then
		echo "!sched:opid" >> "$RV_DIR/enabled_monitors" 2>/dev/null || true
	fi
	if [[ "$CHANGED_OPID_REACTOR" -eq 1 && -n "$ORIG_OPID_REACTOR" ]]; then
		echo "$ORIG_OPID_REACTOR" \
			> "$RV_DIR/monitors/sched/opid/reactors" 2>/dev/null || true
	fi
	if [[ -n "$ORIG_WQ_WATCHDOG" && "$ORIG_WQ_WATCHDOG" != "0" ]]; then
		echo "$ORIG_WQ_WATCHDOG" > "$WQ_WATCHDOG_FILE" 2>/dev/null || true
	fi
	if [[ -n "$ORIG_WATCHDOG" && "$ORIG_WATCHDOG" != "0" ]]; then
		sysctl -q kernel.watchdog="$ORIG_WATCHDOG" 2>/dev/null || true
	fi
	echo "$ORIG_FAIR_RUNTIME" > "$FAIR_RUNTIME_FILE" 2>/dev/null || true
	sysctl -q kernel.sched_rt_runtime_us="$ORIG_RT_RUNTIME" 2>/dev/null || true
	cleanup
}
trap cleanup_cond_resched EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

sysctl -q kernel.sched_rt_runtime_us=-1
echo 0 > "$FAIR_RUNTIME_FILE"
if [[ -n "$ORIG_WATCHDOG" && "$ORIG_WATCHDOG" != "0" ]]; then
	sysctl -q kernel.watchdog=0
fi
if [[ -n "$ORIG_WQ_WATCHDOG" && "$ORIG_WQ_WATCHDOG" != "0" ]]; then
	echo 0 > "$WQ_WATCHDOG_FILE"
fi

taskset -c "$RUNNER_CPU" bash -c 'while :; do :; done' &
BG_BUSY_PID=$!

if [[ -f "$RV_DIR/available_monitors" ]] &&
   grep -q '^sched:opid$' "$RV_DIR/available_monitors" &&
   [[ -r "$RV_DIR/monitoring_on" ]] &&
   [[ "$(tr -d '\0' < "$RV_DIR/monitoring_on")" == "1" ]] &&
   [[ -r "$RV_DIR/reacting_on" ]] &&
   [[ "$(tr -d '\0' < "$RV_DIR/reacting_on")" == "1" ]] &&
   [[ -w "$RV_DIR/monitors/sched/opid/reactors" ]] &&
   grep -qE '^\[?printk\]?$' "$RV_DIR/monitors/sched/opid/reactors"; then
	ORIG_OPID_REACTOR=$(sed -n 's/^\[\(.*\)\]$/\1/p' \
			    "$RV_DIR/monitors/sched/opid/reactors" 2>/dev/null || true)
	rv_ready=1
	if [[ -n "$ORIG_OPID_REACTOR" && "$ORIG_OPID_REACTOR" != "printk" ]]; then
		if echo printk > "$RV_DIR/monitors/sched/opid/reactors" 2>/dev/null; then
			CHANGED_OPID_REACTOR=1
		else
			rv_ready=0
		fi
	fi
	if [[ "$rv_ready" -eq 1 ]] && ! grep -q '^sched:opid$' "$RV_DIR/enabled_monitors"; then
		echo sched:opid >> "$RV_DIR/enabled_monitors" && ENABLED_OPID=1
	fi
fi

function check_rv_opid() {
	local opid_err

	opid_err=$(dmesg -r | awk -v last="$LAST_DMESG" 'p { print } $0 == last { p = 1 }' |
		   grep 'rv: monitor opid does not allow' || true)
	if [[ -n "$opid_err" ]]; then
		echo -e "not ok\n"
		echo -e "$opid_err\n" >&2
		die "RV sched:opid violation detected during livepatch transition"
	fi
}

function user_spin_started() {
	dmesg -r | awk -v last="$LAST_DMESG" 'p { print } $0 == last { p = 1 }' |
		grep -q "$MOD_RESCHED: user_spin_read: spinning"
}

function run_freezer_subtest() {
	local mode="$1"
	local label="$2"
	local insmod_cmd="% insmod test_modules/$MOD_RESCHED.ko"

	insmod_cmd+=" target_cpu=$TARGET_CPU spawn_kthread=1 mode=$mode"

	start_test "CPU-bound freezable kthread spinning in $label transition"

	load_mod $MOD_RESCHED target_cpu=$TARGET_CPU spawn_kthread=1 mode=$mode
	load_lp $MOD_LIVEPATCH

	if [[ "$(cat /proc/cmdline)" != "$MOD_LIVEPATCH: this has been live patched" ]]; then
		echo -e "FAIL\n\n"
		die "livepatch kselftest(s) failed"
	fi

	disable_lp $MOD_LIVEPATCH
	unload_lp $MOD_LIVEPATCH

	if [[ "$(cat /proc/cmdline)" == "$MOD_LIVEPATCH: this has been live patched" ]]; then
		echo -e "FAIL\n\n"
		die "livepatch kselftest(s) failed"
	fi

	unload_mod $MOD_RESCHED

	check_rv_opid

	check_result "$insmod_cmd
$MOD_RESCHED: cond_resched_kthread_fn: spinning in $label
% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_RESCHED
$MOD_RESCHED: stopped"
}

# Test 1: Verify a sole-runnable CPU-bound freezable kthread spinning in
# try_to_freeze() transitions immediately via klp_try_to_freeze() without
# waiting for klp_send_signals().
if [[ "$SUBTEST" == "all" || "$SUBTEST" == "try_to_freeze" ]]; then
	run_freezer_subtest try_to_freeze "try_to_freeze()"
fi

# Test 2: Verify a sole-runnable CPU-bound freezable kthread spinning in
# kthread_freezable_should_stop() transitions immediately via
# klp_try_to_freeze() without waiting for klp_send_signals().
if [[ "$SUBTEST" == "all" || "$SUBTEST" == "kthread_freezable" ]]; then
	run_freezer_subtest kthread_freezable "kthread_freezable_should_stop()"
fi

# Test 3: Verify a sole-runnable CPU-bound kthread spinning in cond_resched()
# transitions cleanly via klp_send_signals() -> __schedule().
if [[ "$SUBTEST" == "all" || "$SUBTEST" == "kthread" ]]; then
	start_test "CPU-bound kthread spinning in cond_resched() transition"

	load_mod $MOD_RESCHED target_cpu=$TARGET_CPU spawn_kthread=1
	load_lp $MOD_LIVEPATCH

	if [[ "$(cat /proc/cmdline)" != "$MOD_LIVEPATCH: this has been live patched" ]]; then
		echo -e "FAIL\n\n"
		die "livepatch kselftest(s) failed"
	fi

	disable_lp $MOD_LIVEPATCH
	unload_lp $MOD_LIVEPATCH

	if [[ "$(cat /proc/cmdline)" == "$MOD_LIVEPATCH: this has been live patched" ]]; then
		echo -e "FAIL\n\n"
		die "livepatch kselftest(s) failed"
	fi

	unload_mod $MOD_RESCHED

	check_rv_opid

	check_result "% insmod test_modules/$MOD_RESCHED.ko target_cpu=$TARGET_CPU spawn_kthread=1
$MOD_RESCHED: cond_resched_kthread_fn: spinning in cond_resched()
% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: signaling remaining tasks
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_RESCHED
$MOD_RESCHED: stopped"
fi

# Test 4: Verify a normal userspace task (!(PF_KTHREAD | PF_USER_WORKER))
# spinning inside a kernel cond_resched() loop (without checking
# signal_pending()) transitions cleanly via klp_send_signals() -> __schedule().
if [[ "$SUBTEST" == "all" || "$SUBTEST" == "usertask" ]]; then
	start_test "CPU-bound user task spinning in kernel cond_resched() transition"

	load_mod $MOD_RESCHED

	taskset -c "$TARGET_CPU" cat /proc/test_klp_cond_resched >/dev/null &
	USER_SPIN_PID=$!
	loop_until 'user_spin_started' ||
		die "user task failed to enter kernel spin"

	load_lp $MOD_LIVEPATCH

	echo 1 > /proc/test_klp_cond_resched
	wait "$USER_SPIN_PID"
	USER_SPIN_PID=""

	if [[ "$(cat /proc/cmdline)" != "$MOD_LIVEPATCH: this has been live patched" ]]; then
		echo -e "FAIL\n\n"
		die "livepatch kselftest(s) failed"
	fi

	disable_lp $MOD_LIVEPATCH
	unload_lp $MOD_LIVEPATCH

	if [[ "$(cat /proc/cmdline)" == "$MOD_LIVEPATCH: this has been live patched" ]]; then
		echo -e "FAIL\n\n"
		die "livepatch kselftest(s) failed"
	fi

	unload_mod $MOD_RESCHED

	check_rv_opid

	check_result "% insmod test_modules/$MOD_RESCHED.ko
$MOD_RESCHED: user_spin_read: spinning in cond_resched()
% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: signaling remaining tasks
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_RESCHED
$MOD_RESCHED: stopped"
fi

exit 0
