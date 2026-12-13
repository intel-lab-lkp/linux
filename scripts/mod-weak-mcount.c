// SPDX-License-Identifier: GPL-2.0-only
/*
 * mod-weak-mcount: drop the __mcount_loc entries of a module that are not
 * inside a function symbol, as sorttable does for vmlinux.
 *
 * A weak function that is overridden inside its own module loses its symbol
 * when the module is linked, but its code and its __mcount_loc entry stay.
 * Turn the relocation of each such entry into R_*_NONE, so that the entry is
 * still zero after the module loader has applied the relocations.
 * ftrace_process_locs() skips zero entries.
 *
 * Only ELF64 files of the byte order of the host with RELA relocations.
 *
 * Usage: mod-weak-mcount [-n] [-v] module.ko
 *   -n  change nothing
 *   -v  print the entries that are dropped
 */
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct func {
	uint32_t shndx;
	uint64_t start;
	uint64_t end;	/* highest end so far in the section, once sorted */
};

static int cmp_func(const void *A, const void *B)
{
	const struct func *a = A, *b = B;

	if (a->shndx != b->shndx)
		return a->shndx < b->shndx ? -1 : 1;
	if (a->start != b->start)
		return a->start < b->start ? -1 : 1;
	return 0;
}

/* Is offset @off of section @shndx inside a function? */
static int in_func(const struct func *f, size_t nr, uint32_t shndx, uint64_t off)
{
	size_t lo = 0, hi = nr;

	/* The first function that starts after @off. */
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (f[mid].shndx < shndx ||
		    (f[mid].shndx == shndx && f[mid].start <= off))
			lo = mid + 1;
		else
			hi = mid;
	}
	if (!lo || f[lo - 1].shndx != shndx)
		return 0;
	return off < f[lo - 1].end;
}

static int host_data(void)
{
	const uint16_t one = 1;

	return *(const uint8_t *)&one ? ELFDATA2LSB : ELFDATA2MSB;
}

int main(int argc, char **argv)
{
	Elf64_Shdr *sh, *symsec = NULL, *relasec = NULL;
	size_t nsym, nrela, nfunc = 0, i, dropped = 0;
	int verbose = 0, dry_run = 0, opt, fd;
	unsigned int mcount = 0;
	struct func *funcs;
	const char *shstr;
	const char *path;
	Elf64_Rela *rela;
	Elf64_Ehdr *eh;
	Elf64_Sym *sym;
	struct stat st;
	void *map;

	while ((opt = getopt(argc, argv, "nv")) != -1) {
		if (opt == 'n')
			dry_run = 1;
		else if (opt == 'v')
			verbose = 1;
		else
			return 2;
	}
	if (optind + 1 != argc) {
		fprintf(stderr, "usage: mod-weak-mcount [-n] [-v] module.ko\n");
		return 2;
	}
	path = argv[optind];

	fd = open(path, dry_run ? O_RDONLY : O_RDWR);
	if (fd < 0 || fstat(fd, &st) < 0) {
		perror(path);
		return 1;
	}
	map = mmap(NULL, st.st_size, PROT_READ | (dry_run ? 0 : PROT_WRITE),
		   MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		perror(path);
		return 1;
	}
	eh = map;
	if ((size_t)st.st_size < sizeof(*eh) ||
	    memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
	    eh->e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh->e_ident[EI_DATA] != host_data() || eh->e_type != ET_REL) {
		fprintf(stderr, "%s: not an ELF64 relocatable file in host byte order\n",
			path);
		return 1;
	}
	sh = map + eh->e_shoff;
	shstr = map + sh[eh->e_shstrndx].sh_offset;

	for (i = 1; i < eh->e_shnum; i++) {
		if (sh[i].sh_type == SHT_SYMTAB)
			symsec = &sh[i];
		else if (sh[i].sh_type == SHT_PROGBITS &&
			 !strcmp(shstr + sh[i].sh_name, "__mcount_loc"))
			mcount = i;
	}
	if (!mcount || !symsec)
		return 0;
	for (i = 1; i < eh->e_shnum; i++)
		if (sh[i].sh_type == SHT_RELA && sh[i].sh_info == mcount)
			relasec = &sh[i];
	if (!relasec)
		return 0;

	sym = map + symsec->sh_offset;
	nsym = symsec->sh_size / sizeof(*sym);
	rela = map + relasec->sh_offset;
	nrela = relasec->sh_size / sizeof(*rela);

	funcs = malloc((nsym + 1) * sizeof(*funcs));
	if (!funcs) {
		perror("malloc");
		return 1;
	}
	for (i = 1; i < nsym; i++) {
		if (ELF64_ST_TYPE(sym[i].st_info) != STT_FUNC || !sym[i].st_size ||
		    sym[i].st_shndx == SHN_UNDEF || sym[i].st_shndx >= SHN_LORESERVE)
			continue;
		funcs[nfunc].shndx = sym[i].st_shndx;
		funcs[nfunc].start = sym[i].st_value;
		funcs[nfunc].end = sym[i].st_value + sym[i].st_size;
		nfunc++;
	}
	qsort(funcs, nfunc, sizeof(*funcs), cmp_func);
	for (i = 1; i < nfunc; i++)
		if (funcs[i].shndx == funcs[i - 1].shndx &&
		    funcs[i].end < funcs[i - 1].end)
			funcs[i].end = funcs[i - 1].end;

	for (i = 0; i < nrela; i++) {
		Elf64_Sym *s = &sym[ELF64_R_SYM(rela[i].r_info)];
		uint64_t off = s->st_value + rela[i].r_addend;

		/* Already dropped by an earlier run. */
		if (!ELF64_R_TYPE(rela[i].r_info))
			continue;
		if (s->st_shndx == SHN_UNDEF || s->st_shndx >= SHN_LORESERVE)
			continue;
		if (in_func(funcs, nfunc, s->st_shndx, off))
			continue;
		if (verbose)
			fprintf(stderr, "%s: drop %s+0x%llx\n", path,
				shstr + sh[s->st_shndx].sh_name,
				(unsigned long long)off);
		dropped++;
		if (dry_run)
			continue;
		/* R_*_NONE is 0 on every architecture. */
		rela[i].r_info = 0;
		rela[i].r_addend = 0;
		if (rela[i].r_offset + 8 <= sh[mcount].sh_size)
			memset(map + sh[mcount].sh_offset + rela[i].r_offset, 0, 8);
	}
	if (verbose)
		fprintf(stderr, "%s: %zu entries, %zu functions, %zu dropped\n",
			path, nrela, nfunc, dropped);
	if (munmap(map, st.st_size) || close(fd)) {
		perror(path);
		return 1;
	}
	return 0;
}
