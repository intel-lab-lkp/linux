# SPDX-License-Identifier: GPL-2.0-or-later

source $(dirname -- "${BASH_SOURCE[0]}")/lib.sh

function cleanup_devices() {
	local device_bdf
	local device_dir
	local driver
	local ret=0

	for device_bdf in "$@"; do
		device_dir=${DEVICES_DIR}/${device_bdf}

		if [ -f ${device_dir}/vfio-pci ]; then
			if ! unbind ${device_bdf} vfio-pci; then
				ret=1
				continue
			fi
			rm "${device_dir}/vfio-pci" || return 1
		fi

		if [ -f ${device_dir}/driver ]; then
			driver=$(cat "${device_dir}/driver")
			# Keep the temporary override for vfio-pci, but let
			# other drivers match their normal PCI IDs.
			if [ -f "${device_dir}/driver_override" ] && [ "$driver" != vfio-pci ]; then
				set_driver_override ${device_bdf} ""
			fi
			# Keep the saved state so a failed bind can be retried.
			if ! bind ${device_bdf} "${driver}"; then
				ret=1
				continue
			fi
		fi

		if [ -f ${device_dir}/driver_override ]; then
			set_driver_override ${device_bdf} "$(cat "${device_dir}/driver_override")"
		fi

		if [ -f ${device_dir}/sriov_numvfs ]; then
			set_sriov_numvfs ${device_bdf} $(cat ${device_dir}/sriov_numvfs)
		fi

		rm -rf ${device_dir}
	done
	return "${ret}"
}

function main() {
	if [ $# = 0 ]; then
		cleanup_devices $(ls ${DEVICES_DIR}) || return 1
		rmdir ${DEVICES_DIR}
	else
		cleanup_devices "$@"
	fi
}

main "$@"
