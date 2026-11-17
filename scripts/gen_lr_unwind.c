// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generate .lr_unwind_fde and .lr_unwind_ranges sections from .eh_frame
 * for arm64 exception-boundary unwinding.
 */

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct lr_unwind_ctx {
	const void	*map;
	size_t		map_size;

	const Elf64_Shdr *eh_sec;
	const Elf64_Shdr *rela_eh_sec;
	const Elf64_Shdr *fde_sec;
	unsigned int	symtab_shndx;
};

static int parse_eh_frame(struct lr_unwind_ctx *ctx)
{
	/* TODO: Parse CIEs/FDEs from .eh_frame and .rela.eh_frame */
	(void)ctx;
	return 0;
}

static int emit_lr_unwind_sections(const char *fname, struct lr_unwind_ctx *ctx,
				   unsigned int orig_shnum,
				   unsigned int shstrndx)
{
	/* TODO: Emit .lr_unwind_fde, .rela.lr_unwind_fde, and .lr_unwind_ranges */
	(void)fname;
	(void)ctx;
	(void)orig_shnum;
	(void)shstrndx;
	return 0;
}

int main(int argc, char *argv[])
{
	struct lr_unwind_ctx ctx = { 0 };
	unsigned int shnum, shstrndx;
	const Elf64_Ehdr *ehdr;
	const Elf64_Shdr *shdrs;
	const char *shstrtab;
	struct stat sb;
	int fd, ret = 1;

	if (argc != 2) {
		fprintf(stderr, "Usage: %s <file>\n", argv[0]);
		return 1;
	}

	fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "gen_lr_unwind: cannot open %s: %s\n",
			argv[1], strerror(errno));
		return 1;
	}
	if (fstat(fd, &sb) < 0 || (size_t)sb.st_size < sizeof(Elf64_Ehdr)) {
		fprintf(stderr, "gen_lr_unwind: invalid file %s\n", argv[1]);
		close(fd);
		return 1;
	}

	ctx.map_size = sb.st_size;
	ctx.map = mmap(NULL, ctx.map_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (ctx.map == MAP_FAILED) {
		fprintf(stderr, "gen_lr_unwind: mmap failed on %s: %s\n",
			argv[1], strerror(errno));
		return 1;
	}

	ehdr = ctx.map;
	if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) ||
	    ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
	    ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
	    ehdr->e_type != ET_REL ||
	    ehdr->e_machine != EM_AARCH64) {
		fprintf(stderr, "gen_lr_unwind: %s is not an AArch64 ET_REL ELF\n",
			argv[1]);
		goto out;
	}

	shdrs = ctx.map + ehdr->e_shoff;
	shnum = ehdr->e_shnum == SHN_UNDEF ? shdrs[0].sh_size : ehdr->e_shnum;
	shstrndx = ehdr->e_shstrndx == SHN_XINDEX ?
		   shdrs[0].sh_link : ehdr->e_shstrndx;
	shstrtab = ctx.map + shdrs[shstrndx].sh_offset;

	for (unsigned int i = 0; i < shnum; i++) {
		const char *name = shstrtab + shdrs[i].sh_name;

		if (!strcmp(name, ".lr_unwind_fde"))
			ctx.fde_sec = &shdrs[i];
		else if (!strcmp(name, ".eh_frame") ||
			 !strcmp(name, ".init.eh_frame"))
			ctx.eh_sec = &shdrs[i];
		else if (!strcmp(name, ".rela.eh_frame") ||
			 !strcmp(name, ".rela.init.eh_frame"))
			ctx.rela_eh_sec = &shdrs[i];
		else if (!strcmp(name, ".symtab"))
			ctx.symtab_shndx = i;
	}

	if (ctx.fde_sec) {
		ret = 0;
		goto out;
	}

	if (!ctx.eh_sec || !ctx.rela_eh_sec || !ctx.symtab_shndx) {
		ret = 0;
		goto out;
	}

	if (!parse_eh_frame(&ctx) &&
	    !emit_lr_unwind_sections(argv[1], &ctx, shnum, shstrndx))
		ret = 0;
	else
		fprintf(stderr, "gen_lr_unwind: failed to generate .lr_unwind for %s\n",
			argv[1]);

out:
	if (ctx.map)
		munmap((void *)ctx.map, ctx.map_size);
	return ret;
}
