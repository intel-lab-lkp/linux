// SPDX-License-Identifier: GPL-2.0
/*
 * vgic_dist_reenable - check that interrupts made pending while the
 * distributor is disabled are taken once the guest enables it again.
 *
 * Each interrupt becomes pending with GICD_CTLR.EnableGrp1 clear: a level SPI
 * driven by userspace with KVM_IRQ_LINE, which stays high, the virtual timer,
 * which is a HW-mapped PPI, and an LPI signalled with KVM_SIGNAL_MSI.
 */
#include <linux/sizes.h>
#include "kvm_util.h"
#include "processor.h"
#include "arch_timer.h"
#include "gic.h"
#include "gic_v3.h"
#include "gic_v3_its.h"
#include "vgic.h"
#include "ucall.h"

#define SPI_ID		(MIN_SPI + 3)
#define LPI_ID		8192
#define WAIT_MS		100
#define TEST_MEMSLOT	1

enum { SYNC_SPI_RAISE = 1, SYNC_SPI_LOWER, SYNC_LPI };

static unsigned int spi_irqs, timer_irqs, lpi_irqs;
static u32 vtimer_irq;

static struct {
	gpa_t	device_table;
	gpa_t	collection_table;
	gpa_t	cmdq;
	void	*cmdq_va;
	gpa_t	itt;
	gpa_t	prop_table;
	gpa_t	pend_table;
} its_data;

static void guest_irq(struct ex_regs *regs)
{
	unsigned int intid = gic_get_and_ack_irq();

	if (intid == IAR_SPURIOUS)
		return;

	if (intid == SPI_ID) {
		/* Still high until userspace lowers it */
		gic_irq_disable(SPI_ID);
		WRITE_ONCE(spi_irqs, spi_irqs + 1);
	} else if (intid == vtimer_irq) {
		timer_set_ctl(VIRTUAL, CTL_IMASK);
		WRITE_ONCE(timer_irqs, timer_irqs + 1);
	} else if (intid == LPI_ID) {
		WRITE_ONCE(lpi_irqs, lpi_irqs + 1);
	} else {
		GUEST_FAIL("unexpected IRQ %u", intid);
	}
	gic_set_eoi(intid);
}

static void dist_set(u32 ctlr)
{
	writel(ctlr, GICD_BASE_GVA + GICD_CTLR);
	while (readl(GICD_BASE_GVA + GICD_CTLR) & GICD_CTLR_RWP)
		cpu_relax();
}

static void spin_ms(unsigned int ms)
{
	u64 end = timer_get_cntct(VIRTUAL) + msec_to_cycles(ms);

	while (timer_get_cntct(VIRTUAL) < end)
		cpu_relax();
}

static void wait_for(unsigned int *count)
{
	u64 end = timer_get_cntct(VIRTUAL) + msec_to_cycles(WAIT_MS);

	while (!READ_ONCE(*count) && timer_get_cntct(VIRTUAL) < end)
		cpu_relax();
}

/* Map event 0 of device 0 to LPI_ID on vCPU 0 */
static void guest_setup_lpi(void)
{
	gic_rdist_enable_lpis(its_data.prop_table, SZ_64K, its_data.pend_table);
	its_init(its_data.collection_table, SZ_64K, its_data.device_table, SZ_64K,
		 its_data.cmdq, SZ_64K);
	its_send_mapc_cmd(its_data.cmdq_va, 0, 0, true);
	its_send_mapd_cmd(its_data.cmdq_va, 0, its_data.itt, SZ_64K, true);
	its_send_mapti_cmd(its_data.cmdq_va, 0, 0, 0, LPI_ID);
	its_send_invall_cmd(its_data.cmdq_va, 0);
	its_send_sync_cmd(its_data.cmdq_va, 0);
}

static void guest_code(void)
{
	u32 ctlr;

	gic_init(GIC_V3, 1);
	guest_setup_lpi();
	ctlr = readl(GICD_BASE_GVA + GICD_CTLR);
	gic_irq_enable(SPI_ID);
	gic_irq_enable(vtimer_irq);

	/* SPI: raised by userspace while the distributor is off */
	local_irq_disable();
	dist_set(0);
	GUEST_SYNC(SYNC_SPI_RAISE);
	dist_set(ctlr);
	local_irq_enable();
	wait_for(&spi_irqs);
	GUEST_SYNC(SYNC_SPI_LOWER);

	/* vtimer: expires while the distributor is off */
	local_irq_disable();
	dist_set(0);
	timer_set_cval(VIRTUAL, timer_get_cntct(VIRTUAL) + msec_to_cycles(1));
	timer_set_ctl(VIRTUAL, CTL_ENABLE);
	while (!(timer_get_ctl(VIRTUAL) & CTL_ISTATUS))
		cpu_relax();
	/* Let the host observe the expiry before the distributor comes back */
	spin_ms(5);
	dist_set(ctlr);
	local_irq_enable();
	wait_for(&timer_irqs);

	/* LPI: an MSI is sent while the distributor is off */
	local_irq_disable();
	dist_set(0);
	GUEST_SYNC(SYNC_LPI);
	dist_set(ctlr);
	local_irq_enable();
	wait_for(&lpi_irqs);

	__GUEST_ASSERT(spi_irqs == 1 && timer_irqs == 1 && lpi_irqs == 1,
		       "raised while the distributor was disabled: SPI %u IRQs, vtimer %u IRQs, LPI %u IRQs",
		       spi_irqs, timer_irqs, lpi_irqs);

	GUEST_DONE();
}

static void setup_its_data(struct kvm_vm *vm)
{
	size_t pages_64k = vm_calc_num_guest_pages(vm->mode, SZ_64K);
	/* Device, collection and LPI property tables, command queue, ITT, LPI pending table */
	size_t sz = 6 * SZ_64K;
	gpa_t base = ((vm_compute_max_gfn(vm) + 1) * vm->page_size) - sz;
	u8 *prop;

	vm_override_mem_region(vm, MEM_REGION_TEST_EXTRA, VM_MEM_SRC_ANONYMOUS,
			       base, TEST_MEMSLOT, sz / vm->page_size);

	its_data.device_table = vm_phy_pages_alloc(vm, pages_64k, MEM_REGION_TEST_EXTRA);
	its_data.collection_table = vm_phy_pages_alloc(vm, pages_64k, MEM_REGION_TEST_EXTRA);
	its_data.cmdq = vm_phy_pages_alloc(vm, pages_64k, MEM_REGION_TEST_EXTRA);
	virt_map(vm, its_data.cmdq, its_data.cmdq, pages_64k);
	its_data.cmdq_va = (void *)its_data.cmdq;
	its_data.itt = vm_phy_pages_alloc(vm, pages_64k, MEM_REGION_TEST_EXTRA);
	its_data.prop_table = vm_phy_pages_alloc(vm, pages_64k, MEM_REGION_TEST_EXTRA);
	its_data.pend_table = vm_phy_pages_alloc(vm, pages_64k, MEM_REGION_TEST_EXTRA);

	prop = addr_gpa2hva(vm, its_data.prop_table);
	prop[LPI_ID - 8192] = 0xa0 | LPI_PROP_GROUP1 | LPI_PROP_ENABLED;

	sync_global_to_guest(vm, its_data);
}

static void signal_lpi(struct kvm_vm *vm)
{
	gpa_t db = GITS_BASE_GPA + GITS_TRANSLATER;
	struct kvm_msi msi = {
		.address_lo	= db,
		.address_hi	= db >> 32,
		.data		= 0,
		.devid		= 0,
		.flags		= KVM_MSI_VALID_DEVID,
	};

	/* 1 means the MSI was translated by the ITS */
	TEST_ASSERT(__vm_ioctl(vm, KVM_SIGNAL_MSI, &msi) == 1,
		    "KVM_SIGNAL_MSI failed");
}

int main(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	int its_fd;

	TEST_REQUIRE(kvm_supports_vgic_v3());

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_init_descriptor_tables(vm);
	vcpu_init_descriptor_tables(vcpu);
	vm_install_exception_handler(vm, VECTOR_IRQ_CURRENT, guest_irq);
	vtimer_irq = vcpu_get_vtimer_irq(vcpu);
	sync_global_to_guest(vm, vtimer_irq);
	its_fd = vgic_its_setup(vm);
	setup_its_data(vm);

	for (;;) {
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_MMIO);
		switch (get_ucall(vcpu, &uc)) {
		case UCALL_SYNC:
			if (uc.args[1] == SYNC_LPI)
				signal_lpi(vm);
			else
				kvm_arm_irq_line(vm, SPI_ID,
						 uc.args[1] == SYNC_SPI_RAISE);
			break;
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			break;
		case UCALL_DONE:
			pr_info("PASS: SPI, vtimer and LPI made pending while the distributor was disabled were delivered\n");
			close(its_fd);
			kvm_vm_free(vm);
			return 0;
		default:
			TEST_FAIL("unexpected ucall %lu", uc.cmd);
		}
	}
}
