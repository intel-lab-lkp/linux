/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ASPEED_AST2600_SSP_ELF_H
#define ASPEED_AST2600_SSP_ELF_H

#include "aspeed_ast2600_ssp_layout.h"

#define AST2600_SSP_MAX_PHDRS	16
#define AST2600_SSP_VECTOR_SIZE	64

/* The counter image and its loader both use little-endian ELF32. */
static inline int ast2600_ssp_validate_elf(const void *data, size_t size)
{
	const unsigned char *image = data;
	struct {
		Elf32_Addr start;
		Elf32_Addr end;
	} ranges[AST2600_SSP_MAX_PHDRS];
	unsigned int i, j, nranges = 0;
	bool have_vectors = false, have_entry = false;
	struct elf32_hdr ehdr;
	Elf32_Addr entry;

	if (size < sizeof(ehdr))
		return -EINVAL;

	memcpy(&ehdr, image, sizeof(ehdr));
	if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) ||
	    ehdr.e_ident[EI_CLASS] != ELFCLASS32 ||
	    ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
	    ehdr.e_ident[EI_VERSION] != EV_CURRENT ||
	    ehdr.e_version != EV_CURRENT || ehdr.e_type != ET_EXEC ||
	    ehdr.e_machine != EM_ARM || ehdr.e_ehsize != sizeof(ehdr) ||
	    ehdr.e_phentsize != sizeof(struct elf32_phdr) ||
	    !ehdr.e_phnum || ehdr.e_phnum > AST2600_SSP_MAX_PHDRS ||
	    ehdr.e_phoff < sizeof(ehdr) || ehdr.e_phoff > size ||
	    ehdr.e_phnum > (size - ehdr.e_phoff) / sizeof(struct elf32_phdr) ||
	    !(ehdr.e_entry & 1))
		return -EINVAL;

	entry = ehdr.e_entry & ~1U;
	for (i = 0; i < ehdr.e_phnum; i++) {
		struct elf32_phdr phdr;

		memcpy(&phdr, image + ehdr.e_phoff + i * sizeof(phdr), sizeof(phdr));
		if (phdr.p_type != PT_LOAD)
			continue;

		/* Check by subtraction before adding any untrusted size. */
		if (!phdr.p_memsz || phdr.p_filesz > phdr.p_memsz ||
		    phdr.p_offset > size || phdr.p_filesz > size - phdr.p_offset ||
		    phdr.p_vaddr != phdr.p_paddr ||
		    phdr.p_paddr >= AST2600_SSP_STACK_BASE ||
		    phdr.p_memsz > AST2600_SSP_STACK_BASE - phdr.p_paddr)
			return -EINVAL;

		ranges[nranges].start = phdr.p_paddr;
		ranges[nranges].end = phdr.p_paddr + phdr.p_memsz;
		for (j = 0; j < nranges; j++)
			if (ranges[nranges].start < ranges[j].end &&
			    ranges[j].start < ranges[nranges].end)
				return -EINVAL;
		nranges++;

		if (phdr.p_paddr == AST2600_SSP_VECTOR_BASE) {
			Elf32_Addr vectors[2];

			if (phdr.p_filesz < AST2600_SSP_VECTOR_SIZE)
				return -EINVAL;
			memcpy(vectors, image + phdr.p_offset, sizeof(vectors));
			if (vectors[0] != AST2600_SSP_STACK_TOP ||
			    vectors[1] != ehdr.e_entry)
				return -EINVAL;
			have_vectors = true;
		}

		if ((phdr.p_flags & PF_X) && entry >= phdr.p_paddr &&
		    entry - phdr.p_paddr < phdr.p_filesz)
			have_entry = true;
	}

	return have_vectors && have_entry ? 0 : -EINVAL;
}

#endif
