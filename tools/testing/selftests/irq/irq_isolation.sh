#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Runtime IRQ isolation: placement-boundary test.
#
# Create a cpuset isolated partition and check the placement contract:
#
#   - an explicit mask which spans the isolated CPU and a housekeeping CPU
#     is programmed with the housekeeping subset while
#     /proc/irq/N/smp_affinity keeps the requested mask;
#   - a single-CPU explicit write to the isolated CPU is authoritative;
#   - removing the partition does not rewrite the request or move the
#     interrupt.
#
# Automatic (default and hint) placements need a driver request and are
# outside this userspace test.  The interrupt is moved to the victim
# before the partition is created: the kernel does not evict it when the
# partition is created, and the sticky vector assignment makes the
# wide-mask step fail on a kernel without the filter.
#
# The test is root-only and skips (exit 4) when cgroup2, the cpuset
# partition feature, debugfs or a suitable interrupt is unavailable.
# The interrupt has to move in process context: a chain which defers the
# move (IRQCHIP_MOVE_DEFERRED, e.g. x86 without interrupt remapping)
# completes it on the device's next interrupt and is not a candidate.
# It changes the affinity of one interrupt; the original request is
# restored on exit.
#
# The explicit writes clear IRQS_AFFINITY_AUTO for that interrupt
# permanently, so the exit trap restores the request, not the provenance.

set -u

DEBUGFS=/sys/kernel/debug
IRQDIR=$DEBUGFS/irq/irqs
CGROOT=/sys/fs/cgroup
CGTEST=$CGROOT/irq_isolation_test.$$

KSFT_PASS=0
KSFT_FAIL=1
KSFT_SKIP=4

irq=""
orig_affinity=""
changed=0
cg_created=0
cg_added=0

say() { echo "irq_isolation: $*"; }
skip() { say "SKIP: $*"; exit $KSFT_SKIP; }
fail() { say "FAIL: $*"; exit $KSFT_FAIL; }
pass() { say "PASS: $*"; exit $KSFT_PASS; }

# shellcheck disable=SC2317  # called through the trap below
cleanup()
{
	# De-isolate first: while the partition exists the restore write
	# goes through the filter and would leave the placement on the
	# housekeeping subset.
	if [ "$cg_created" = 1 ] && [ -d "$CGTEST" ]; then
		echo member > "$CGTEST/cpuset.cpus.partition" 2>/dev/null
	fi
	if [ -n "$irq" ] && [ -n "$orig_affinity" ] && [ "$changed" = 1 ]; then
		echo "$orig_affinity" > "/proc/irq/$irq/smp_affinity_list" 2>/dev/null
	fi
	if [ "$cg_created" = 1 ] && [ -d "$CGTEST" ]; then
		rmdir "$CGTEST" 2>/dev/null
	fi
	if [ "$cg_added" = 1 ]; then
		echo "-cpuset" > "$CGROOT/cgroup.subtree_control" 2>/dev/null
	fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# Read a "key: value" line from a per-IRQ debugfs file.  The effective
# affinity line is spelled "effectiv" by the kernel interface.
irq_field()
{
	awk -v key="$2" '$1 == key ":" { sub(/^[^:]*:[ \t]*/, ""); print; exit }' "$1"
}

# Is the CPU $1 part of the cpulist $2?
cpu_in_list()
{
	echo "$2" | tr ',' '\n' | while read -r range; do
		case $range in
		*-*)
			if [ "$1" -ge "${range%-*}" ] && [ "$1" -le "${range#*-}" ]; then
				echo yes
			fi
			;;
		*)
			[ "$1" = "$range" ] && echo yes
			;;
		esac
	done | grep -q yes
}

# Number of CPUs in the cpulist $1.
cpu_list_count()
{
	echo "$1" | tr ',' '\n' | while read -r range; do
		[ -n "$range" ] || continue
		case $range in
		*-*) echo $(( ${range#*-} - ${range%-*} + 1 )) ;;
		*)   echo 1 ;;
		esac
	done | awk '{ sum += $1 } END { print sum + 0 }'
}

[ "$(id -u)" = 0 ] || skip "must be run as root"
if command -v pgrep >/dev/null 2>&1 && pgrep -x irqbalance >/dev/null 2>&1
then
	skip "irqbalance is running and would race the affinity writes"
fi
[ -d "$CGROOT" ] || skip "cgroup2 is not mounted on $CGROOT"
[ -f "$CGROOT/cgroup.controllers" ] || skip "not a cgroup2 hierarchy"
[ -d "$IRQDIR" ] || skip "no IRQ debugfs (CONFIG_GENERIC_IRQ_DEBUGFS)"

online=$(cat /sys/devices/system/cpu/online)
ncpu=$(cpu_list_count "$online")
[ "$ncpu" -ge 2 ] || skip "needs at least 2 online CPUs"

# A CPU which was isolated at boot keeps its interrupts: the runtime
# filter deliberately preserves boot-time isolcpus=domain targets.  Such a
# CPU cannot be the victim.  A CPU which is already in a runtime isolated
# partition cannot be the victim or the housekeeping target either.
boot_isolated=$(cat /sys/devices/system/cpu/isolated 2>/dev/null)
runtime_isolated=$(cat "$CGROOT/cpuset.cpus.isolated" 2>/dev/null)

grep -qw cpuset "$CGROOT/cgroup.controllers" ||
	skip "the cpuset controller is not available"
if ! grep -qw cpuset "$CGROOT/cgroup.subtree_control" 2>/dev/null; then
	echo "+cpuset" > "$CGROOT/cgroup.subtree_control" 2>/dev/null ||
		skip "cannot enable the cpuset controller"
	cg_added=1
fi

# Pick two online CPUs which were not isolated at boot: the lower one
# becomes the runtime-isolated victim, the other the housekeeping target.
# An unfiltered placement prefers the lower CPU, so the test fails
# without the filter.  CPU 0 is left alone when at least three CPUs are
# eligible; the victim has to stay the lower CPU of the pair.
victim=""
hk=""
eligible=""
neligible=0
for cpu in $(echo "$online" | tr ',' '\n' | while read -r r; do
		case $r in
		*-*) c=${r%-*}; while [ "$c" -le "${r#*-}" ]; do echo "$c"; c=$((c+1)); done ;;
		*) echo "$r" ;;
		esac
	done | sort -n); do
	if [ -n "$boot_isolated" ] && cpu_in_list "$cpu" "$boot_isolated"; then
		continue
	fi
	if [ -n "$runtime_isolated" ] &&
	   cpu_in_list "$cpu" "$runtime_isolated"; then
		continue
	fi
	eligible="$eligible $cpu"
	neligible=$((neligible + 1))
done

for cpu in $eligible; do
	if [ "$cpu" = 0 ] && [ "$neligible" -gt 2 ]; then
		continue
	fi
	if [ -z "$victim" ]; then
		victim=$cpu
	elif [ -z "$hk" ]; then
		hk=$cpu
		break
	fi
done
[ -n "$victim" ] && [ -n "$hk" ] ||
	skip "needs two online CPUs which are not isolated or in a partition"
say "victim CPU $victim, housekeeping CPU $hk"

# Find an unmanaged, filterable interrupt which can move in process
# context.  A managed, per-CPU, no-balancing or already moving interrupt
# is not a valid candidate, and a chip which defers the move would only
# complete it on the device's next interrupt.  An interrupt which is
# already on the victim is preferred only once its previous move has
# settled.
cand=""
cand_victim=""
seen=0
for f in "$IRQDIR"/*; do
	[ -f "$f" ] || continue
	grep -q '^isolation: filterable$' "$f" || continue
	grep -q IRQD_AFFINITY_MANAGED "$f" && continue
	grep -q IRQD_NO_BALANCING "$f" && continue
	grep -q IRQD_PER_CPU "$f" && continue
	grep -q IRQD_SETAFFINITY_PENDING "$f" && continue
	grep -q IRQD_IRQ_STARTED "$f" || continue
	grep -q IRQCHIP_MOVE_DEFERRED "$f" && continue
	# The kernel creates smp_affinity mode 0444 when the chip has no
	# user-settable affinity (MSI_FLAG_NO_AFFINITY, e.g. VMD).
	perm=$(ls -l "/proc/irq/${f##*/}/smp_affinity" 2>/dev/null) || continue
	case $perm in
	??w*) ;;
	*) continue ;;
	esac
	req=$(irq_field "$f" affinity)
	eff=$(irq_field "$f" effectiv)
	[ -n "$req" ] && [ -n "$eff" ] || continue
	[ -n "$cand" ] || cand=${f##*/}
	if [ "$eff" = "$victim" ] &&
	   [ "$(irq_field "$f" move_in_progress)" != 1 ] &&
	   [ "$(irq_field "$f" cleanup_pending)" != 1 ]; then
		cand_victim=${f##*/}
		break
	fi
	seen=$((seen + 1))
	[ "$seen" -lt 32 ] || break
done
[ -n "$cand$cand_victim" ] ||
	skip "no unmanaged filterable IRQ which moves in process context"

if [ -n "$cand_victim" ]; then
	irq=$cand_victim
else
	irq=$cand
fi
f=$IRQDIR/$irq
orig_affinity=$(irq_field "$f" affinity)
say "irq $irq: request=$orig_affinity effective=$(irq_field "$f" effectiv)"

# Move the interrupt to the victim before the partition exists, unless
# the vector assignment already keeps it there and no move is still in
# flight.  The assignment is sticky, so a kernel without the filter
# keeps the victim when step 2 writes {hk,victim} and fails the check
# below.
moved=0
if [ "$(irq_field "$f" effectiv)" = "$victim" ] &&
   [ "$(irq_field "$f" move_in_progress)" != 1 ] &&
   [ "$(irq_field "$f" cleanup_pending)" != 1 ]; then
	say "IRQ $irq is already on CPU $victim before the partition"
else
	say "moving IRQ $irq to CPU $victim before the partition"
	echo "$victim" > "/proc/irq/$irq/smp_affinity_list" 2>/dev/null ||
		skip "cannot write the affinity of IRQ $irq (the chip rejected the mask)"
	changed=1
	moved=1
fi

if [ "$moved" = 1 ]; then
	i=0
	while [ "$i" -lt 5 ]; do
		if [ "$(irq_field "$f" effectiv)" = "$victim" ] &&
		   [ "$(irq_field "$f" move_in_progress)" != 1 ] &&
		   [ "$(irq_field "$f" cleanup_pending)" != 1 ]; then
			break
		fi
		sleep 1
		i=$((i + 1))
	done
	[ "$(irq_field "$f" effectiv)" = "$victim" ] ||
		skip "IRQ $irq did not move to CPU $victim before the partition"
	if [ "$(irq_field "$f" move_in_progress)" = 1 ] ||
	   [ "$(irq_field "$f" cleanup_pending)" = 1 ]; then
		skip "IRQ $irq did not complete its move to CPU $victim (no interrupt yet)"
	fi
fi

# Step 1: create the isolated partition on the victim.
mkdir "$CGTEST" || skip "cannot create $CGTEST"
cg_created=1
[ -f "$CGTEST/cpuset.cpus.partition" ] ||
	skip "the kernel has no cpuset partition support"
echo "$victim" > "$CGTEST/cpuset.cpus.exclusive" 2>/dev/null || true
echo "$victim" > "$CGTEST/cpuset.cpus" || skip "cannot set cpuset.cpus"
echo isolated > "$CGTEST/cpuset.cpus.partition" 2>/dev/null ||
	skip "cannot create an isolated cpuset partition"
[ "$(cat "$CGTEST/cpuset.cpus.partition")" = isolated ] ||
	skip "the cpuset partition is not isolated"

# Creating the partition must not evict the interrupt which is already
# placed on the victim.
[ "$(irq_field "$f" effectiv)" = "$victim" ] ||
	fail "creating the partition evicted IRQ $irq (effective $(irq_field "$f" effectiv))"

# Step 2: an explicit mask which spans the isolated CPU and the
# housekeeping CPU keeps its request but programs the housekeeping
# subset.  This is the wide-mask filter, not an eviction: the interrupt
# is moved because the administrator asked for the new mask.  The
# interrupt starts on the victim and the vector assignment is sticky, so
# a kernel without the filter keeps it there and fails the check below.
echo "$hk,$victim" > "/proc/irq/$irq/smp_affinity_list" 2>/dev/null ||
	skip "cannot write the affinity of IRQ $irq (the chip rejected the mask)"
changed=1

i=0
while [ "$i" -lt 5 ]; do
	[ "$(irq_field "$f" effectiv)" = "$hk" ] && break
	sleep 1
	i=$((i + 1))
done
if [ "$(irq_field "$f" effectiv)" != "$hk" ]; then
	# A previous cleanup can still convert the wide write into a
	# pending move; it completes on the device's next interrupt.
	# That is a correct kernel, so skip instead of failing.
	grep -q IRQD_SETAFFINITY_PENDING "$f" &&
		cpu_in_list "$hk" "$(irq_field "$f" pending)" &&
		skip "the wide move to CPU $hk is queued and completes on the next interrupt"
	fail "IRQ $irq is not on housekeeping CPU $hk (effective $(irq_field "$f" effectiv))"
fi
say "filtered: request $(irq_field "$f" affinity), effective $(irq_field "$f" effectiv)"
req_now=$(irq_field "$f" affinity)
cpu_in_list "$victim" "$req_now" ||
	fail "the request of IRQ $irq lost the isolated CPU"
cpu_in_list "$hk" "$req_now" ||
	fail "the request of IRQ $irq lost the housekeeping CPU"
[ "$(cpu_list_count "$req_now")" -eq 2 ] ||
	fail "the request of IRQ $irq is not {$victim,$hk}"

# Step 3: a single-CPU explicit write to the isolated CPU is authoritative.
echo "$victim" > "/proc/irq/$irq/smp_affinity_list" ||
	fail "cannot write the affinity of IRQ $irq"

i=0
while [ "$i" -lt 5 ]; do
	[ "$(irq_field "$f" effectiv)" = "$victim" ] && break
	sleep 1
	i=$((i + 1))
done
if [ "$(irq_field "$f" effectiv)" != "$victim" ]; then
	grep -q IRQD_SETAFFINITY_PENDING "$f" ||
		fail "the explicit affinity did not move IRQ $irq to CPU $victim"
	[ "$(irq_field "$f" pending)" = "$victim" ] ||
		fail "the queued explicit affinity is not CPU $victim"
	skip "the explicit move to CPU $victim is queued and completes on the next interrupt"
fi
[ "$(irq_field "$f" affinity)" = "$victim" ] ||
	fail "the request of IRQ $irq is not CPU $victim"

# Step 4: removing the partition does not rewrite the request or move
# the interrupt.
echo member > "$CGTEST/cpuset.cpus.partition" ||
	fail "cannot remove the isolated partition"
[ "$(cat "$CGTEST/cpuset.cpus.partition")" = member ] ||
	fail "the cpuset is not a member again"
[ "$(irq_field "$f" affinity)" = "$victim" ] ||
	fail "the request of IRQ $irq changed on de-isolation"
[ "$(irq_field "$f" effectiv)" = "$victim" ] ||
	fail "IRQ $irq moved on de-isolation (effective $(irq_field "$f" effectiv))"

pass "IRQ $irq: wide request kept, placement on CPU $hk, explicit write authoritative"
