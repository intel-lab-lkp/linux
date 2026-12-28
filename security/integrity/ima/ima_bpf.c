// SPDX-License-Identifier: GPL-2.0-only
#include <linux/filter.h>
#include <linux/ima.h>
#include <linux/lsm_hooks.h>
#include <linux/seq_buf.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "ima.h"

#define IMA_BPF_RECORD_VERSION 1U

static const char *ima_bpf_keyring_name(enum bpf_sig_keyring keyring)
{
	switch (keyring) {
	case BPF_SIG_KEYRING_BUILTIN:
		return "builtin";
	case BPF_SIG_KEYRING_SECONDARY:
		return "secondary";
	case BPF_SIG_KEYRING_PLATFORM:
		return "platform";
	case BPF_SIG_KEYRING_BPF:
		return "bpf";
	case BPF_SIG_KEYRING_USER:
		return "user";
	default:
		return "unknown";
	}
}

static struct bpf_insn *ima_bpf_normalized_copy(const struct bpf_prog *prog)
{
	struct bpf_insn *copy;
	unsigned int i;

	copy = kvmemdup(prog->insnsi, bpf_prog_insn_size(prog),
			GFP_KERNEL_ACCOUNT);
	if (!copy)
		return NULL;

	for (i = 0; i + 1 < prog->len; i++) {
		struct bpf_insn *insn = &copy[i];

		if (insn->code != (BPF_LD | BPF_IMM | BPF_DW) ||
		    insn[1].code || insn[1].dst_reg || insn[1].src_reg ||
		    insn[1].off)
			continue;

		switch (insn->src_reg) {
		case BPF_PSEUDO_MAP_FD:
		case BPF_PSEUDO_MAP_VALUE:
			insn->imm = 0;
			break;
		case BPF_PSEUDO_BTF_ID:
			/* Keep zero for vmlinux; set any supplied FD to one. */
			if (insn[1].imm != 0)
				insn[1].imm = 1;
			break;
		}
	}

	return copy;
}

/**
 * ima_bpf_prog_load() - Measure a BPF program load attempt as critical data
 * @prog: BPF program being loaded
 * @attr: BPF load attributes
 * @token: BPF token used for the load, or NULL
 * @kernel: true if the load originated in the kernel
 *
 * If selected by IMA policy, record the FD-normalized instruction digest and
 * the BPF signature verdict. The verifier can still reject the program.
 *
 * Return: Always 0.
 */
static int ima_bpf_prog_load(struct bpf_prog *prog, union bpf_attr *attr,
			     struct bpf_token *token, bool kernel)
{
	/* Allow 256 bytes for the other fields and the algorithm name. */
	DECLARE_SEQ_BUF(data, 256 + 2 * IMA_MAX_DIGEST_SIZE);
	const struct bpf_prog_aux *aux = prog->aux;
	struct ima_max_digest_data hash;
	struct ima_digest_data *hash_hdr =
		container_of(&hash.hdr, struct ima_digest_data, hdr);
	struct bpf_insn *copy;
	int rc;

	/* IMA initializes hashing before activating its policy. */
	if (!ima_policy_flag)
		return 0;

	copy = ima_bpf_normalized_copy(prog);
	if (!copy)
		return 0;

	hash_hdr->algo = ima_hash_algo;
	rc = ima_calc_buffer_hash(copy, bpf_prog_insn_size(prog), hash_hdr);
	kvfree(copy);
	/* On a hash error, skip measurement without denying the load. */
	if (rc)
		return 0;

	/* Construct the bpf_load measurement payload. */
	seq_buf_printf(&data, "version=%u;", IMA_BPF_RECORD_VERSION);
	seq_buf_printf(&data, "name=%s;prog_type=%u;expected_attach_type=%u;",
		       aux->name, prog->type, prog->expected_attach_type);
	seq_buf_printf(&data, "insn_digest=%s:%*phN;",
		       hash_algo_name[hash_hdr->algo], hash_hdr->length,
		       hash_hdr->digest);
	switch (aux->sig.verdict) {
	case BPF_SIG_UNSIGNED:
		seq_buf_puts(&data, "sig=unsigned;");
		break;
	case BPF_SIG_VERIFIED:
		seq_buf_printf(&data, "sig=verified;keyring=%s;",
			       ima_bpf_keyring_name(aux->sig.keyring_type));
		if (aux->sig.keyring_type == BPF_SIG_KEYRING_USER)
			seq_buf_printf(&data, "keyring_serial=%d;",
				       aux->sig.keyring_serial);
		break;
	default:
		seq_buf_puts(&data, "sig=unknown;");
	}

	if (WARN_ON(seq_buf_has_overflowed(&data)))
		return 0;

	ima_measure_critical_data("bpf", "bpf_load", data.buffer,
				  seq_buf_used(&data), false, NULL, 0);
	return 0;
}

static struct security_hook_list ima_bpf_hooks[] __ro_after_init = {
	LSM_HOOK_INIT(bpf_prog_load, ima_bpf_prog_load),
};

void __init init_ima_bpf_lsm(const struct lsm_id *lsmid)
{
	security_add_hooks(ima_bpf_hooks, ARRAY_SIZE(ima_bpf_hooks), lsmid);
}
