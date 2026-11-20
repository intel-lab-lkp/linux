// SPDX-License-Identifier: GPL-2.0-only
/*
 * MPC7448 L2 cache error capture and machine check decode.
 *
 * The MPC7448 protects its L2 data array with SEC-DED ECC and its tag
 * array with parity.  Detected errors are latched in L2ERRDET and, for
 * the error types enabled in L2ERRINTEN, raise a machine check with
 * SRR1[MSS] and MSSSR0[L2DAT] or MSSSR0[L2TAG] set.  See the MPC7450 RISC
 * Microprocessor Family Reference Manual, rev. 5, sections 2.2.5.5 and
 * 3.6.3.4.
 */

#include <linux/bitfield.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/percpu.h>
#include <linux/printk.h>

#include <asm/cputable.h>
#include <asm/local.h>
#include <asm/mpc7448_l2.h>
#include <asm/ptrace.h>
#include <asm/reg.h>

/* L2 machine checks not yet collected by mpc7448_l2_mce_take() */
static DEFINE_PER_CPU(local_t, mpc7448_l2_mce_count);

/*
 * Read the error detect and capture registers, then clear the detected
 * errors and re-arm capture.  Must run on the CPU whose L2 is of interest.
 */
void mpc7448_l2_err_capture(struct mpc7448_l2_err *e)
{
	e->det = mfspr(SPRN_L2ERRDET);
	e->attr = mfspr(SPRN_L2ERRATTR);
	e->eaddr = mfspr(SPRN_L2ERREADDR);
	e->addr = mfspr(SPRN_L2ERRADDR);
	e->capt_hi = mfspr(SPRN_L2CAPTDATAHI);
	e->capt_lo = mfspr(SPRN_L2CAPTDATALO);
	e->capt_ecc = mfspr(SPRN_L2CAPTECC);

	if (e->det)
		mtspr(SPRN_L2ERRDET, e->det);	/* write 1 to clear */
	if (e->attr & L2ERRATTR_VALINFO)
		mtspr(SPRN_L2ERRATTR, 0);	/* unfreeze capture */
}
EXPORT_SYMBOL_GPL(mpc7448_l2_err_capture);

static const char *transsrc_str(u32 attr)
{
	switch (FIELD_GET(L2ERRATTR_TRANSSRC, attr)) {
	case 0x00:
		return "external";
	case 0x10:
		return "instruction";
	case 0x11:
		return "data";
	default:
		return "unknown source";
	}
}

static const char *transtype_str(u32 attr)
{
	static const char * const types[] = {
		"snoop", "write", "read", "reserved"
	};

	return types[FIELD_GET(L2ERRATTR_TRANSTYPE, attr)];
}

static unsigned int transsize(u32 attr)
{
	unsigned int siz = FIELD_GET(L2ERRATTR_TRANSSIZ, attr);

	if (attr & L2ERRATTR_BURST)
		return siz * 16;
	return siz ?: 8;
}

void mpc7448_l2_err_print(const struct mpc7448_l2_err *e)
{
	pr_err("MPC7448 L2 error: L2ERRDET=%08x%s%s%s%s\n", e->det,
	       e->det & L2ERR_TPARERR ? " [tag parity]" : "",
	       e->det & L2ERR_MBECCERR ? " [multi-bit ECC]" : "",
	       e->det & L2ERR_SBECCERR ? " [single-bit ECC]" : "",
	       e->det & L2ERR_MULL2ERR ? " [multiple errors]" : "");
	pr_err("  address 0x%09llx (dw %u): %s %s, %u bytes%s%s\n",
	       mpc7448_l2_err_paddr(e),
	       (unsigned int)FIELD_GET(L2ERRATTR_DWNUM, e->attr),
	       transsrc_str(e->attr), transtype_str(e->attr), transsize(e->attr),
	       e->attr & L2ERRATTR_BURST ? " burst" : "",
	       e->attr & L2ERRATTR_VALINFO ? "" : " (not latched)");
	pr_err("  data %08x_%08x syndrome %02x ECC %02x\n",
	       e->capt_hi, e->capt_lo,
	       (unsigned int)FIELD_GET(L2CAPTECC_ECCSYND, e->capt_ecc),
	       (unsigned int)FIELD_GET(L2CAPTECC_ECCCHKSUM, e->capt_ecc));
}
EXPORT_SYMBOL_GPL(mpc7448_l2_err_print);

/* Return the number of L2 machine checks on this CPU since the last call */
unsigned int mpc7448_l2_mce_take(void)
{
	return local_xchg(this_cpu_ptr(&mpc7448_l2_mce_count), 0);
}
EXPORT_SYMBOL_GPL(mpc7448_l2_mce_take);

int machine_check_7448(struct pt_regs *regs)
{
	struct mpc7448_l2_err e;
	bool l2 = (regs->msr & SRR1_MCE_MSS) &&
		  (mfspr(SPRN_MSSSR0) & (MSSSR0_L2TAG | MSSSR0_L2DAT));

	machine_check_745x(regs);

	if (l2) {
		mpc7448_l2_err_capture(&e);
		mpc7448_l2_err_print(&e);
		local_inc(this_cpu_ptr(&mpc7448_l2_mce_count));
	}

	/* Never recoverable: the CPU clears SRR1[RI] for L2 errors. */
	return 0;
}
