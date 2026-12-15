#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# With IBT the original of a function can't be called through a pointer if its
# ENDBR is sealed.  A patch which takes the address of such a function, and
# gets a klp reloc to the original for it, must be rejected.

. "$(dirname "$0")/../lib.sh"

# check <expected exit status> <-DPATCH_... flag>
check()
{
	local expect="$1"; shift

	setup
	cc_supports -fcf-protection=branch ||
		declared_skip "compiler has no -fcf-protection=branch"

	# CONFIG_X86_KERNEL_IBT; -fno-pie -mcmodel=kernel is the kernel's
	# code model, where "ptr = func" is a mov with an absolute reloc.
	build_pair func_addr.c -fcf-protection=branch -fno-pie \
		-mcmodel=kernel "$@"
	run_objtool_check --ibt --link
	has_input_section orig.o .ibt_endbr_seal ||
		fail "no .ibt_endbr_seal in orig.o; the fixture tests nothing"

	run_diff "$expect"
}

# quiet() is not changed and its ENDBR is sealed.
check 255 -DPATCH_QUIET
assert_diff_log "can't take the address of quiet()"
cleanup

# open_fn() is not changed and keeps its ENDBR.
check 0 -DPATCH_OPEN
assert_not_patched quiet
assert_not_patched open_fn
assert_klp_sym open_fn vmlinux
assert_reloc_sym .text.arm .klp.tombstone.open_fn
cleanup

pass "address of a function with a sealed ENDBR rejected"
