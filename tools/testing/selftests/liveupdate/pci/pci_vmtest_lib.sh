# SPDX-License-Identifier: GPL-2.0
#
# Common setup for the PCI Live Update selftests.
#
# Sourced by pci/*.vmtest.sh, which are themselves sourced by ../vmtest.sh
# after $arch, $target, $test_dir and $workspace_dir are set. See vmtest.sh for
# the TEST_* variables.
#
# Each test builds a PCIe topology out of the helpers below, using the QEMU
# "igb" device as the endpoint, and names the endpoints to preserve and the
# control endpoints (bound to the test driver but not preserved) by their path
# from the root bus. See luo_pci_test.c for the path format.

PCI_CHASSIS=0

TEST_BINARY=pci/luo_pci_test
TEST_MODULES=(luo_pci_test_driver)
TEST_TIMEOUT="180s"

TEST_QEMU_ARGS=()

# The default x86 machine (pc) does not support PCIe.
if [[ "$arch" == "x86" ]]; then
	TEST_QEMU_ARGS+=(-M q35)
fi

# pci_vmtest_add_root_port <id> <addr>
#   Add a root port at device <addr> on the root bus.
function pci_vmtest_add_root_port() {
	PCI_CHASSIS=$((PCI_CHASSIS + 1))
	TEST_QEMU_ARGS+=(-device "pcie-root-port,id=$1,bus=pcie.0,addr=$2,chassis=$PCI_CHASSIS")
}

# pci_vmtest_add_igb <id> <bus> [<addr>]
#   Add an IGB endpoint at device <addr> (default 0) on <bus>.
function pci_vmtest_add_igb() {
	TEST_QEMU_ARGS+=(-device "igb,id=$1,bus=$2,addr=${3:-0}")
}

# pci_vmtest_preserve_endpoint <path>
#   Preserve the endpoint at <path>.
function pci_vmtest_preserve_endpoint() {
	TEST_ARGS+=(-p "$1")
}

# pci_vmtest_bind_control_endpoint <path>
#   Bind the endpoint at <path> to the test driver, but don't preserve it.
#   Bus Master must be cleared on it during kexec.
function pci_vmtest_bind_control_endpoint() {
	TEST_ARGS+=(-c "$1")
}

# pci_vmtest_preserve_below_root_port
#   Preserve an endpoint below a root port, next to a control endpoint below
#   another root port.
function pci_vmtest_preserve_below_root_port() {
	pci_vmtest_add_root_port rp1 0x2
	pci_vmtest_add_igb igb1 rp1
	pci_vmtest_add_root_port rp2 0x3
	pci_vmtest_add_igb igb2 rp2

	pci_vmtest_preserve_endpoint 0000:00:02.0/00.0
	pci_vmtest_bind_control_endpoint 0000:00:03.0/00.0
}
