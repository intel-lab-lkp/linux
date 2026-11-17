// SPDX-License-Identifier: GPL-2.0-only
/*
 * Common CPER section reporting.
 *
 * Copyright (C) 2013 Intel Corp.
 * Author: Chen, Gong <gong.chen@intel.com>
 */

#include <linux/acpi.h>
#include <linux/aer.h>
#include <linux/cper.h>
#include <linux/export.h>
#include <linux/pci.h>
#include <linux/ratelimit.h>
#include <linux/ras.h>
#include <cxl/event.h>
#include <acpi/ghes.h>
#include <ras/ras_event.h>

#include "apei-internal.h"

/*
 * PCIe AER errors need to be sent to the AER driver for reporting and
 * recovery. The CPER severities map to the following AER severities and
 * require the following handling:
 *
 * CPER_SEV_CORRECTED or CPER_SEV_INFORMATIONAL -> AER_CORRECTABLE
 *     These need to be reported by the AER driver but no recovery is
 *     necessary.
 * CPER_SEV_RECOVERABLE -> AER_NONFATAL
 * CPER_SEV_FATAL or CPER_SEC_RESET -> AER_FATAL
 *     These both need to be reported and recovered from by the AER driver.
 */
static void extlog_print_pcie(struct acpi_hest_generic_data *gdata)
{
#ifdef CONFIG_ACPI_APEI_PCIEAER
	struct cper_sec_pcie *pcie_err = acpi_hest_get_payload(gdata);
	struct aer_capability_regs aer_regs = {};
	unsigned int devfn;
	unsigned int bus;
	int aer_severity;
	int domain;

	if (gdata->error_data_length < sizeof(*pcie_err)) {
		pr_warn_ratelimited(FW_WARN
				    "PCIe error section too small (%u)\n",
				    gdata->error_data_length);
		return;
	}

	if (!(pcie_err->validation_bits & CPER_PCIE_VALID_DEVICE_ID &&
	      pcie_err->validation_bits & CPER_PCIE_VALID_AER_INFO))
		return;

	aer_severity = cper_severity_to_aer(gdata->error_severity);
	/* A component reset by firmware needs reinitialization. */
	if (gdata->flags & CPER_SEC_RESET)
		aer_severity = AER_FATAL;

	aer_cap_regs_unpack(&aer_regs, pcie_err->aer_info, sizeof(pcie_err->aer_info));

	domain = pcie_err->device_id.segment;
	bus = pcie_err->device_id.bus;
	devfn = PCI_DEVFN(pcie_err->device_id.device,
			  pcie_err->device_id.function);
	aer_recover_queue(domain, bus, devfn, aer_severity, &aer_regs);
#endif
}

/*
 * The fields from "extended" on are absent from the 73-byte UEFI 2.1/2.2
 * layout that older firmware still emits. Return the length needed for the
 * fields the validation bits claim, so over-claiming is rejected without
 * rejecting an honest short record.
 */
u32 acpi_extlog_mem_err_min_len(u64 validation_bits)
{
	u32 len = sizeof(struct cper_sec_mem_err_old);

	if (validation_bits & (CPER_MEM_VALID_ROW_EXT | CPER_MEM_VALID_CHIP_ID))
		len = offsetof(struct cper_sec_mem_err, rank);
	if (validation_bits & CPER_MEM_VALID_RANK_NUMBER)
		len = offsetof(struct cper_sec_mem_err, mem_array_handle);
	if (validation_bits & CPER_MEM_VALID_CARD_HANDLE)
		len = offsetof(struct cper_sec_mem_err, mem_dev_handle);
	if (validation_bits & CPER_MEM_VALID_MODULE_HANDLE)
		len = sizeof(struct cper_sec_mem_err);

	return len;
}

/**
 * acpi_extlog_mem_error - trace a validated CPER memory section
 * @gdata: section header followed by its payload
 * @err_seq: sequence number shared by sections in the same error record
 *
 * The caller must validate the payload length, including any optional fields
 * claimed by the memory validation bits, before calling this function.
 */
static void acpi_extlog_mem_error(struct acpi_hest_generic_data *gdata, u32 err_seq)
{
#ifdef CONFIG_RAS
	struct cper_sec_mem_err *mem = acpi_hest_get_payload(gdata);
	const guid_t *fru_id;
	const char *fru_text;

	if (gdata->validation_bits & CPER_SEC_VALID_FRU_ID)
		fru_id = (guid_t *)gdata->fru_id;
	else
		fru_id = &guid_null;
	if (gdata->validation_bits & CPER_SEC_VALID_FRU_TEXT)
		fru_text = gdata->fru_text;
	else
		fru_text = "";

	trace_extlog_mem_event(mem, err_seq, fru_id, fru_text,
			       (u8)gdata->error_severity);
#endif
}

/**
 * acpi_extlog_mem2_error - trace a validated CPER memory section 2
 * @gdata: section header followed by its payload
 * @err_seq: sequence number shared by sections in the same error record
 *
 * The caller must validate the payload length before calling this function.
 */
static void acpi_extlog_mem2_error(struct acpi_hest_generic_data *gdata, u32 err_seq)
{
#ifdef CONFIG_RAS
	struct cper_sec_mem_err2 *mem = acpi_hest_get_payload(gdata);
	const guid_t *fru_id;
	const char *fru_text;

	if (gdata->validation_bits & CPER_SEC_VALID_FRU_ID)
		fru_id = (guid_t *)gdata->fru_id;
	else
		fru_id = &guid_null;
	if (gdata->validation_bits & CPER_SEC_VALID_FRU_TEXT)
		fru_text = gdata->fru_text;
	else
		fru_text = "";

	trace_extlog_mem2_event(mem, err_seq, fru_id, fru_text,
				(u8)gdata->error_severity);
#endif
}

/**
 * acpi_extlog_report - report sections of a validated generic error status block
 * @estatus: caller-owned status block, already checked by cper_estatus_check()
 *
 * The caller handles console output and firmware acknowledgment. Section
 * processing, including PCIe recovery, does not depend on RAS consumers.
 */
void acpi_extlog_report(const struct acpi_hest_generic_status *estatus)
{
	static atomic_t seqno = ATOMIC_INIT(0);
	struct acpi_hest_generic_data *gdata;
	const guid_t *fru_id;
	const char *fru_text;
	guid_t *sec_type;
	u32 err_seq;

	/* log event via trace */
	err_seq = atomic_inc_return(&seqno);
	apei_estatus_for_each_section(estatus, gdata) {
		int fallback_log = 0;

		if (gdata->validation_bits & CPER_SEC_VALID_FRU_ID)
			fru_id = (guid_t *)gdata->fru_id;
		else
			fru_id = &guid_null;
		if (gdata->validation_bits & CPER_SEC_VALID_FRU_TEXT)
			fru_text = gdata->fru_text;
		else
			fru_text = "";
		sec_type = (guid_t *)gdata->section_type;
		if (guid_equal(sec_type, &CPER_SEC_PLATFORM_MEM)) {
			struct cper_sec_mem_err *mem = acpi_hest_get_payload(gdata);

			if (gdata->error_data_length <
			    sizeof(struct cper_sec_mem_err_old))
				continue;
			if (gdata->error_data_length <
			    acpi_extlog_mem_err_min_len(mem->validation_bits))
				continue;
			acpi_extlog_mem_error(gdata, err_seq);
		} else if (guid_equal(sec_type, &CPER_SEC_PLATFORM_MEM2)) {
			struct cper_sec_mem_err2 *mem = acpi_hest_get_payload(gdata);

			if (gdata->error_data_length >= sizeof(*mem))
				acpi_extlog_mem2_error(gdata, err_seq);
		} else if (guid_equal(sec_type, &CPER_SEC_CXL_PROT_ERR)) {
			struct cxl_cper_sec_prot_err *prot_err =
				acpi_hest_get_payload(gdata);

			cxl_cper_post_prot_err(prot_err,
					       gdata->error_severity,
					       gdata->error_data_length);
		} else if (guid_equal(sec_type, &CPER_SEC_PCIE)) {
			extlog_print_pcie(gdata);
		} else if (guid_equal(sec_type, &CPER_SEC_PROC_ARM)) {
			struct cper_sec_proc_arm *err = acpi_hest_get_payload(gdata);

			if (gdata->error_data_length >= sizeof(*err))
				log_arm_hw_error(err, ghes_severity(gdata->error_severity));
		} else if (guid_equal(sec_type, &CPER_SEC_CXL_GEN_MEDIA_GUID)) {
			struct cxl_cper_event_rec *rec = acpi_hest_get_payload(gdata);

			fallback_log = cxl_cper_post_event(CXL_CPER_EVENT_GEN_MEDIA, rec,
							   gdata->error_data_length);
		} else if (guid_equal(sec_type, &CPER_SEC_CXL_DRAM_GUID)) {
			struct cxl_cper_event_rec *rec = acpi_hest_get_payload(gdata);

			fallback_log = cxl_cper_post_event(CXL_CPER_EVENT_DRAM, rec,
							   gdata->error_data_length);
		} else if (guid_equal(sec_type, &CPER_SEC_CXL_MEM_MODULE_GUID)) {
			struct cxl_cper_event_rec *rec = acpi_hest_get_payload(gdata);

			fallback_log = cxl_cper_post_event(CXL_CPER_EVENT_MEM_MODULE, rec,
							   gdata->error_data_length);
		} else {
			fallback_log = 1;
		}

		if (fallback_log) {
			void *err = acpi_hest_get_payload(gdata);

			log_non_standard_event(sec_type, fru_id, fru_text,
					       ghes_severity(gdata->error_severity), err,
					       gdata->error_data_length);
		}
	}
}
EXPORT_SYMBOL_FOR_MODULES(acpi_extlog_report, "acpi_extlog");
