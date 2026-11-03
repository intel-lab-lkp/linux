// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013
 * Phillip Lougher <phillip@squashfs.org.uk>
 */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/pagemap.h>
#include "squashfs_fs_sb.h"
#include "decompressor.h"
#include "page_actor.h"

/*
 * This file contains implementations of page_actor for decompressing into
 * an intermediate buffer, and for decompressing directly into the
 * page cache.
 *
 * Calling code should avoid sleeping between calls to squashfs_first_page()
 * and squashfs_finish_page().
 */

/* Implementation of page_actor for decompressing into intermediate buffer */
static void *cache_first_page(struct squashfs_page_actor *actor)
{
	actor->next_page = 1;
	return actor->buffer[0];
}

static void *cache_next_page(struct squashfs_page_actor *actor)
{
	if (actor->next_page == actor->pages)
		return NULL;

	return actor->buffer[actor->next_page++];
}

static void cache_finish_page(struct squashfs_page_actor *actor)
{
	/* empty */
}

struct squashfs_page_actor *squashfs_page_actor_init(void **buffer,
	int pages, int length)
{
	struct squashfs_page_actor *actor = kmalloc_obj(*actor);

	if (actor == NULL)
		return NULL;

	actor->length = length ? : pages * PAGE_SIZE;
	actor->buffer = buffer;
	actor->pages = pages;
	actor->next_page = 0;
	actor->tmp_buffer = NULL;
	actor->squashfs_first_page = cache_first_page;
	actor->squashfs_next_page = cache_next_page;
	actor->squashfs_finish_page = cache_finish_page;
	return actor;
}

/* Implementation of page_actor for decompressing directly into page cache. */
static void *handle_next_folio(struct squashfs_page_actor *actor)
{
	int max_pages = DIV_ROUND_UP(actor->length, PAGE_SIZE);
	struct folio *folio;
	pgoff_t index;

	if (actor->returned_pages == max_pages)
		return NULL;

	index = actor->next_index++;
	actor->returned_pages++;

	if (actor->next_page == actor->pages)
		goto missing;

	folio = actor->folio[actor->next_page];
	if (index != folio->index + (actor->folio_offset >> PAGE_SHIFT))
		goto missing;

	actor->last_folio = folio;
	actor->pageaddr = kmap_local_folio(folio, actor->folio_offset);

	actor->folio_offset += PAGE_SIZE;
	if (actor->folio_offset == folio_size(folio)) {
		actor->folio_offset = 0;
		actor->next_page++;
	}

	return actor->pageaddr;

missing:
	actor->last_folio = NULL;
	return actor->alloc_buffer ? actor->tmp_buffer : ERR_PTR(-ENOMEM);
}

static void *direct_first_page(struct squashfs_page_actor *actor)
{
	return handle_next_folio(actor);
}

static void *direct_next_page(struct squashfs_page_actor *actor)
{
	if (actor->pageaddr) {
		kunmap_local(actor->pageaddr);
		actor->pageaddr = NULL;
	}

	return handle_next_folio(actor);
}

static void direct_finish_page(struct squashfs_page_actor *actor)
{
	if (actor->pageaddr)
		kunmap_local(actor->pageaddr);
}

struct squashfs_page_actor *squashfs_page_actor_init_folios(struct squashfs_sb_info *msblk,
	struct folio **folio, int nr_folios, int length, loff_t start)
{
	struct squashfs_page_actor *actor = kmalloc_obj(*actor);
	int i;

	if (actor == NULL)
		return NULL;

	if (msblk->decompressor->alloc_buffer) {
		actor->tmp_buffer = kmalloc(PAGE_SIZE, GFP_KERNEL);

		if (actor->tmp_buffer == NULL) {
			kfree(actor);
			return NULL;
		}
	} else
		actor->tmp_buffer = NULL;

	if (!length)
		for (i = 0; i < nr_folios; i++)
			length += folio_size(folio[i]);

	actor->length = length;
	actor->folio = folio;
	actor->folio_offset = 0;
	actor->pages = nr_folios;
	actor->next_page = 0;
	actor->returned_pages = 0;
	actor->next_index = start >> PAGE_SHIFT;
	actor->pageaddr = NULL;
	actor->last_folio = NULL;
	actor->alloc_buffer = msblk->decompressor->alloc_buffer;
	actor->squashfs_first_page = direct_first_page;
	actor->squashfs_next_page = direct_next_page;
	actor->squashfs_finish_page = direct_finish_page;
	return actor;
}
