#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later

# Devices that have a driver in selftests/vfio/lib/drivers.
readonly DEVICES=(
	"8086:0b25,Intel DSA SPR"
	"8086:11fb,Intel DSA GNR-D"
	"8086:1212,Intel DSA DMR"
	"8086:2021,Intel IOAT SKX"
	"8086:10c9,Intel 82576 Gigabit Ethernet Controller"
	"15b3:1011,Mellanox Connect-IB"
	"15b3:1012,Mellanox Connect-IB VF"
	"15b3:1013,Mellanox ConnectX-4"
	"15b3:1014,Mellanox ConnectX-4 VF"
	"15b3:1015,Mellanox ConnectX-4LX"
	"15b3:1016,Mellanox ConnectX-4LX VF"
	"15b3:1017,Mellanox ConnectX-5"
	"15b3:1018,Mellanox ConnectX-5 VF"
	"15b3:1019,Mellanox ConnectX-5 Ex"
	"15b3:101a,Mellanox ConnectX-5 Ex VF"
	"15b3:101b,Mellanox ConnectX-6"
	"15b3:101c,Mellanox ConnectX-6 VF"
	"15b3:101d,Mellanox ConnectX-6 Dx"
	"15b3:101e,Mellanox ConnectX-6 Dx VF"
	"15b3:101f,Mellanox ConnectX-6 LX"
	"15b3:1021,Mellanox ConnectX-7"
	"15b3:1023,Mellanox ConnectX-8"
	"15b3:1025,Mellanox ConnectX-9"
	"15b3:1027,Mellanox ConnectX-10"
	"15b3:2101,Mellanox ConnectX-10 NVLink-C2C"
	"15b3:a2d2,Mellanox BlueField integrated ConnectX-5"
	"15b3:a2d3,Mellanox BlueField integrated ConnectX-5 VF"
	"15b3:a2d6,Mellanox BlueField-2 integrated ConnectX-6 Dx"
	"15b3:a2dc,Mellanox BlueField-3 integrated ConnectX-7"
	"15b3:a2df,Mellanox BlueField-4 integrated ConnectX-8"
)

# Devices in DEVICES that are also on the vfio-pci denylist. The denylist is
# in vfio_pci_dev_in_denylist() in drivers/vfio/pci/vfio_pci.c.
readonly DENYLIST=(
	"8086:0b25"
)

readonly DISABLE_DENYLIST=/sys/module/vfio_pci/parameters/disable_denylist
readonly VFIO_PCI_DRIVER=/sys/bus/pci/drivers/vfio-pci

function vfio_pci_loaded() {
	[ -d ${VFIO_PCI_DRIVER} ]
}

function denylisted() {
	local id

	for id in "${DENYLIST[@]}"; do
		[ "${id}" = "${1}" ] && return 0
	done

	return 1
}

function denylist_enforced() {
	local value

	read -r value 2>/dev/null < ${DISABLE_DENYLIST}
	[ "${value}" != "Y" ]
}

function is_blocked() {
	if ! vfio_pci_loaded; then
		return 0
	fi

	denylisted ${1} && denylist_enforced
}

function device_name() {
	local entry

	for entry in "${DEVICES[@]}"; do
		if [ "${entry%%,*}" = "${1}" ]; then
			echo "${entry#*,}"
			return 0
		fi
	done

	return 1
}

function print_allowed_devices() {
	local device

	if vfio_pci_loaded; then
		echo "Supported:"
	else
		echo "Unusable (available, but vfio-pci not loaded):"
	fi

	for device in "$@"; do
		echo "  ${device}"
	done
}

function print_denylisted_devices() {
	local device

	if ! vfio_pci_loaded; then
		echo "Unusable (available, but vfio-pci not loaded, and denylisted by the kernel):"
	elif denylist_enforced; then
		echo "Unusable (available, but denylisted by the kernel):"
	else
		echo "Supported (on denylist, but denylist disabled):"
	fi

	for device in "$@"; do
		echo "  ${device}"
	done

	if ! vfio_pci_loaded || denylist_enforced; then
		echo
		echo "  To use denylisted devices, load vfio-pci with disable_denylist=1"
		echo "  (or boot the kernel with vfio_pci.disable_denylist=1)."
	fi
}

function usage() {
	echo "Usage: $0 [-q] [-a]" >&2
	echo >&2
	echo "Options:" >&2
	echo "  -q  Print only the PCI addresses of usable devices." >&2
	echo "  -a  Include unusable devices when used with -q." >&2
	exit 1
}

# Print the segment:bus:device.function numbers of PCI devices that can be used
# to run VFIO selftests.
function main() {
	local denylisted_devices=()
	local allowed_devices=()
	local quiet=""
	local all=""
	local vendor
	local device
	local name
	local bdf
	local opt
	local id

	while getopts "qa" opt; do
		case $opt in
			q) quiet="true" ;;
			a) all="true" ;;
			\?) usage ;;
		esac
	done

	if [ "${all}" ] && [ -z "${quiet}" ]; then
		usage
	fi

	for bdf in $(ls /sys/bus/pci/devices); do
		read -r vendor < /sys/bus/pci/devices/${bdf}/vendor
		read -r device < /sys/bus/pci/devices/${bdf}/device
		printf -v id "%04x:%04x" ${vendor} ${device}

		name=$(device_name ${id}) || continue

		if [ "${quiet}" ]; then
			if [ "${all}" ] || ! is_blocked ${id}; then
				echo "${bdf}"
			fi
			continue
		fi

		if denylisted ${id}; then
			denylisted_devices+=("${bdf} - ${name} [${id}]")
		else
			allowed_devices+=("${bdf} - ${name} [${id}]")
		fi
	done

	if [ "${quiet}" ]; then
		return 0
	fi

	if [ ${#allowed_devices[@]} -eq 0 ] && [ ${#denylisted_devices[@]} -eq 0 ]; then
		echo "No devices with a VFIO selftest driver found." >&2
		return 0
	fi

	if [ ${#allowed_devices[@]} -gt 0 ]; then
		print_allowed_devices "${allowed_devices[@]}"
	fi

	if [ ${#denylisted_devices[@]} -gt 0 ]; then
		print_denylisted_devices "${denylisted_devices[@]}"
	fi
}

main "$@"
