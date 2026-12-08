#!/bin/sh
# SPDX-License-Identifier: GPL-2.0

# Author: Matthias May <matthias.may@westermo.com>
#
# This script evaluates ip tunnels that are capable of carrying L2 traffic
# if they inherit or set the inheritable fields.
# The tunnel types are gretap, vxlan, geneve and erspan.
# Check outer TOS and TTL, and the COS in the ERSPAN header.
# The outer tunnel protocol of 'IPv4' or 'IPv6' is verified-
# As payload frames of type 'IPv4', 'IPv6' and 'other'(ARP) are verified.
# In addition this script also checks if forcing a specific field in the
# outer header is working.

# Return 4 by default (Kselftest SKIP code)
ERR=4

if [ "$(id -u)" != "0" ]; then
	echo "Please run as root."
	exit $ERR
fi
if ! which tcpdump > /dev/null 2>&1; then
	echo "No tcpdump found. Required for this test."
	exit $ERR
fi

expected_tos="0x00"
expected_ttl="0"
failed=false
tested=false
ping_pid=""

NS0=$(mktemp -u ns0-XXXXXXXX)
NS1=$(mktemp -u ns1-XXXXXXXX)
readonly NS0 NS1

RUN_NS0="ip netns exec ${NS0}"

get_random_tos() {
	# Get a random hex tos value between 0x00 and 0xfc, a multiple of 4
	echo "0x$(tr -dc '0-9a-f' < /dev/urandom | head -c 1)\
$(tr -dc '048c' < /dev/urandom | head -c 1)"
}
get_random_ttl() {
	# Get a random dec value between 0 and 255
	printf "%d" "0x$(tr -dc '0-9a-f' < /dev/urandom | head -c 2)"
}
get_field() {
	# Expects to get the 'head -n 1' of a captured frame by tcpdump.
	# Parses this first line and returns the specified field.
	local field="$1"
	local input="$2"
	local found=false
	input="$(echo "$input" | tr -d '(),')"
	for input_field in $input; do
		if $found; then
			echo "$input_field"
			return
		fi
		# The next field that we iterate over is the looked for value
		if [ "$input_field" = "$field" ]; then
			found=true
		fi
	done
	echo "0"
}
add_tunnel()
{
	local ns=$1 dev=$2 kind=$3 src=$4 dst=$5
	shift 5
	[ "$kind" = geneve ] || set -- "$@" local "$src"
	LC_ALL=C ip -n "$ns" link add "$dev" type "$kind" remote "$dst" "$@"
}

setup() {
	local type="$1"
	local outer="$2"
	local inner="$3"
	local tos_ttl="$4"
	local vlan="$5"
	local test_tos="0x00"
	local test_ttl="0"

	case "$type" in
	gre|vxlan|geneve)
		# Use a non-default TOS and TTL to distinguish inheritance.
		expected_tos="$(get_random_tos)"
		while [ "$expected_tos" = "0x00" ]; do
			expected_tos="$(get_random_tos)"
		done
		expected_ttl="$(get_random_ttl)"
		while [ "$expected_ttl" = 64 ] || [ "$expected_ttl" = 0 ]; do
			expected_ttl="$(get_random_ttl)"
		done
		;;
	*)
		expected_tos=0xb8	# EF gives ERSPAN COS 5
		expected_ttl=33
		;;
	esac
	if [ "$tos_ttl" = "inherit" ]; then
		test_tos=inherit
		test_ttl=inherit
	else
		test_tos=$expected_tos
		test_ttl=$expected_ttl
	fi
	if [ "$tos_ttl" = "cos" ]; then
		# The COS must follow the inner DS field even with fixed outer TOS.
		test_tos=0x20
		test_ttl=64
	fi
	local tos="fixed $test_tos" ttl="fixed $test_ttl"
	if [ "$tos_ttl" = "inherit" ]; then
		tos="inherit $expected_tos"
		ttl="inherit $expected_ttl"
	fi
	printf "│%7s │%6s │%6s │%13s │%13s │%6s │" \
	"$type" "$outer" "$inner" "$tos" "$ttl" "$vlan"

	# Create netns NS0 and NS1 and connect them with a veth pair
	ip netns add "${NS0}"
	ip netns add "${NS1}"
	ERR=1
	ip link add name veth0 netns "${NS0}" type veth \
		peer name veth1 netns "${NS1}"
	ip -netns "${NS0}" link set dev veth0 up
	ip -netns "${NS1}" link set dev veth1 up
	ip -netns "${NS0}" address flush dev veth0
	ip -netns "${NS1}" address flush dev veth1

	local addr1 addr2 kind error
	if [ "$outer" = 4 ]; then
		addr1=198.18.0.1
		addr2=198.18.0.2
		ip -n "$NS0" addr add "$addr1/24" dev veth0
		ip -n "$NS1" addr add "$addr2/24" dev veth1
	else
		addr1=fdd1:ced0:5d88:3fce::1
		addr2=fdd1:ced0:5d88:3fce::2
		ip -n "$NS0" addr add "$addr1/64" dev veth0 nodad
		ip -n "$NS1" addr add "$addr2/64" dev veth1 nodad
	fi
	set -- tos "$test_tos" ttl "$test_ttl"
	case "$type" in
	gre|gre-key)
		kind=gretap
		[ "$outer" = 4 ] || kind=ip6gretap
		[ "$type" = gre ] || set -- "$@" key 1 encaplimit none
		;;
	erspan1|erspan2)
		kind=erspan
		if [ "$type" = erspan1 ]; then
			set -- "$@" seq key 1 erspan_ver 1 erspan 1
		else
			set -- "$@" seq key 1 erspan_ver 2 erspan_dir ingress erspan_hwid 1
		fi
		if [ "$outer" = 6 ]; then
			kind=ip6erspan
			set -- "$@" encaplimit none
		fi
		;;
	vxlan) kind=vxlan; set -- "$@" vni 100 dstport 4789 ;;
	geneve) kind=geneve; set -- "$@" vni 100 ;;
	esac

	if ! error=$(add_tunnel "$NS0" tep0 "$kind" "$addr1" "$addr2" "$@" 2>&1); then
		case "$type" in
		gre-key|erspan1|erspan2)
			case "$error" in
			*"not supported"*|*"Unknown device type"*|*"is unknown"*)
				skip_variant=true
				printf '   SKIP │ %s\n' "$error"
				return
				;;
			esac
			;;
		esac
		echo "$error" >&2
		exit 1
	fi
	add_tunnel "$NS1" tep1 "$kind" "$addr2" "$addr1" "$@"

	# Bring L2-tunnel link up and create VLAN on top
	ip -netns "${NS0}" link set tep0 up
	ip -netns "${NS1}" link set tep1 up
	ip -netns "${NS0}" address flush dev tep0
	ip -netns "${NS1}" address flush dev tep1
	local parent
	if $vlan; then
		parent="vlan99-"
		ip -netns "${NS0}" link add link tep0 name ${parent}0 \
			type vlan id 99
		ip -netns "${NS1}" link add link tep1 name ${parent}1 \
			type vlan id 99
		ip -netns "${NS0}" link set dev ${parent}0 up
		ip -netns "${NS1}" link set dev ${parent}1 up
		ip -netns "${NS0}" address flush dev ${parent}0
		ip -netns "${NS1}" address flush dev ${parent}1
	else
		parent="tep"
	fi

	# Assign inner IPv4/IPv6 addresses
	if [ "$inner" = "4" ] || [ "$inner" = "other" ]; then
		ip -netns "${NS0}" address add 198.19.0.1/24 brd + dev ${parent}0
		ip -netns "${NS1}" address add 198.19.0.2/24 brd + dev ${parent}1
	elif [ "$inner" = "6" ]; then
		ip -netns "${NS0}" address add fdd4:96cf:4eae:443b::1/64 \
			dev ${parent}0 nodad
		ip -netns "${NS1}" address add fdd4:96cf:4eae:443b::2/64 \
			dev ${parent}1 nodad
	fi
	case "$type" in
	gre-key|erspan1|erspan2)
		local dst=198.19.0.2
		[ "$inner" = 4 ] || dst=fdd4:96cf:4eae:443b::2
		ip -n "$NS0" neigh replace "$dst" lladdr 00:00:5e:00:53:01 \
			nud permanent dev "${parent}0"
		;;
	esac
}

# Offsets are relative to the outer IP header on the veth underlay.
capture_filter()
{
	local outer=$1 inner=$2 vlan=$3 ip hlen proto_at proto l2 etype
	if [ "$outer" = 4 ]; then
		ip=ip hlen=20 proto_at=9
	else
		ip=ip6 hlen=40 proto_at=6
	fi
	case "$type" in
	gre)
		# The original IPv6 GRE cases have an eight-byte encap limit option.
		if [ "$outer" = 6 ]; then
			hlen=48
			proto_at=40
		fi
		proto=47 l2=$((hlen + 4))
		;;
	gre-key) proto=47 l2=$((hlen + 8)) ;;
	erspan1) proto=47 l2=$((hlen + 8 + 8)) ;;
	erspan2) proto=47 l2=$((hlen + 8 + 12)) ;;
	vxlan|geneve) proto=17 l2=$((hlen + 8 + 8)) ;;
	esac
	local filter="${ip}[$proto_at] = $proto"
	case "$type" in
	gre|gre-key) filter="$filter and ${ip}[$((hlen + 2)):2] = 0x6558" ;;
	erspan1) filter="$filter and ${ip}[$((hlen + 2)):2] = 0x88be" ;;
	erspan2) filter="$filter and ${ip}[$((hlen + 2)):2] = 0x22eb" ;;
	esac
	etype=$((l2 + 12))
	if $vlan; then
		filter="$filter and ${ip}[$etype:2] = 0x8100"
		etype=$((etype + 4))
	fi
	local nh=$((etype + 2))
	case "$inner" in
	4)
		echo "$filter and ${ip}[$etype:2] = 0x0800 and
		      ${ip}[$((nh + 9))] = 1 and ${ip}[$((nh + 20))] = 8"
		;;
	6)
		echo "$filter and ${ip}[$etype:2] = 0x86dd and
		      ${ip}[$((nh + 6))] = 58 and ${ip}[$((nh + 40))] = 128"
		;;
	other)
		echo "$filter and ${ip}[$etype:2] = 0x0806 and
		      ${ip}[$((nh + 6)):2] = 1"
		;;
	esac
}

# Query the same captured request even when its COS differs from the expected one.
check_cos()
{
	local outer=$1 ip=ip offset=30 cos match
	if [ "$outer" = 6 ]; then
		ip=ip6
		offset=50
	fi
	# Outer IP (20 or 40), GRE with sequence (8), third ERSPAN byte.
	# Try the expected value first; decode other values for the failure message.
	for cos in 5 0 1 2 3 4 6 7; do
		match=$(tcpdump -nr "$pcap" "${ip}[$offset] >> 5 = $cos" 2>/dev/null)
		if [ -n "$match" ]; then
			if [ "$cos" = 5 ]; then
				echo "  COS 5 OK"
			else
				echo "  COS FAIL: expected 5, got $cos"
				failed=true
			fi
			return
		fi
	done
	echo "  COS FAIL: missing ERSPAN header"
	failed=true
}

verify() {
	local outer="$1"
	local inner="$2"
	local tos_ttl="$3"
	local vlan="$4"

	local out captured_tos captured_ttl result

	local ping_dst
	if [ "$inner" = "4" ]; then
		ping_dst="198.19.0.2"
	elif [ "$inner" = "6" ]; then
		ping_dst="fdd4:96cf:4eae:443b::2"
	elif [ "$inner" = "other" ]; then
		ping_dst="198.19.0.3" # Generates ARPs which are not IPv4/IPv6
	fi
	if [ "$tos_ttl" != "random" ]; then
		${RUN_NS0} ping -i 0.1 $ping_dst -Q "$expected_tos"          \
			 -t "$expected_ttl" 2>/dev/null 1>&2 & ping_pid="$!"
	else
		${RUN_NS0} ping -i 0.1 $ping_dst 2>/dev/null 1>&2 & ping_pid="$!"
	fi
	tested=true
	local captured=true filter
	filter=$(capture_filter "$outer" "$inner" "$vlan")
	timeout 5 ip netns exec "$NS0" tcpdump --immediate-mode -p -c 1 -n -i veth0 \
		-w - "$filter" > "$pcap" 2>/dev/null || captured=false
	kill "$ping_pid" 2>/dev/null || true
	wait "$ping_pid" 2>/dev/null || true
	ping_pid=""
	if ! $captured; then
		echo "   FAIL │ no matching capture"
		failed=true
		return
	fi
	if [ "$tos_ttl" = cos ]; then
		check_cos "$outer"
		return
	fi
	out=$(tcpdump -n -v -r "$pcap" 2>/dev/null | head -n 1)
	if [ "$inner" = other ] && [ "$tos_ttl" = inherit ]; then
		expected_tos=0x00
		expected_ttl=64
	fi
	result="FAIL"
	if [ "$outer" = "4" ]; then
		captured_ttl="$(get_field "ttl" "$out")"
		captured_tos="$(printf "0x%02x" "$(get_field "tos" "$out")")"
		if [ "$captured_tos" = "$expected_tos" ] &&
		   [ "$captured_ttl" = "$expected_ttl" ]; then
			result="OK"
		fi
	elif [ "$outer" = "6" ]; then
		captured_ttl="$(get_field "hlim" "$out")"
		captured_tos="$(printf "0x%02x" "$(get_field "class" "$out")")"
		if [ "$captured_tos" = "$expected_tos" ] &&
		   [ "$captured_ttl" = "$expected_ttl" ]; then
			result="OK"
		fi
	fi

	printf "%7s │\n" "$result"
	if [ "$result" = "FAIL" ]; then
		failed=true
		if [ "$captured_tos" != "$expected_tos" ]; then
			printf "│%43s%27s │\n" \
			"Expected TOS value: $expected_tos" \
			"Captured TOS value: $captured_tos"
		fi
		if [ "$captured_ttl" != "$expected_ttl" ]; then
			printf "│%43s%27s │\n" \
			"Expected TTL value: $expected_ttl" \
			"Captured TTL value: $captured_ttl"
		fi
		printf "│%71s│\n" " "
	fi
	case "$type" in
	erspan1|erspan2) check_cos "$outer" ;;
	esac
}

cleanup() {
	ip netns del "${NS0}" 2>/dev/null
	ip netns del "${NS1}" 2>/dev/null
}

exit_handler() {
	# Don't exit immediately if one of the intermediate commands fails.
	# We might be called at the end of the script, when the network
	# namespaces have already been deleted. So cleanup() may fail, but we
	# still need to run until 'exit $ERR' or the script won't return the
	# correct error code.
	set +e

	if [ -n "$ping_pid" ]; then
		kill "$ping_pid" 2>/dev/null
		wait "$ping_pid" 2>/dev/null
	fi
	cleanup
	rm -f "$pcap"

	exit $ERR
}

# Restore the default SIGINT handler (just in case) and exit.
# The exit handler will take care of cleaning everything up.
interrupted() {
	trap - INT

	exit $ERR
}

set -e
pcap=$(mktemp)
trap exit_handler EXIT
trap interrupted INT

printf "┌────────┬───────┬───────┬──────────────┬"
printf "──────────────┬───────┬────────┐\n"
for type in gre vxlan geneve; do
	if ! modprobe "$type" 2>/dev/null; then
		continue
	fi
	for outer in 4 6; do
		printf "├────────┼───────┼───────┼──────────────┼"
		printf "──────────────┼───────┼────────┤\n"
		printf "│  Type  │ outer | inner │     tos      │"
		printf "      ttl     │  vlan │ result │\n"
		for inner in 4 6 other; do
			printf "├────────┼───────┼───────┼──────────────┼"
			printf "──────────────┼───────┼────────┤\n"
			for tos_ttl in inherit random; do
				for vlan in false true; do
					setup "$type" "$outer" "$inner" \
					"$tos_ttl" "$vlan"
					verify "$outer" "$inner" "$tos_ttl" \
					"$vlan"
					cleanup
				done
			done
		done
	done
done
for type in gre-key erspan1 erspan2; do
	for outer in 4 6; do
		if [ "$type" = gre-key ] && [ "$outer" = 4 ]; then
			continue
		fi
		tos_ttl=inherit
		[ "$outer" = 6 ] || tos_ttl=cos
		skip_variant=false
		for inner in 4 6; do
			for vlan in false true; do
				setup "$type" "$outer" "$inner" "$tos_ttl" "$vlan"
				if $skip_variant; then
					cleanup
					break 2
				fi
				verify "$outer" "$inner" "$tos_ttl" "$vlan"
				cleanup
			done
		done
	done
done
printf "└────────┴───────┴───────┴──────────────┴"
printf "──────────────┴───────┴────────┘\n"

# All tests done.
# Set ERR appropriately: it will be returned by the exit handler.
if $failed; then
	ERR=1
elif $tested; then
	ERR=0
else
	ERR=4
fi
