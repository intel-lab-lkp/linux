#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (c) 2026 Meta Platforms, Inc. and affiliates.

. $(dirname $0)/functions.sh

MOD_TARGET=test_klp_cold_mod
MOD_LIVEPATCH=test_klp_cold_patch
MOD_LIVEPATCH2=test_klp_cold_patch2
MOD_REPLACE=test_klp_atomic_replace

setup_config

# Compilers can move the cold blocks of a function into a separate
# "<name>.cold" part, which the function enters with a jump, not a call.
# A task sleeping in a call made from the .cold part has no return address
# inside the function itself.  So the livepatch names the .cold parts of
# the old and the new function in a stack_only function, which klp-build
# does automatically, and the transition waits for tasks in them.
#
# On x86, GCC moves the paths that call a cold function into a .cold part.
# GCC 8 calls the part "<name>.cold.<N>", so it must be GCC 9 or newer.
# Clang only splits functions when it has a profile, so the test modules
# give it a basic block sections list instead.

for mod in $MOD_TARGET $MOD_LIVEPATCH $MOD_LIVEPATCH2 $MOD_REPLACE; do
	[[ -f "test_modules/$mod.ko" ]] ||
		die "Can't find \"test_modules/$mod.ko\", try \"make\""
done

# Look for the exact symbol name.  The livepatch module refers to the .cold
# part of its new function by name even when there is none, so check the
# target module, which is built the same way.  If the livepatch module has
# no .cold part anyway, it fails to load.
tr '\0' '\n' < "test_modules/$MOD_TARGET.ko" | grep -qxF "test_klp_cold_func.cold" ||
	skip "test functions have no .cold part, this needs GCC 9 or newer on x86, or clang"

# release_worker() - let the worker leave the .cold part
function release_worker() {
	log "% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition"
	echo 0 > "/sys/module/$MOD_TARGET/parameters/block_transition"
}

# call_again() - let a second worker call test_klp_cold_func() and sleep in
#	the same way
function call_again() {
	log "% echo 1 > /sys/module/$MOD_TARGET/parameters/call_again"
	echo 1 > "/sys/module/$MOD_TARGET/parameters/call_again"
}

# release_again() - let the second worker leave the .cold part
function release_again() {
	log "% echo 0 > /sys/module/$MOD_TARGET/parameters/call_again"
	echo 0 > "/sys/module/$MOD_TARGET/parameters/call_again"
}

# check_transition_blocked(modname) - the transition must wait for the
#	worker while it sleeps in a .cold part.  Give the kernel 3 seconds,
#	so it retries the transition a few times.
#	modname - livepatch in transition
function check_transition_blocked() {
	local transition="$SYSFS_KLP_DIR/$1/transition"
	local i

	for i in $(seq 30); do
		if [[ "$(cat "$transition" 2>/dev/null)" != "1" ]]; then
			release_worker
			echo 0 > "/sys/module/$MOD_TARGET/parameters/call_again"
			die "transition finished while a task was sleeping in a .cold part"
		fi
		sleep .1
	done
}


# A task sleeps in the .cold part of the function being patched:
#
# - Load the target module.  Its worker calls test_klp_cold_func() and
#   sleeps in a call made from test_klp_cold_func.cold.
#
# - Load the livepatch.  The patching transition waits for the worker.
#
# - Release the worker, and the transition completes.

start_test "patch a function while a task sleeps in its .cold part"

load_mod $MOD_TARGET block_transition=Y
load_lp_nowait $MOD_LIVEPATCH
check_transition_blocked $MOD_LIVEPATCH
release_worker
loop_until 'grep -q '^0$' $SYSFS_KLP_DIR/$MOD_LIVEPATCH/transition' ||
	die "failed to complete transition"
disable_lp $MOD_LIVEPATCH
unload_lp $MOD_LIVEPATCH
unload_mod $MOD_TARGET

check_result "% insmod test_modules/$MOD_TARGET.ko block_transition=Y
$MOD_TARGET: ${MOD_TARGET}_init
$MOD_TARGET: test_klp_cold_wait enter
% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition
$MOD_TARGET: test_klp_cold_wait exit
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_TARGET
$MOD_TARGET: ${MOD_TARGET}_exit"


# A task sleeps in the .cold part of the new function, in the livepatch
# module:
#
# - Load the livepatch, then the target module.  The worker calls the
#   new function and sleeps in a call made from
#   livepatch_test_klp_cold_func.cold.
#
# - Disable the livepatch.  The unpatching transition waits for the
#   worker.  If it didn't, the livepatch module could be removed while
#   the worker still has a return address into it.
#
# - Release the worker, and the transition completes.

start_test "unpatch a function while a task sleeps in the new function's .cold part"

load_lp $MOD_LIVEPATCH
load_mod $MOD_TARGET block_transition=Y
log "% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled"
echo 0 > "$SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled" || {
	release_worker
	die "failed to disable livepatch $MOD_LIVEPATCH"
}
check_transition_blocked $MOD_LIVEPATCH
release_worker
loop_until '[[ ! -e "$SYSFS_KLP_DIR/$MOD_LIVEPATCH" ]]' ||
	die "failed to disable livepatch $MOD_LIVEPATCH"
unload_lp $MOD_LIVEPATCH
unload_mod $MOD_TARGET

check_result "% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% insmod test_modules/$MOD_TARGET.ko block_transition=Y
livepatch: applying patch '$MOD_LIVEPATCH' to loading module '$MOD_TARGET'
$MOD_TARGET: ${MOD_TARGET}_init
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait enter
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait exit
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_TARGET
$MOD_TARGET: ${MOD_TARGET}_exit"


# A task sleeps in the .cold part of the new function of a livepatch,
# which an atomic replace livepatch replaces:
#
# - Load the livepatch, then the target module.  The worker sleeps in a
#   call made from livepatch_test_klp_cold_func.cold.
#
# - Load an atomic replace livepatch, which doesn't patch the target
#   module.  Its transition waits for the worker, as the replaced
#   livepatch, and its module, go away when it completes.
#
# - Release the worker, and the transition completes.

start_test "replace a livepatch while a task sleeps in its new function's .cold part"

load_lp $MOD_LIVEPATCH
load_mod $MOD_TARGET block_transition=Y
load_lp_nowait $MOD_REPLACE replace=1
check_transition_blocked $MOD_REPLACE
release_worker
loop_until 'grep -q '^0$' $SYSFS_KLP_DIR/$MOD_REPLACE/transition' ||
	die "failed to complete transition"
loop_until '[[ ! -e "$SYSFS_KLP_DIR/$MOD_LIVEPATCH" ]]' ||
	die "replaced livepatch $MOD_LIVEPATCH wasn't removed"
unload_lp $MOD_LIVEPATCH
disable_lp $MOD_REPLACE
unload_lp $MOD_REPLACE
unload_mod $MOD_TARGET

check_result "% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% insmod test_modules/$MOD_TARGET.ko block_transition=Y
livepatch: applying patch '$MOD_LIVEPATCH' to loading module '$MOD_TARGET'
$MOD_TARGET: ${MOD_TARGET}_init
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait enter
% insmod test_modules/$MOD_REPLACE.ko replace=1
livepatch: enabling patch '$MOD_REPLACE'
livepatch: '$MOD_REPLACE': initializing patching transition
livepatch: '$MOD_REPLACE': starting patching transition
% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait exit
livepatch: '$MOD_REPLACE': completing patching transition
livepatch: '$MOD_REPLACE': patching complete
% rmmod $MOD_LIVEPATCH
% echo 0 > $SYSFS_KLP_DIR/$MOD_REPLACE/enabled
livepatch: '$MOD_REPLACE': initializing unpatching transition
livepatch: '$MOD_REPLACE': starting unpatching transition
livepatch: '$MOD_REPLACE': completing unpatching transition
livepatch: '$MOD_REPLACE': unpatching complete
% rmmod $MOD_REPLACE
% rmmod $MOD_TARGET
$MOD_TARGET: ${MOD_TARGET}_exit"


# A task sleeps in the .cold part of the new function of a livepatch, and
# another livepatch patches the same function again, without an atomic
# replace:
#
# - Load the livepatch, then the target module.  The worker sleeps in a
#   call made from livepatch_test_klp_cold_func.cold.
#
# - Load the other livepatch.  Its transition waits for the worker, which
#   still runs the new function of the first livepatch.
#
# - Release the worker, and the transition completes.

start_test "patch a function again while a task sleeps in its new function's .cold part"

load_lp $MOD_LIVEPATCH
load_mod $MOD_TARGET block_transition=Y
load_lp_nowait $MOD_LIVEPATCH2
check_transition_blocked $MOD_LIVEPATCH2
release_worker
loop_until 'grep -q '^0$' $SYSFS_KLP_DIR/$MOD_LIVEPATCH2/transition' ||
	die "failed to complete transition"
disable_lp $MOD_LIVEPATCH2
unload_lp $MOD_LIVEPATCH2
disable_lp $MOD_LIVEPATCH
unload_lp $MOD_LIVEPATCH
unload_mod $MOD_TARGET

check_result "% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% insmod test_modules/$MOD_TARGET.ko block_transition=Y
livepatch: applying patch '$MOD_LIVEPATCH' to loading module '$MOD_TARGET'
$MOD_TARGET: ${MOD_TARGET}_init
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait enter
% insmod test_modules/$MOD_LIVEPATCH2.ko
livepatch: enabling patch '$MOD_LIVEPATCH2'
livepatch: '$MOD_LIVEPATCH2': initializing patching transition
livepatch: '$MOD_LIVEPATCH2': starting patching transition
% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait exit
livepatch: '$MOD_LIVEPATCH2': completing patching transition
livepatch: '$MOD_LIVEPATCH2': patching complete
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH2/enabled
livepatch: '$MOD_LIVEPATCH2': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH2': starting unpatching transition
livepatch: '$MOD_LIVEPATCH2': completing unpatching transition
livepatch: '$MOD_LIVEPATCH2': unpatching complete
% rmmod $MOD_LIVEPATCH2
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_TARGET
$MOD_TARGET: ${MOD_TARGET}_exit"


# A task sleeps in the .cold part of the original function, which it runs
# through the nop of an atomic replace livepatch, and the transition of the
# atomic replace is reversed:
#
# - Load the livepatch, then the target module.  The worker sleeps in a
#   call made from livepatch_test_klp_cold_func.cold.
#
# - Load an atomic replace livepatch, which doesn't patch the target
#   module.  Its transition waits for the worker.
#
# - Let a second worker, which the transition has switched to the atomic
#   replace, call test_klp_cold_func().  It runs the original function
#   through the nop, and sleeps in a call made from test_klp_cold_func.cold.
#
# - Reverse the transition.  It waits for the second worker, which would go
#   back to the new function of the livepatch, while it still runs the
#   original one.
#
# - Release the second worker, and the transition completes.  Then disable
#   the livepatch, and release the first worker.

start_test "reverse an atomic replace while a task sleeps in the original function's .cold part"

load_lp $MOD_LIVEPATCH
load_mod $MOD_TARGET block_transition=Y
load_lp_nowait $MOD_REPLACE replace=1
check_transition_blocked $MOD_REPLACE
call_again
log "% echo 0 > $SYSFS_KLP_DIR/$MOD_REPLACE/enabled"
echo 0 > "$SYSFS_KLP_DIR/$MOD_REPLACE/enabled" || {
	release_again
	release_worker
	die "failed to reverse the transition of $MOD_REPLACE"
}
check_transition_blocked $MOD_REPLACE
release_again
loop_until '[[ ! -e "$SYSFS_KLP_DIR/$MOD_REPLACE" ]]' ||
	die "failed to reverse the transition of $MOD_REPLACE"
log "% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled"
echo 0 > "$SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled" || {
	release_worker
	die "failed to disable livepatch $MOD_LIVEPATCH"
}
release_worker
loop_until '[[ ! -e "$SYSFS_KLP_DIR/$MOD_LIVEPATCH" ]]' ||
	die "failed to disable livepatch $MOD_LIVEPATCH"
unload_lp $MOD_REPLACE
unload_lp $MOD_LIVEPATCH
unload_mod $MOD_TARGET

check_result "% insmod test_modules/$MOD_LIVEPATCH.ko
livepatch: enabling patch '$MOD_LIVEPATCH'
livepatch: '$MOD_LIVEPATCH': initializing patching transition
livepatch: '$MOD_LIVEPATCH': starting patching transition
livepatch: '$MOD_LIVEPATCH': completing patching transition
livepatch: '$MOD_LIVEPATCH': patching complete
% insmod test_modules/$MOD_TARGET.ko block_transition=Y
livepatch: applying patch '$MOD_LIVEPATCH' to loading module '$MOD_TARGET'
$MOD_TARGET: ${MOD_TARGET}_init
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait enter
% insmod test_modules/$MOD_REPLACE.ko replace=1
livepatch: enabling patch '$MOD_REPLACE'
livepatch: '$MOD_REPLACE': initializing patching transition
livepatch: '$MOD_REPLACE': starting patching transition
% echo 1 > /sys/module/$MOD_TARGET/parameters/call_again
$MOD_TARGET: test_klp_cold_wait enter
% echo 0 > $SYSFS_KLP_DIR/$MOD_REPLACE/enabled
livepatch: '$MOD_REPLACE': reversing transition from patching to unpatching
livepatch: '$MOD_REPLACE': starting unpatching transition
% echo 0 > /sys/module/$MOD_TARGET/parameters/call_again
$MOD_TARGET: test_klp_cold_wait exit
livepatch: '$MOD_REPLACE': completing unpatching transition
livepatch: '$MOD_REPLACE': unpatching complete
% echo 0 > $SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled
livepatch: '$MOD_LIVEPATCH': initializing unpatching transition
livepatch: '$MOD_LIVEPATCH': starting unpatching transition
% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition
$MOD_LIVEPATCH: livepatch_test_klp_cold_wait exit
livepatch: '$MOD_LIVEPATCH': completing unpatching transition
livepatch: '$MOD_LIVEPATCH': unpatching complete
% rmmod $MOD_REPLACE
% rmmod $MOD_LIVEPATCH
% rmmod $MOD_TARGET
$MOD_TARGET: ${MOD_TARGET}_exit"

exit 0
