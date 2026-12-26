/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __X86_COCO_SEV_INTERNAL_H__
#define __X86_COCO_SEV_INTERNAL_H__

#define DR7_RESET_VALUE        0x400

extern u64 sev_hv_features;
extern u64 sev_secrets_pa;

struct svsm_ca_runtime_data {
	/*
	 * The CA registered with the SVSM for this CPU: the boot CA for the
	 * BSP, registered via SVSM_CORE_REMAP_CA during early boot, and the
	 * CA for each AP via SVSM_CORE_CREATE_VCPU.
	 *
	 * Unlike the GHCB, whose GPA is handed to the hypervisor on every
	 * VMGEXIT, the CA GPA is registered state inside the SVSM. It cannot
	 * be swapped for another page on the fly, only its contents can be
	 * saved and restored.
	 */
	struct svsm_ca *ca_page;
	u64 caa_pa;

	/*
	 * Reserve one page per CPU as backup storage for CA.
	 * It is needed when an NMI happens while the SVSM call uses the real
	 * CA, and the NMI handler itself is causing another SVSM call. In
	 * that case the CA content of the first SVSM call needs to be backed up
	 * and restored.
	 */
	struct svsm_ca backup_ca;

	/*
	 * Mark the per-cpu CAs as in-use to detect a nested SVSM call.
	 * There is no need for it to be atomic, because nothing is written to
	 * the CA between the read and the write of ca_active. So it is safe
	 * to use it when a nested SVSM call happens before the write.
	 *
	 * This is necessary for example in the SVSM CALL->NMI->SVSM CALL case
	 * when the NMI happens while the first SVSM call uses the CA. When the
	 * NMI code raises a second SVSM call it might overwrite the contents of
	 * the CA written by the first SVSM call. To avoid this the content of
	 * the CA is saved and restored when the CA is detected to be in use
	 * already.
	 */
	bool ca_active;
	bool backup_ca_active;
};

/* #VC handler runtime per-CPU data */
struct sev_es_runtime_data {
	struct ghcb ghcb_page;

	/*
	 * Reserve one page per CPU as backup storage for the unencrypted GHCB.
	 * It is needed when an NMI happens while the #VC handler uses the real
	 * GHCB, and the NMI handler itself is causing another #VC exception. In
	 * that case the GHCB content of the first handler needs to be backed up
	 * and restored.
	 */
	struct ghcb backup_ghcb;

	/*
	 * Mark the per-cpu GHCBs as in-use to detect nested #VC exceptions.
	 * There is no need for it to be atomic, because nothing is written to
	 * the GHCB between the read and the write of ghcb_active. So it is safe
	 * to use it when a nested #VC exception happens before the write.
	 *
	 * This is necessary for example in the #VC->NMI->#VC case when the NMI
	 * happens while the first #VC handler uses the GHCB. When the NMI code
	 * raises a second #VC handler it might overwrite the contents of the
	 * GHCB written by the first handler. To avoid this the content of the
	 * GHCB is saved and restored when the GHCB is detected to be in use
	 * already.
	 */
	bool ghcb_active;
	bool backup_ghcb_active;

	/*
	 * Cached DR7 value - write it on DR7 writes and return it on reads.
	 * That value will never make it to the real hardware DR7 as debugging
	 * is currently unsupported in SEV-ES guests.
	 */
	unsigned long dr7;

	struct svsm_ca_runtime_data *ca_runtime_data;
};

struct ghcb_state {
	struct ghcb *ghcb;
};

struct caa_state {
	struct svsm_ca *caa;
};

extern struct svsm_ca boot_svsm_ca_page;

struct ghcb *__sev_get_ghcb(struct ghcb_state *state);
void __sev_put_ghcb(struct ghcb_state *state);

DECLARE_PER_CPU(struct sev_es_runtime_data*, runtime_data);
DECLARE_PER_CPU(struct sev_es_save_area *, sev_vmsa);

void early_set_pages_state(unsigned long vaddr, unsigned long paddr,
			   unsigned long npages, const struct psc_desc *desc);

extern u64 boot_svsm_caa_pa;

enum es_result verify_exception_info(struct ghcb *ghcb, struct es_em_ctxt *ctxt);
void vc_forward_exception(struct es_em_ctxt *ctxt);
void svsm_pval_pages(struct snp_psc_desc *desc);
int svsm_perform_call_protocol(struct svsm_call *call);
int __svsm_perform_call_protocol(struct svsm_call *call);
bool snp_svsm_vtpm_probe(void);

noinstr void kernel_exc_vmm_communication(struct pt_regs *regs, unsigned long error_code);
noinstr void user_exc_vmm_communication(struct pt_regs *regs, unsigned long error_code);

static inline u64 sev_es_rd_ghcb_msr(void)
{
	return native_rdmsrq(MSR_AMD64_SEV_ES_GHCB);
}

static __always_inline void sev_es_wr_ghcb_msr(u64 val)
{
	native_wrmsrq(MSR_AMD64_SEV_ES_GHCB, val);
}

enum es_result __vc_handle_msr(struct ghcb *ghcb, struct es_em_ctxt *ctxt, bool write);

u64 get_hv_features(void);

const struct snp_cpuid_table *snp_cpuid_get_table(void);

static inline u64 svsm_get_caa_pa(void)
{
	if (!sev_cfg.use_cas)
		return boot_svsm_caa_pa;

	return this_cpu_read(runtime_data)->ca_runtime_data->caa_pa;
}

static inline u64 svsm_get_cpu_caa_pa(int cpu)
{
	struct sev_es_runtime_data *data = per_cpu(runtime_data, cpu);

	if (!data || !data->ca_runtime_data)
		return 0;

	return data->ca_runtime_data->caa_pa;
}

struct svsm_ca *__svsm_get_caa(struct caa_state *state);
void __svsm_put_caa(struct caa_state *state);

static inline void __pval_terminate(u64 pfn, bool action, unsigned int page_size,
				    int ret, u64 svsm_ret)
{
	WARN(1, "PVALIDATE failure: pfn: 0x%llx, action: %u, size: %u, ret: %d, svsm_ret: 0x%llx\n",
	     pfn, action, page_size, ret, svsm_ret);

	sev_es_terminate(SEV_TERM_SET_LINUX, GHCB_TERM_PVALIDATE);
}

#endif /* __X86_COCO_SEV_INTERNAL_H__ */
