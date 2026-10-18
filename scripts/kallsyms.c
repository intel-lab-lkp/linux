/* Generate assembler source containing symbol information
 *
 * Copyright 2002       by Kai Germaschewski
 *
 * This software may be used and distributed according to the terms
 * of the GNU General Public License, incorporated herein by reference.
 *
 * Usage: kallsyms [--all-symbols] in.map > out.S
 *
 *      Table compression uses all the unused char codes on the symbols and
 *  maps these to the most used substrings (tokens). For instance, it might
 *  map char code 0xF7 to represent "write_" and then in every symbol where
 *  "write_" appears it can be replaced by 0xF7, saving 5 bytes.
 *      The used codes themselves are also placed in the table so that the
 *  decompresion can work without "special cases".
 *      Applied to kernel symbols, this usually produces a compression ratio
 *  of about 50%.
 *
 */

#include <err.h>
#include <errno.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>

#include <xalloc.h>

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof(arr[0]))

#define KSYM_NAME_LEN		512

struct sym_entry {
	unsigned long long addr;
	unsigned int len;
	unsigned int seq;
	unsigned char sym[];
};

struct addr_range {
	const char *start_sym, *end_sym;
	unsigned long long start, end;
};

static unsigned long long _text;
static struct addr_range text_ranges[] = {
	{ "_stext",     "_etext"     },
	{ "_sinittext", "_einittext" },
};
#define text_range_text     (&text_ranges[0])
#define text_range_inittext (&text_ranges[1])

static struct sym_entry **symbol;
static unsigned int symbol_table_size, symbol_cnt;
static int all_symbols;
static int pc_relative;
/* Default to one kallsyms_markers[] entry for each 256 symbols */
static unsigned long marker_shift = 8;

/*
 * token_profit[PAIR(left, right)] is the number of times the characters
 * left and right appear adjacent (in that order) and is usually the same
 * as the number of bytes saved (the profit) by replacing the pair with
 * a single byte token.
 */
#define LEFT(pair) ((pair) & 0xff)
#define RIGHT(pair) ((pair) >> 8)
#define PAIR(left, right) ((left) | (right) << 8)
static int token_profit[0x10000];

/* the table that holds the result of the compression */
static struct token_table {
	char           *str;		/* Full expansion, '\0' terminated */
	unsigned short len;		/* Length of str */
	unsigned short pair;		/* Original token pair for this token */
	unsigned int   refs;		/* Number of time used in a symbol */
} token_table[256];

static void usage(void)
{
	fprintf(stderr, "Usage: kallsyms [--all-symbols] [--pc-relative] [--marker-shift=n] in.map > out.S\n");
	exit(1);
}

static char *sym_name(const struct sym_entry *s)
{
	return (char *)s->sym + 1;
}

static bool is_ignored_symbol(const char *name, char type)
{
	if (type == 'u' || type == 'n')
		return true;

	if (toupper(type) == 'A') {
		/* Keep these useful absolute symbols */
		if (strcmp(name, "__kernel_syscall_via_break") &&
		    strcmp(name, "__kernel_syscall_via_epc") &&
		    strcmp(name, "__kernel_sigtramp") &&
		    strcmp(name, "__gp"))
			return true;
	}

	return false;
}

static void check_symbol_range(const char *sym, unsigned long long addr,
			       struct addr_range *ranges, int entries)
{
	size_t i;
	struct addr_range *ar;

	for (i = 0; i < entries; ++i) {
		ar = &ranges[i];

		if (strcmp(sym, ar->start_sym) == 0) {
			ar->start = addr;
			return;
		} else if (strcmp(sym, ar->end_sym) == 0) {
			ar->end = addr;
			return;
		}
	}
}

static struct sym_entry *read_symbol(FILE *in, char **buf, size_t *buf_len)
{
	char *name, type, *p;
	unsigned long long addr;
	size_t len;
	ssize_t readlen;
	struct sym_entry *sym;

	errno = 0;
	readlen = getline(buf, buf_len, in);
	if (readlen < 0) {
		if (errno) {
			perror("read_symbol");
			exit(EXIT_FAILURE);
		}
		return NULL;
	}

	if ((*buf)[readlen - 1] == '\n')
		(*buf)[readlen - 1] = 0;

	addr = strtoull(*buf, &p, 16);

	if (*buf == p || *p++ != ' ' || !isascii((type = *p++)) || *p++ != ' ')
		errx(1, "line format error");

	name = p;
	len = strlen(name);

	if (len >= KSYM_NAME_LEN) {
		warnx("Symbol %s too long for kallsyms (%zu >= %d).\n"
		      "Please increase KSYM_NAME_LEN both in kernel and kallsyms.c",
		      name, len, KSYM_NAME_LEN);
		return NULL;
	}

	if (strcmp(name, "_text") == 0)
		_text = addr;

	/* Ignore most absolute/undefined (?) symbols. */
	if (is_ignored_symbol(name, type))
		return NULL;

	check_symbol_range(name, addr, text_ranges, ARRAY_SIZE(text_ranges));

	/* include the type field in the symbol name, so that it gets
	 * compressed together */
	len++;

	sym = xmalloc(sizeof(*sym) + len + 1);
	sym->addr = addr;
	sym->len = len;
	sym->sym[0] = type;
	strcpy(sym_name(sym), name);

	return sym;
}

static int symbol_in_range(const struct sym_entry *s,
			   const struct addr_range *ranges, int entries)
{
	size_t i;
	const struct addr_range *ar;

	for (i = 0; i < entries; ++i) {
		ar = &ranges[i];

		if (s->addr >= ar->start && s->addr <= ar->end)
			return 1;
	}

	return 0;
}

static bool string_starts_with(const char *s, const char *prefix)
{
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

static int symbol_valid(const struct sym_entry *s)
{
	const char *name = sym_name(s);

	/* if --all-symbols is not specified, then symbols outside the text
	 * and inittext sections are discarded */
	if (!all_symbols) {
		/*
		 * Symbols starting with __start and __stop are used to denote
		 * section boundaries, and should always be included:
		 */
		if (string_starts_with(name, "__start_") ||
		    string_starts_with(name, "__stop_"))
			return 1;

		if (symbol_in_range(s, text_ranges,
				    ARRAY_SIZE(text_ranges)) == 0)
			return 0;
		/* Corner case.  Discard any symbols with the same value as
		 * _etext _einittext; they can move between pass 1 and 2 when
		 * the kallsyms data are added.  If these symbols move then
		 * they may get dropped in pass 2, which breaks the kallsyms
		 * rules.
		 */
		if ((s->addr == text_range_text->end &&
		     strcmp(name, text_range_text->end_sym)) ||
		    (s->addr == text_range_inittext->end &&
		     strcmp(name, text_range_inittext->end_sym)))
			return 0;
	}

	return 1;
}

/* remove all the invalid symbols from the table */
static void shrink_table(void)
{
	unsigned int i, pos;

	pos = 0;
	for (i = 0; i < symbol_cnt; i++) {
		if (symbol_valid(symbol[i])) {
			if (pos != i)
				symbol[pos] = symbol[i];
			pos++;
		} else {
			free(symbol[i]);
		}
	}
	symbol_cnt = pos;
}

static void read_map(const char *in)
{
	FILE *fp;
	struct sym_entry *sym;
	char *buf = NULL;
	size_t buflen = 0;

	fp = fopen(in, "r");
	if (!fp)
		err(1, "failed to open %s", in);

	while (!feof(fp)) {
		sym = read_symbol(fp, &buf, &buflen);
		if (!sym)
			continue;

		sym->seq = symbol_cnt;

		if (symbol_cnt >= symbol_table_size) {
			symbol_table_size += 10000;
			symbol = xrealloc(symbol, sizeof(*symbol) * symbol_table_size);
		}

		symbol[symbol_cnt++] = sym;
	}

	free(buf);
	fclose(fp);
}

static void output_label(const char *label)
{
	printf(".globl %s\n", label);
	printf("\t.balign 4\n");
	printf("%s:\n", label);
}

static void output_value(const char *label, unsigned int value)
{
	output_label(label);
	printf("\t.long\t%u\n", value);
	printf(".size %s, 4\n", label);
	printf("\n");
}

static unsigned int expand_symbol(const unsigned char *data, int len, char *result)
{
	struct token_table *tt;
	unsigned int total = 0;

	while (len--) {
		tt = token_table + *data++;
		memcpy(result + total, tt->str, tt->len);
		total += tt->len;
	}
	result[total] = 0;

	return total;
}

static int compare_names(const void *a, const void *b)
{
	int ret;
	const struct sym_entry *sa = *(const struct sym_entry **)a;
	const struct sym_entry *sb = *(const struct sym_entry **)b;

	ret = strcmp(sym_name(sa), sym_name(sb));
	if (!ret) {
		if (sa->addr > sb->addr)
			return 1;
		else if (sa->addr < sb->addr)
			return -1;

		/* keep old order */
		return (int)(sa->seq - sb->seq);
	}

	return ret;
}

static void sort_symbols_by_name(void)
{
	qsort(symbol, symbol_cnt, sizeof(symbol[0]), compare_names);
}

static void write_src(void)
{
	unsigned int i, k, off, off_size, table_size;
	unsigned int best_idx[256];
	char buf[1 + KSYM_NAME_LEN];
	struct sym_entry *se;

	printf("\t.section .rodata, \"a\"\n");
	printf("\n");

	output_label("kallsyms_token_table");
	off = 0;
	for (i = 0; i < 256; i++) {
		best_idx[i] = off;
		off += token_table[i].len + 1;
		printf("\t.asciz\t\"%s\"\t/* %u: %u */\n",
		       token_table[i].str, i, token_table[i].refs);
	}
	printf(".size kallsyms_token_table, . - kallsyms_token_table\n");
	printf("\n");

	output_label("kallsyms_token_index");
	for (i = 0; i < 256; i++) {
		if (i & 15)
			printf(",");
		else
			printf("\n\t.short\t" + !i);
		printf("%u", best_idx[i]);
	}
	printf("\n");
	printf(".size kallsyms_token_index, . - kallsyms_token_index\n");
	printf("\n");

	output_value("kallsyms_num_syms", symbol_cnt);

	output_label("kallsyms_names");
	off = 0;
	for (i = 0; i < symbol_cnt; i++) {
		se = symbol[i];
		se->seq = off;

		/* The length must be less than that of the original symbol. */
		if (!se->len || se->len > KSYM_NAME_LEN)
			errx(1, "symbol %d has corrupt compressed length %d\n",
			     i, se->len);

		/*
		 * Output the number that identifies the symbol at the start
		 * of the line so that they line up nicely.
		 */
		printf("\t/* n:%u */\t.byte\t", off);

		/* Encode length with ULEB128. */
		if (se->len <= 0x7F) {
			/* Most symbols use a single byte for the length. */
			printf("%u", se->len);
			off += se->len + 1;
		} else {
			/* "Big" symbols use two bytes. */
			printf("%u,%u", (se->len & 0x7F) | 0x80, (se->len >> 7) & 0x7F);
			off += se->len + 2;
		}
		for (k = 0; k < se->len; k++)
			printf(",%u", se->sym[k]);
		printf("\n");

		/*
		 * Now that we wrote out the compressed symbol name, restore the
		 * original name.
		 */
		se->len = expand_symbol(se->sym, se->len, buf);
		memcpy(se->sym, buf, se->len + 1);
	}
	table_size = off;
	printf(".size kallsyms_names, . - kallsyms_names\n");
	printf("\n");

	output_value("kallsyms_marker_shift", marker_shift);
	output_label("kallsyms_markers");
	for (i = 0, k = 0; i < symbol_cnt; i += 1u << marker_shift, k++) {
		if (k & 7)
			printf(",");
		else
			printf("\n\t.long\t" + !k);
		printf("%u", symbol[i]->seq);
	}
	printf("\n");
	printf(".size kallsyms_markers, . - kallsyms_markers\n");
	printf("\n");

	output_label("kallsyms_offsets");

	for (i = 0; i < symbol_cnt; i++) {
		se = symbol[i];
		if (pc_relative) {
			long long offset = se->addr - _text;

			if (offset < INT_MIN || offset > INT_MAX)
				errx(1, "relative symbol %s value %#llx out of range\n",
					se->sym + 1, se->addr);
			printf("\t.long\t_text-.+%d\t/* n:%u %c %s */\n",
			       (int)offset, se->seq, se->sym[0], se->sym + 1);
		} else {
			printf("\t.long\t%#x\t/* n:%u %c %s */\n",
			       (unsigned int)se->addr, se->seq, se->sym[0], se->sym + 1);
		}
	}
	printf(".size kallsyms_offsets, . - kallsyms_offsets\n");
	printf("\n");

	sort_symbols_by_name();
	off_size = table_size < (1u << 23) ? 24 : 32;
	output_value("kallsyms_off_size", off_size);
	output_label(off_size == 24 ? "kallsyms_off_24_of_names" : "kallsyms_off_32_of_names");
	for (i = 0; i < symbol_cnt; i++) {
		se = symbol[i];
		off = se->seq << 1;
		if (i && symbol[i - 1]->len == se->len &&
		    !memcmp(symbol[i - 1]->sym + 1, se->sym + 1, se->len - 1))
			/* Mark that this is a duplicate of the previous symbol */
			off |= 1;
		if (off_size == 24) {
#ifdef CONFIG_CPU_BIG_ENDIAN
			off = __builtin_bswap32(off) >> 8;
#endif
			/* The three spaces before the tab line up the comments */
			printf("\t.byte\t%u,%u,%u   \t/* n:%u */\n",
				off & 0xff, (off >> 8) & 0xff, off >> 16, se->seq);
		} else {
			printf("\t.long\t%#04x\t/* n:%u */\n", off, se->seq);
		}
	}
	/* Terminator without the 'duplicate' flag. */
	if (off_size == 24)
		printf("\t.byte\t0,0,0\n");
	else
		printf("\t.long\t0\n");
	printf(".size kallsyms_off_%d_of_names, . - kallsyms_off_%d_of_names\n", off_size, off_size);

	fflush(stdout);
	if (ferror(stdout))
		errx(1, "error writing to output file");
}


/* table lookup compression functions */

/* count all the possible tokens in a symbol */
static void learn_symbol(const unsigned char *sym, int len)
{
	int i;

	for (i = 0; i < len - 1; i++)
		token_profit[PAIR(sym[i], sym[i + 1])]++;
}

static void adjust_profit(unsigned int old_left, unsigned int new_left,
			  unsigned int old_right, unsigned int new_right)
{
	token_profit[PAIR(old_left, old_right)]--;
	token_profit[PAIR(new_left, new_right)]++;
}

/* do the initial token count */
static void build_initial_token_table(void)
{
	unsigned int i;

	for (i = 0; i < symbol_cnt; i++)
		learn_symbol(symbol[i]->sym, symbol[i]->len);
}

/* Check that the token_profit[] matches the compressed symbols. */
static void check_tables(void)
{
	unsigned int save_profit[0x10000];
	unsigned int tok_refs[256];
	unsigned int i, j;

	memcpy(save_profit, token_profit, sizeof(save_profit));
	memset(token_profit, 0, sizeof(token_profit));

	build_initial_token_table();

	for (i = 0; i < 0x10000; i++) {
		if (token_profit[i] != save_profit[i])
			errx(1, "profit error for %u,%u (%s/%s) discrepency %u != %u\n",
			     LEFT(i), RIGHT(i), token_table[LEFT(i)].str,
			     token_table[RIGHT(i)].str, token_profit[i], save_profit[i]);
	}

	memset(tok_refs, 0, sizeof(tok_refs));
	for (i = 0; i < symbol_cnt; i++)
		for (j = 0; j < symbol[i]->len; j++)
			tok_refs[symbol[i]->sym[j]]++;

	for (i = 1; i < 256; i++) {
		if (tok_refs[i] != token_table[i].refs)
			errx(1, "token reference error for %u (%s) %u != %u\n",
			     i, token_table[i].str, token_table[i].refs, tok_refs[i]);
	}
}

static unsigned char *find_token(unsigned char *str, unsigned char *end,
				 unsigned int want)
{
	unsigned int token = PAIR(0, *str++);

	while (str < end) {
		token = PAIR(RIGHT(token), *str++);
		if (token == want)
			return str - 2;
	}
	return NULL;
}

/* replace a given token in all the valid symbols. Use the sampled symbols
 * to update the counts.
 * Marked noinline to help register allocation. compress_symbols() is only called
 * about 200 times whereas find_token() can be called well over a million times. */
static __attribute__((noinline)) unsigned int compress_symbols(unsigned int token_pair, int idx)
{
	unsigned int i, len;
	unsigned char *sym, *p, *end;
	unsigned int substitutions;

	for (i = 0; i < symbol_cnt; i++) {
		sym = symbol[i]->sym;
		end = sym + symbol[i]->len;

		for (p = sym; (p = find_token(p, end, token_pair)); p++) {
			len = end - p - 2;
			end--;
			*p = idx;
			if (p != sym)
				adjust_profit(p[-1], p[-1], LEFT(token_pair), idx);
			if (!len)
				break;
			adjust_profit(RIGHT(token_pair), idx, p[2], p[2]);
			memmove(p + 1, p + 2, len);
		}
		symbol[i]->len = end - sym;
	}

	substitutions = token_profit[token_pair];
	token_profit[token_pair] = 0;

	return substitutions;
}

/* Change every occurance of idx back to token_pair.
 * This extends all the symbol table entries but frees up a token. */
static __attribute__((noinline)) void uncompress_symbols(unsigned int token_pair, int idx)
{
	unsigned int i, len;
	unsigned char *sym, *p, *end;
	unsigned int substitutions;

	for (i = 0; i < symbol_cnt; i++) {
		sym = symbol[i]->sym;
		len = symbol[i]->len;
		p = memchr(sym, idx, len);
		if (!p)
			continue;
		end = sym + len;

		do {
			len = end - p - 1;
			end++;
			if (len) {
				adjust_profit(idx, RIGHT(token_pair), p[1], p[1]);
				memmove(p + 2, p + 1, len);
			}
			p[0] = LEFT(token_pair);
			p[1] = RIGHT(token_pair);
			if (p != sym)
				adjust_profit(p[-1], p[-1], idx, LEFT(token_pair));
			p = memchr(p + 2, idx, len);
		} while (p);
		symbol[i]->len = end - sym;
	}

	substitutions = token_table[idx].refs;

	token_profit[token_pair] += substitutions;

	token_table[idx].refs = 0;
	token_table[LEFT(token_pair)].refs += substitutions;
	token_table[RIGHT(token_pair)].refs += substitutions;
}

/* search the token with the maximum profit */
static int find_best_token(void)
{
	int i, best, bestprofit;

	bestprofit = 0;
	best = -1;

	for (i = 0; i < 0x10000; i++) {
		if (token_profit[i] > bestprofit) {
			best = i;
			bestprofit = token_profit[i];
		}
	}
	return best;
}

static int split_token(unsigned int profit)
{
	struct token_table *tt, *left, *right;
	unsigned int i;
	int best = -1;

	for (i = 0; i < 256; i++) {
		tt = token_table + i;

		if (tt->len == 1 || tt->refs >= profit)
			continue;

		/* Ignore tokens where the original parts have be reused */
		left = &token_table[LEFT(tt->pair)];
		right = &token_table[RIGHT(tt->pair)];
		if (tt->len != left->len + right->len ||
		    memcmp(tt->str, left->str, left->len) ||
		    memcmp(tt->str + left->len, right->str, right->len))
			continue;

		best = i;
		if (tt->refs == 2)
			break;
		profit = tt->refs;
	}
	if (best < 0)
		return -1;

	uncompress_symbols(token_table[best].pair, best);

	return best;
}

/* this is the core of the algorithm: calculate the "best" table */
static void optimize_result(void)
{
	struct token_table *t, *left, *right;
	unsigned char to_process[256];
	unsigned int idx, len, refs;
	int i, best;
	char *str;

	/* Generate a list of the unused tokens. */
	for (i = 0, idx = 0; i < 256; i++) {
		if (!token_table[i].len)
			to_process[idx++] = i;
	}

	for (;;) {
		/* find the token pair with the best profit value */
		best = find_best_token();
		if (best < 0)
			break;
		if (idx) {
			i = to_process[--idx];
		} else {
			/* Try to free up a little-used token. */
			i = split_token(token_profit[best]);
			if (i < 0)
				break;
		}

		/* replace this token pair in all the valid symbols */
		refs = compress_symbols(best, i);
		t = &token_table[i];

		/* Update the number of times each token is used */
		t->refs += refs;
		t->pair = best;

		left = &token_table[LEFT(best)];
		right = &token_table[RIGHT(best)];
		if (!(left->refs -= refs))
			/* There are no references left, reuse the token. */
			to_process[idx++] = LEFT(best);
		if (!(right->refs -= refs))
			to_process[idx++] = RIGHT(best);

		/* Generate the full name for this symbol */
		len = left->len + right->len;
		str = xmalloc(len + 1);
		str[len] = 0;
		memcpy(str, left->str, left->len);
		memcpy(str + left->len, right->str, right->len);
		free(t->str);
		t->str = str;
		t->len = len;
	}
}

/* start by placing the symbols that are actually used on the table */
static void insert_real_symbols_in_table(void)
{
	unsigned int i, j;

	for (i = 0; i < symbol_cnt; i++) {
		for (j = 0; j < symbol[i]->len; j++) {
			token_table[symbol[i]->sym[j]].refs++;
		}
	}

	for (i = 0; i <= 255; i++) {
		if (!token_table[i].refs)
			continue;
		token_table[i].len = 1;
		token_table[i].str = xmalloc(2);
		token_table[i].str[0] = i;
		token_table[i].str[1] = 0;
	}
}

static void optimize_token_table(void)
{
	build_initial_token_table();

	insert_real_symbols_in_table();

	optimize_result();

	check_tables();
}

/* guess for "linker script provide" symbol */
static int may_be_linker_script_provide_symbol(const struct sym_entry *se)
{
	const char *symbol = sym_name(se);
	int len = se->len - 1;

	if (len < 8)
		return 0;

	if (symbol[0] != '_' || symbol[1] != '_')
		return 0;

	/* __start_XXXXX */
	if (!memcmp(symbol + 2, "start_", 6))
		return 1;

	/* __stop_XXXXX */
	if (!memcmp(symbol + 2, "stop_", 5))
		return 1;

	/* __end_XXXXX */
	if (!memcmp(symbol + 2, "end_", 4))
		return 1;

	/* __XXXXX_start */
	if (!memcmp(symbol + len - 6, "_start", 6))
		return 1;

	/* __XXXXX_end */
	if (!memcmp(symbol + len - 4, "_end", 4))
		return 1;

	return 0;
}

static int compare_symbols(const void *a, const void *b)
{
	const struct sym_entry *sa = *(const struct sym_entry **)a;
	const struct sym_entry *sb = *(const struct sym_entry **)b;
	int wa, wb;

	/* sort by address first */
	if (sa->addr > sb->addr)
		return 1;
	if (sa->addr < sb->addr)
		return -1;

	/* sort by "weakness" type */
	wa = (sa->sym[0] == 'w') || (sa->sym[0] == 'W');
	wb = (sb->sym[0] == 'w') || (sb->sym[0] == 'W');
	if (wa != wb)
		return wa - wb;

	/* sort by "linker script provide" type */
	wa = may_be_linker_script_provide_symbol(sa);
	wb = may_be_linker_script_provide_symbol(sb);
	if (wa != wb)
		return wa - wb;

	/* sort by the number of prefix underscores */
	wa = strspn(sym_name(sa), "_");
	wb = strspn(sym_name(sb), "_");
	if (wa != wb)
		return wa - wb;

	/* sort by initial order, so that other symbols are left undisturbed */
	return sa->seq - sb->seq;
}

static void sort_symbols(void)
{
	qsort(symbol, symbol_cnt, sizeof(symbol[0]), compare_symbols);
}

int main(int argc, char **argv)
{
	while (1) {
		static const struct option long_options[] = {
			{"all-symbols", no_argument, &all_symbols, 1},
			{"pc-relative", no_argument, &pc_relative, 1},
			{"marker-shift", required_argument, NULL, 'm'},
			{},
		};

		switch (getopt_long(argc, argv, "", long_options, NULL)) {
		case -1:
			break;
		case 0:
			continue;
		case 'm':
			if (!optarg[0])
				continue;
			marker_shift = strtoul(optarg, NULL, 10);
			if (marker_shift > 24)
				usage();
			continue;
		default:
			usage();
		}
		break;
	}

	if (optind >= argc)
		usage();

	read_map(argv[optind]);
	shrink_table();
	sort_symbols();
	optimize_token_table();
	write_src();

	return 0;
}
