// SPDX-License-Identifier: GPL-2.0-only
/*
 * mm/percpu-km.c - kernel memory based chunk allocation
 *
 * Copyright (C) 2010		SUSE Linux Products GmbH
 * Copyright (C) 2010		Tejun Heo <tj@kernel.org>
 *
 * Chunks are allocated as a contiguous kernel memory using gfp
 * allocation.  This is to be used on nommu architectures.
 *
 * To use percpu-km,
 *
 * - define CONFIG_NEED_PER_CPU_KM from the arch Kconfig.
 *
 * - CONFIG_NEED_PER_CPU_PAGE_FIRST_CHUNK must not be defined.  It's
 *   not compatible with PER_CPU_KM.  EMBED_FIRST_CHUNK should work
 *   fine.
 *
 * - NUMA is not supported.  When setting up the first chunk,
 *   @cpu_distance_fn should be NULL or report all CPUs to be nearer
 *   than or at LOCAL_DISTANCE.
 *
 * - It's best if the chunk size is power of two multiple of
 *   PAGE_SIZE.  Because each chunk is allocated as a contiguous
 *   kernel memory block using alloc_pages(), memory will be wasted if
 *   chunk size is not aligned.  percpu-km code will whine about it.
 */

#if defined(CONFIG_SMP) && defined(CONFIG_NEED_PER_CPU_PAGE_FIRST_CHUNK)
#error "contiguous percpu allocation is incompatible with paged first chunk"
#endif

#include <linux/log2.h>

static void pcpu_post_unmap_tlb_flush(struct pcpu_chunk *chunk,
				      int page_start, int page_end)
{
	/* nothing */
}

static int pcpu_populate_chunk(struct pcpu_chunk *chunk,
			       int page_start, int page_end, gfp_t gfp)
{
	return 0;
}

static void pcpu_depopulate_chunk(struct pcpu_chunk *chunk,
				  int page_start, int page_end)
{
	/* nada */
}

/* where __pcpu_create_chunk() takes a chunk's pages from */
enum pcpu_km_from {
	PCPU_KM_FREE_LISTS,	/* alloc_pages() */
	PCPU_KM_RANGE,		/* alloc_contig_pages(), may wait for a folio lock */
	PCPU_KM_RANGE_NOWAIT,	/* alloc_contig_pages(), skips locked folios */
};

#if defined(CONFIG_SMP) && defined(CONFIG_CONTIG_ALLOC)
/*
 * Empty an aligned range: its clean page cache is dropped, the rest migrated.
 * @nowait: the caller may hold a locked folio in the range, so migration must
 * not wait for one (PF_MEMALLOC, as in direct compaction)
 */
static struct page *pcpu_km_alloc_contig(struct pcpu_chunk *chunk, int order,
					 bool nowait)
{
	unsigned int noreclaim = 0;
	struct page *pages;

	if (nowait)
		noreclaim = memalloc_noreclaim_save();
	pages = alloc_contig_pages(1UL << order, GFP_KERNEL | __GFP_NOWARN,
				   numa_mem_id(), NULL);
	if (nowait)
		memalloc_noreclaim_restore(noreclaim);
	if (pages)
		chunk->contig_pages = true;
	return pages;
}

static void pcpu_km_free_pages(struct pcpu_chunk *chunk, struct page *pages,
			       int order)
{
	if (chunk->contig_pages)
		free_contig_range(page_to_pfn(pages), 1UL << order);
	else
		__free_pages(pages, order);
}
#else
static struct page *pcpu_km_alloc_contig(struct pcpu_chunk *chunk, int order,
					 bool nowait)
{
	return NULL;
}

static void pcpu_km_free_pages(struct pcpu_chunk *chunk, struct page *pages,
			       int order)
{
	__free_pages(pages, order);
}
#endif

static struct pcpu_chunk *__pcpu_create_chunk(gfp_t gfp,
					      enum pcpu_km_from from)
{
	const int nr_pages = pcpu_group_sizes[0] >> PAGE_SHIFT;
	struct pcpu_chunk *chunk;
	struct page *pages;
	unsigned long flags;
	int i;

	chunk = pcpu_alloc_chunk(gfp);
	if (!chunk)
		return NULL;

	if (from == PCPU_KM_FREE_LISTS)
		pages = alloc_pages(gfp, order_base_2(nr_pages));
	else
		pages = pcpu_km_alloc_contig(chunk, order_base_2(nr_pages),
					     from == PCPU_KM_RANGE_NOWAIT);
	if (!pages) {
		pcpu_free_chunk(chunk);
		return NULL;
	}

	for (i = 0; i < nr_pages; i++)
		pcpu_set_page_chunk(pages + i, chunk);

	chunk->data = pages;
	chunk->base_addr = page_address(pages);

	spin_lock_irqsave(&pcpu_lock, flags);
	pcpu_chunk_populated(chunk, 0, chunk->nr_pages);
	spin_unlock_irqrestore(&pcpu_lock, flags);

	pcpu_stats_chunk_alloc();
	trace_percpu_create_chunk(chunk->base_addr);

	return chunk;
}

static struct pcpu_chunk *pcpu_create_chunk(gfp_t gfp)
{
	return __pcpu_create_chunk(gfp, PCPU_KM_FREE_LISTS);
}

static void pcpu_destroy_chunk(struct pcpu_chunk *chunk)
{
	const int nr_pages = pcpu_group_sizes[0] >> PAGE_SHIFT;

	if (!chunk)
		return;

	pcpu_stats_chunk_dealloc();
	trace_percpu_destroy_chunk(chunk->base_addr);

	if (chunk->data) {
		struct page *pages = (struct page *)chunk->data;
		int i;

		/* clear chunk info from each page before free them */
		for (i = 0; i < nr_pages; i++)
			pcpu_set_page_chunk(pages + i, NULL);
		pcpu_km_free_pages(chunk, chunk->data, order_base_2(nr_pages));
	}
	pcpu_free_chunk(chunk);
}

static struct page *pcpu_addr_to_page(void *addr)
{
	return virt_to_page(addr);
}

static int __init pcpu_verify_alloc_info(const struct pcpu_alloc_info *ai)
{
	size_t nr_pages, alloc_pages;

	/* all units must be in a single group */
	if (ai->nr_groups != 1) {
		pr_crit("can't handle more than one group\n");
		return -EINVAL;
	}

	nr_pages = (ai->groups[0].nr_units * ai->unit_size) >> PAGE_SHIFT;
	alloc_pages = roundup_pow_of_two(nr_pages);

	if (alloc_pages > nr_pages)
		pr_warn("wasting %zu pages per chunk\n",
			alloc_pages - nr_pages);

	return 0;
}

static bool pcpu_should_reclaim_chunk(struct pcpu_chunk *chunk)
{
	return false;
}

#if defined(CONFIG_SMP) && defined(CONFIG_CONTIG_ALLOC)
/* keeps one free chunk made ahead */
static void pcpu_km_spare_workfn(struct work_struct *work);
static DECLARE_WORK(pcpu_km_spare_work, pcpu_km_spare_workfn);

/* may the caller (@gfp after current_gfp_context()) reclaim with IO and FS? */
static bool pcpu_may_create_chunk_unlocked(gfp_t gfp)
{
	return (gfp & GFP_KERNEL) == GFP_KERNEL;
}

/* add a new chunk; the balance work trims the free chunks to one */
static void pcpu_km_add_chunk(struct pcpu_chunk *chunk)
{
	unsigned long flags;

	spin_lock_irqsave(&pcpu_lock, flags);
	pcpu_chunk_relocate(chunk, -1);
	if (!list_is_singular(&pcpu_chunk_lists[pcpu_free_slot]))
		pcpu_schedule_balance_work();
	spin_unlock_irqrestore(&pcpu_lock, flags);
}

/*
 * Make a chunk from alloc_contig_pages() with pcpu_alloc_mutex dropped.
 * Returns 0 or -ENOMEM with the mutex held again, -EINTR without it.
 */
static int pcpu_create_chunk_unlocked(gfp_t gfp)
{
	gfp_t chunk_gfp = GFP_KERNEL | (gfp & (__GFP_NORETRY | __GFP_NOWARN));
	struct pcpu_chunk *chunk;

	lockdep_assert_held(&pcpu_alloc_mutex);
	if (!(gfp & __GFP_NORETRY))
		chunk_gfp |= __GFP_RETRY_MAYFAIL;

	mutex_unlock(&pcpu_alloc_mutex);
	chunk = __pcpu_create_chunk(chunk_gfp, PCPU_KM_RANGE_NOWAIT);
	if (chunk)
		pcpu_km_add_chunk(chunk);

	if (gfp & __GFP_NOFAIL)
		mutex_lock(&pcpu_alloc_mutex);
	else if (mutex_lock_killable(&pcpu_alloc_mutex))
		return -EINTR;

	return chunk ? 0 : -ENOMEM;
}

/* an allocation took a free chunk: if it was the last, make the next one */
static void pcpu_spare_chunk_taken(void)
{
	lockdep_assert_held(&pcpu_lock);

	if (list_empty(&pcpu_chunk_lists[pcpu_free_slot]) && pcpu_async_enabled)
		schedule_work(&pcpu_km_spare_work);
}

/* async management starts: make the spare while memory is still fresh */
static void pcpu_queue_spare_chunk(void)
{
	schedule_work(&pcpu_km_spare_work);
}

/* outside every percpu lock and NOIO scope: the free lists, then a range */
static void pcpu_km_spare_workfn(struct work_struct *work)
{
	struct pcpu_chunk *chunk;
	bool have_free;

	spin_lock_irq(&pcpu_lock);
	have_free = !list_empty(&pcpu_chunk_lists[pcpu_free_slot]);
	spin_unlock_irq(&pcpu_lock);
	if (have_free)
		return;

	chunk = pcpu_create_chunk(GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN);
	if (!chunk)
		chunk = __pcpu_create_chunk(GFP_KERNEL | __GFP_RETRY_MAYFAIL |
					    __GFP_NOWARN, PCPU_KM_RANGE);
	if (chunk)
		pcpu_km_add_chunk(chunk);
}
#else
/* a UP chunk is one unit; without CONTIG_ALLOC only GFP_NOIO is tried */
static bool pcpu_may_create_chunk_unlocked(gfp_t gfp)
{
	return false;
}

static int pcpu_create_chunk_unlocked(gfp_t gfp)
{
	return -ENOMEM;
}

static void pcpu_spare_chunk_taken(void)
{
}

static void pcpu_queue_spare_chunk(void)
{
}
#endif
