#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Patched code which takes the address of a patched function must get the
# address of the original.  A pointer to the copy in the patch module can be
# used after the module is unloaded.

. "$(dirname "$0")/../lib.sh"

# check <cflags...>
check()
{
	setup
	build_pair func_addr.c "$@"
	[ -z "$ibt" ] || run_objtool_check --ibt --link
	run_diff
	assert_patched callback
	assert_patched sealed
	assert_patched arm
	assert_patched caller
	assert_not_patched open_fn
}

# The address is the original, the direct call goes to the copy.
check_relocs()
{
	assert_klp_sym callback vmlinux
	assert_reloc_sym .text.arm .klp.sym.vmlinux.callback,0
	assert_no_reloc_sym .text.arm callback
	assert_reloc_sym .text.caller callback
	assert_no_reloc_sym .text.caller .klp.sym.vmlinux.callback,0

	run_post_link
	assert_klp_rela vmlinux .text.arm
	assert_livepatch_sym callback
	# The regular reloc to the placeholder is disabled.
	section_relocs .text.arm | grep "R_X86_64_NONE" |
		grep -q "\.klp\.sym\.vmlinux\.callback,0" ||
		fail "no R_X86_64_NONE reloc for 'callback' in '.text.arm'"
}

# count_relocs <section> <symbol>
count_relocs()
{
	section_relocs "$1" | awk -v n="$2" '$5 == n' | grep -c .
}

# The kernel's code model: "ptr = func" is a mov with an absolute reloc.
# -fcf-protection=none is CONFIG_X86_KERNEL_IBT=n.
ibt=
check -fno-pie -mcmodel=kernel -fcf-protection=none
check_relocs
cc_supports -fcf-protection=branch && have_ibt=1
cleanup

# PC-relative relocs: klp diff has to tell a lea from a call or a jump.
check -fno-pie -mcmodel=kernel -fcf-protection=none -DPATCH_ASM
assert_patched branches
n="$(count_relocs .text.branches callback)"
[ "$n" = 3 ] ||
	fail "expected 3 relocs to the copy in '.text.branches', found $n"
n="$(count_relocs .text.branches .klp.sym.vmlinux.callback,0)"
[ "$n" = 1 ] ||
	fail "expected 1 reloc to the original in '.text.branches', found $n"
cleanup

[ -n "${have_ibt:-}" ] ||
	pass "address of a patched function refers to the original (no IBT)"

# CONFIG_X86_KERNEL_IBT
ibt=1
check -fcf-protection=branch -fno-pie -mcmodel=kernel -DPATCH_SEALED
has_input_section orig.o .ibt_endbr_seal ||
	fail "no .ibt_endbr_seal in orig.o; the fixture tests nothing"
check_relocs
# The original sealed() can't be called indirectly: only the copy is left.
assert_reloc_sym .text.arm sealed
out_relocs | grep -q "\.klp\.sym\.[^.]*\.sealed," &&
	fail "unexpected klp reloc for 'sealed'"
cleanup

pass "address of a patched function refers to the original"
