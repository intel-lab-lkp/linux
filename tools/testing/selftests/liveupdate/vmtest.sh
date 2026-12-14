#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

set -ue

CROSS_COMPILE="${CROSS_COMPILE:-""}"

test_dir=$(realpath "$(dirname "$0")")
kernel_dir=$(realpath "$test_dir/../../../..")

workspace_dir=""
headers_dir=""
initrd=""
KEEP_WORKSPACE=0

# A test named "foo" either runs the binary "foo" built by the Makefile, or is
# described by foo.vmtest.sh. A test definition is sourced after $arch,
# $target, $test_dir and $workspace_dir are set, and may override any of the
# following:
#
#   TEST_BINARY          Test binary to run, as named in the Makefile
#                        (default: the test name)
#   TEST_ARGS            Arguments for the test binary in both stages
#   TEST_MODULES         Kernel modules to place at /<module>.ko in the
#                        initrd, built from the Makefile's TEST_GEN_MODS_DIR
#   TEST_QEMU_ARGS       Extra QEMU arguments
#   TEST_CMDLINE_STAGE1  Extra command line for the first kernel only
#   TEST_CMDLINE_STAGE2  Extra command line for the kexec'd kernel only
#   TEST_TIMEOUT         Timeout for the QEMU run
#   test_check()         Host-side check, run after the test passes in the VM
TEST_ARGS=()
TEST_MODULES=()
TEST_QEMU_ARGS=()
TEST_CMDLINE_STAGE1=""
TEST_CMDLINE_STAGE2=""
TEST_TIMEOUT="30s"

function test_check() {
	return 0
}

source "$test_dir/../kselftest/ktap_helpers.sh"

function get_arch_conf() {
	local arch=$1
	if [[ "$arch" == "arm64" ]]; then
		QEMU_CMD="qemu-system-aarch64 -M virt -cpu max"
		KERNEL_IMAGE="Image"
		KERNEL_CMDLINE="console=ttyAMA0"
	elif [[ "$arch" == "x86" ]]; then
		QEMU_CMD="qemu-system-x86_64"
		KERNEL_IMAGE="bzImage"
		KERNEL_CMDLINE="console=ttyS0"
	elif [[ "$arch" == "riscv" ]]; then
		QEMU_CMD="qemu-system-riscv64 -M virt -cpu max"
		KERNEL_IMAGE="Image"
		KERNEL_CMDLINE="console=ttyS0"
	else
		echo "Unsupported architecture: $arch"
		exit 1
	fi
}

function usage() {
	cat <<EOF
$0 [-d build_dir] [-j jobs] [-t target_arch] [-T test_name] [-w workspace_dir] [-k] [-h]
Options:
	-d)	path to the kernel build directory (default: .luo_test_build.<arch>)
	-j)	number of jobs for compilation
	-t)	run test for target_arch (aarch64, x86_64, riscv64)
	-T)	test name to run, e.g. luo_kexec_simple or pci/root_port (default: luo_kexec_simple)
	-w)	custom workspace directory (default: creates temp dir)
	-k)	keep workspace directory
	-h)	display this help
EOF
}

function cleanup() {
	local exit_code=$?

	if [ "$KEEP_WORKSPACE" -eq 1 ]; then
		echo "# Workspace preserved at: $workspace_dir"
	else
		rm -fr "$workspace_dir"
	fi

	# ktap_finished() exits with KSFT_PASS for skipped tests
	if [ "$exit_code" -eq "$KSFT_SKIP" ]; then
		ktap_print_totals
		exit "$KSFT_SKIP"
	fi

	ktap_finished
}

function skip() {
	local msg=${1:-""}
	ktap_test_skip "$msg"
	exit "$KSFT_SKIP"
}

function fail() {
	local msg=${1:-""}
	ktap_test_fail "$msg"
	exit "$KSFT_FAIL"
}

function detect_cross_compile() {
	local target=$1
	local host=$(uname -m)

	[[ "$host" == "arm64" ]] && host="aarch64"
	[[ "$target" == "arm64" ]] && target="aarch64"

	if [[ "$host" == "$target" ]]; then
		CROSS_COMPILE=""
		return
	fi

	if [[ -n "$CROSS_COMPILE" ]]; then
		return
	fi

	local candidate=""
	case "$target" in
		aarch64) candidate="aarch64-linux-gnu-" ;;
		x86_64)  candidate="x86_64-linux-gnu-" ;;
		riscv64) candidate="riscv64-linux-gnu-" ;;
		*)       skip "Auto-detection for target '$target' not supported. Please set CROSS_COMPILE manually." ;;
	esac

	if command -v "${candidate}gcc" &> /dev/null; then
		CROSS_COMPILE="$candidate"
	else
		skip "Compiler '${candidate}gcc' not found. Please install it (e.g., 'apt install gcc-aarch64-linux-gnu') or set CROSS_COMPILE."
	fi
}

function build_kernel() {
	local build_dir=$1
	local make_cmd=$2
	local kimage=$3
	local target_arch=$4

	local luo_config="$build_dir/luo.config"
	local kconfig="$build_dir/.config"
	local common_conf="$test_dir/config"
	local arch_conf="$test_dir/config.$target_arch"

	echo "# Building kernel in: $build_dir"

	cat "$arch_conf" "$common_conf" | tee "$kconfig" > "$luo_config"
	$make_cmd olddefconfig

	# verify that kernel confiration has all necessary options
	while read -r opt ; do
		grep "$opt" "$kconfig" &>/dev/null || skip "$opt is missing"
	done < "$luo_config"

	$make_cmd "$kimage"
	$make_cmd headers_install INSTALL_HDR_PATH="$headers_dir"

	# External modules need Module.symvers
	if [ ${#TEST_MODULES[@]} -gt 0 ]; then
		$make_cmd modules
	fi
}

function mkinitrd() {
	local build_dir=$1
	local kernel_path=$2
	local make_cmd=$3
	local cmdline_stage2=$4
	local output="$workspace_dir/build"
	local init="$output/init"
	local test_binary="$output/$TEST_BINARY"
	local extra_files="$workspace_dir/cpio_list_extra"
	local module ko

	# Build the test binary and the init process, from scratch since the
	# workspace may have been used for another architecture
	rm -rf "$output"
	mkdir -p "$output"
	$make_cmd -C "$test_dir" NOLIBC=1 OUTPUT="$output" \
		KHDR_INCLUDES="-I$headers_dir/include" "$init" "$test_binary"

	# Build the test modules against the test kernel, and place the ones
	# the test needs in both initrds
	: > "$extra_files"
	if [ ${#TEST_MODULES[@]} -gt 0 ]; then
		$make_cmd -C "$test_dir" KDIR="$build_dir" MO="$output/modules" gen_mods_dir
	fi
	for module in "${TEST_MODULES[@]}"; do
		ko="$output/modules/$module.ko"
		[ -f "$ko" ] || fail "Module $module was not built"
		echo "file /$module.ko $ko 0644 0 0" >> "$extra_files"
	done

	# init passes these to the test binary in both stages
	echo "${TEST_ARGS[*]}" > "$workspace_dir/test_args"

	cat > "$workspace_dir/cpio_list_inner" <<EOF
dir /dev 0755 0 0
dir /proc 0755 0 0
dir /debugfs 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init $init 0755 0 0
file /test_binary $test_binary 0755 0 0
file /test_args $workspace_dir/test_args 0644 0 0
EOF
	cat "$extra_files" >> "$workspace_dir/cpio_list_inner"

	# Generate inner_initrd.cpio
	"$build_dir/scripts/gen_init_cpio" "$workspace_dir/cpio_list_inner" > "$workspace_dir/inner_initrd.cpio"

	cat > "$workspace_dir/cpio_list" <<EOF
dir /dev 0755 0 0
dir /proc 0755 0 0
dir /debugfs 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init $init 0755 0 0
file /kernel $kernel_path 0644 0 0
file /test_binary $test_binary 0755 0 0
file /test_args $workspace_dir/test_args 0644 0 0
file /initrd.img $workspace_dir/inner_initrd.cpio 0644 0 0
EOF
	cat "$extra_files" >> "$workspace_dir/cpio_list"

	# Only the first kernel needs the command line for the kexec'd kernel
	if [ -n "$cmdline_stage2" ]; then
		echo "$cmdline_stage2" > "$workspace_dir/cmdline_stage2"
		echo "file /cmdline_stage2 $workspace_dir/cmdline_stage2 0644 0 0" \
			>> "$workspace_dir/cpio_list"
	fi

	# Generate the final initrd
	"$build_dir/scripts/gen_init_cpio" "$workspace_dir/cpio_list" > "$initrd"
}

function run_qemu() {
	local qemu_cmd=$1
	local cmdline=$2
	local kernel_path=$3
	local serial="$workspace_dir/qemu.serial"

	echo "# Serial Log: $serial"
	timeout "$TEST_TIMEOUT" \
	$qemu_cmd -m 1G -smp 2 -no-reboot -nographic -nodefaults \
		  -accel kvm -accel hvf -accel tcg \
		  -serial file:"$serial" \
		  -append "$cmdline" \
		  -kernel "$kernel_path" \
		  -initrd "$initrd" \
		  "${TEST_QEMU_ARGS[@]}"

	grep "TEST PASSED" "$serial" &> /dev/null || fail "Liveupdate failed"
	test_check || fail "Host-side check failed"
}

function target_to_arch() {
	local target=$1
	case $target in
	     aarch64) echo "arm64" ;;
	     x86_64) echo "x86" ;;
	     riscv64) echo "riscv" ;;
	     *) skip "architecture $target is not supported"
	esac
}

function main() {
	local build_dir=""
	local jobs=$(nproc)
	local target="$(uname -m)"
	local test_name="luo_kexec_simple"
	local workspace_arg=""

	set -o errtrace
	trap fail ERR

	while getopts 'hd:j:t:T:w:k' opt; do
		case $opt in
		d) build_dir="$OPTARG" ;;
		j) jobs="$OPTARG" ;;
		t) target="$OPTARG" ;;
		T) test_name="$OPTARG" ;;
		w) workspace_arg="$OPTARG" ;;
		k) KEEP_WORKSPACE=1 ;;
		h) usage; exit 0 ;;
		*) echo "Unknown argument $opt"; usage; exit 1 ;;
		esac
	done

	ktap_print_header
	ktap_set_plan 1
	trap cleanup EXIT

	if [ -n "$workspace_arg" ]; then
		workspace_dir="$(realpath -m "$workspace_arg")"
		mkdir -p "$workspace_dir"
	else
		workspace_dir=$(mktemp -d /tmp/luo-test.XXXXXXXX)
	fi

	echo "# Workspace created at: $workspace_dir"
	headers_dir="$workspace_dir/usr"
	initrd="$workspace_dir/initrd.cpio"

	detect_cross_compile "$target"

	local arch=$(target_to_arch "$target")

	TEST_BINARY="$test_name"
	if [ -f "$test_dir/$test_name.vmtest.sh" ]; then
		source "$test_dir/$test_name.vmtest.sh"
	fi

	if [ -z "$build_dir" ]; then
		build_dir="$kernel_dir/.luo_test_build.$arch"
	fi

	mkdir -p "$build_dir"
	build_dir=$(realpath "$build_dir")
	get_arch_conf "$arch"

	local make_cmd="make -s ARCH=$arch CROSS_COMPILE=$CROSS_COMPILE -j$jobs"
	local make_cmd_build="$make_cmd -C $kernel_dir O=$build_dir"

	build_kernel "$build_dir" "$make_cmd_build" "$KERNEL_IMAGE" "$target"

	local final_kernel="$build_dir/arch/$arch/boot/$KERNEL_IMAGE"
	local cmdline="$KERNEL_CMDLINE liveupdate=on panic=-1"
	local cmdline_stage2=""

	# By default, the kexec'd kernel reuses the first kernel's command line
	if [ -n "$TEST_CMDLINE_STAGE1$TEST_CMDLINE_STAGE2" ]; then
		cmdline_stage2="$cmdline $TEST_CMDLINE_STAGE2"
	fi

	mkinitrd "$build_dir" "$final_kernel" "$make_cmd" "$cmdline_stage2"

	run_qemu "$QEMU_CMD" "$cmdline $TEST_CMDLINE_STAGE1" "$final_kernel"
	ktap_test_pass "$test_name succeeded"
}

main "$@"
