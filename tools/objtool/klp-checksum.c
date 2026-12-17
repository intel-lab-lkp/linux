// SPDX-License-Identifier: GPL-2.0-or-later
#include <stdlib.h>
#include <string.h>
#include <subcmd/parse-options.h>

#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/objtool_types.h>

#include <objtool/arch.h>
#include <objtool/builtin.h>
#include <objtool/check.h>
#include <objtool/elf.h>
#include <objtool/klp.h>
#include <objtool/objtool.h>
#include <objtool/warn.h>
#include <objtool/checksum.h>

struct bug_entry_info {
	struct hlist_node hash;
	struct instruction *insn;
	unsigned long offset;
	unsigned long size;
	size_t first_reloc;
	size_t nr_relocs;
};

struct bug_table {
	struct section *sec;
	struct bug_entry_info *entries;
	struct reloc **relocs;
	struct hlist_head *buckets;
	size_t nr_entries;
	size_t nr_relocs;
	unsigned int bits;
};

static int checksum_debug_init(struct objtool_file *file)
{
	char *dup, *s;

	if (!opts.debug_checksum)
		return 0;

	dup = strdup(opts.debug_checksum);
	if (!dup) {
		ERROR_GLIBC("strdup");
		return -1;
	}

	s = dup;
	while (*s) {
		bool found = false;
		struct symbol *sym;
		char *comma;

		comma = strchr(s, ',');
		if (comma)
			*comma = '\0';

		for_each_sym_by_name(file->elf, s, sym) {
			if (!is_func_sym(sym) && !is_object_sym(sym))
				continue;
			sym->debug_checksum = 1;
			found = true;
		}

		if (!found)
			WARN("--debug-checksum: can't find '%s'", s);

		if (!comma)
			break;

		s = comma + 1;
	}

	free(dup);
	return 0;
}

/*
 * Detect a reference to anonymous constant pool data which the compiler places
 * in .rodata.cst<num> and which either has an .LC<num> symbol associated with
 * it or (with Clang) no symbol at all.  These are typically initializers for
 * local function stack data, so they're considered part of the function rather
 * than data per se.
 */
static bool is_anonymous_const_data(struct symbol *sym)
{
	return strstarts(sym->sec->name, ".rodata.cst") &&
	       (is_sec_sym(sym) || strstarts(sym->name, ".LC"));
}

static bool reloc_target_offset(struct reloc *reloc, unsigned long *off)
{
	struct symbol *sym = reloc->sym;
	s64 addend = reloc_addend(reloc);
	unsigned long size, target_off;

	if (!sym || !sym->sec || is_undef_sym(sym))
		return false;

	size = sec_size(sym->sec);
	if (addend < 0) {
		u64 neg = (u64)(-(addend + 1)) + 1;

		if (neg > sym->offset)
			return false;
		target_off = sym->offset - neg;
	} else {
		if ((u64)addend > size || sym->offset > size - (u64)addend)
			return false;
		target_off = sym->offset + (u64)addend;
	}

	if (target_off >= size)
		return false;

	*off = target_off;
	return true;
}

static bool bug_annotype(struct elf *elf, struct section *sec,
			 struct reloc *reloc, unsigned int *type)
{
	u64 r_off = reloc_offset(reloc);
	u32 val;

	if (r_off % 8 != 0 || sec_size(sec) < 8 || r_off > sec_size(sec) - 8)
		return false;

	memcpy(&val, sec->data->d_buf + r_off + 4, sizeof(val));
	*type = bswap_if_needed(elf, val);
	return true;
}

static int cmp_ulong(const void *a, const void *b)
{
	unsigned long oa = *(const unsigned long *)a;
	unsigned long ob = *(const unsigned long *)b;

	if (oa != ob)
		return oa < ob ? -1 : 1;
	return 0;
}

static int cmp_reloc_offset(const void *a, const void *b)
{
	struct reloc *ra = *(struct reloc * const *)a;
	struct reloc *rb = *(struct reloc * const *)b;
	u64 oa = reloc_offset(ra);
	u64 ob = reloc_offset(rb);

	if (oa != ob)
		return oa < ob ? -1 : 1;
	if (reloc_idx(ra) != reloc_idx(rb))
		return reloc_idx(ra) < reloc_idx(rb) ? -1 : 1;
	return 0;
}

static void bug_table_free(struct bug_table *bt)
{
	free(bt->entries);
	free(bt->relocs);
	free(bt->buckets);
	memset(bt, 0, sizeof(*bt));
}

/*
 * Return 1 if __bug_table has ANNOTATE_DATA_SPECIAL entries, 0 if none (so the
 * caller can fall back to sh_entsize), or -1 on error.
 */
static int bug_table_parse_annotations(struct elf *elf, struct section *sec,
				       struct bug_table *bt)
{
	struct section *ann_sec;
	unsigned long *offsets = NULL;
	struct reloc *reloc;
	size_t nr_ann = 0, idx = 0, i;
	bool need_sort = false;
	int ret = -1;

	ann_sec = find_section_by_name(elf, ".discard.annotate_data");
	if (!ann_sec || !ann_sec->rsec || !sec_size(ann_sec->rsec) ||
	    !ann_sec->rsec->data || !ann_sec->rsec->data->d_buf ||
	    !ann_sec->data || !ann_sec->data->d_buf)
		return 0;

	if (ann_sec->rsec->sh.sh_type != SHT_RELA) {
		ERROR(".discard.annotate_data: unsupported relocation type");
		return -1;
	}

	for_each_reloc(ann_sec->rsec, reloc) {
		unsigned int type;

		if (reloc_type(reloc) == R_NONE || !reloc->sym ||
		    reloc->sym->sec != sec)
			continue;

		if (!bug_annotype(elf, ann_sec, reloc, &type)) {
			ERROR(".discard.annotate_data: malformed entry");
			return -1;
		}
		if (type == ANNOTYPE_DATA_SPECIAL)
			nr_ann++;
	}

	if (!nr_ann)
		return 0;

	offsets = calloc(nr_ann, sizeof(*offsets));
	if (!offsets) {
		ERROR_GLIBC("calloc");
		return -1;
	}

	for_each_reloc(ann_sec->rsec, reloc) {
		unsigned long off;
		unsigned int type;

		if (reloc_type(reloc) == R_NONE || !reloc->sym ||
		    reloc->sym->sec != sec)
			continue;

		if (!bug_annotype(elf, ann_sec, reloc, &type) ||
		    type != ANNOTYPE_DATA_SPECIAL)
			continue;

		if (!reloc_target_offset(reloc, &off)) {
			ERROR("__bug_table annotation out of bounds");
			goto out;
		}

		offsets[idx] = off;
		if (idx > 0 && offsets[idx] < offsets[idx - 1])
			need_sort = true;
		idx++;
	}

	if (need_sort)
		qsort(offsets, nr_ann, sizeof(*offsets), cmp_ulong);

	bt->entries = calloc(nr_ann, sizeof(*bt->entries));
	if (!bt->entries) {
		ERROR_GLIBC("calloc");
		goto out;
	}

	idx = 0;
	for (i = 0; i < nr_ann; i++) {
		unsigned long end;

		end = (i + 1 < nr_ann) ? offsets[i + 1] : sec_size(sec);
		if (end <= offsets[i])
			continue;

		bt->entries[idx].offset = offsets[i];
		bt->entries[idx].size = end - offsets[i];
		idx++;
	}

	if (!idx) {
		free(bt->entries);
		bt->entries = NULL;
	}

	bt->nr_entries = idx;
	ret = 1;

out:
	free(offsets);
	return ret;
}

static int bug_table_collect_relocs(struct section *sec, struct bug_table *bt)
{
	struct reloc *reloc;
	size_t nr_relocs = 0, idx = 0, i, r;
	bool need_sort = false;

	if (sec->rsec->sh.sh_type != SHT_RELA) {
		ERROR("__bug_table: unsupported relocation type");
		return -1;
	}

	for_each_reloc(sec->rsec, reloc) {
		if (reloc_type(reloc) != R_NONE)
			nr_relocs++;
	}

	if (!nr_relocs)
		return 0;

	bt->relocs = calloc(nr_relocs, sizeof(*bt->relocs));
	if (!bt->relocs) {
		ERROR_GLIBC("calloc");
		return -1;
	}

	for_each_reloc(sec->rsec, reloc) {
		if (reloc_type(reloc) == R_NONE)
			continue;

		bt->relocs[idx] = reloc;
		if (idx > 0 &&
		    cmp_reloc_offset(&bt->relocs[idx - 1], &bt->relocs[idx]) > 0)
			need_sort = true;
		idx++;
	}

	if (need_sort)
		qsort(bt->relocs, nr_relocs, sizeof(*bt->relocs),
		      cmp_reloc_offset);

	bt->nr_relocs = nr_relocs;

	r = 0;
	for (i = 0; i < bt->nr_entries; i++) {
		struct bug_entry_info *entry = &bt->entries[i];
		unsigned long end = entry->offset + entry->size;

		while (r < bt->nr_relocs &&
		       reloc_offset(bt->relocs[r]) < entry->offset)
			r++;

		entry->first_reloc = r;
		while (r < bt->nr_relocs && reloc_offset(bt->relocs[r]) < end)
			r++;
		entry->nr_relocs = r - entry->first_reloc;
	}

	return 0;
}

static int bug_table_init(struct objtool_file *file, struct bug_table *bt)
{
	struct section *sec;
	size_t i;
	int ret;

	memset(bt, 0, sizeof(*bt));

	sec = find_section_by_name(file->elf, "__bug_table");
	if (!sec || !sec_size(sec) || !sec->data || !sec->data->d_buf)
		return 0;

	if (!sec->rsec || !sec_size(sec->rsec) || !sec->rsec->data ||
	    !sec->rsec->data->d_buf) {
		ERROR("__bug_table: missing relocations");
		return -1;
	}

	ret = bug_table_parse_annotations(file->elf, sec, bt);
	if (ret < 0)
		return -1;

	if (ret == 0) {
		unsigned long entsize = sec->sh.sh_entsize;

		if (!entsize) {
			ERROR("__bug_table: missing entsize or annotations");
			return -1;
		}
		if (sec_size(sec) % entsize != 0) {
			ERROR("__bug_table size not a multiple of %lu", entsize);
			return -1;
		}

		bt->nr_entries = sec_size(sec) / entsize;
		bt->entries = calloc(bt->nr_entries, sizeof(*bt->entries));
		if (!bt->entries) {
			ERROR_GLIBC("calloc");
			return -1;
		}

		for (i = 0; i < bt->nr_entries; i++) {
			bt->entries[i].offset = i * entsize;
			bt->entries[i].size = entsize;
		}
	}

	if (!bt->nr_entries)
		return 0;

	if (bug_table_collect_relocs(sec, bt)) {
		bug_table_free(bt);
		return -1;
	}

	bt->sec = sec;
	bt->bits = clamp((unsigned int)ilog2(bt->nr_entries), 4U, 14U);
	bt->buckets = calloc(1UL << bt->bits, sizeof(*bt->buckets));
	if (!bt->buckets) {
		ERROR_GLIBC("calloc");
		bug_table_free(bt);
		return -1;
	}
	__hash_init(bt->buckets, 1UL << bt->bits);

	for (i = bt->nr_entries; i-- > 0; ) {
		struct bug_entry_info *entry = &bt->entries[i];
		struct instruction *insn;
		unsigned long text_off;
		struct reloc *reloc;

		if (!entry->nr_relocs)
			continue;

		reloc = bt->relocs[entry->first_reloc];
		if (reloc_offset(reloc) != entry->offset)
			continue;

		if (!reloc->sym || !reloc->sym->sec ||
		    !is_text_sec(reloc->sym->sec))
			continue;

		if (!reloc_target_offset(reloc, &text_off))
			continue;

		insn = find_insn(file, reloc->sym->sec, text_off);
		if (!insn)
			continue;

		entry->insn = insn;
		hlist_add_head(&entry->hash,
			       &bt->buckets[hash_ptr(insn, bt->bits)]);
	}

	return 0;
}

static void checksum_update_bug_string(struct symbol *func,
				       struct instruction *insn,
				       struct reloc *reloc)
{
	struct section *sec = reloc->sym->sec;
	unsigned long str_off;
	const char *str;
	size_t str_len;

	if (!sec->data || !sec->data->d_buf ||
	    !reloc_target_offset(reloc, &str_off))
		return;

	str = sec->data->d_buf + str_off;
	str_len = strnlen(str, sec_size(sec) - str_off);
	__checksum_update_insn(func, insn, &str_len, sizeof(str_len));
	if (str_len)
		__checksum_update_insn(func, insn, str, str_len);
}

static void checksum_update_bug_reloc(struct symbol *func,
				      struct instruction *insn,
				      struct reloc *reloc)
{
	struct symbol *target = reloc->sym;
	s64 offset = reloc_addend(reloc);

	if (!target || !target->sec)
		return;

	if (is_string_sec(target->sec)) {
		checksum_update_bug_string(func, insn, reloc);
		return;
	}

	if (is_sec_sym(target)) {
		unsigned long target_off;

		if (!reloc_target_offset(reloc, &target_off))
			return;

		target = find_symbol_containing(target->sec, target_off);
		if (!target) {
			if (is_rodata_sec(reloc->sym->sec))
				checksum_update_bug_string(func, insn, reloc);
			return;
		}

		offset = target_off - target->offset;
	}

	if (is_rodata_sec(target->sec) && strstarts(target->name, ".L")) {
		checksum_update_bug_string(func, insn, reloc);
		return;
	}

	__checksum_update_insn(func, insn, target->demangled_name,
			       strlen(target->demangled_name) + 1);
	__checksum_update_insn(func, insn, &offset, sizeof(offset));
}

static void checksum_update_bug_entry(struct objtool_file *file,
				      struct symbol *func,
				      struct instruction *insn,
				      struct bug_table *bt,
				      struct bug_entry_info *entry)
{
	struct section *sec = bt->sec;
	unsigned long start = entry->offset;
	unsigned long end = start + entry->size;
	unsigned long pos = start;
	size_t i;

	__checksum_update_insn(func, insn, &entry->size, sizeof(entry->size));

	for (i = 0; i < entry->nr_relocs; i++) {
		struct reloc *reloc = bt->relocs[entry->first_reloc + i];
		unsigned long r_off = reloc_offset(reloc);
		unsigned long field_off;
		unsigned int r_size;

		if (r_off > pos)
			__checksum_update_insn(func, insn,
					       sec->data->d_buf + pos,
					       r_off - pos);

		r_size = min_t(unsigned int, arch_reloc_size(reloc),
			       elf_addr_size(file->elf));
		if (r_off + r_size > pos)
			pos = min(r_off + r_size, end);

		/*
		 * Skip bug_addr at offset 0: it only associates this entry with
		 * @insn, whose position in @func is already reflected by the
		 * instruction stream.
		 */
		if (r_off == start)
			continue;

		field_off = r_off - start;
		__checksum_update_insn(func, insn, &field_off,
				       sizeof(field_off));
		checksum_update_bug_reloc(func, insn, reloc);
	}

	if (pos < end)
		__checksum_update_insn(func, insn,
				       sec->data->d_buf + pos,
				       end - pos);
}

static void checksum_update_bug_table(struct objtool_file *file,
				      struct symbol *func,
				      struct instruction *insn,
				      struct bug_table *bt)
{
	struct bug_entry_info *entry;

	if (!bt->buckets)
		return;

	hlist_for_each_entry(entry, &bt->buckets[hash_ptr(insn, bt->bits)], hash) {
		if (entry->insn != insn)
			continue;
		checksum_update_bug_entry(file, func, insn, bt, entry);
	}
}

static void checksum_update_insn(struct objtool_file *file, struct symbol *func,
				 struct instruction *insn,
				 struct bug_table *bt)
{
	struct reloc *reloc = insn_reloc(file, insn);
	struct alternative *alt;
	unsigned long offset;
	struct symbol *sym;
	static bool in_alt;

	if (insn->fake)
		return;

	if (!reloc) {
		struct symbol *call_dest = insn_call_dest(insn);
		struct instruction *jump_dest = insn->jump_dest;

		/*
		 * For a jump/call non-relocated dest offset embedded in the
		 * instruction, the offset may vary due to changes in
		 * surrounding code.  Just hash the opcode and a
		 * position-independent representation of the destination.
		 */

		if (call_dest || jump_dest) {
			unsigned char buf[16];
			size_t len;

			len = arch_jump_opcode_bytes(file, insn, buf);
			__checksum_update_insn(func, insn, buf, len);

			if (call_dest) {
				__checksum_update_insn(func, insn, call_dest->demangled_name,
						       strlen(call_dest->demangled_name));

			} else if (jump_dest) {
				struct symbol *dest_sym;
				unsigned long offset;

				/*
				 * use insn->_sym instead of insn_sym() here.
				 * For alternative replacements, the latter
				 * would give the function of the code being
				 * replaced.
				 */
				dest_sym = jump_dest->_sym;
				if (!dest_sym)
					goto alts;

				__checksum_update_insn(func, insn, dest_sym->demangled_name,
						       strlen(dest_sym->demangled_name));

				offset = jump_dest->offset - dest_sym->offset;
				__checksum_update_insn(func, insn, &offset, sizeof(offset));
			}

			goto alts;
		}
	}

	__checksum_update_insn(func, insn, insn->sec->data->d_buf + insn->offset, insn->len);

	if (!reloc)
		goto alts;

	sym = reloc->sym;
	offset = arch_insn_adjusted_addend(insn, reloc);

	if (is_string_sec(sym->sec)) {
		char *str;

		str = sym->sec->data->d_buf + sym->offset + offset;
		__checksum_update_insn(func, insn, str, strlen(str));
		goto alts;
	}

	if (is_anonymous_const_data(sym)) {
		void *cst;

		cst = sym->sec->data->d_buf + sym->offset + offset;
		__checksum_update_insn(func, insn, cst, sym->sec->sh.sh_entsize);
		goto alts;
	}

	if (is_sec_sym(sym)) {
		sym = find_symbol_containing(reloc->sym->sec, offset);
		if (!sym)
			goto alts;

		offset -= sym->offset;
	}

	__checksum_update_insn(func, insn, sym->demangled_name,
			       strlen(sym->demangled_name));
	__checksum_update_insn(func, insn, &offset, sizeof(offset));

alts:
	checksum_update_bug_table(file, func, insn, bt);

	for (alt = insn->alts; alt; alt = alt->next) {
		struct alt_group *alt_group = alt->insn->alt_group;

		/* Prevent __ex_table recursion, e.g. LOAD_SEGMENT() */
		if (in_alt)
			break;
		in_alt = true;

		__checksum_update_insn(func, insn, &alt->type,
				       sizeof(alt->type));

		if (alt_group && alt_group->orig_group) {
			struct instruction *alt_insn;

			__checksum_update_insn(func, insn, &alt_group->feature,sizeof(alt_group->feature));

			for (alt_insn = alt->insn; alt_insn; alt_insn = next_insn_same_sec(file, alt_insn)) {
				checksum_update_insn(file, func, alt_insn, bt);
				if (!alt_group->last_insn || alt_insn == alt_group->last_insn)
					break;
			}
		} else {
			checksum_update_insn(file, func, alt->insn, bt);
		}

		in_alt = false;
	}
}

static void checksum_update_object(struct objtool_file *file, struct symbol *sym)
{
	struct reloc *reloc;

	__checksum_update_object(sym, 0, "len", &sym->len, sizeof(sym->len));

	if (sym->sec->data->d_buf)
		__checksum_update_object(sym, 0, "data",
					 sym->sec->data->d_buf + sym->offset,
					 sym->len);

	sym_for_each_reloc(file->elf, sym, reloc) {
		unsigned long sym_offset = reloc_offset(reloc) - sym->offset;
		struct symbol *target = reloc->sym;
		s64 offset;

		offset = reloc_addend(reloc);

		if (is_string_sec(target->sec)) {
			char *str;

			str = target->sec->data->d_buf + target->offset + offset;
			__checksum_update_object(sym, sym_offset,
						 "reloc string", str, strlen(str));
			continue;
		}

		if (is_sec_sym(target)) {
			target = find_symbol_containing(reloc->sym->sec, offset);
			if (!target)
				continue;

			offset -= target->offset;
		}

		__checksum_update_object(sym, sym_offset, "reloc name",
					 target->demangled_name,
					 strlen(target->demangled_name));
		__checksum_update_object(sym, sym_offset, "reloc addend",
					 &offset, sizeof(offset));
	}
}

int calculate_checksums(struct objtool_file *file)
{
	struct bug_table bt;
	struct instruction *insn;
	struct symbol *sym;

	if (checksum_debug_init(file))
		return -1;

	if (bug_table_init(file, &bt))
		return -1;

	for_each_sym(file->elf, sym) {

		/*
		 * Skip cold subfunctions and aliases: they share the
		 * parent's checksum via func_for_each_insn() which
		 * follows func->cfunc into the cold subfunction.
		 */
		if (is_cold_func(sym) || is_alias_sym(sym) || !sym->len ||
		    !sym->sec || !sym->sec->data)
			continue;

		if (is_func_sym(sym)) {
			checksum_init(sym);
			func_for_each_insn(file, sym, insn)
				checksum_update_insn(file, sym, insn, &bt);
			checksum_finish(sym);

		} else if (is_object_sym(sym)) {
			checksum_init(sym);
			checksum_update_object(file, sym);
			checksum_finish(sym);
		}

	}

	bug_table_free(&bt);
	return 0;
}

int create_sym_checksum_section(struct objtool_file *file)
{
	struct section *sec;
	struct symbol *sym;
	unsigned int idx = 0;
	struct sym_checksum *checksum;
	size_t entsize = sizeof(struct sym_checksum);

	sec = find_section_by_name(file->elf, ".discard.sym_checksum");
	if (sec) {
		if (!opts.dryrun)
			WARN("file already has .discard.sym_checksum section, skipping");

		return 0;
	}

	for_each_sym(file->elf, sym)
		if (sym->csum.checksum)
			idx++;

	sec = elf_create_section_pair(file->elf, ".discard.sym_checksum", entsize,
				      idx, idx);
	if (!sec)
		return -1;

	idx = 0;
	for_each_sym(file->elf, sym) {
		if (!sym->csum.checksum)
			continue;

		if (!elf_init_reloc(file->elf, sec->rsec, idx, idx * entsize,
				    sym, 0, R_TEXT64))
			return -1;

		checksum = (struct sym_checksum *)sec->data->d_buf + idx;
		checksum->addr = 0; /* reloc */
		checksum->checksum = sym->csum.checksum;

		mark_sec_changed(file->elf, sec, true);

		idx++;
	}

	return 0;
}

static const char * const klp_checksum_usage[] = {
	"objtool klp checksum [<options>] file.o",
	NULL,
};

int cmd_klp_checksum(int argc, const char **argv)
{
	struct objtool_file *file;
	int ret;

	const struct option options[] = {
		OPT_STRING(0,	"debug-checksum", &opts.debug_checksum,	"syms", "enable checksum debug output"),
		OPT_BOOLEAN(0,	"dry-run", &opts.dryrun, "don't write modifications"),
		OPT_END(),
	};

	argc = parse_options(argc, argv, options, klp_checksum_usage, 0);
	if (argc != 1)
		usage_with_options(klp_checksum_usage, options);

	opts.checksum = true;

	objname = argv[0];

	file = objtool_open_read(objname);
	if (!file)
		return 1;

	ret = decode_file(file);
	if (ret)
		goto out;

	ret = calculate_checksums(file);
	if (ret)
		goto out;

	ret = create_sym_checksum_section(file);

out:
	free_insns(file);

	if (ret)
		return ret;

	if (!opts.dryrun && file->elf->changed && elf_write(file->elf))
		return 1;

	return elf_close(file->elf);
}
