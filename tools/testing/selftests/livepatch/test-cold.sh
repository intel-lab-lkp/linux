#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (c) 2026 Meta Platforms, Inc. and affiliates.

. $(dirname $0)/functions.sh

MOD_TARGET=test_klp_cold_mod
MOD_LIVEPATCH=test_klp_cold_patch

setup_config

# With CONFIG_AUTOFDO_CLANG, Clang moves the blocks that the profile says
# are cold out of a function and into a separate "<name>.cold" part,
# which the function enters with a jump, not a call.  A task sleeping in
# a call made from the .cold part has no return address inside the
# function itself, so the livepatch stack check has to look at the .cold
# part too.
#
# Clang only splits functions when it has a profile.  These tests rely on
# GCC instead, which on x86 moves the paths that call a __cold function
# into a .cold part.  The kernel's __cold is empty with GCC older than 14
# when CONFIG_FUNCTION_ALIGNMENT is set (always on x86_64), so the test
# modules must be built for x86_64 with GCC 14 or newer.

for mod in $MOD_TARGET $MOD_LIVEPATCH; do
	[[ -f "test_modules/$mod.ko" ]] ||
		die "Can't find \"test_modules/$mod.ko\", try \"make\""
done

grep -qaF "test_klp_cold_func.cold" "test_modules/$MOD_TARGET.ko" &&
grep -qaF "livepatch_test_klp_cold_func.cold" "test_modules/$MOD_LIVEPATCH.ko" ||
	skip "test functions have no .cold part, this needs x86_64 and GCC 14 or newer"

# release_worker() - let the worker leave the .cold part
function release_worker() {
	log "% echo 0 > /sys/module/$MOD_TARGET/parameters/block_transition"
	echo 0 > "/sys/module/$MOD_TARGET/parameters/block_transition"
}

# check_transition_blocked() - the transition must wait for the worker
#	while it sleeps in a .cold part.  Give the kernel 3 seconds, so it
#	retries the transition a few times.
function check_transition_blocked() {
	local transition="$SYSFS_KLP_DIR/$MOD_LIVEPATCH/transition"
	local i

	for i in $(seq 30); do
		if [[ "$(cat "$transition" 2>/dev/null)" != "1" ]]; then
			release_worker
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
check_transition_blocked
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
echo 0 > "$SYSFS_KLP_DIR/$MOD_LIVEPATCH/enabled"
check_transition_blocked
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

exit 0
