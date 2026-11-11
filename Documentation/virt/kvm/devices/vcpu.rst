.. SPDX-License-Identifier: GPL-2.0

======================
Generic vcpu interface
======================

The virtual cpu "device" also accepts the ioctls KVM_SET_DEVICE_ATTR,
KVM_GET_DEVICE_ATTR, and KVM_HAS_DEVICE_ATTR. The interface uses the same struct
kvm_device_attr as other devices, but targets VCPU-wide settings and controls.

The groups and attributes per virtual cpu, if any, are architecture specific.

1. GROUP: KVM_ARM_VCPU_PMU_V3_CTRL
==================================

:Architectures: ARM64

1.1. ATTRIBUTE: KVM_ARM_VCPU_PMU_V3_IRQ
---------------------------------------

:Parameters: in kvm_device_attr.addr the address for PMU overflow interrupt is a
	     pointer to an int

Returns:

	 =======  ========================================================
	 -EBUSY   The PMU overflow interrupt is already set
	 -EFAULT  Error reading interrupt number
	 -ENXIO   PMUv3 not supported or the overflow interrupt not set
		  when attempting to get it
	 -ENODEV  KVM_ARM_VCPU_PMU_V3 feature missing from VCPU
	 -EINVAL  Invalid PMU overflow interrupt number supplied or
		  trying to set the IRQ number without using an in-kernel
		  irqchip.
	 =======  ========================================================

A value describing the PMUv3 (Performance Monitor Unit v3) overflow interrupt
number for this vcpu. This interrupt could be a PPI or SPI, but the interrupt
type must be same for each vcpu. As a PPI, the interrupt number is the same for
all vcpus, while as an SPI it must be a separate number per vcpu.

For GICv5-based guests, the architected PPI (23) must be used, and must be
communicated as the full GICv5-style Interrupt ID, i.e., 0x20000017. This ioctl
can be omitted altogether for a GICv5-based guest.

1.2 ATTRIBUTE: KVM_ARM_VCPU_PMU_V3_INIT
---------------------------------------

:Parameters: no additional parameter in kvm_device_attr.addr

Returns:

	 =======  ======================================================
	 -EEXIST  Interrupt number already used
	 -ENODEV  PMUv3 not supported or GIC not initialized
	 -ENXIO   PMUv3 not supported, missing VCPU feature, missing
                  hardware PMU, or interrupt number not set (non-GICv5
                  guests, only)
	 -EBUSY   PMUv3 already initialized
	 =======  ======================================================

Request the initialization of the PMUv3.  If using the PMUv3 with an in-kernel
virtual GIC implementation, this must be done after initializing the in-kernel
irqchip.

When the KVM_ARM_VCPU_PMU_V3_STRICT vCPU feature is enabled this must be done
after selecting a hardware PMU.

1.3 ATTRIBUTE: KVM_ARM_VCPU_PMU_V3_FILTER
-----------------------------------------

:Parameters: in kvm_device_attr.addr the address for a PMU event filter is a
             pointer to a struct kvm_pmu_event_filter

:Returns:

	 =======  ======================================================
	 -ENODEV  PMUv3 not supported or GIC not initialized
	 -ENXIO   PMUv3 not properly configured or in-kernel irqchip not
	 	  configured as required prior to calling this attribute
	 -EBUSY   PMUv3 already initialized or a VCPU has already run
	 -EINVAL  Invalid filter range
	 =======  ======================================================

Request the installation of a PMU event filter described as follows::

    struct kvm_pmu_event_filter {
	    __u16	base_event;
	    __u16	nevents;

    #define KVM_PMU_EVENT_ALLOW	0
    #define KVM_PMU_EVENT_DENY	1

	    __u8	action;
	    __u8	pad[3];
    };

A filter range is defined as the range [@base_event, @base_event + @nevents),
together with an @action (KVM_PMU_EVENT_ALLOW or KVM_PMU_EVENT_DENY). The
first registered range defines the global policy (global ALLOW if the first
@action is DENY, global DENY if the first @action is ALLOW). Multiple ranges
can be programmed, and must fit within the event space defined by the PMU
architecture (10 bits on ARMv8.0, 16 bits from ARMv8.1 onwards).

Note: "Cancelling" a filter by registering the opposite action for the same
range doesn't change the default action. For example, installing an ALLOW
filter for event range [0:10) as the first filter and then applying a DENY
action for the same range will leave the whole range as disabled.

Restrictions: Event 0 (SW_INCR) is never filtered, as it doesn't count a
hardware event. Filtering event 0x1E (CHAIN) has no effect either, as it
isn't strictly speaking an event. Filtering the cycle counter is possible
using event 0x11 (CPU_CYCLES).

When the KVM_ARM_VCPU_PMU_V3_STRICT vCPU feature is enabled this must be done
after selecting a hardware PMU.

1.4 ATTRIBUTE: KVM_ARM_VCPU_PMU_V3_SET_PMU
------------------------------------------

:Parameters: in kvm_device_attr.addr the address to an int representing the PMU
             identifier.

:Returns:

	 =======  ====================================================
	 -EBUSY   PMUv3 already initialized, a VCPU has already run or
                  an event filter has already been set
	 -EFAULT  Error accessing the PMU identifier
	 -ENXIO   PMU not found
	 -ENODEV  PMUv3 not supported or GIC not initialized
	 -ENOMEM  Could not allocate memory
	 =======  ====================================================

Request that the VCPU uses the specified hardware PMU when creating guest events
for the purpose of PMU emulation. The PMU identifier can be read from the "type"
file for the desired PMU instance under /sys/devices (or, equivalent,
/sys/bus/event_source). This attribute is particularly useful on heterogeneous
systems where there are at least two CPU PMUs on the system. The PMU that is set
for one VCPU will be used by all the other VCPUs. It isn't possible to set a PMU
if a PMU event filter is already present.

Note that KVM will not make any attempts to run the VCPU on the physical CPUs
associated with the PMU specified by this attribute. This is entirely left to
userspace. However, attempting to run the VCPU on a physical CPU not supported
by the PMU will fail and KVM_RUN will return with
exit_reason = KVM_EXIT_FAIL_ENTRY and populate the fail_entry struct by setting
hardare_entry_failure_reason field to KVM_EXIT_FAIL_ENTRY_CPU_UNSUPPORTED and
the cpu field to the processor id.

1.5 ATTRIBUTE: KVM_ARM_VCPU_PMU_V3_SET_NR_COUNTERS
--------------------------------------------------

:Parameters: in kvm_device_attr.addr the address to an unsigned int
	     representing the maximum value taken by PMCR_EL0.N

:Returns:

	 =======  ====================================================
	 -EBUSY   PMUv3 already initialized, a VCPU has already run or
                  an event filter has already been set
	 -EFAULT  Error accessing the value pointed to by addr
	 -ENODEV  PMUv3 not supported or GIC not initialized
	 -EINVAL  No PMUv3 explicitly selected, or value of N out of
	 	  range
	 =======  ====================================================

Set the number of implemented event counters in the virtual PMU. This
mandates that a PMU has explicitly been selected via
KVM_ARM_VCPU_PMU_V3_SET_PMU, and will fail when no PMU has been
explicitly selected, or the number of counters is out of range for the
selected PMU. Selecting a new PMU cancels the effect of setting this
attribute.

2. GROUP: KVM_ARM_VCPU_TIMER_CTRL
=================================

:Architectures: ARM64

2.1. ATTRIBUTES: KVM_ARM_VCPU_TIMER_IRQ_{VTIMER,PTIMER,HVTIMER,HPTIMER}
-----------------------------------------------------------------------

:Parameters: in kvm_device_attr.addr the address for the timer interrupt is a
	     pointer to an int

Returns:

	 =======  =================================
	 -EINVAL  Invalid timer interrupt number
	 -EBUSY   One or more VCPUs has already run
	 =======  =================================

A value describing the architected timer interrupt number when connected to an
in-kernel virtual GIC.  These must be a PPI (16 <= intid < 32).  Setting the
attribute overrides the default values (see below).

==============================  ==========================================
KVM_ARM_VCPU_TIMER_IRQ_VTIMER   The EL1 virtual timer intid (default: 27)
KVM_ARM_VCPU_TIMER_IRQ_PTIMER   The EL1 physical timer intid (default: 30)
KVM_ARM_VCPU_TIMER_IRQ_HVTIMER  The EL2 virtual timer intid (default: 28)
KVM_ARM_VCPU_TIMER_IRQ_HPTIMER  The EL2 physical timer intid (default: 26)
==============================  ==========================================

Setting the same PPI for different timers will prevent the VCPUs from running.
Setting the interrupt number on a VCPU configures all VCPUs created at that
time to use the number provided for a given timer, overwriting any previously
configured values on other VCPUs.  Userspace should configure the interrupt
numbers on at least one VCPU after creating all VCPUs and before running any
VCPUs.

.. _kvm_arm_vcpu_pvtime_ctrl:

3. GROUP: KVM_ARM_VCPU_PVTIME_CTRL
==================================

:Architectures: ARM64

3.1 ATTRIBUTE: KVM_ARM_VCPU_PVTIME_IPA
--------------------------------------

:Parameters: 64-bit base address

Returns:

	 =======  ======================================
	 -ENXIO   Stolen time not implemented
	 -EEXIST  Base address already set for this VCPU
	 -EINVAL  Base address not 64 byte aligned
	 =======  ======================================

Specifies the base address of the stolen time structure for this VCPU. The
base address must be 64 byte aligned and exist within a valid guest memory
region. See Documentation/virt/kvm/arm/pvtime.rst for more information
including the layout of the stolen time structure. Stolen time is not
supported for protected VMs (see Documentation/virt/kvm/arm/pkvm.rst).

4. GROUP: KVM_VCPU_TSC_CTRL
===========================

:Architectures: x86

4.1 ATTRIBUTE: KVM_VCPU_TSC_OFFSET
----------------------------------

:Parameters: 64-bit unsigned TSC offset

Returns:

	 ======= ======================================
	 -EFAULT Error reading/writing the provided
		 parameter address.
	 -ENXIO  Attribute not supported
	 ======= ======================================

Specifies the guest's TSC offset relative to the host's TSC. The guest's
TSC is then derived by the following equation:

  guest_tsc = ((host_tsc * tsc_ratio) >> tsc_frac_bits) + KVM_VCPU_TSC_OFFSET

The values of tsc_ratio and tsc_frac_bits can be obtained using
the KVM_VCPU_TSC_SCALE attribute.

This attribute is useful to adjust the guest's TSC on live migration,
so that the TSC counts the time during which the VM was paused. The
following describes a possible algorithm to use for this purpose.

From the source VMM process:

1. Invoke the KVM_GET_CLOCK ioctl to record the host TSC (host_tsc_src),
   kvmclock nanoseconds (guest_src), and host CLOCK_REALTIME nanoseconds
   (time_src) at a given moment (Tsrc). The host_tsc field is only valid
   when the returned flags include KVM_CLOCK_HOST_TSC.

2. For each vCPU[i]:

   a. Read the KVM_VCPU_TSC_OFFSET attribute to record the guest TSC offset
      (ofs_src[i]).

   b. Read the KVM_VCPU_TSC_SCALE attribute to record the guest TSC scaling
      ratio (ratio_src[i], frac_bits_src[i]). If the attribute is not
      supported (-ENXIO), there is no hardware TSC scaling and identity
      scaling applies: use ratio 1, frac_bits 0.

   c. Invoke the KVM_GET_TSC_KHZ ioctl to record the frequency of the
      guest's TSC (freq[i]).

   d. Use host_tsc_src and the scaling/offset factors to calculate this
      vCPU's TSC at time Tsrc:

      tsc_src[i] = ((host_tsc_src * ratio_src[i]) >> frac_bits_src[i]) + ofs_src[i]

      Note that frac_bits may be as high as 48, so this multiplication
      needs a 128-bit intermediate to avoid overflow.

3. Invoke the KVM_GET_CLOCK_GUEST ioctl on the boot vCPU to return the KVM
   clock as a function of the guest TSC (pvti_src). (This ioctl may not
   succeed if the host and guest TSCs are not consistent and well-behaved.)

From the destination VMM process:

4. Invoke the KVM_SET_TSC_KHZ ioctl to set the scaled frequency of the
   guest's TSC (freq[i]) — either on the VM before creating the vCPUs, or
   on each vCPU after creating it (as the exemplar test does). When using
   the per-vCPU form, create all the vCPUs before setting the frequency
   on any of them (each vCPU's creation synchronizes it at the default
   frequency, so interleaving creation with frequency changes fragments
   the TSC matching), and set the frequency before performing step 7 on
   that vCPU: KVM_VCPU_TSC_SCALE reports the ratio for the currently
   configured frequency.

5. Invoke the KVM_GET_CLOCK ioctl to record the host TSC (host_tsc_dst) and
   host CLOCK_REALTIME nanoseconds (time_dst) at a given moment (Tdst),
   again checking KVM_CLOCK_HOST_TSC in the returned flags.

6. Calculate the number of nanoseconds elapsed between Tsrc and Tdst:

   ΔT = time_dst - time_src

7. As each vCPU[i] is created:

   a. Read the KVM_VCPU_TSC_SCALE attribute to record the guest TSC scaling
      ratio (ratio_dst[i], frac_bits_dst[i]). As in step 2b, -ENXIO means
      identity scaling: use ratio 1, frac_bits 0.

   b. Calculate the intended guest TSC value at time Tdst, taking care
      with the units (ΔT is in nanoseconds; freq, as set by
      KVM_SET_TSC_KHZ, is in kHz):

      tsc_dst[i] = tsc_src[i] + (ΔT * freq[i] / 10^6)

      As in step 2d, this multiplication needs a 128-bit intermediate:
      the product exceeds a signed 64-bit value once ΔT reaches about
      51 minutes for a 3GHz guest.

   c. Use host_tsc_dst and the scaling factors to calculate this vCPU's
      raw scaled TSC at time Tdst without offsetting:

      raw_dst[i] = ((host_tsc_dst * ratio_dst[i]) >> frac_bits_dst[i])

   d. Calculate ofs_dst[i] = tsc_dst[i] - raw_dst[i] and set the resulting
      offset using the KVM_VCPU_TSC_OFFSET attribute.

8. If pvti_src was provided, invoke the KVM_SET_CLOCK_GUEST ioctl on the boot
   vCPU to restore the KVM clock as a precise function of the guest TSC.

9. If KVM_SET_CLOCK_GUEST was not available or failed (e.g. because the
   master clock is not active), fall back to the KVM_SET_CLOCK ioctl,
   providing the source nanoseconds from kvmclock (guest_src) and
   CLOCK_REALTIME (time_src) in their respective fields. Ensure that the
   KVM_CLOCK_REALTIME flag is set in the provided structure.

   KVM will restore the VM's kvmclock, accounting for elapsed time since
   the clock values were recorded. Note that this will cause problems in
   the guest (e.g., timeouts) unless CLOCK_REALTIME is synchronized between
   the source and destination, and a reasonably short time passes between
   the source pausing the VMs and the destination resuming them.
   Due to the KVM_[SG]ET_CLOCK API using CLOCK_REALTIME instead of
   CLOCK_TAI, leap seconds during the migration may also introduce errors.

4.2 ATTRIBUTE: KVM_VCPU_TSC_SCALE
---------------------------------

:Parameters: struct kvm_vcpu_tsc_scale

Returns:

	 ======= ======================================
	 -EFAULT Error writing the result to the
		 provided address.
	 -ENXIO  Attribute not supported (no TSC scaling)
	 -EINVAL Invalid request to write the attribute
	 ======= ======================================

This read-only attribute reports the guest's TSC scaling factor, in the form
of a fixed-point number represented by the following structure::

  struct kvm_vcpu_tsc_scale {
	__u64 tsc_ratio;
	__u64 tsc_frac_bits;
  };

The tsc_frac_bits field indicates the location of the fixed point, such that
host TSC values are converted to guest TSC using the formula:

  guest_tsc = ((host_tsc * tsc_ratio) >> tsc_frac_bits) + offset

Userspace can use this to precisely calculate the guest TSC from the host
TSC at any given moment. This is needed for accurate migration of guests,
as described in the documentation for the KVM_VCPU_TSC_OFFSET attribute.
