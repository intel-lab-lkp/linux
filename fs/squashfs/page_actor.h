/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PAGE_ACTOR_H
#define PAGE_ACTOR_H
/*
 * Copyright (c) 2013
 * Phillip Lougher <phillip@squashfs.org.uk>
 */

#include <linux/highmem.h>
#include <linux/pagemap.h>

struct squashfs_page_actor {
	union {
		void		**buffer;
		struct folio	**folio;
	};
	void	*pageaddr;
	void	*tmp_buffer;
	void    *(*squashfs_first_page)(struct squashfs_page_actor *);
	void    *(*squashfs_next_page)(struct squashfs_page_actor *);
	void    (*squashfs_finish_page)(struct squashfs_page_actor *);
	struct folio *last_folio;
	size_t	folio_offset;
	int	pages;
	int	length;
	int	next_page;
	int	alloc_buffer;
	int	returned_pages;
	pgoff_t	next_index;
};

extern struct squashfs_page_actor *squashfs_page_actor_init(void **buffer,
				int pages, int length);
struct squashfs_page_actor *squashfs_page_actor_init_folios(
				struct squashfs_sb_info *msblk,
				struct folio **folio, int nr_folios, int length,
				loff_t start);
static inline struct folio *squashfs_page_actor_free(struct squashfs_page_actor *actor)
{
	struct folio *last_folio = actor->next_page == actor->pages ?
				   actor->last_folio : ERR_PTR(-EIO);

	kfree(actor->tmp_buffer);
	kfree(actor);

	return last_folio;
}
static inline void *squashfs_first_page(struct squashfs_page_actor *actor)
{
	return actor->squashfs_first_page(actor);
}
static inline void *squashfs_next_page(struct squashfs_page_actor *actor)
{
	return actor->squashfs_next_page(actor);
}
static inline void squashfs_finish_page(struct squashfs_page_actor *actor)
{
	actor->squashfs_finish_page(actor);
}
static inline void squashfs_actor_nobuff(struct squashfs_page_actor *actor)
{
	actor->alloc_buffer = 0;
}

/*
 * Zero whatever is left of @folio past the data, which starts at @start and
 * is @length bytes long. Meant for the last folio the actor filled.
 */
static inline void squashfs_actor_zero_tail(struct folio *folio, loff_t start,
				size_t length)
{
	size_t end = length - (folio_pos(folio) - start);

	if (end < folio_size(folio))
		folio_zero_segment(folio, end, folio_size(folio));
}
#endif
