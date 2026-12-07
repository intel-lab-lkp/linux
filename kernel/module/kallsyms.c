// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Module kallsyms support
 *
 * Copyright (C) 2010 Rusty Russell
 */

#include <linux/module.h>
#include <linux/module_symbol.h>
#include <linux/kallsyms.h>
#include <linux/buildid.h>
#include <linux/bsearch.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/workqueue.h>
#include "internal.h"

#define MOD_KALLSYMS_IDX_THRESHOLD 64

struct mod_kallsyms_idx {
	unsigned int num_addr;
	unsigned int num_name;
	u32 *addr_idx;
	u32 *name_idx;
};

/* Lookup exported symbol in given range of kernel_symbols */
static const struct kernel_symbol *lookup_exported_symbol(const char *name,
							  const struct kernel_symbol *start,
							  const struct kernel_symbol *stop)
{
	return bsearch(name, start, stop - start,
			sizeof(struct kernel_symbol), cmp_name);
}

static int is_exported(const char *name, unsigned long value,
		       const struct module *mod)
{
	const struct kernel_symbol *ks;

	if (!mod)
		ks = lookup_exported_symbol(name, __start___ksymtab, __stop___ksymtab);
	else
		ks = lookup_exported_symbol(name, mod->syms, mod->syms + mod->num_syms);

	return ks && kernel_symbol_value(ks) == value;
}

/* As per nm */
static char elf_type(const Elf_Sym *sym, const struct load_info *info)
{
	const Elf_Shdr *sechdrs = info->sechdrs;

	if (ELF_ST_BIND(sym->st_info) == STB_WEAK) {
		if (ELF_ST_TYPE(sym->st_info) == STT_OBJECT)
			return 'v';
		else
			return 'w';
	}
	if (sym->st_shndx == SHN_UNDEF)
		return 'U';
	if (sym->st_shndx == SHN_ABS || sym->st_shndx == info->index.pcpu)
		return 'a';
	if (sym->st_shndx >= SHN_LORESERVE)
		return '?';
	if (sechdrs[sym->st_shndx].sh_flags & SHF_EXECINSTR)
		return 't';
	if (sechdrs[sym->st_shndx].sh_flags & SHF_ALLOC &&
	    sechdrs[sym->st_shndx].sh_type != SHT_NOBITS) {
		if (!(sechdrs[sym->st_shndx].sh_flags & SHF_WRITE))
			return 'r';
		else if (sechdrs[sym->st_shndx].sh_flags & ARCH_SHF_SMALL)
			return 'g';
		else
			return 'd';
	}
	if (sechdrs[sym->st_shndx].sh_type == SHT_NOBITS) {
		if (sechdrs[sym->st_shndx].sh_flags & ARCH_SHF_SMALL)
			return 's';
		else
			return 'b';
	}
	if (strstarts(info->secstrings + sechdrs[sym->st_shndx].sh_name,
		      ".debug")) {
		return 'n';
	}
	return '?';
}

static bool is_core_symbol(struct module *mod, const struct load_info *info,
			   unsigned int symnum, const Elf_Sym *src)
{
	const Elf_Shdr *sec;
	enum mod_mem_type type;

	if (symnum == 0 || is_livepatch_module(mod))
		return true;

	if (src->st_shndx == SHN_UNDEF ||
	    src->st_shndx >= info->hdr->e_shnum ||
	    !src->st_name)
		return false;

	if (is_ignored_kernel_symbol(&info->strtab[src->st_name]))
		return false;

#ifdef CONFIG_KALLSYMS_ALL
	if (src->st_shndx == info->index.pcpu)
		return true;
#endif

	sec = info->sechdrs + src->st_shndx;
	type = sec->sh_entsize >> SH_ENTSIZE_TYPE_SHIFT;
	if (!(sec->sh_flags & SHF_ALLOC)
#ifndef CONFIG_KALLSYMS_ALL
	    || !(sec->sh_flags & SHF_EXECINSTR)
#endif
	    || mod_mem_type_is_init(type))
		return false;

	return true;
}

/*
 * We only allocate and copy the strings needed by the parts of symtab
 * we keep.  This is simple, but has the effect of making multiple
 * copies of duplicates.  We could be more sophisticated, see
 * linux-kernel thread starting with
 * <73defb5e4bca04a6431392cc341112b1@localhost>.
 */
void layout_symtab(struct module *mod, struct load_info *info)
{
	Elf_Shdr *symsect = info->sechdrs + info->index.sym;
	Elf_Shdr *strsect = info->sechdrs + info->index.str;
	const Elf_Sym *src;
	unsigned int i, nsrc, ndst, strtab_size = 0;
	struct module_memory *mod_mem_data = &mod->mem[MOD_DATA];
	struct module_memory *mod_mem_init_data = &mod->mem[MOD_INIT_DATA];

	/* Put symbol section at end of init part of module. */
	symsect->sh_flags |= SHF_ALLOC;
	symsect->sh_entsize = module_get_offset_and_type(mod, MOD_INIT_DATA,
							 symsect, info->index.sym);
	pr_debug("\t%s\n", info->secstrings + symsect->sh_name);

	src = (void *)info->hdr + symsect->sh_offset;
	nsrc = symsect->sh_size / sizeof(*src);

	/* Compute total space required for the core symbols' strtab. */
	for (ndst = i = 0; i < nsrc; i++) {
		if (!is_core_symbol(mod, info, i, src + i))
			continue;

		strtab_size += strlen(&info->strtab[src[i].st_name]) + 1;
		ndst++;
	}

	/* Append room for core symbols at end of core part. */
	info->symoffs = ALIGN(mod_mem_data->size, symsect->sh_addralign ?: 1);
	info->stroffs = mod_mem_data->size = info->symoffs + ndst * sizeof(Elf_Sym);
	mod_mem_data->size += strtab_size;
	/* Note add_kallsyms() computes strtab_size as core_typeoffs - stroffs */
	info->core_typeoffs = mod_mem_data->size;
	mod_mem_data->size += ndst * sizeof(char);

	/* Put string table section at end of init part of module. */
	strsect->sh_flags |= SHF_ALLOC;
	strsect->sh_entsize = module_get_offset_and_type(mod, MOD_INIT_DATA,
							 strsect, info->index.str);
	pr_debug("\t%s\n", info->secstrings + strsect->sh_name);

	/* We'll tack temporary mod_kallsyms on the end. */
	mod_mem_init_data->size = ALIGN(mod_mem_init_data->size,
					__alignof__(struct mod_kallsyms));
	info->mod_kallsyms_init_off = mod_mem_init_data->size;

	mod_mem_init_data->size += sizeof(struct mod_kallsyms);
	info->init_typeoffs = mod_mem_init_data->size;
	mod_mem_init_data->size += nsrc * sizeof(char);
}

/*
 * We use the full symtab and strtab which layout_symtab arranged to
 * be appended to the init section.  Later we switch to the cut-down
 * core-only ones.
 */
static void module_kallsyms_idx_workfn(struct work_struct *work);

void add_kallsyms(struct module *mod, const struct load_info *info)
{
	unsigned int i, ndst;
	const Elf_Sym *src;
	Elf_Sym *dst;
	char *s;
	Elf_Shdr *symsec = &info->sechdrs[info->index.sym];
	unsigned long strtab_size;
	void *data_base = mod->mem[MOD_DATA].base;
	void *init_data_base = mod->mem[MOD_INIT_DATA].base;
	struct mod_kallsyms *kallsyms;

	kallsyms = init_data_base + info->mod_kallsyms_init_off;

	kallsyms->symtab = (void *)symsec->sh_addr;
	kallsyms->num_symtab = symsec->sh_size / sizeof(Elf_Sym);
	/* Make sure we get permanent strtab: don't use info->strtab. */
	kallsyms->strtab = (void *)info->sechdrs[info->index.str].sh_addr;
	kallsyms->typetab = init_data_base + info->init_typeoffs;

	/*
	 * Now populate the cut down core kallsyms for after init
	 * and set types up while we still have access to sections.
	 */
	mod->core_kallsyms.symtab = dst = data_base + info->symoffs;
	mod->core_kallsyms.strtab = s = data_base + info->stroffs;
	mod->core_kallsyms.typetab = data_base + info->core_typeoffs;
	strtab_size = info->core_typeoffs - info->stroffs;
	src = kallsyms->symtab;
	for (ndst = i = 0; i < kallsyms->num_symtab; i++) {
		ssize_t ret;

		kallsyms->typetab[i] = elf_type(src + i, info);

		if (!is_core_symbol(mod, info, i, src + i))
			continue;

		mod->core_kallsyms.typetab[ndst] = kallsyms->typetab[i];
		dst[ndst] = src[i];
		dst[ndst++].st_name = s - mod->core_kallsyms.strtab;
		ret = strscpy(s, &kallsyms->strtab[src[i].st_name], strtab_size);
		if (ret < 0)
			break;
		s += ret + 1;
		strtab_size -= ret + 1;
	}

	RCU_INIT_POINTER(kallsyms->idx, NULL);
	RCU_INIT_POINTER(mod->core_kallsyms.idx, NULL);
	atomic_set(&mod->kallsyms_idx_state, 0);
	INIT_WORK(&mod->kallsyms_idx_work, module_kallsyms_idx_workfn);

	/* Set up to point into init section. */
	rcu_assign_pointer(mod->kallsyms, kallsyms);
	mod->core_kallsyms.num_symtab = ndst;
}

#if IS_ENABLED(CONFIG_STACKTRACE_BUILD_ID)
void init_build_id(struct module *mod, const struct load_info *info)
{
	const Elf_Shdr *sechdr;
	unsigned int i;

	for (i = 0; i < info->hdr->e_shnum; i++) {
		sechdr = &info->sechdrs[i];
		if (!sect_empty(sechdr) && sechdr->sh_type == SHT_NOTE &&
		    !build_id_parse_buf((void *)sechdr->sh_addr, mod->build_id,
					sechdr->sh_size))
			break;
	}
}
#else
void init_build_id(struct module *mod, const struct load_info *info)
{
}
#endif

static const char *kallsyms_symbol_name(const struct mod_kallsyms *kallsyms,
					unsigned int symnum)
{
	return kallsyms->strtab + kallsyms->symtab[symnum].st_name;
}

static int mod_ksym_addr_cmp(const void *a, const void *b, const void *priv)
{
	const struct mod_kallsyms *ks = priv;
	u32 ia = *(const u32 *)a;
	u32 ib = *(const u32 *)b;
	unsigned long va = kallsyms_symbol_value(&ks->symtab[ia]);
	unsigned long vb = kallsyms_symbol_value(&ks->symtab[ib]);

	if (va < vb)
		return -1;
	if (va > vb)
		return 1;
	if (ia < ib)
		return -1;
	return ia > ib;
}

static int mod_ksym_name_cmp(const void *a, const void *b, const void *priv)
{
	const struct mod_kallsyms *ks = priv;
	u32 ia = *(const u32 *)a;
	u32 ib = *(const u32 *)b;
	int ret = strcmp(kallsyms_symbol_name(ks, ia), kallsyms_symbol_name(ks, ib));

	if (ret)
		return ret;
	if (ia < ib)
		return -1;
	return ia > ib;
}

static void module_kallsyms_idx_workfn(struct work_struct *work)
{
	struct module *mod = container_of(work, struct module, kallsyms_idx_work);
	struct mod_kallsyms *ks = &mod->core_kallsyms;
	struct mod_kallsyms_idx *idx;
	unsigned int n_addr = 0, n_name = 0;
	unsigned int i, ai = 0, ni = 0;

	idx = kzalloc_obj(*idx, GFP_KERNEL);
	if (!idx) {
		atomic_set(&mod->kallsyms_idx_state, 2);
		return;
	}

	for (i = 0; i < ks->num_symtab; i++) {
		const Elf_Sym *sym = &ks->symtab[i];
		const char *name;

		if (sym->st_shndx == SHN_UNDEF)
			continue;

		n_name++;
		if (i == 0)
			continue;

		name = kallsyms_symbol_name(ks, i);
		if (*name != '\0' && !is_ignored_kernel_symbol(name))
			n_addr++;
	}

	if (n_addr) {
		idx->addr_idx = kvcalloc(n_addr, sizeof(*idx->addr_idx), GFP_KERNEL);
		if (!idx->addr_idx)
			goto err_free;
	}

	if (n_name) {
		idx->name_idx = kvcalloc(n_name, sizeof(*idx->name_idx), GFP_KERNEL);
		if (!idx->name_idx)
			goto err_free;
	}

	for (i = 0; i < ks->num_symtab; i++) {
		const Elf_Sym *sym = &ks->symtab[i];
		const char *name;

		if (sym->st_shndx == SHN_UNDEF)
			continue;

		idx->name_idx[ni++] = i;
		if (i == 0)
			continue;

		name = kallsyms_symbol_name(ks, i);
		if (*name != '\0' && !is_ignored_kernel_symbol(name))
			idx->addr_idx[ai++] = i;
	}

	idx->num_addr = ai;
	idx->num_name = ni;

	if (ai > 1)
		sort_r(idx->addr_idx, ai, sizeof(*idx->addr_idx),
		       mod_ksym_addr_cmp, NULL, ks);
	if (ni > 1)
		sort_r(idx->name_idx, ni, sizeof(*idx->name_idx),
		       mod_ksym_name_cmp, NULL, ks);

	rcu_assign_pointer(ks->idx, idx);
	atomic_set(&mod->kallsyms_idx_state, 2);
	return;

err_free:
	kvfree(idx->addr_idx);
	kvfree(idx->name_idx);
	kfree(idx);
	atomic_set(&mod->kallsyms_idx_state, 2);
}

static void module_kallsyms_maybe_index(struct module *mod,
					struct mod_kallsyms *ks)
{
	if (ks != &mod->core_kallsyms ||
	    ks->num_symtab <= MOD_KALLSYMS_IDX_THRESHOLD)
		return;

	if (!in_task() || irqs_disabled() || oops_in_progress ||
	    READ_ONCE(mod->state) != MODULE_STATE_LIVE)
		return;

	if (atomic_read(&mod->kallsyms_idx_state) != 0)
		return;

	if (atomic_cmpxchg(&mod->kallsyms_idx_state, 0, 1) == 0)
		schedule_work(&mod->kallsyms_idx_work);
}

void module_kallsyms_free_idx(struct module *mod)
{
	struct mod_kallsyms_idx *idx;

	if (atomic_read(&mod->kallsyms_idx_state) != 0)
		cancel_work_sync(&mod->kallsyms_idx_work);

	idx = rcu_dereference_raw(mod->core_kallsyms.idx);
	if (idx) {
		RCU_INIT_POINTER(mod->core_kallsyms.idx, NULL);
		kvfree(idx->addr_idx);
		kvfree(idx->name_idx);
		kfree(idx);
	}
}

/*
 * Given a module and address, find the corresponding symbol and return its name
 * while providing its size and offset if needed.
 */
static const char *find_kallsyms_symbol(struct module *mod,
					unsigned long addr,
					unsigned long *size,
					unsigned long *offset)
{
	unsigned int i, best = 0;
	unsigned long nextval, bestval;
	struct mod_kallsyms *kallsyms = rcu_dereference(mod->kallsyms);
	struct mod_kallsyms_idx *idx;
	struct module_memory *mod_mem = NULL;

	for_each_mod_mem_type(type) {
#ifndef CONFIG_KALLSYMS_ALL
		if (!mod_mem_type_is_text(type))
			continue;
#endif
		if (within_module_mem_type(addr, mod, type)) {
			mod_mem = &mod->mem[type];
			break;
		}
	}

	if (!mod_mem)
		return NULL;

	/* Initialize bounds within memory region the address belongs to. */
	nextval = (unsigned long)mod_mem->base + mod_mem->size;
	bestval = (unsigned long)mod_mem->base - 1;

	idx = rcu_dereference(kallsyms->idx);
	if (idx) {
		unsigned int lo = 0, hi = idx->num_addr;
		unsigned int pos, l, r;

		while (lo < hi) {
			unsigned int mid = lo + (hi - lo) / 2;
			unsigned long thisval =
				kallsyms_symbol_value(&kallsyms->symtab[idx->addr_idx[mid]]);

			if (thisval <= addr)
				lo = mid + 1;
			else
				hi = mid;
		}

		if (!lo)
			return NULL;

		pos = lo - 1;
		bestval = kallsyms_symbol_value(&kallsyms->symtab[idx->addr_idx[pos]]);
		if (bestval < (unsigned long)mod_mem->base)
			return NULL;

		/* Keep the smallest symbol index on address ties, matching linear scan. */
		l = 0;
		r = pos;
		while (l < r) {
			unsigned int m = l + (r - l) / 2;
			unsigned long mval =
				kallsyms_symbol_value(&kallsyms->symtab[idx->addr_idx[m]]);

			if (mval < bestval)
				l = m + 1;
			else
				r = m;
		}
		best = idx->addr_idx[l];

		if (lo < idx->num_addr) {
			unsigned long cand =
				kallsyms_symbol_value(&kallsyms->symtab[idx->addr_idx[lo]]);

			if (cand < nextval)
				nextval = cand;
		}
		goto found;
	}

	module_kallsyms_maybe_index(mod, kallsyms);

	/*
	 * Scan for closest preceding symbol, and next symbol. (ELF
	 * starts real symbols at 1).
	 */
	for (i = 1; i < kallsyms->num_symtab; i++) {
		const Elf_Sym *sym = &kallsyms->symtab[i];
		unsigned long thisval = kallsyms_symbol_value(sym);

		if (sym->st_shndx == SHN_UNDEF)
			continue;

		/*
		 * We ignore unnamed symbols: they're uninformative
		 * and inserted at a whim.
		 */
		if (*kallsyms_symbol_name(kallsyms, i) == '\0' ||
		    is_ignored_kernel_symbol(kallsyms_symbol_name(kallsyms, i)))
			continue;

		if (thisval <= addr && thisval > bestval) {
			best = i;
			bestval = thisval;
		}
		if (thisval > addr && thisval < nextval)
			nextval = thisval;
	}

	if (!best)
		return NULL;

found:

	if (size)
		*size = nextval - bestval;
	if (offset)
		*offset = addr - bestval;

	return kallsyms_symbol_name(kallsyms, best);
}

void * __weak dereference_module_function_descriptor(struct module *mod,
						     void *ptr)
{
	return ptr;
}

/*
 * For kallsyms to ask for address resolution.  NULL means not found.  Careful
 * not to lock to avoid deadlock on oopses, RCU is enough.
 */
int module_address_lookup(unsigned long addr,
			  unsigned long *size,
			  unsigned long *offset,
			  char **modname,
			  const unsigned char **modbuildid,
			  char *namebuf)
{
	const char *sym;
	int ret = 0;
	struct module *mod;

	guard(rcu)();
	mod = __module_address(addr);
	if (mod) {
		if (modname)
			*modname = mod->name;
		if (modbuildid)
			*modbuildid = module_buildid(mod);

		sym = find_kallsyms_symbol(mod, addr, size, offset);

		if (sym)
			ret = strscpy(namebuf, sym, KSYM_NAME_LEN);
	}
	return ret;
}

int lookup_module_symbol_name(unsigned long addr, char *symname)
{
	struct module *mod;

	guard(rcu)();
	list_for_each_entry_rcu(mod, &modules, list) {
		if (mod->state == MODULE_STATE_UNFORMED)
			continue;
		if (within_module(addr, mod)) {
			const char *sym;

			sym = find_kallsyms_symbol(mod, addr, NULL, NULL);
			if (!sym)
				goto out;

			strscpy(symname, sym, KSYM_NAME_LEN);
			return 0;
		}
	}
out:
	return -ERANGE;
}

int module_get_kallsym(unsigned int symnum, unsigned long *value, char *type,
		       char *name, char *module_name, int *exported)
{
	struct module *mod;

	guard(rcu)();
	list_for_each_entry_rcu(mod, &modules, list) {
		struct mod_kallsyms *kallsyms;

		if (mod->state == MODULE_STATE_UNFORMED)
			continue;
		kallsyms = rcu_dereference(mod->kallsyms);
		if (symnum < kallsyms->num_symtab) {
			const Elf_Sym *sym = &kallsyms->symtab[symnum];

			*value = kallsyms_symbol_value(sym);
			*type = kallsyms->typetab[symnum];
			strscpy(name, kallsyms_symbol_name(kallsyms, symnum), KSYM_NAME_LEN);
			strscpy(module_name, mod->name, MODULE_NAME_LEN);
			*exported = is_exported(name, *value, mod);
			return 0;
		}
		symnum -= kallsyms->num_symtab;
	}
	return -ERANGE;
}

/* Given a module and name of symbol, find and return the symbol's value */
static unsigned long __find_kallsyms_symbol_value(struct module *mod, const char *name)
{
	unsigned int i;
	struct mod_kallsyms *kallsyms = rcu_dereference(mod->kallsyms);
	struct mod_kallsyms_idx *idx;

	idx = rcu_dereference(kallsyms->idx);
	if (idx) {
		unsigned int lo = 0, hi = idx->num_name;

		while (lo < hi) {
			unsigned int mid = lo + (hi - lo) / 2;
			const char *sname = kallsyms_symbol_name(kallsyms, idx->name_idx[mid]);

			if (strcmp(sname, name) < 0)
				lo = mid + 1;
			else
				hi = mid;
		}

		if (lo < idx->num_name &&
		    strcmp(kallsyms_symbol_name(kallsyms, idx->name_idx[lo]), name) == 0)
			return kallsyms_symbol_value(&kallsyms->symtab[idx->name_idx[lo]]);

		return 0;
	}

	module_kallsyms_maybe_index(mod, kallsyms);

	for (i = 0; i < kallsyms->num_symtab; i++) {
		const Elf_Sym *sym = &kallsyms->symtab[i];

		if (strcmp(name, kallsyms_symbol_name(kallsyms, i)) == 0 &&
		    sym->st_shndx != SHN_UNDEF)
			return kallsyms_symbol_value(sym);
	}
	return 0;
}

static unsigned long __module_kallsyms_lookup_name(const char *name)
{
	struct module *mod;
	char *colon;

	colon = strnchr(name, MODULE_NAME_LEN, ':');
	if (colon) {
		mod = find_module_all(name, colon - name, false);
		if (mod)
			return __find_kallsyms_symbol_value(mod, colon + 1);
		return 0;
	}

	list_for_each_entry_rcu(mod, &modules, list) {
		unsigned long ret;

		if (mod->state == MODULE_STATE_UNFORMED)
			continue;
		ret = __find_kallsyms_symbol_value(mod, name);
		if (ret)
			return ret;
	}
	return 0;
}

/* Look for this name: can be of form module:name. */
unsigned long module_kallsyms_lookup_name(const char *name)
{
	/* Don't lock: we're in enough trouble already. */
	guard(rcu)();
	return __module_kallsyms_lookup_name(name);
}

unsigned long find_kallsyms_symbol_value(struct module *mod, const char *name)
{
	guard(rcu)();
	return __find_kallsyms_symbol_value(mod, name);
}

int module_kallsyms_on_each_symbol(const char *modname,
				   int (*fn)(void *, const char *, unsigned long),
				   void *data)
{
	struct module *mod;
	unsigned int i;
	int ret = 0;

	mutex_lock(&module_mutex);
	list_for_each_entry(mod, &modules, list) {
		struct mod_kallsyms *kallsyms;

		if (mod->state == MODULE_STATE_UNFORMED)
			continue;

		if (modname && strcmp(modname, mod->name))
			continue;

		kallsyms = rcu_dereference_check(mod->kallsyms,
						 lockdep_is_held(&module_mutex));

		for (i = 0; i < kallsyms->num_symtab; i++) {
			const Elf_Sym *sym = &kallsyms->symtab[i];

			if (sym->st_shndx == SHN_UNDEF)
				continue;

			ret = fn(data, kallsyms_symbol_name(kallsyms, i),
				 kallsyms_symbol_value(sym));
			if (ret != 0)
				goto out;
		}

		/*
		 * The given module is found, the subsequent modules do not
		 * need to be compared.
		 */
		if (modname)
			break;
	}
out:
	mutex_unlock(&module_mutex);
	return ret;
}
