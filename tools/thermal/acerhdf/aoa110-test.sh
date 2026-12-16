#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0

set -euo pipefail

fanon=54000
fanoff=52000
heat_limit=65000
heat_timeout=600
listen_timeout=10
cool_timeout=240
settle_timeout=5
cases=(1 2 3 4 5 6 7 8 9 10)
case_names=(
	[1]='Load-time enable and three heat/cool cycles'
	[2]='Sysfs enable and three heat/cool cycles'
	[3]='Cold disable/re-enable'
	[4]='Warm disable/re-enable'
	[5]='Cold suspend / cold resume'
	[6]='Hot suspend / cold resume'
	[7]='Hot suspend / hot resume'
	[8]='Unload with fan forced off'
	[9]='Suspend and resume with kernel control disabled'
	[10]='Re-enable in the hysteresis band from both directions'
)
workers=()
zone=
cooler=
loaded=0
results=()
case_result=PASS
tests_done=0
current_case=
kernel_log_start=

inconclusive()
{
	printf 'INCONCLUSIVE: %s\n' "$*"
	case_result=INCONCLUSIVE
}

die()
{
	printf 'FAIL: %s\n' "$*" >&2
	exit 1
}

stop_load()
{
	if [[ -n ${workers[0]:-} ]]; then
		kill "${workers[@]}" 2>/dev/null || true
		wait "${workers[@]}" 2>/dev/null || true
		workers=()
	fi
}

cleanup()
{
	local status=$? result messages

	trap - EXIT
	stop_load
	if (( loaded )); then
		if [[ -n $zone && -w $zone/mode ]]; then
			if ! printf 'disabled\n' > "$zone/mode"; then
				printf 'FAIL: could not disable the thermal zone\n' >&2
				status=1
			fi
		fi
		if ! rmmod acerhdf; then
			printf 'FAIL: could not unload acerhdf\n' >&2
			status=1
		fi
	fi
	# Include new kernel warnings and errors when the ring buffer is readable.
	if [[ -n $kernel_log_start ]]; then
		messages=$(dmesg --raw 2>/dev/null | KERNEL_LOG_START="$kernel_log_start" awk '
			found && /^<[0-9]+>/ {
				level = $0
				sub(/^</, "", level)
				sub(/>.*/, "", level)
				if (level % 8 <= 4)
					print
			}
			$0 == ENVIRON["KERNEL_LOG_START"] { found = 1 }
		') || messages=
		if [[ -n $messages ]]; then
			printf '\nKernel warnings and errors during the run\n%s\n' "$messages"
		fi
	fi
	printf '\nResults\n'
	if (( status == 1 )) && [[ -n $current_case ]]; then
		results+=("FAIL $current_case. ${case_names[current_case]}")
	fi
	for result in "${results[@]:-}"; do
		[[ -z $result ]] || printf '%s\n' "$result"
	done
	if (( status == 0 && tests_done )); then
		for result in "${results[@]}"; do
			if [[ $result != PASS* ]]; then
				status=2
				break
			fi
		done
	fi
	case $status in
		0) printf 'PASS: all checks completed\n' ;;
		2) printf 'INCONCLUSIVE: some checks were skipped or could not be verified\n' ;;
		1) printf 'FAIL: test run failed\n' ;;
		*) printf 'ABORTED: exit status %s\n' "$status" ;;
	esac
	printf 'Log: %s\n' "$logfile"
	exit "$status"
}

load_driver()
{
	local path param value mode

	zone=
	cooler=
	insmod "$module" verbose=1 "fanon=$fanon" "fanoff=$fanoff" "$@" ||
		die "could not load $module"
	loaded=1

	for path in /sys/class/thermal/thermal_zone*; do
		[[ -r $path/type ]] || continue
		[[ $(< "$path/type") == acerhdf ]] || continue
		zone=$path
		break
	done
	[[ -n $zone ]] || die 'acerhdf thermal zone missing'

	for path in "$zone"/cdev[0-9]*; do
		[[ -r $path/type ]] || continue
		[[ $(< "$path/type") == acerhdf-fan ]] || continue
		cooler=$path
		break
	done
	[[ -n $cooler ]] || die 'acerhdf cooling device is not bound'
	[[ $(< "$zone/policy") == bang_bang ]] || die 'expected bang_bang policy'
	[[ $(< "$zone/trip_point_0_type") == active &&
	   $(< "$zone/trip_point_0_temp") == "$fanon" &&
	   $(< "$zone/trip_point_0_hyst") == "$((fanon - fanoff))" ]] ||
		die 'unexpected active trip or hysteresis'
	[[ $(< "$cooler/max_state") == 1 ]] || die 'expected maximum cooling state 1'
	for param in fanon fanoff; do
		path=/sys/module/acerhdf/parameters/$param
		value=${!param}
		mode=$(stat -c %a "$path")
		[[ $(< "$path") == "$value" ]] && (( (8#$mode & 8#222) == 0 )) ||
			die "expected a read-only $param parameter with value $value"
	done
	printf 'Zone: %s, cooling device: %s\n' "$zone" "$cooler"
}

set_mode()
{
	printf '%s\n' "$1" > "$zone/mode" || die "could not set mode to $1"
	[[ $(< "$zone/mode") == "$1" ]] || die "zone did not enter $1 mode"
}

sample()
{
	local pid

	if [[ -n ${workers[0]:-} ]]; then
		for pid in "${workers[@]}"; do
			kill -0 "$pid" 2>/dev/null ||
				die "CPU load worker $pid exited unexpectedly"
		done
	fi
	temp=$(< "$zone/temp")
	state=$(< "$cooler/cur_state")
	[[ $temp =~ ^[0-9]+$ && $state =~ ^[01]$ ]] ||
		die "invalid reading: temp=$temp state=$state"
	printf '[%s] temp=%s state=%s mode=%s\n' \
		"$(date '+%T')" "$temp" "$state" "$(< "$zone/mode")"
	if (( temp >= heat_limit )); then
		stop_load
		die "temperature reached the $heat_limit mC test ceiling"
	fi
}

listen()
{
	local answer deadline=$((SECONDS + listen_timeout)) status expected=$state

	printf '%s\n' "$1" >&3
	while true; do
		sample >> "$logfile"
		printf '\r\033[KTemp %s mC | state %s | Fan audible? [y/n/?] ' \
			"$temp" "$state" >&3
		if (( SECONDS >= deadline )); then
			stop_load
			printf '\n' >&3
			inconclusive "audible observation timed out ($1)"
			return 0
		fi
		if IFS= read -rsn 1 -t 0.25 answer <&3; then
			:
		else
			status=$?
			(( status > 128 )) || die 'operator input closed'
			continue
		fi
		case $answer in
			y|Y) answer=audible ;;
			n|N) answer=quiet ;;
			\?) answer=uncertain ;;
			*) continue ;;
		esac
		stop_load
		printf '\n' >&3
		printf 'Observation (%s): %s\n' "$1" "$answer"
		if [[ $answer == uncertain ]] || (( state != expected )); then
			inconclusive 'could not verify audibility in the expected cooling state'
		elif (( expected == 0 )) && [[ $answer == audible ]]; then
			die 'operator heard the fan while the EC reported forced OFF'
		fi
		return 0
	done
}

wait_cold()
{
	local deadline=$((SECONDS + cool_timeout))

	while (( SECONDS < deadline )); do
		sample
		if (( temp < fanoff && state == 0 )); then
			return
		fi
		sleep 1
	done
	die 'did not reach the lower trip with the fan forced off'
}

start_load()
{
	local count i

	count=$(getconf _NPROCESSORS_ONLN) || die 'could not count online CPUs'
	[[ $count =~ ^[1-9][0-9]*$ ]] || die "invalid online CPU count: $count"
	printf 'Heating to %s mC with %s CPU worker(s). Listen for the fan.\n' \
		"$fanon" "$count"
	for ((i = 0; i < count; i++)); do
		(while :; do :; done) &
		workers+=("$!")
	done
}

heat()
{
	local deadline=$((SECONDS + heat_timeout)) expected=${1:-} seen_band=0

	start_load
	while (( SECONDS < deadline )); do
		sample
		if (( temp >= fanon )); then
			if [[ $expected == 0 ]] && (( !seen_band )); then
				inconclusive 'no heating sample in the hysteresis band'
			fi
			return 0
		fi
		if [[ -n $expected ]]; then
			if (( state != expected )) && [[ $expected == 0 ]]; then
				sample
				if (( temp >= fanon )); then
					if (( !seen_band )); then
						inconclusive 'heating hysteresis was not observed'
					fi
					return 0
				fi
			fi
			(( state == expected )) ||
				die "unexpected cooling state below the upper trip"
			if (( temp >= fanoff )); then
				seen_band=1
			fi
		fi
		sleep 0.25
	done
	stop_load
	die 'did not reach the upper trip before the heating timeout'
}

expect_auto()
{
	local deadline=$((SECONDS + 5))

	while (( SECONDS < deadline )); do
		sample
		(( temp >= fanoff )) || die 'cooled below the lower trip before observing AUTO'
		if (( state == 1 )); then
			return 0
		fi
		sleep 0.25
	done
	die 'fan did not return to firmware AUTO'
}

heat_and_cool()
{
	local deadline seen_band=0

	heat "${1:-}"
	expect_auto
	listen 'Upper trip reached, firmware AUTO requested.'
	deadline=$((SECONDS + cool_timeout))
	while (( SECONDS < deadline )); do
		sample
		if (( temp >= fanoff && temp < fanon )); then
			if (( state == 0 )); then
				sample
				(( temp < fanoff || state == 1 )) ||
					die 'fan was forced off in the cooling hysteresis band'
			fi
			if (( temp >= fanoff && temp < fanon )); then
				seen_band=1
			fi
		elif (( temp < fanoff && state == 0 )); then
			if (( !seen_band )); then
				inconclusive 'no cooling sample in the hysteresis band'
			fi
			listen 'Below the lower trip, fan forced off.'
			return
		fi
		sleep 0.25
	done
	die 'fan did not switch off during cooldown'
}

cycle()
{
	wait_cold
	heat_and_cool 0
}

cold_toggle()
{
	printf '\nCold disable/re-enable regression\n'
	wait_cold
	set_mode disabled
	sample
	(( temp < fanoff && state == 1 )) || die 'expected firmware AUTO below the lower trip'
	set_mode enabled
	sample
	(( temp < fanoff && state == 0 )) || die 're-enable did not restore fan-off'
	listen 'Re-enabled below the lower trip.'
}

warm_toggle()
{
	printf '\nWarm disable/re-enable\n'
	heat
	expect_auto
	set_mode disabled
	sample
	(( state == 1 )) || die 'expected firmware AUTO while disabled'
	set_mode enabled
	sample
	if (( temp < fanon )); then
		printf 'SKIP: cooled below the upper trip during mode switching\n'
		case_result=SKIP
		stop_load
	else
		expect_auto
		listen 'Re-enabled at or above the upper trip.'
	fi
	wait_cold
}

suspend_test()
{
	local suspend_temp=${1%-suspend} resume_temp=$2 mode=${3:-enabled}
	local seconds before_temp deadline i wake_instruction

	if [[ $resume_temp == hot ]]; then
		wake_instruction='Once the laptop is asleep, press the power button immediately.'
	else
		wake_instruction='Wait 60 seconds after suspend, then press the power button.'
	fi
	if [[ $suspend_temp == hot ]]; then
		heat
		expect_auto
		printf 'Keeping the CPU loaded for 30 seconds before the suspend countdown.\n'
		deadline=$((SECONDS + 30))
		while (( SECONDS < deadline )); do
			sample >> "$logfile"
			printf '\r\033[KHeat soak: %2ds left | %s mC | state %s' \
				"$((deadline - SECONDS))" "$temp" "$state" >&3
			sleep 0.25
		done
		printf '\n' >&3
	elif [[ $mode == enabled ]]; then
		wait_cold
	fi
	printf 'Leave the lid open. The test continues automatically after waking.\n%s\n' \
		"$wake_instruction" >&3
	for ((seconds = 10; seconds > 0; seconds--)); do
		printf '\r\033[KSuspending in %2d seconds (Ctrl-C to abort)' "$seconds" >&3
		for i in 1 2 3 4; do
			sample >> "$logfile"
			sleep 0.25
		done
	done
	stop_load
	printf '\r\033[KSuspending in  0 seconds.\n' >&3
	sample
	before_temp=$temp
	printf 'Before %s suspend: %s mC, state %s\n' "$suspend_temp" "$temp" "$state"
	if [[ $suspend_temp == hot ]] && (( temp < fanon )); then
		printf 'NOTE: below the upper trip at suspend entry\n'
		# AUTO in the band can still demonstrate a hot-to-cold handoff.
		if (( temp < fanoff || state != 1 )); then
			inconclusive 'hot suspend entry was not observed'
		fi
	elif [[ $suspend_temp == cold ]] && (( temp >= fanoff )); then
		inconclusive 'cold suspend entry was not observed'
	fi
	printf '%s\n' "$wake_instruction" | tee -a "$logfile" >&3
	printf 'mem\n' > /sys/power/state || die 'suspend failed'
	[[ $(< "$zone/mode") == "$mode" ]] || die 'zone mode changed across suspend'
	[[ $(< "$zone/policy") == bang_bang ]] || die 'zone policy changed across suspend'
	sample
	printf 'Resume temperature: %s mC (before suspend: %s mC)\n' "$temp" "$before_temp"
	if { [[ $resume_temp == hot ]] && (( temp < fanon )); } ||
	   { [[ $resume_temp == cold ]] && (( temp >= fanoff )); }; then
		inconclusive "intended $resume_temp resume was not observed"
	fi
	if [[ $mode == disabled ]]; then
		(( state == 1 )) || die 'firmware AUTO was lost across disabled suspend'
		set_mode enabled
		sample
	fi
	resume_state
}

resume_state()
{
	local deadline=$((SECONDS + settle_timeout)) target

	if (( temp < fanoff )); then
		target=0
	elif (( temp >= fanon )); then
		target=1
	else
		inconclusive 'resumed in the hysteresis band; checking subsequent trips'
		heat_and_cool
		return
	fi
	while (( state != target )); do
		if (( SECONDS >= deadline )); then
			die "cooling state did not settle to $target after resume"
		fi
		sleep 0.25
		sample
		if (( (target == 0 && temp >= fanoff) || (target == 1 && temp < fanon) )); then
			inconclusive 'temperature left the resume range before state verification'
			return
		fi
	done
	listen "Verified resume cooling state $target."
}

unload_test()
{
	local attempt

	for attempt in 1 2 3; do
		wait_cold
		rmmod acerhdf || die 'could not unload while the fan was forced off'
		loaded=0
		load_driver
		[[ $(< "$zone/mode") == disabled ]] || die 'reload did not start disabled'
		sample
		(( state == 1 )) || die 'unload did not restore firmware AUTO'
		set_mode enabled
	done
}

band_toggle()
{
	local direction=$1 expected=$2 deadline disabled_temp

	if [[ $direction == heating ]]; then
		wait_cold
		start_load
		deadline=$((SECONDS + heat_timeout))
	else
		heat
		expect_auto
		stop_load
		deadline=$((SECONDS + cool_timeout))
	fi
	while (( SECONDS < deadline )); do
		sample
		if (( temp >= fanoff && temp < fanon )); then
			(( state == expected )) ||
				die "wrong cooling state entering the band while $direction"
			set_mode disabled
			sample
			(( state == 1 )) || die 'expected firmware AUTO while disabled'
			disabled_temp=$temp
			set_mode enabled
			sample
			stop_load
			if (( temp < fanoff || temp >= fanon ||
			      disabled_temp < fanoff || disabled_temp >= fanon )); then
				inconclusive "left the hysteresis band during the $direction toggle"
			else
				(( state == expected )) ||
					die "re-enable lost hysteresis while $direction"
			fi
			return
		fi
		if { [[ $direction == heating ]] && (( temp >= fanon )); } ||
		   { [[ $direction == cooling ]] && (( temp < fanoff )); }; then
			break
		fi
		sleep 0.1
	done
	stop_load
	inconclusive "did not observe the hysteresis band while $direction"
}

usage="usage: $0 [--case N | --list] [path/to/acerhdf.ko]"
case ${1:-} in
	--list)
		(( $# == 1 )) || die "$usage"
		for test_case in "${cases[@]}"; do
			printf '%s. %s\n' "$test_case" "${case_names[test_case]}"
		done
		exit 0
		;;
	--case)
		[[ ${2:-} =~ ^([1-9]|10)$ ]] || die 'use --list to see the available case numbers'
		cases=("$2")
		shift 2
		;;
esac
(( $# <= 1 )) && [[ ${1:-} != -* ]] || die "$usage"
module=${1:-/tmp/acerhdf.ko}
(( EUID == 0 )) || die 'run this test as root'
[[ -r /sys/class/dmi/id/product_name &&
   $(< /sys/class/dmi/id/product_name) == AOA110* ]] ||
	die 'this test requires an Aspire One AOA110'
[[ -r $module ]] || die "cannot read $module"
release=$(uname -r)
vermagic=$(modinfo -F vermagic "$module") || die "cannot inspect $module"
[[ ${vermagic%% *} == "$release" ]] || die "module does not match $release"
for test_case in "${cases[@]}"; do
	if (( (test_case >= 5 && test_case <= 7) || test_case == 9 )); then
		grep -qw mem /sys/power/state || die 'suspend-to-RAM is unavailable'
		break
	fi
done
{ exec 3<>/dev/tty; } || die 'an interactive terminal is required'

logfile=$(mktemp "${TMPDIR:-/tmp}/acerhdf-aoa110.XXXXXX.log")
exec > >(tee -a "$logfile") 2>&1
printf 'Logging to %s\n' "$logfile"
kernel_log_start=$(dmesg --raw 2>/dev/null | tail -n 1) || kernel_log_start=
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
if [[ -r /sys/power/mem_sleep ]]; then
	printf 'Suspend modes: %s\n' "$(< /sys/power/mem_sleep)"
fi
module_version=$(modinfo -F version "$module")
printf 'Module version: %s\n' "${module_version:-unavailable}"
printf 'Kernel: %s\nModule: %s\nProduct: %s\nBIOS: %s\n' \
	"$release" "$module" "$(< /sys/class/dmi/id/product_name)" \
	"$(< /sys/class/dmi/id/bios_version)"
if [[ -d /sys/module/acerhdf ]]; then
	rmmod acerhdf || die 'could not unload the existing acerhdf'
fi

for test_case in "${cases[@]}"; do
	current_case=$test_case
	printf '\nTest %s: %s\n' "$test_case" "${case_names[test_case]}"
	if (( (test_case == 2 || test_case == 10) && loaded )); then
		set_mode disabled
		rmmod acerhdf || die 'could not unload between test cases'
		loaded=0
	fi
	if (( test_case == 10 )); then
		# The AOA110 can skip the default 2 C band between sensor reads.
		fanon=58000
		fanoff=51000
		printf 'Hysteresis test trips: fan-on %s mC, fan-off %s mC\n' "$fanon" "$fanoff"
	fi
	if (( !loaded )); then
		if (( test_case == 1 )); then
			load_driver kernelmode=1
			[[ $(< "$zone/mode") == enabled ]] || die 'zone did not start enabled'
		else
			load_driver
			[[ $(< "$zone/mode") == disabled ]] || die 'zone did not start disabled'
			set_mode enabled
		fi
	fi

	case_result=PASS
	case $test_case in
		1|2)
			for i in 1 2 3; do
				printf '\nTest %s, heat/cool cycle %s\n' "$test_case" "$i"
				cycle
			done
			;;
		3) cold_toggle ;;
		4) warm_toggle ;;
		5) suspend_test cold-suspend cold ;;
		6) suspend_test hot-suspend cold ;;
		7) suspend_test hot-suspend hot ;;
		8) unload_test ;;
		9)
			wait_cold
			set_mode disabled
			suspend_test cold-suspend cold disabled
			;;
		10)
			band_toggle heating 0
			band_toggle cooling 1
			;;
	esac
	results+=("$case_result $test_case. ${case_names[test_case]}")
	current_case=
done
tests_done=1
