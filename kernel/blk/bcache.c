#include "arch.h"
#include "bcache.h"
#include "blk.h"
#include "mm.h"
#include "console.h"
#include "string.h"
#include "stats.h"

/*
 * Block Device Registry + Adaptive Two-Tier LRU-2 Block Cache with Sequential Prefetch
 *
 * Innovation:
 *  - Splits cache into Probation (tier 0, 25%) and Protected (tier 1, 75%) queues.
 *    Sequential bulk I/O (e.g. iozone) stays in Probation and never evicts hot
 *    EXT4 superblock/inode/directory metadata in Protected!
 *  - Detects sequential read streams (2 consecutive misses at B, B+1) and
 *    issues 4-block read-ahead prefetching to cut VirtIO round-trips.
 */

static blk_dev_t *g_primary_blk = NULL;
uint64_t g_blk_iowait_ns = 0;
uint64_t g_blk_iowait_start_ns = 0;

uint64_t blk_iowait_ns(void) {
    uint64_t acc = g_blk_iowait_ns;
    uint64_t st  = g_blk_iowait_start_ns;
    if (st) {
        uint64_t now = arch_time_ns();
        if (now > st) acc += (now - st);
    }
    return acc;
}

void blk_register(blk_dev_t *dev) {
    if (!g_primary_blk) g_primary_blk = dev;
}

blk_dev_t *blk_get_primary(void) {
    return g_primary_blk;
}

int blk_read(blk_dev_t *dev, uint64_t lba, uint32_t count, void *buf) {
    if (!dev || !dev->read_sectors) return -1;
    g_stats.blk_reads++;
    return dev->read_sectors(dev, lba, count, buf);
}

int blk_write(blk_dev_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    if (!dev || !dev->write_sectors) return -1;
    g_stats.blk_writes++;
    return dev->write_sectors(dev, lba, count, buf);
}

#define BCACHE_HASH_BUCKETS 4096

typedef struct lru_list {
    bcache_buf_t *head; /* MRU */
    bcache_buf_t *tail; /* LRU */
    size_t        count;
} lru_list_t;

static bcache_buf_t *hash_table[BCACHE_HASH_BUCKETS];
static bcache_buf_t *buf_pool = NULL;
static size_t        pool_size = 0;
static size_t        protected_limit = 0;
static lru_list_t    tier_list[2]; /* 0 = probation, 1 = protected */
static bool          prefetch_enabled = true;
static bcache_buf_t *last_hit_buf = NULL;
static uint8_t      *g_stage_buf = NULL; /* 64 KiB contiguous DMA staging buffer */
uint64_t             g_bcache_evict_gen = 1;

/* Sequential stream detector */
static blk_dev_t *last_miss_dev = NULL;
static uint64_t   last_miss_blk = 0;
static uint32_t   seq_streak    = 0;

static inline uint32_t hash_blk(uint64_t block_no) {
    return (uint32_t)((block_no * 11400714819323198485ULL) >> 52);
}

static void lru_remove(bcache_buf_t *b) {
    lru_list_t *l = &tier_list[b->tier];
    if (b->lru_prev) b->lru_prev->lru_next = b->lru_next;
    else l->head = b->lru_next;
    if (b->lru_next) b->lru_next->lru_prev = b->lru_prev;
    else l->tail = b->lru_prev;
    b->lru_prev = b->lru_next = NULL;
    l->count--;
}

static void lru_push_head(bcache_buf_t *b, uint8_t tier) {
    lru_list_t *l = &tier_list[tier];
    b->tier = tier;
    b->lru_prev = NULL;
    b->lru_next = l->head;
    if (l->head) l->head->lru_prev = b;
    else l->tail = b;
    l->head = b;
    l->count++;
}

static void lru_push_tail(bcache_buf_t *b, uint8_t tier) {
    lru_list_t *l = &tier_list[tier];
    b->tier = tier;
    b->lru_next = NULL;
    b->lru_prev = l->tail;
    if (l->tail) l->tail->lru_next = b;
    else l->head = b;
    l->tail = b;
    l->count++;
}

static void hash_remove(bcache_buf_t *b) {
    if (!b->valid) return;
    uint32_t h = hash_blk(b->block_no);
    bcache_buf_t **pp = &hash_table[h];
    while (*pp) {
        if (*pp == b) {
            *pp = b->hash_next;
            b->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void hash_insert(bcache_buf_t *b) {
    uint32_t h = hash_blk(b->block_no);
    b->hash_next = hash_table[h];
    hash_table[h] = b;
}

static bcache_buf_t *hash_lookup(blk_dev_t *dev, uint64_t block_no) {
    uint32_t h = hash_blk(block_no);
    for (bcache_buf_t *b = hash_table[h]; b; b = b->hash_next) {
        if (b->valid && b->dev == dev && b->block_no == block_no) {
            return b;
        }
    }
    return NULL;
}

static void flush_buf(bcache_buf_t *b) {
    if (b->valid && b->dirty && b->dev) {
        uint64_t lba = b->block_no * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
        blk_write(b->dev, lba, BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE, b->data);
        b->dirty = false;
        g_stats.bcache_writebacks++;
    }
}

static void demote_if_needed(void) {
    while (tier_list[1].count > protected_limit && tier_list[1].tail) {
        bcache_buf_t *b = tier_list[1].tail;
        lru_remove(b);
        lru_push_head(b, 0);
    }
}

static inline void bcache_touch_lru(bcache_buf_t *b) {
    if (b->tier == 0) {
        if (b->access_cnt >= 2) {
            lru_remove(b);
            lru_push_head(b, 1);
            demote_if_needed();
        } else if (tier_list[0].head != b) {
            lru_remove(b);
            lru_push_head(b, 0);
        }
    } else {
        if (tier_list[1].count >= protected_limit &&
            (b->access_cnt & 7U) == 0 &&
            tier_list[1].head != b) {
            lru_remove(b);
            lru_push_head(b, 1);
        }
    }
}

static bcache_buf_t *evict_victim(void) {
    /* Prefer evicting unpinned tail from Probation (tier 0) first, then Protected (tier 1) */
    for (int t = 0; t < 2; t++) {
        for (bcache_buf_t *b = tier_list[t].tail; b; b = b->lru_prev) {
            if (b->refcount == 0) {
                if (b == last_hit_buf) last_hit_buf = NULL;
                g_bcache_evict_gen++;
                flush_buf(b);
                hash_remove(b);
                lru_remove(b);
                b->valid = false;
                b->dirty = false;
                b->prefetched = false;
                b->access_cnt = 0;
                return b;
            }
        }
    }
    kpanic("[bcache] All %lu cache buffers are pinned!", pool_size);
}

void bcache_init(size_t num_buffers) {
    g_blk_iowait_ns = 0;
    g_blk_iowait_start_ns = 0;
    pool_size = num_buffers;
    protected_limit = (num_buffers * 3) / 4;
    last_hit_buf = NULL;
    memset(hash_table, 0, sizeof(hash_table));
    memset(tier_list, 0, sizeof(tier_list));

    buf_pool = (bcache_buf_t *)kzalloc(num_buffers * sizeof(bcache_buf_t));
    ASSERT(buf_pool != NULL);

    paddr_t stage_pa = pmm_alloc_pages(16);
    if (stage_pa) {
        g_stage_buf = (uint8_t *)pa_to_va(stage_pa);
    }

    for (size_t i = 0; i < num_buffers; i++) {
        paddr_t pa = pmm_alloc_page();
        ASSERT(pa != 0);
        buf_pool[i].data = (uint8_t *)pa_to_va(pa);
        buf_pool[i].valid = false;
        lru_push_head(&buf_pool[i], 0);
    }
    kprintf("[bcache] Adaptive LRU-2 cache ready: %lu blocks (%lu MiB, protected=%lu)\n",
            num_buffers, (num_buffers * BCACHE_BLOCK_SIZE) / (1024ULL * 1024ULL), protected_limit);
}

void bcache_set_prefetch(bool enable) {
    prefetch_enabled = enable;
}

static bcache_buf_t *bcache_load_one(blk_dev_t *dev, uint64_t block_no, bool is_prefetch) {
    bcache_buf_t *b = evict_victim();
    uint64_t lba = block_no * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
    if (blk_read(dev, lba, BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE, b->data) < 0) {
        lru_push_head(b, 0);
        return NULL;
    }
    b->dev = dev;
    b->block_no = block_no;
    b->valid = true;
    b->dirty = false;
    b->prefetched = is_prefetch;
    b->access_cnt = is_prefetch ? 0 : 1;
    hash_insert(b);
    lru_push_head(b, 0);
    return b;
}

bcache_buf_t *bcache_get(blk_dev_t *dev, uint64_t block_no) {
    bcache_buf_t *b = last_hit_buf;
    if (!b || !b->valid || b->dev != dev || b->block_no != block_no) {
        b = hash_lookup(dev, block_no);
    }
    if (b) {
        last_hit_buf = b;
        g_stats.bcache_hits++;
        if (__builtin_expect(b->prefetched, 0)) {
            b->prefetched = false;
            g_stats.bcache_prefetch_hits++;
        }
        b->refcount++;
        if (b->access_cnt < 0xFFFFFFFFU) b->access_cnt++;
        bcache_touch_lru(b);
        return b;
    }

    g_stats.bcache_misses++;

    /* Adaptive sequential read-ahead prefetch with batched 64 KiB DMA */
    if (prefetch_enabled) {
        if (dev == last_miss_dev && block_no == last_miss_blk + 1) {
            seq_streak++;
        } else {
            seq_streak = 0;
        }
        last_miss_dev = dev;
        last_miss_blk = block_no;

        if (seq_streak >= 2 && g_stage_buf) {
            uint64_t max_blk = dev->capacity_sectors / (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
            uint32_t ahead = (seq_streak >= 6) ? 15U : 3U;
            uint32_t run = 1;
            while (run <= ahead && block_no + run < max_blk && !hash_lookup(dev, block_no + run)) {
                run++;
            }
            if (run > 1) {
                uint64_t lba = block_no * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
                if (blk_read(dev, lba, run * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE), g_stage_buf) == 0) {
                    bcache_buf_t *b0 = NULL;
                    for (uint32_t k = 0; k < run; k++) {
                        bcache_buf_t *bk = evict_victim();
                        memcpy(bk->data, g_stage_buf + (size_t)k * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
                        bk->dev = dev;
                        bk->block_no = block_no + k;
                        bk->valid = true;
                        bk->dirty = false;
                        bk->prefetched = (k > 0);
                        bk->access_cnt = (k > 0) ? 0 : 1;
                        bk->refcount = (k == 0) ? 1 : 0;
                        hash_insert(bk);
                        lru_push_head(bk, 0);
                        if (k == 0) b0 = bk;
                    }
                    g_stats.bcache_prefetch_issued += (run - 1);
                    last_miss_blk = block_no + run - 1;
                    last_hit_buf = b0;
                    return b0;
                }
            }
        }
    }

    b = bcache_load_one(dev, block_no, false);
    if (!b) return NULL;
    b->refcount = 1;
    last_hit_buf = b;

    if (prefetch_enabled && seq_streak >= 2) {
        uint64_t max_blk = dev->capacity_sectors / (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
        uint32_t ahead = (seq_streak >= 6) ? 4 : 2;
        for (uint32_t k = 1; k <= ahead; k++) {
            uint64_t pb = block_no + k;
            if (pb < max_blk && !hash_lookup(dev, pb)) {
                bcache_load_one(dev, pb, true);
                g_stats.bcache_prefetch_issued++;
            }
        }
        last_miss_blk = block_no + ahead;
    }
    return b;
}

bcache_buf_t *bcache_get_ra(blk_dev_t *dev, uint64_t block_no, uint32_t max_blocks) {
    bcache_buf_t *b = last_hit_buf;
    if (!b || !b->valid || b->dev != dev || b->block_no != block_no) {
        b = hash_lookup(dev, block_no);
    }
    if (b) {
        last_hit_buf = b;
        g_stats.bcache_hits++;
        if (__builtin_expect(b->prefetched, 0)) {
            b->prefetched = false;
            g_stats.bcache_prefetch_hits++;
        }
        b->refcount++;
        if (b->access_cnt < 0xFFFFFFFFU) b->access_cnt++;
        bcache_touch_lru(b);
        return b;
    }

    if (prefetch_enabled && g_stage_buf && max_blocks > 1) {
        uint64_t max_blk = dev->capacity_sectors / (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
        uint32_t cap = (dev == last_miss_dev && block_no == last_miss_blk + 1) ? 16U : 8U;
        uint32_t want = (max_blocks > cap) ? cap : max_blocks;
        uint32_t run = 1;
        while (run < want && block_no + run < max_blk && !hash_lookup(dev, block_no + run)) {
            run++;
        }
        if (run > 1) {
            uint64_t lba = block_no * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
            if (blk_read(dev, lba, run * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE), g_stage_buf) == 0) {
                g_stats.bcache_misses++;
                bcache_buf_t *b0 = NULL;
                for (uint32_t k = 0; k < run; k++) {
                    bcache_buf_t *bk = evict_victim();
                    memcpy(bk->data, g_stage_buf + (size_t)k * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
                    bk->dev = dev;
                    bk->block_no = block_no + k;
                    bk->valid = true;
                    bk->dirty = false;
                    bk->prefetched = (k > 0);
                    bk->access_cnt = (k > 0) ? 0 : 1;
                    bk->refcount = (k == 0) ? 1 : 0;
                    hash_insert(bk);
                    lru_push_head(bk, 0);
                    if (k == 0) b0 = bk;
                }
                g_stats.bcache_prefetch_issued += (run - 1);
                last_miss_dev = dev;
                last_miss_blk = block_no + run - 1;
                seq_streak = 0;
                last_hit_buf = b0;
                return b0;
            }
        }
    }

    return bcache_get(dev, block_no);
}

bcache_buf_t *bcache_get_zero(blk_dev_t *dev, uint64_t block_no) {
    bcache_buf_t *b = last_hit_buf;
    if (!b || !b->valid || b->dev != dev || b->block_no != block_no) {
        b = hash_lookup(dev, block_no);
    }
    if (b) {
        last_hit_buf = b;
        b->refcount++;
        if (b->access_cnt < 0xFFFFFFFFU) b->access_cnt++;
        bcache_touch_lru(b);
        memset(b->data, 0, BCACHE_BLOCK_SIZE);
        b->dirty = true;
        return b;
    }
    b = evict_victim();
    b->dev = dev;
    b->block_no = block_no;
    b->valid = true;
    b->dirty = true;
    b->prefetched = false;
    b->access_cnt = 1;
    b->refcount = 1;
    memset(b->data, 0, BCACHE_BLOCK_SIZE);
    hash_insert(b);
    lru_push_head(b, 0);
    last_hit_buf = b;
    return b;
}

bcache_buf_t *bcache_get_overwrite(blk_dev_t *dev, uint64_t block_no) {
    bcache_buf_t *b = last_hit_buf;
    if (!b || !b->valid || b->dev != dev || b->block_no != block_no) {
        b = hash_lookup(dev, block_no);
    }
    if (b) {
        last_hit_buf = b;
        g_stats.bcache_hits++;
        if (__builtin_expect(b->prefetched, 0)) {
            b->prefetched = false;
        }
        b->refcount++;
        if (b->access_cnt < 0xFFFFFFFFU) b->access_cnt++;
        b->dirty = true;
        bcache_touch_lru(b);
        return b;
    }
    b = evict_victim();
    b->dev = dev;
    b->block_no = block_no;
    b->valid = true;
    b->dirty = true;
    b->prefetched = false;
    b->access_cnt = 1;
    b->refcount = 1;
    hash_insert(b);
    lru_push_head(b, 0);
    last_hit_buf = b;
    return b;
}

void bcache_discard(blk_dev_t *dev, uint64_t block_no) {
    bcache_buf_t *b = last_hit_buf;
    if (!b || !b->valid || b->dev != dev || b->block_no != block_no) {
        b = hash_lookup(dev, block_no);
    }
    if (!b || b->refcount > 0) return;
    if (b == last_hit_buf) last_hit_buf = NULL;
    g_bcache_evict_gen++;
    hash_remove(b);
    lru_remove(b);
    b->valid = false;
    b->dirty = false;
    b->prefetched = false;
    b->access_cnt = 0;
    lru_push_tail(b, 0);
}

void bcache_mark_dirty(bcache_buf_t *buf) {
    if (buf) buf->dirty = true;
}

void bcache_put(bcache_buf_t *buf) {
    if (buf && buf->refcount > 0) {
        buf->refcount--;
    }
}

void bcache_flush_range(blk_dev_t *dev, uint64_t pblk0, uint32_t count) {
    if (!dev || count == 0) return;
    uint32_t done = 0;
    while (done < count) {
        bcache_buf_t *b0 = hash_lookup(dev, pblk0 + done);
        if (!b0 || !b0->dirty) {
            done++;
            continue;
        }
        bcache_buf_t *batch[16];
        uint32_t run = 1;
        batch[0] = b0;
        uint32_t max_run = MIN(16U, count - done);
        if (g_stage_buf) {
            while (run < max_run) {
                bcache_buf_t *bn = hash_lookup(dev, pblk0 + done + run);
                if (!bn || !bn->dirty) break;
                batch[run++] = bn;
            }
        }
        uint64_t lba = (pblk0 + done) * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE);
        if (run == 1) {
            blk_write(dev, lba, BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE, b0->data);
            b0->dirty = false;
            g_stats.bcache_writebacks++;
        } else {
            for (uint32_t k = 0; k < run; k++) {
                memcpy(g_stage_buf + (size_t)k * BCACHE_BLOCK_SIZE,
                       batch[k]->data, BCACHE_BLOCK_SIZE);
            }
            blk_write(dev, lba, run * (BCACHE_BLOCK_SIZE / BLK_SECTOR_SIZE), g_stage_buf);
            for (uint32_t k = 0; k < run; k++) {
                batch[k]->dirty = false;
            }
            g_stats.bcache_writebacks += run;
        }
        done += run;
    }
}

void bcache_sync_all(void) {
    for (size_t i = 0; i < pool_size; i++) {
        bcache_buf_t *b = &buf_pool[i];
        if (!b->valid || !b->dirty || !b->dev) continue;
        uint64_t start = b->block_no;
        for (uint32_t back = 0; back < 15 && start > 0; back++) {
            bcache_buf_t *prev = hash_lookup(b->dev, start - 1);
            if (!prev || !prev->dirty) break;
            start--;
        }
        bcache_flush_range(b->dev, start, 16);
    }
}
