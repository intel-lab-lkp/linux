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
#
# QEMU traces every PCI config write, and check_cfg_trace.py checks that none
# of them disrupts a preserved device between the end of stage 1 and the end
# of stage 2.

PCI_TRACE="$workspace_dir/qemu-pci-trace.log"
PCI_MARKER_ADDR=1e
PCI_CHASSIS=0

TEST_BINARY=pci/luo_pci_test
TEST_MODULES=(luo_pci_test_driver)
TEST_TIMEOUT="180s"

# The marker device lets the test binary mark the phases of the test in the
# trace by writing to its config space.
TEST_QEMU_ARGS=(
	-device "pci-testdev,bus=pcie.0,addr=0x$PCI_MARKER_ADDR"
	-trace "enable=pci_cfg_write,file=$PCI_TRACE"
)
TEST_ARGS=(-m "0000:00:$PCI_MARKER_ADDR.0")

# The default x86 machine (pc) does not support PCIe.
if [[ "$arch" == "x86" ]]; then
	TEST_QEMU_ARGS+=(-M q35)
fi

if ! command -v python3 &> /dev/null; then
	skip "python3 is required to check the QEMU trace"
fi

# pci_vmtest_add_root_port <id> <addr>
#   Add a root port at device <addr> on the root bus.
function pci_vmtest_add_root_port() {
	PCI_CHASSIS=$((PCI_CHASSIS + 1))
	TEST_QEMU_ARGS+=(-device "pcie-root-port,id=$1,bus=pcie.0,addr=$2,chassis=$PCI_CHASSIS")
}

# pci_vmtest_add_switch <id> <bus> <downstream_id>...
#   Add a switch below <bus>, with one downstream port per <downstream_id>. The
#   downstream ports are devices 0, 1, ... on the switch's internal bus.
function pci_vmtest_add_switch() {
	local id=$1 bus=$2 i=0 dsp
	shift 2

	TEST_QEMU_ARGS+=(-device "x3130-upstream,id=$id,bus=$bus,addr=0")
	for dsp in "$@"; do
		PCI_CHASSIS=$((PCI_CHASSIS + 1))
		TEST_QEMU_ARGS+=(-device
			"xio3130-downstream,id=$dsp,bus=$id,addr=$i,chassis=$PCI_CHASSIS,slot=0")
		i=$((i + 1))
	done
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

# pci_vmtest_expect_control_changes <reg>[,<reg>...]
#   Check that <reg> changes across the Live Update on the bridges above the
#   control endpoint. See -x in luo_pci_test.c for the registers.
function pci_vmtest_expect_control_changes() {
	TEST_ARGS+=(-x "$1")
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

# pci_vmtest_preserve_below_switch
#   Preserve an endpoint below a switch, next to a control endpoint below
#   another downstream port of the same switch.
function pci_vmtest_preserve_below_switch() {
	pci_vmtest_add_root_port rp1 0x2
	pci_vmtest_add_switch sw1 rp1 dsp1 dsp2
	pci_vmtest_add_igb igb1 dsp1
	pci_vmtest_add_igb igb2 dsp2

	pci_vmtest_preserve_endpoint 0000:00:02.0/00.0/00.0/00.0
	pci_vmtest_bind_control_endpoint 0000:00:02.0/00.0/01.0/00.0
}

function test_check() {
	python3 "$test_dir/pci/check_cfg_trace.py" \
		--serial "$workspace_dir/qemu.serial" --trace "$PCI_TRACE"
}
