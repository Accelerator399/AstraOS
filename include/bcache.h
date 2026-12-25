#ifndef ASTRA_BCACHE_H
#define ASTRA_BCACHE_H

#include "types.h"
#include "blk.h"

/*
 * Adaptive Two-Tier LRU-K Block Cache with Sequential Read-Ahead Prefetch
 * Default cache unit: 4096 bytes (matches EXT4 block size & hardware page size)
 */
#define BCACHE_BLOCK_SIZE 4096

typedef struct bcache_buf {
    uint64_t           block_no;
    blk_dev_t         *dev;
    uint8_t           *data;
    bool               dirty;
    bool               valid;
    bool               prefetched;
    uint32_t           refcount;
    uint32_t           access_cnt;   /* LRU-2 hotness promotion counter */
    uint8_t            tier;         /* 0 = probation (cold), 1 = protected (hot) */
    struct bcache_buf *hash_next;
    struct bcache_buf *lru_prev;
    struct bcache_buf *lru_next;
} bcache_buf_t;

extern uint64_t g_bcache_evict_gen;

void          bcache_init(size_t num_buffers);
bcache_buf_t *bcache_get(blk_dev_t *dev, uint64_t block_no);
bcache_buf_t *bcache_get_ra(blk_dev_t *dev, uint64_t block_no, uint32_t max_blocks);
bcache_buf_t *bcache_get_zero(blk_dev_t *dev, uint64_t block_no);
bcache_buf_t *bcache_get_overwrite(blk_dev_t *dev, uint64_t block_no);
void          bcache_discard(blk_dev_t *dev, uint64_t block_no);
void          bcache_mark_dirty(bcache_buf_t *buf);
static inline void bcache_mark_dirty_fast(bcache_buf_t *buf) {
    if (buf && !buf->dirty) buf->dirty = true;
}
void          bcache_put(bcache_buf_t *buf);
void          bcache_flush_range(blk_dev_t *dev, uint64_t pblk0, uint32_t count);
void          bcache_sync_all(void);
void          bcache_set_prefetch(bool enable);

#endif /* ASTRA_BCACHE_H */
