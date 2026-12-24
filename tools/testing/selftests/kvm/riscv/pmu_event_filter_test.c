// SPDX-License-Identifier: GPL-2.0
/*
 * Test KVM_SET_PMU_EVENT_FILTER for SBI PMU events on RISC-V.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <linux/perf_event.h>

#include "kvm_util.h"
#include "test_util.h"
#include "processor.h"
#include "ucall_common.h"
#include "sbi.h"

#define EV_CYCLES SBI_PMU_HW_CPU_CYCLES
#define EV_INSTR SBI_PMU_HW_INSTRUCTIONS
#define EV_RAW 0x20000
#define EV_RAWV2 0x30000
#define MAX_EVENTS 256

static_assert(sizeof(struct kvm_pmu_event) == 16);
static_assert(offsetof(struct kvm_pmu_event_filter, events) == 16);

enum test_stage {
	STAGE_CYCLES,
	STAGE_INSTRUCTIONS,
	STAGE_RAW_A,
	STAGE_RAW_B,
	STAGE_RAWV2_A,
	STAGE_RAWV2_B,
	STAGE_BAD_ZERO,
	STAGE_BAD_RAW_CODE,
	STAGE_BAD_RAWV2_CODE,
	STAGE_BAD_INDEX_HIGH,
	STAGE_BAD_HW_DATA,
	STAGE_BAD_CACHE_DATA,
	STAGE_BAD_CACHE_ID,
	STAGE_BAD_CACHE_OP,
	STAGE_BAD_FW_DATA,
	STAGE_BAD_FW_RESERVED,
	STAGE_BAD_FW_RESERVED_LAST,
	STAGE_FW_IMPL_UNSUPPORTED,
	STAGE_FW_IMPL_LAST_UNSUPPORTED,
	STAGE_FW_PLATFORM_UNSUPPORTED,
	STAGE_FW_STANDARD,
	STAGE_BAD_FW_IMPL_DATA,
	STAGE_BAD_FW_IMPL_LAST_DATA,
	STAGE_BAD_FW_PLATFORM_DATA,
	STAGE_BAD_RAW_DATA,
	STAGE_BAD_RAWV2_DATA,
};

static unsigned int guest_stage;

static int guest_find_programmable_counter(void)
{
	struct sbiret ret;
	union sbi_pmu_ctr_info info;
	unsigned long count, i;

	ret = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_NUM_COUNTERS,
			0, 0, 0, 0, 0, 0);
	GUEST_ASSERT_EQ(ret.error, SBI_SUCCESS);
	count = ret.value;

	for (i = 3; i < count; i++) {
		ret = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_COUNTER_GET_INFO,
				i, 0, 0, 0, 0, 0);
		if (ret.error || ret.value == -1)
			continue;
		info.value = ret.value;
		if (info.type == SBI_PMU_CTR_TYPE_HW)
			return i;
	}

	return -1;
}

static int guest_find_firmware_counter(void)
{
	struct sbiret ret;
	union sbi_pmu_ctr_info info;
	unsigned long count, i;

	ret = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_NUM_COUNTERS,
			0, 0, 0, 0, 0, 0);
	if (ret.error)
		return -1;
	count = ret.value;
	for (i = 0; i < count; i++) {
		ret = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_COUNTER_GET_INFO,
				i, 0, 0, 0, 0, 0);
		if (ret.error)
			continue;
		info.value = ret.value;
		if (info.type == SBI_PMU_CTR_TYPE_FW)
			return i;
	}
	return -1;
}

static void guest_code(void)
{
	for (;;) {
		struct sbiret ret, start, stop;
		unsigned long event_idx = EV_CYCLES;
		unsigned long event_data = 0;
		unsigned long ctr_base = 0, ctr_mask = 1, flags = 0;
		int programmable_ctr;

		switch (READ_ONCE(guest_stage)) {
		case STAGE_INSTRUCTIONS:
			event_idx = EV_INSTR;
			ctr_base = 2;
			ctr_mask = 1;
			break;
		case STAGE_FW_STANDARD:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) |
				SBI_PMU_FW_MISALIGNED_LOAD;
			programmable_ctr = guest_find_firmware_counter();
			if (programmable_ctr < 0) {
				GUEST_SYNC1(SBI_ERR_NOT_SUPPORTED);
				continue;
			}
			ctr_base = programmable_ctr;
			ctr_mask = 1;
			break;
		case STAGE_RAW_A:
			event_idx = EV_RAW;
			event_data = 1;
			goto raw_event;
		case STAGE_RAW_B:
			event_idx = EV_RAW;
			event_data = 2;
			goto raw_event;
		case STAGE_RAWV2_A:
			event_idx = EV_RAWV2;
			event_data = 1;
			goto raw_event;
		case STAGE_RAWV2_B:
			event_idx = EV_RAWV2;
			event_data = 2;
raw_event:
			programmable_ctr = guest_find_programmable_counter();
			if (programmable_ctr < 0) {
				GUEST_SYNC1(SBI_ERR_NOT_SUPPORTED);
				continue;
			}
			ctr_base = programmable_ctr;
			ctr_mask = 1;
			break;
		case STAGE_BAD_ZERO:
			event_idx = 0;
			break;
		case STAGE_BAD_RAW_CODE:
			event_idx = EV_RAW | 1;
			event_data = 2;
			break;
		case STAGE_BAD_RAWV2_CODE:
			event_idx = EV_RAWV2 | 1;
			event_data = 2;
			break;
		case STAGE_BAD_INDEX_HIGH:
			event_idx = EV_CYCLES | BIT(20);
			break;
		case STAGE_BAD_HW_DATA:
			event_data = 1;
			break;
		case STAGE_BAD_CACHE_DATA:
			event_idx = SBI_PMU_EVENT_TYPE_CACHE << 16;
			event_data = 1;
			break;
		case STAGE_BAD_CACHE_ID:
			event_idx = (SBI_PMU_EVENT_TYPE_CACHE << 16) |
				(PERF_COUNT_HW_CACHE_MAX << 3);
			break;
		case STAGE_BAD_CACHE_OP:
			event_idx = (SBI_PMU_EVENT_TYPE_CACHE << 16) |
				(PERF_COUNT_HW_CACHE_OP_MAX << 1);
			break;
		case STAGE_BAD_FW_DATA:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) |
				SBI_PMU_FW_MISALIGNED_LOAD;
			event_data = 1;
			break;
		case STAGE_BAD_FW_RESERVED:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 22;
			break;
		case STAGE_BAD_FW_RESERVED_LAST:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 255;
			break;
		case STAGE_FW_IMPL_UNSUPPORTED:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 256;
			break;
		case STAGE_FW_IMPL_LAST_UNSUPPORTED:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65534;
			break;
		case STAGE_FW_PLATFORM_UNSUPPORTED:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65535;
			event_data = 1;
			break;
		case STAGE_BAD_FW_IMPL_DATA:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 256;
			event_data = 1;
			break;
		case STAGE_BAD_FW_IMPL_LAST_DATA:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65534;
			event_data = 1;
			break;
		case STAGE_BAD_FW_PLATFORM_DATA:
			event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65535;
			event_data = 1ULL << 62;
			break;
		case STAGE_BAD_RAW_DATA:
			event_idx = EV_RAW;
			event_data = 1ULL << 48;
			break;
		case STAGE_BAD_RAWV2_DATA:
			event_idx = EV_RAWV2;
			event_data = 1ULL << 56;
			break;
		default:
			break;
		}

		ret = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_COUNTER_CFG_MATCH,
				ctr_base, ctr_mask, flags, event_idx,
				event_data, 0);
		if (ret.error) {
			GUEST_SYNC1(ret.error);
			continue;
		}

		start = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_COUNTER_START,
				  ret.value, 1, 0, 0, 0, 0);
		GUEST_ASSERT_EQ(start.error, SBI_SUCCESS);
		stop = sbi_ecall(SBI_EXT_PMU, SBI_EXT_PMU_COUNTER_STOP,
				 ret.value, 1, SBI_PMU_STOP_FLAG_RESET,
				 0, 0, 0);
		GUEST_ASSERT_EQ(stop.error, SBI_SUCCESS);
		GUEST_SYNC1(SBI_SUCCESS);
	}
}

static struct kvm_pmu_event_filter *
build_filter(__u32 action, const struct kvm_pmu_event *events, __u32 nevents)
{
	struct kvm_pmu_event_filter *filter;
	size_t size = sizeof(*filter) + (size_t)nevents * sizeof(*events);

	filter = calloc(1, size);
	TEST_ASSERT(filter, "calloc(pmu_event_filter)");
	filter->action = action;
	filter->nevents = nevents;
	if (nevents && events)
		memcpy(filter->events, events, nevents * sizeof(*events));
	return filter;
}

static int try_set_filter(struct kvm_vm *vm, __u32 action,
			  const struct kvm_pmu_event *events, __u32 nevents)
{
	struct kvm_pmu_event_filter *filter = build_filter(action, events, nevents);
	int ret;

	errno = 0;
	ret = __vm_ioctl(vm, KVM_SET_PMU_EVENT_FILTER, filter);

	free(filter);
	return ret;
}

static void set_filter(struct kvm_vm *vm, __u32 action,
		       const struct kvm_pmu_event *events, __u32 nevents)
{
	int ret;

	errno = 0;
	ret = try_set_filter(vm, action, events, nevents);
	TEST_ASSERT_EQ(ret, 0);
}

static long run_stage(struct kvm_vm *vm, struct kvm_vcpu *vcpu,
		      enum test_stage stage)
{
	struct ucall uc;

	write_guest_global(vm, guest_stage, stage);
	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_SYNC);
	return (long)uc.args[0];
}

static void test_filter_case(struct kvm_vm *vm, struct kvm_vcpu *vcpu,
			     enum test_stage stage, __u32 action,
			     const struct kvm_pmu_event *events, __u32 nevents,
			     long expected, const char *name)
{
	long actual;

	set_filter(vm, action, events, nevents);
	actual = run_stage(vm, vcpu, stage);
	TEST_ASSERT_EQ(actual, expected);
	pr_info("%s: result=%ld\n", name, actual);
}

static void test_invalid_guest_events(struct kvm_vm *vm, struct kvm_vcpu *vcpu)
{
	static const enum test_stage invalid_stages[] = {
		STAGE_BAD_ZERO,
		STAGE_BAD_RAW_CODE,
		STAGE_BAD_RAWV2_CODE,
		STAGE_BAD_INDEX_HIGH,
		STAGE_BAD_HW_DATA,
		STAGE_BAD_CACHE_DATA,
		STAGE_BAD_CACHE_ID,
		STAGE_BAD_CACHE_OP,
		STAGE_BAD_FW_DATA,
		STAGE_BAD_FW_RESERVED,
		STAGE_BAD_FW_RESERVED_LAST,
		STAGE_BAD_FW_IMPL_DATA,
		STAGE_BAD_FW_IMPL_LAST_DATA,
		STAGE_BAD_FW_PLATFORM_DATA,
		STAGE_BAD_RAW_DATA,
		STAGE_BAD_RAWV2_DATA,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(invalid_stages); i++)
		TEST_ASSERT_EQ(run_stage(vm, vcpu, invalid_stages[i]),
			       SBI_ERR_INVALID_PARAM);
	pr_info("invalid guest event_idx/event_data requests rejected\n");
}

static void test_invalid_filters(struct kvm_vm *vm, struct kvm_vcpu *vcpu)
{
	const struct kvm_pmu_event cycles = { .event_idx = EV_CYCLES };
	struct kvm_pmu_event invalid = { 0 };
	struct kvm_pmu_event_filter *filter;
	static const struct kvm_pmu_event invalid_events[] = {
		{ .event_idx = 0 },
		{ .event_idx = EV_RAW | 1 },
		{ .event_idx = EV_RAWV2 | 1 },
		{ .event_idx = EV_CYCLES | BIT(20) },
		{ .event_idx = EV_RAW, .event_data = 1ULL << 48 },
		{ .event_idx = EV_RAWV2, .event_data = 1ULL << 56 },
		{ .event_idx = EV_CYCLES, .event_data = 1 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_CACHE << 16), .event_data = 1 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) |
			SBI_PMU_FW_MISALIGNED_LOAD, .event_data = 1 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 22 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 255 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 256,
			.event_data = 1 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65534,
			.event_data = 1 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65535,
			.event_data = 1ULL << 62 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_CACHE << 16) |
			(PERF_COUNT_HW_CACHE_MAX << 3) },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_CACHE << 16) |
			(PERF_COUNT_HW_CACHE_OP_MAX << 1) },
	};
	unsigned int i;
	int ret;

	set_filter(vm, KVM_PMU_EVENT_ACTION_DENY, &cycles, 1);

	ret = try_set_filter(vm, 2, &cycles, 1);
	TEST_ASSERT(ret < 0 && errno == EINVAL, "invalid action accepted");

	filter = build_filter(KVM_PMU_EVENT_ACTION_ALLOW, &cycles, 1);
	filter->pad[0] = 1;
	errno = 0;
	ret = __vm_ioctl(vm, KVM_SET_PMU_EVENT_FILTER, filter);
	free(filter);
	TEST_ASSERT(ret < 0 && errno == EINVAL, "filter padding accepted");
	filter = build_filter(KVM_PMU_EVENT_ACTION_ALLOW, &cycles, 1);
	filter->pad[1] = 1;
	errno = 0;
	ret = __vm_ioctl(vm, KVM_SET_PMU_EVENT_FILTER, filter);
	free(filter);
	TEST_ASSERT(ret < 0 && errno == EINVAL, "filter pad[1] accepted");

	invalid = cycles;
	invalid.pad = 1;
	ret = try_set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW, &invalid, 1);
	TEST_ASSERT(ret < 0 && errno == EINVAL, "event padding accepted");

	for (i = 0; i < ARRAY_SIZE(invalid_events); i++) {
		errno = 0;
		ret = try_set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW,
				     &invalid_events[i], 1);
		TEST_ASSERT(ret < 0 && errno == EINVAL,
			    "invalid event %u accepted, ret=%d errno=%d",
			    i, ret, errno);
		TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_CYCLES),
			       SBI_ERR_NOT_SUPPORTED);
	}

	errno = 0;
	ret = __vm_ioctl(vm, KVM_SET_PMU_EVENT_FILTER,
			 (struct kvm_pmu_event_filter *)-1UL);
	TEST_ASSERT(ret < 0 && errno == EFAULT, "invalid user pointer accepted");

	errno = 0;
	ret = try_set_filter(vm, KVM_PMU_EVENT_ACTION_DENY, NULL, MAX_EVENTS + 1);
	TEST_ASSERT(ret < 0 && errno == E2BIG, "oversized filter accepted");

	/* Rejected replacements leave the previously installed DENY active. */
	TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_CYCLES), SBI_ERR_NOT_SUPPORTED);
	pr_info("invalid ioctl filters rejected and previous filter retained\n");
}

static void test_instructions(struct kvm_vm *vm, struct kvm_vcpu *vcpu,
			      const struct kvm_pmu_event *instructions)
{
	long probe;

	set_filter(vm, KVM_PMU_EVENT_ACTION_DENY, NULL, 0);
	probe = run_stage(vm, vcpu, STAGE_INSTRUCTIONS);
	if (probe) {
		pr_info("Instructions probe failed (%ld), SKIP positive case\n",
			probe);
		test_filter_case(vm, vcpu, STAGE_CYCLES,
				 KVM_PMU_EVENT_ACTION_ALLOW, instructions, 1,
				 SBI_ERR_NOT_SUPPORTED,
				 "ALLOW instructions rejects cycles");
		return;
	}

	test_filter_case(vm, vcpu, STAGE_INSTRUCTIONS,
			 KVM_PMU_EVENT_ACTION_ALLOW, instructions, 1,
			 SBI_SUCCESS, "ALLOW instructions");
	test_filter_case(vm, vcpu, STAGE_CYCLES,
			 KVM_PMU_EVENT_ACTION_ALLOW, instructions, 1,
			 SBI_ERR_NOT_SUPPORTED, "ALLOW instructions rejects cycles");
	test_filter_case(vm, vcpu, STAGE_INSTRUCTIONS,
			 KVM_PMU_EVENT_ACTION_DENY, instructions, 1,
			 SBI_ERR_NOT_SUPPORTED, "DENY instructions");
	test_filter_case(vm, vcpu, STAGE_CYCLES,
			 KVM_PMU_EVENT_ACTION_DENY, instructions, 1,
			 SBI_SUCCESS, "DENY instructions permits cycles");
}

static void test_firmware_events(struct kvm_vm *vm, struct kvm_vcpu *vcpu)
{
	const struct kvm_pmu_event impl = {
		.event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 256,
	};
	const struct kvm_pmu_event impl_last = {
		.event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65534,
	};
	const struct kvm_pmu_event platform = {
		.event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65535,
		.event_data = 1,
	};
	const struct kvm_pmu_event standard = {
		.event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) |
			SBI_PMU_FW_MISALIGNED_LOAD,
	};
	const struct kvm_pmu_event valid_firmware[] = {
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 256 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65534 },
		{ .event_idx = (SBI_PMU_EVENT_TYPE_FW << 16) | 65535,
		  .event_data = 1 },
	};
	long result;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(valid_firmware); i++) {
		errno = 0;
		ret = try_set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW,
				     &valid_firmware[i], 1);
		TEST_ASSERT_EQ(ret, 0);
	}

	set_filter(vm, KVM_PMU_EVENT_ACTION_DENY, NULL, 0);
	TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_BAD_FW_RESERVED),
		       SBI_ERR_INVALID_PARAM);
	TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_BAD_FW_RESERVED_LAST),
		       SBI_ERR_INVALID_PARAM);
	TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_BAD_FW_IMPL_DATA),
		       SBI_ERR_INVALID_PARAM);
	TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_BAD_FW_IMPL_LAST_DATA),
		       SBI_ERR_INVALID_PARAM);
	TEST_ASSERT_EQ(run_stage(vm, vcpu, STAGE_BAD_FW_PLATFORM_DATA),
		       SBI_ERR_INVALID_PARAM);

	set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW, &impl, 1);
	result = run_stage(vm, vcpu, STAGE_FW_IMPL_UNSUPPORTED);
	TEST_ASSERT_EQ(result, SBI_ERR_NOT_SUPPORTED);
	set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW, &impl_last, 1);
	result = run_stage(vm, vcpu, STAGE_FW_IMPL_LAST_UNSUPPORTED);
	TEST_ASSERT_EQ(result, SBI_ERR_NOT_SUPPORTED);
	set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW, &platform, 1);
	result = run_stage(vm, vcpu, STAGE_FW_PLATFORM_UNSUPPORTED);
	TEST_ASSERT_EQ(result, SBI_ERR_NOT_SUPPORTED);

	set_filter(vm, KVM_PMU_EVENT_ACTION_ALLOW, &standard, 1);
	result = run_stage(vm, vcpu, STAGE_FW_STANDARD);
	if (!result) {
		test_filter_case(vm, vcpu, STAGE_FW_STANDARD,
				 KVM_PMU_EVENT_ACTION_DENY, &standard, 1,
				 SBI_ERR_NOT_SUPPORTED, "DENY standard firmware event");
		pr_info("standard firmware event ALLOW/DENY executed\n");
	} else {
		pr_info("standard firmware runtime returned %ld, SKIP\n", result);
	}
	pr_info("Firmware encoding boundaries and unsupported Guest requests tested\n");
}

static void test_raw_events(struct kvm_vm *vm, struct kvm_vcpu *vcpu,
			    bool rawv2)
{
	struct kvm_pmu_event event_a = {
		.event_idx = rawv2 ? EV_RAWV2 : EV_RAW,
		.event_data = 1,
	};
	struct kvm_pmu_event event_b = {
		.event_idx = rawv2 ? EV_RAWV2 : EV_RAW,
		.event_data = 2,
	};
	enum test_stage stage_b = rawv2 ? STAGE_RAWV2_B : STAGE_RAW_B;
	const char *kind = rawv2 ? "RAWv2" : "RAW";
	long probe;

	set_filter(vm, KVM_PMU_EVENT_ACTION_DENY, NULL, 0);
	probe = run_stage(vm, vcpu, stage_b);
	if (probe) {
		pr_info("%s event_data=2 probe returned SBI error %ld, SKIP\n",
			kind, probe);
		return;
	}

	test_filter_case(vm, vcpu, stage_b, KVM_PMU_EVENT_ACTION_ALLOW,
			 &event_a, 1, SBI_ERR_NOT_SUPPORTED,
			 rawv2 ? "RAWv2 ALLOW A denies B" : "RAW ALLOW A denies B");
	test_filter_case(vm, vcpu, stage_b, KVM_PMU_EVENT_ACTION_DENY,
			 &event_a, 1, SBI_SUCCESS,
			 rawv2 ? "RAWv2 DENY A allows B" : "RAW DENY A allows B");
	test_filter_case(vm, vcpu, stage_b, KVM_PMU_EVENT_ACTION_ALLOW,
			 &event_b, 1, SBI_SUCCESS,
			 rawv2 ? "RAWv2 ALLOW B" : "RAW ALLOW B");
	test_filter_case(vm, vcpu, stage_b, KVM_PMU_EVENT_ACTION_DENY,
			 &event_b, 1, SBI_ERR_NOT_SUPPORTED,
			 rawv2 ? "RAWv2 DENY B" : "RAW DENY B");
	pr_info("%s event_data distinction executed using event_data 1 and 2\n", kind);
}

int main(void)
{
	const struct kvm_pmu_event cycles = { .event_idx = EV_CYCLES };
	const struct kvm_pmu_event instructions = { .event_idx = EV_INSTR };
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpu;

	TEST_REQUIRE(kvm_has_cap(KVM_CAP_PMU_EVENT_FILTER));
	vm = vm_create_with_one_vcpu(&vcpu, guest_code);

	if (run_stage(vm, vcpu, STAGE_CYCLES)) {
		pr_info("baseline cycle event unavailable, SKIP PMU runtime cases\n");
		test_invalid_filters(vm, vcpu);
		kvm_vm_free(vm);
		exit(KSFT_SKIP);
	}

	test_filter_case(vm, vcpu, STAGE_CYCLES, KVM_PMU_EVENT_ACTION_DENY,
			 &cycles, 1, SBI_ERR_NOT_SUPPORTED, "DENY cycles");
	test_filter_case(vm, vcpu, STAGE_CYCLES, KVM_PMU_EVENT_ACTION_ALLOW,
			 &cycles, 1, SBI_SUCCESS, "ALLOW cycles");
	test_instructions(vm, vcpu, &instructions);
	test_firmware_events(vm, vcpu);
	test_filter_case(vm, vcpu, STAGE_CYCLES, KVM_PMU_EVENT_ACTION_ALLOW,
			 NULL, 0, SBI_ERR_NOT_SUPPORTED, "empty ALLOW");
	test_filter_case(vm, vcpu, STAGE_CYCLES, KVM_PMU_EVENT_ACTION_DENY,
			 NULL, 0, SBI_SUCCESS, "empty DENY clears restriction");

	test_raw_events(vm, vcpu, false);
	test_raw_events(vm, vcpu, true);
	test_invalid_filters(vm, vcpu);
	test_invalid_guest_events(vm, vcpu);

	kvm_vm_free(vm);
	return 0;
}
