#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later

# Devices that have a driver in selftests/vfio/lib/drivers. NVIDIA GPUs are
# matched separately in is_nv_gpu() because nv_falcon_probe() matches on
# vendor, PCI class, and PMC_BOOT_0 rather than PCI device ID.
readonly DEVICES=(
	"8086:0b25,Intel DSA SPR,dsa"
	"8086:11fb,Intel DSA GNR-D,dsa"
	"8086:1212,Intel DSA DMR,dsa"
	"8086:2021,Intel IOAT SKX,ioat"
	"8086:10c9,Intel 82576 Gigabit Ethernet Controller,igb"
	"15b3:1011,Mellanox Connect-IB,mlx5"
	"15b3:1012,Mellanox Connect-IB VF,mlx5"
	"15b3:1013,Mellanox ConnectX-4,mlx5"
	"15b3:1014,Mellanox ConnectX-4 VF,mlx5"
	"15b3:1015,Mellanox ConnectX-4LX,mlx5"
	"15b3:1016,Mellanox ConnectX-4LX VF,mlx5"
	"15b3:1017,Mellanox ConnectX-5,mlx5"
	"15b3:1018,Mellanox ConnectX-5 VF,mlx5"
	"15b3:1019,Mellanox ConnectX-5 Ex,mlx5"
	"15b3:101a,Mellanox ConnectX-5 Ex VF,mlx5"
	"15b3:101b,Mellanox ConnectX-6,mlx5"
	"15b3:101c,Mellanox ConnectX-6 VF,mlx5"
	"15b3:101d,Mellanox ConnectX-6 Dx,mlx5"
	"15b3:101e,Mellanox ConnectX-6 Dx VF,mlx5"
	"15b3:101f,Mellanox ConnectX-6 LX,mlx5"
	"15b3:1021,Mellanox ConnectX-7,mlx5"
	"15b3:1023,Mellanox ConnectX-8,mlx5"
	"15b3:1025,Mellanox ConnectX-9,mlx5"
	"15b3:1027,Mellanox ConnectX-10,mlx5"
	"15b3:2101,Mellanox ConnectX-10 NVLink-C2C,mlx5"
	"15b3:a2d2,Mellanox BlueField integrated ConnectX-5,mlx5"
	"15b3:a2d3,Mellanox BlueField integrated ConnectX-5 VF,mlx5"
	"15b3:a2d6,Mellanox BlueField-2 integrated ConnectX-6 Dx,mlx5"
	"15b3:a2dc,Mellanox BlueField-3 integrated ConnectX-7,mlx5"
	"15b3:a2df,Mellanox BlueField-4 integrated ConnectX-8,mlx5"
)

# Devices in DEVICES that are also on the vfio-pci denylist. The denylist is
# in vfio_pci_dev_in_denylist() in drivers/vfio/pci/vfio_pci.c.
readonly DENYLIST=(
	"8086:0b25"
)

readonly DISABLE_DENYLIST=/sys/module/vfio_pci/parameters/disable_denylist
readonly VFIO_PCI_DRIVER=/sys/bus/pci/drivers/vfio-pci
readonly PCI_VENDOR_ID_NVIDIA=10de
readonly PCI_BASE_CLASS_DISPLAY=3

function is_vfio_pci_loaded() {
	[ -d "${VFIO_PCI_DRIVER}" ]
}

function is_denylisted() {
	local id

	for id in "${DENYLIST[@]}"; do
		[ "${id}" = "${1}" ] && return 0
	done

	return 1
}

function is_denylist_enforced() {
	local value

	read -r value 2>/dev/null < "${DISABLE_DENYLIST}"
	[ "${value}" != "Y" ]
}

function is_blocked() {
	if ! is_vfio_pci_loaded; then
		return 0
	fi

	is_denylisted "${1}" && is_denylist_enforced
}

function is_nv_gpu() {
	local bdf="${1}"
	local id="${2}"
	local class

	if [[ "${id}" != "${PCI_VENDOR_ID_NVIDIA}:"* ]]; then
		return 1
	fi

	read -r class < "/sys/bus/pci/devices/${bdf}/class"
	[ $((class >> 16)) -eq ${PCI_BASE_CLASS_DISPLAY} ]
}

function device_entry() {
	local bdf="${1}"
	local id="${2}"
	local entry

	for entry in "${DEVICES[@]}"; do
		if [ "${entry%%,*}" = "${id}" ]; then
			echo "${entry#*,}"
			return 0
		fi
	done

	if is_nv_gpu "${bdf}" "${id}"; then
		echo "NVIDIA GPU,nv_falcon"
		return 0
	fi

	return 1
}

printed=""

function print_section() {
	local header="${1}"
	local device

	shift
	if [ $# -eq 0 ]; then
		return 1
	fi

	[ "${printed}" ] && echo
	printed="true"

	echo "${header}"
	for device in "$@"; do
		echo "  ${device}"
	done
}

# Keep in sync with nv_gpu_arch_lookup() in
# tools/testing/selftests/vfio/lib/drivers/nv_falcon/nv_falcon.c.
function print_nv_falcon_note() {
	echo
	echo "  nv_falcon supports Kepler, Maxwell, Pascal, Volta, Turing, Ampere,"
	echo "  Ada, and Hopper GPUs. It does not support send_msi() and will skip"
	echo "  tests that try to send MSIs."
}

function print_denylist_note() {
	echo
	echo "  To use denylisted devices, load vfio-pci with disable_denylist=1"
	echo "  (or boot the kernel with vfio_pci.disable_denylist=1)."
}

function usage() {
	echo "Usage: $0 [-q] [-a]" >&2
	echo >&2
	echo "Options:" >&2
	echo "  -q  Print only the PCI addresses of usable devices." >&2
	echo "  -a  Include unusable devices when used with -q." >&2
	exit 1
}

function main() {
	local denylisted_devices=()
	local allowed_devices=()
	local nv_gpus=()
	local quiet=""
	local all=""
	local vendor
	local driver
	local device
	local entry
	local line
	local name
	local bdf
	local opt
	local id

	while getopts "qa" opt; do
		case "${opt}" in
			q) quiet="true" ;;
			a) all="true" ;;
			\?) usage ;;
		esac
	done

	if [ "${all}" ] && [ -z "${quiet}" ]; then
		usage
	fi

	for bdf in $(ls /sys/bus/pci/devices); do
		read -r vendor < "/sys/bus/pci/devices/${bdf}/vendor"
		read -r device < "/sys/bus/pci/devices/${bdf}/device"
		printf -v id "%04x:%04x" "${vendor}" "${device}"

		entry=$(device_entry "${bdf}" "${id}") || continue

		if [ "${quiet}" ]; then
			if [ "${all}" ] || ! is_blocked "${id}"; then
				echo "${bdf}"
			fi
			continue
		fi

		IFS=',' read -r name driver <<< "${entry}"
		line="${bdf} - ${name} [${id}] - lib/drivers/${driver}/${driver}.c"
		if is_denylisted "${id}"; then
			denylisted_devices+=("${line}")
		elif [ "${driver}" = "nv_falcon" ]; then
			nv_gpus+=("${line}")
		else
			allowed_devices+=("${line}")
		fi
	done

	if [ "${quiet}" ]; then
		return 0
	fi

	if is_vfio_pci_loaded; then
		print_section "Supported:" "${allowed_devices[@]}"

		if ! is_denylist_enforced; then
			print_section "Supported (on denylist, but denylist disabled):" \
				"${denylisted_devices[@]}"
		fi

		if print_section "Possibly supported (depends on GPU architecture):" \
				"${nv_gpus[@]}"; then
			print_nv_falcon_note
		fi

		if is_denylist_enforced && \
		   print_section "Unusable (available, but denylisted by the kernel):" \
				 "${denylisted_devices[@]}"; then
			print_denylist_note
		fi
	else
		if print_section "Unusable (available, but vfio-pci not loaded):" \
				"${allowed_devices[@]}" "${nv_gpus[@]}" && \
		   [ ${#nv_gpus[@]} -gt 0 ]; then
			print_nv_falcon_note
		fi

		if print_section \
			"Unusable (available, but vfio-pci not loaded, and denylisted by the kernel):" \
			"${denylisted_devices[@]}"; then
			print_denylist_note
		fi
	fi

	if [ -z "${printed}" ]; then
		echo "No devices with a VFIO selftest driver found." >&2
	fi
}

main "$@"
