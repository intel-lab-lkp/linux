# SPDX-License-Identifier: GPL-2.0
#
# Ask the next kernel to assign all bus numbers itself, which it must not do for
# bridges above a preserved endpoint.
#
# On arm64 and riscv64, the generic host bridge driver used by QEMU's virt
# machine reassigns all bus numbers anyway, so every test there covers this.

source "$test_dir/pci/pci_vmtest_lib.sh"

if [[ "$arch" != "x86" ]]; then
	skip "pci=assign-busses is only supported on x86"
fi

pci_vmtest_preserve_below_switch
TEST_CMDLINE_STAGE2="pci=assign-busses"
