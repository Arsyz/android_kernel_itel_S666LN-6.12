/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2021 MediaTek Inc.
 *
 */

#ifndef _MTK_DMABUFHEAP_DEBUG_H
#define _MTK_DMABUFHEAP_DEBUG_H

#include <linux/dma-heap.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>

#include <linux/seq_file.h>
#include <linux/sched/clock.h>
#include <dt-bindings/memory/mtk-memory-port.h>

#define DUMP_INFO_LEN_MAX    (400)

/* Bit map */
#define HEAP_DUMP_SKIP_ATTACH     (1 << 0)
#define HEAP_DUMP_SKIP_RB_DUMP    (1 << 1)
#define HEAP_DUMP_HEAP_SKIP_POOL  (1 << 2)
#define HEAP_DUMP_STATS           (1 << 3)
#define HEAP_DUMP_DEC_1_REF       (1 << 4)
#define HEAP_DUMP_OOM             (1 << 5)

#define HANG_DMABUF_FILE_TAG	((void *)0x1)
typedef void (*hang_dump_cb)(const char *fmt, ...);
extern hang_dump_cb hang_dump_proc;

#define dmabuf_dump(file, fmt, args...)                \
	do {                                           \
		if (file == HANG_DMABUF_FILE_TAG) {             \
			if (hang_dump_proc != NULL)             \
				hang_dump_proc(fmt, ##args);    \
		}                                               \
		else if (file)                                  \
			seq_printf(file, fmt, ##args); \
		else                                   \
			pr_info(fmt, ##args);          \
	} while (0)

/* mtk_heap private info, used for dump */
struct mtk_heap_priv_info {
	/* used for heap dump */
	void (*show)(struct dma_heap *heap, void *seq_file, int flag);

	/* used for buffer dump */
	int (*buf_priv_dump)(const struct dma_buf *dmabuf,
			     struct dma_heap *heap,
			     void *seq_file);
};

struct dma_heap_attachment {
	struct device *dev;
	struct sg_table *table;
	struct list_head list;
	bool mapped;

	bool uncached;

	/* mapping kept until detach, see heap_map_cached() */
	struct sg_table *cached_sgt;
	enum dma_data_direction cached_dir;
};

/*
 * The 6.18 dma-buf core dropped dma_buf_ops.cache_sgt_mapping, which the MTK
 * importers rely on: an attachment is mapped once and stays mapped until it is
 * detached, so that unmap does not invalidate the caches of a buffer still in
 * use. Map and unmap are called with the reservation lock held.
 */
static inline struct sg_table *
heap_map_cached(struct dma_buf_attachment *attachment,
		enum dma_data_direction direction,
		struct sg_table *(*map)(struct dma_buf_attachment *,
					enum dma_data_direction))
{
	struct dma_heap_attachment *a = attachment->priv;
	struct sg_table *sgt;

	if (a->cached_sgt) {
		if (a->cached_dir != direction &&
		    a->cached_dir != DMA_BIDIRECTIONAL)
			return ERR_PTR(-EBUSY);
		return a->cached_sgt;
	}

	sgt = map(attachment, direction);
	if (!IS_ERR_OR_NULL(sgt)) {
		a->cached_sgt = sgt;
		a->cached_dir = direction;
	}
	return sgt;
}

static inline void heap_unmap_cached(struct dma_buf_attachment *attachment,
				     struct sg_table *table,
				     enum dma_data_direction direction)
{
	/* the mapping is released by heap_release_cached() on detach */
}

static inline void
heap_release_cached(struct dma_buf *dmabuf,
		    struct dma_buf_attachment *attachment,
		    void (*unmap)(struct dma_buf_attachment *,
				  struct sg_table *, enum dma_data_direction))
{
	struct dma_heap_attachment *a = attachment->priv;

	dma_resv_lock(dmabuf->resv, NULL);
	if (a->cached_sgt) {
		unmap(attachment, a->cached_sgt, a->cached_dir);
		a->cached_sgt = NULL;
	}
	dma_resv_unlock(dmabuf->resv);
}

struct mtk_heap_dev_info {
	struct device           *dev;
	enum dma_data_direction direction;
	unsigned long           map_attrs;
};

/* common function */
extern void dmabuf_release_check(const struct dma_buf *dmabuf);

#endif /* _MTK_DMABUFHEAP_DEBUG_H */
