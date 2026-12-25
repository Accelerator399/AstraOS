#include "ext4.h"
#include "bcache.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "arch.h"
#include "console.h"
#include "string.h"
#include "errno.h"

/*
 * Native From-Scratch Read/Write EXT4 Filesystem Driver
 *
 * Supports:
 *  - 64-bit group descriptors (32B and 64B), 4 KiB blocks, 256B inodes
 *  - Extent trees (depth 0, 1, 2) AND legacy direct/indirect block pointers
 *  - Linear & HTree directory scanning, file creation, mkdir, unlink, rmdir,
 *    hard link, symlink, rename, truncate, append, block & inode allocation
 *  - Backed by AstraOS Adaptive Two-Tier LRU-2 Block Cache
 */

#define EXT4_SUPER_MAGIC    0xEF53
#define EXT4_EXTENTS_FL     0x00080000U
#define EXT4_EXT_MAGIC      0xF30AU
#define EXT4_ROOT_INO       2

#define EXT4_FT_UNKNOWN  0
#define EXT4_FT_REG_FILE 1
#define EXT4_FT_DIR      2
#define EXT4_FT_CHRDEV   3
#define EXT4_FT_BLKDEV   4
#define EXT4_FT_FIFO     5
#define EXT4_FT_SOCK     6
#define EXT4_FT_SYMLINK  7

struct ext4_super_block {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count_lo;
    uint32_t s_r_blocks_count_lo;
    uint32_t s_free_blocks_count_lo;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_cluster_size;
    uint32_t s_blocks_per_group;
    uint32_t s_clusters_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algorithm_usage_bitmap;
    uint8_t  s_prealloc_blocks;
    uint8_t  s_prealloc_dir_blocks;
    uint16_t s_reserved_gdt_blocks;
    uint8_t  s_journal_uuid[16];
    uint32_t s_journal_inum;
    uint32_t s_journal_dev;
    uint32_t s_last_orphan;
    uint32_t s_hash_seed[4];
    uint8_t  s_def_hash_version;
    uint8_t  s_jnl_backup_type;
    uint16_t s_desc_size;
    uint32_t s_default_mount_opts;
    uint32_t s_first_meta_bg;
    uint32_t s_mkfs_time;
    uint32_t s_jnl_blocks[17];
    uint32_t s_blocks_count_hi;
    uint32_t s_r_blocks_count_hi;
    uint32_t s_free_blocks_count_hi;
} __attribute__((packed));

struct ext4_group_desc {
    uint32_t bg_block_bitmap_lo;
    uint32_t bg_inode_bitmap_lo;
    uint32_t bg_inode_table_lo;
    uint16_t bg_free_blocks_count_lo;
    uint16_t bg_free_inodes_count_lo;
    uint16_t bg_used_dirs_count_lo;
    uint16_t bg_flags;
    uint32_t bg_exclude_bitmap_lo;
    uint16_t bg_block_bitmap_csum_lo;
    uint16_t bg_inode_bitmap_csum_lo;
    uint16_t bg_itable_unused_lo;
    uint16_t bg_checksum;
    /* 64-bit extension */
    uint32_t bg_block_bitmap_hi;
    uint32_t bg_inode_bitmap_hi;
    uint32_t bg_inode_table_hi;
    uint16_t bg_free_blocks_count_hi;
    uint16_t bg_free_inodes_count_hi;
    uint16_t bg_used_dirs_count_hi;
    uint16_t bg_itable_unused_hi;
    uint32_t bg_exclude_bitmap_hi;
    uint16_t bg_block_bitmap_csum_hi;
    uint16_t bg_inode_bitmap_csum_hi;
    uint32_t bg_reserved;
} __attribute__((packed));

struct ext4_inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size_lo;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks_lo;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl_lo;
    uint32_t i_size_high;
    uint32_t i_obso_faddr;
    uint16_t i_blocks_high;
    uint16_t i_file_acl_high;
    uint16_t i_uid_high;
    uint16_t i_gid_high;
    uint16_t i_checksum_lo;
    uint16_t i_reserved;
} __attribute__((packed));

struct ext4_extent_header {
    uint16_t eh_magic;
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
} __attribute__((packed));

struct ext4_extent_idx {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
} __attribute__((packed));

struct ext4_extent {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
} __attribute__((packed));

struct ext4_dir_entry_2 {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed));

typedef struct ext4_fs {
    blk_dev_t *dev;
    uint32_t   block_size;
    uint32_t   inode_size;
    uint32_t   desc_size;
    uint32_t   blocks_per_group;
    uint32_t   inodes_per_group;
    uint64_t   total_blocks;
    uint32_t   total_inodes;
    uint64_t   free_blocks;
    uint32_t   free_inodes;
    uint32_t   num_groups;
    uint64_t   gdt_block;
    uint32_t   alloc_group_hint;
    uint32_t   alloc_bit_hint;
    uint64_t   alloc_stream_cursor;
    bool       is_64bit;
    struct ext4_group_desc *gds;
    bool                   *gd_dirty;
} ext4_fs_t;

#define EXT4_BC_CACHE_SLOTS 512U

typedef struct ext4_vnode_data {
    uint32_t ino;
    struct ext4_inode raw;
    bool     dirty;
    uint32_t ext_cache_lblk;
    uint32_t ext_cache_len;
    uint64_t ext_cache_pblk;
    uint64_t alloc_goal_pblk;
    uint64_t bc_gen;
    uint32_t bc_cap;
    bcache_buf_t **bc_ptrs;
} ext4_vnode_data_t;

static inline int64_t ext4_rt_sec_fast(void) {
    uint64_t t = arch_time_ticks();
    if (__builtin_expect(g_rt_sec_valid && (int64_t)(g_rt_next_sec_ticks - t) > 0, 1)) {
        return g_rt_sec_cached;
    }
    return clock_realtime_sec();
}

static inline void ext4_bc_cache_invalidate(ext4_vnode_data_t *ed) {
    if (ed) ed->bc_gen = 0;
}

static inline void ext4_bc_cache_put(ext4_vnode_data_t *ed, uint32_t lblk, bcache_buf_t *b) {
    if (__builtin_expect(!ed || !b || lblk >= EXT4_BC_CACHE_SLOTS, 0)) return;
    uint64_t cur_gen = g_bcache_evict_gen;
    if (__builtin_expect(!ed->bc_ptrs, 0)) {
        bcache_buf_t **arr = (bcache_buf_t **)kzalloc(EXT4_BC_CACHE_SLOTS * sizeof(bcache_buf_t *));
        if (!arr) return;
        ed->bc_ptrs = arr;
        ed->bc_cap  = EXT4_BC_CACHE_SLOTS;
        ed->bc_gen  = cur_gen;
    } else if (__builtin_expect(ed->bc_gen != cur_gen, 0)) {
        memset(ed->bc_ptrs, 0, ed->bc_cap * sizeof(bcache_buf_t *));
        ed->bc_gen = cur_gen;
    }
    ed->bc_ptrs[lblk] = b;
}

#define INODE_CACHE_BUCKETS 256
typedef struct ino_cache_node {
    vnode_t               *vn;
    struct ino_cache_node *next;
} ino_cache_node_t;

static ext4_fs_t g_ext4;
static ino_cache_node_t *ino_cache[INODE_CACHE_BUCKETS];
const vnode_ops_t g_ext4_vnode_ops;
_Static_assert(offsetof(ext4_vnode_data_t, raw) + offsetof(struct ext4_inode, i_blocks_lo) == 32,
               "ext4_vnode_data_t.raw.i_blocks_lo offset");
_Static_assert(offsetof(bcache_buf_t, data) == 16, "bcache_buf_t.data offset");
_Static_assert(offsetof(bcache_buf_t, dirty) == 24, "bcache_buf_t.dirty offset");
_Static_assert(offsetof(ext4_vnode_data_t, dirty) == 132, "ext4_vnode_data_t.dirty offset");
_Static_assert(offsetof(ext4_vnode_data_t, bc_gen) == 160, "ext4_vnode_data_t.bc_gen offset");
_Static_assert(offsetof(ext4_vnode_data_t, bc_cap) == 168, "ext4_vnode_data_t.bc_cap offset");
_Static_assert(offsetof(ext4_vnode_data_t, bc_ptrs) == 176, "ext4_vnode_data_t.bc_ptrs offset");

static inline uint64_t ext4_pblock_hi_lo(uint16_t hi, uint32_t lo) {
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int ext4_read_group_desc_disk(uint32_t group, struct ext4_group_desc *gd) {
    uint64_t byte_off = (uint64_t)group * g_ext4.desc_size;
    uint64_t blk = g_ext4.gdt_block + byte_off / g_ext4.block_size;
    uint32_t off = (uint32_t)(byte_off % g_ext4.block_size);
    bcache_buf_t *b = bcache_get(g_ext4.dev, blk);
    if (!b) return -EIO;
    memset(gd, 0, sizeof(*gd));
    memcpy(gd, b->data + off, MIN(g_ext4.desc_size, (uint32_t)sizeof(*gd)));
    bcache_put(b);
    return 0;
}

static int ext4_write_group_desc_disk(uint32_t group, const struct ext4_group_desc *gd) {
    uint64_t byte_off = (uint64_t)group * g_ext4.desc_size;
    uint64_t blk = g_ext4.gdt_block + byte_off / g_ext4.block_size;
    uint32_t off = (uint32_t)(byte_off % g_ext4.block_size);
    bcache_buf_t *b = bcache_get(g_ext4.dev, blk);
    if (!b) return -EIO;
    memcpy(b->data + off, gd, MIN(g_ext4.desc_size, (uint32_t)sizeof(*gd)));
    bcache_mark_dirty(b);
    bcache_put(b);
    return 0;
}

static int ext4_read_group_desc(uint32_t group, struct ext4_group_desc *gd) {
    if (group >= g_ext4.num_groups) return -EINVAL;
    if (g_ext4.gds) {
        *gd = g_ext4.gds[group];
        return 0;
    }
    return ext4_read_group_desc_disk(group, gd);
}

static int ext4_write_group_desc(uint32_t group, const struct ext4_group_desc *gd) {
    if (group >= g_ext4.num_groups) return -EINVAL;
    if (g_ext4.gds) {
        g_ext4.gds[group] = *gd;
        g_ext4.gd_dirty[group] = true;
        return 0;
    }
    return ext4_write_group_desc_disk(group, gd);
}

static uint64_t gd_block_bitmap(const struct ext4_group_desc *gd) {
    uint64_t v = gd->bg_block_bitmap_lo;
    if (g_ext4.is_64bit) v |= ((uint64_t)gd->bg_block_bitmap_hi << 32);
    return v;
}

static uint64_t gd_inode_bitmap(const struct ext4_group_desc *gd) {
    uint64_t v = gd->bg_inode_bitmap_lo;
    if (g_ext4.is_64bit) v |= ((uint64_t)gd->bg_inode_bitmap_hi << 32);
    return v;
}

static uint64_t gd_inode_table(const struct ext4_group_desc *gd) {
    uint64_t v = gd->bg_inode_table_lo;
    if (g_ext4.is_64bit) v |= ((uint64_t)gd->bg_inode_table_hi << 32);
    return v;
}

static int ext4_read_raw_inode(uint32_t ino, struct ext4_inode *out) {
    if (ino == 0 || ino > g_ext4.total_inodes) return -ENOENT;
    uint32_t group = (ino - 1) / g_ext4.inodes_per_group;
    uint32_t idx   = (ino - 1) % g_ext4.inodes_per_group;
    struct ext4_group_desc gd;
    if (ext4_read_group_desc(group, &gd) < 0) return -EIO;
    uint64_t itable = gd_inode_table(&gd);
    uint64_t byte_off = (uint64_t)idx * g_ext4.inode_size;
    uint64_t blk = itable + byte_off / g_ext4.block_size;
    uint32_t off = (uint32_t)(byte_off % g_ext4.block_size);
    bcache_buf_t *b = bcache_get(g_ext4.dev, blk);
    if (!b) return -EIO;
    memcpy(out, b->data + off, sizeof(*out));
    bcache_put(b);
    return 0;
}

static int ext4_write_raw_inode(uint32_t ino, const struct ext4_inode *in) {
    if (ino == 0 || ino > g_ext4.total_inodes) return -EINVAL;
    uint32_t group = (ino - 1) / g_ext4.inodes_per_group;
    uint32_t idx   = (ino - 1) % g_ext4.inodes_per_group;
    struct ext4_group_desc gd;
    if (ext4_read_group_desc(group, &gd) < 0) return -EIO;
    uint64_t itable = gd_inode_table(&gd);
    uint64_t byte_off = (uint64_t)idx * g_ext4.inode_size;
    uint64_t blk = itable + byte_off / g_ext4.block_size;
    uint32_t off = (uint32_t)(byte_off % g_ext4.block_size);
    bcache_buf_t *b = bcache_get(g_ext4.dev, blk);
    if (!b) return -EIO;
    memcpy(b->data + off, in, sizeof(*in));
    bcache_mark_dirty(b);
    bcache_put(b);
    return 0;
}

static inline uint32_t ctz64(uint64_t x) {
    uint32_t n = 0;
    if ((x & 0xFFFFFFFFULL) == 0) { n += 32; x >>= 32; }
    if ((x & 0xFFFFULL) == 0)     { n += 16; x >>= 16; }
    if ((x & 0xFFULL) == 0)       { n += 8;  x >>= 8;  }
    if ((x & 0xFULL) == 0)        { n += 4;  x >>= 4;  }
    if ((x & 0x3ULL) == 0)        { n += 2;  x >>= 2;  }
    if ((x & 0x1ULL) == 0)        { n += 1; }
    return n;
}

/* Allocate 1 free physical data block with per-vnode goal hint + 2 MiB multi-stream striding */
static uint64_t ext4_alloc_block_ex(bool full_overwrite, bcache_buf_t **out_buf, uint64_t *goal_ptr) {
    if (out_buf) *out_buf = NULL;
    uint32_t limit = g_ext4.blocks_per_group;

    /* Fast O(1) direct bitmap probe at per-vnode contiguous goal block */
    if (goal_ptr && *goal_ptr > 0 && *goal_ptr < g_ext4.total_blocks) {
        uint32_t g = (uint32_t)(*goal_ptr / limit);
        uint32_t bit = (uint32_t)(*goal_ptr % limit);
        if (g < g_ext4.num_groups) {
            struct ext4_group_desc gd_local;
            struct ext4_group_desc *gd = NULL;
            if (g_ext4.gds) {
                gd = &g_ext4.gds[g];
            } else if (ext4_read_group_desc(g, &gd_local) == 0) {
                gd = &gd_local;
            }
            if (gd) {
                uint32_t fcnt = gd->bg_free_blocks_count_lo;
                if (g_ext4.is_64bit) fcnt |= ((uint32_t)gd->bg_free_blocks_count_hi << 16);
                if (fcnt > 0) {
                    bcache_buf_t *b = bcache_get(g_ext4.dev, gd_block_bitmap(gd));
                    if (b) {
                        if ((b->data[bit >> 3] & (1U << (bit & 7U))) == 0) {
                            uint64_t found_pblk = *goal_ptr;
                            b->data[bit >> 3] |= (uint8_t)(1U << (bit & 7U));
                            bcache_mark_dirty(b);
                            bcache_put(b);

                            fcnt--;
                            gd->bg_free_blocks_count_lo = (uint16_t)(fcnt & 0xFFFF);
                            if (g_ext4.is_64bit) gd->bg_free_blocks_count_hi = (uint16_t)(fcnt >> 16);
                            if (g_ext4.gds) {
                                g_ext4.gd_dirty[g] = true;
                            } else {
                                ext4_write_group_desc(g, gd);
                            }
                            if (g_ext4.free_blocks > 0) g_ext4.free_blocks--;
                            *goal_ptr = found_pblk + 1;

                            bcache_buf_t *db = full_overwrite
                                               ? bcache_get_overwrite(g_ext4.dev, found_pblk)
                                               : bcache_get_zero(g_ext4.dev, found_pblk);
                            if (out_buf) {
                                *out_buf = db;
                            } else if (db) {
                                bcache_put(db);
                            }
                            return found_pblk;
                        }
                        bcache_put(b);
                    }
                }
            }
        }
    }

    bool new_stream = (goal_ptr != NULL && *goal_ptr == 0 && g_ext4.free_blocks >= 4096);
    uint32_t start_group = g_ext4.alloc_group_hint;
    uint32_t start_bit   = g_ext4.alloc_bit_hint;
    if (new_stream) {
        uint64_t cur = g_ext4.alloc_stream_cursor;
        if (cur == 0 || cur >= g_ext4.total_blocks) {
            cur = (uint64_t)g_ext4.alloc_group_hint * limit + g_ext4.alloc_bit_hint;
        }
        start_group = (uint32_t)(cur / limit) % g_ext4.num_groups;
        start_bit   = (uint32_t)(cur % limit);
    } else if (goal_ptr && *goal_ptr > 0 && *goal_ptr < g_ext4.total_blocks) {
        start_group = (uint32_t)(*goal_ptr / limit) % g_ext4.num_groups;
        start_bit   = (uint32_t)(*goal_ptr % limit);
    }

    for (uint32_t step = 0; step < g_ext4.num_groups; step++) {
        uint32_t g = (start_group + step) % g_ext4.num_groups;
        struct ext4_group_desc gd_local;
        struct ext4_group_desc *gd = NULL;
        if (g_ext4.gds) {
            gd = &g_ext4.gds[g];
        } else {
            if (ext4_read_group_desc(g, &gd_local) < 0) continue;
            gd = &gd_local;
        }
        uint32_t fcnt = gd->bg_free_blocks_count_lo;
        if (g_ext4.is_64bit) fcnt |= ((uint32_t)gd->bg_free_blocks_count_hi << 16);
        if (fcnt == 0) continue;

        uint64_t bmp_blk = gd_block_bitmap(gd);
        bcache_buf_t *b = bcache_get(g_ext4.dev, bmp_blk);
        if (!b) continue;
        uint32_t start_i = (step == 0) ? start_bit : 0;
        if (start_i >= limit) start_i = 0;
        uint32_t i = start_i;
        uint32_t checked = 0;
        uint64_t found_pblk = 0;
        while (checked < limit) {
            if ((i & 63U) == 0 && i + 64U <= limit && checked + 64U <= limit) {
                uint64_t word = ((const uint64_t *)b->data)[i >> 6];
                if (word == ~0ULL) {
                    i += 64U;
                    if (i >= limit) i = 0;
                    checked += 64U;
                    continue;
                }
                uint32_t cand = i + ctz64(~word);
                uint64_t pblk = (uint64_t)g * g_ext4.blocks_per_group + cand;
                if (pblk > 0 && pblk < g_ext4.total_blocks) {
                    i = cand;
                    found_pblk = pblk;
                    break;
                }
            }
            if ((b->data[i >> 3] & (1U << (i & 7U))) == 0) {
                uint64_t pblk = (uint64_t)g * g_ext4.blocks_per_group + i;
                if (pblk > 0 && pblk < g_ext4.total_blocks) {
                    found_pblk = pblk;
                    break;
                }
            }
            if (++i >= limit) i = 0;
            checked++;
        }
        if (found_pblk) {
            b->data[i >> 3] |= (uint8_t)(1U << (i & 7U));
            bcache_mark_dirty(b);
            bcache_put(b);

            if (goal_ptr) {
                *goal_ptr = found_pblk + 1;
                if (new_stream) {
                    uint64_t next_cur = found_pblk + 512ULL;
                    if (next_cur >= g_ext4.total_blocks) next_cur %= g_ext4.total_blocks;
                    g_ext4.alloc_stream_cursor = next_cur;
                }
            } else {
                g_ext4.alloc_group_hint = g;
                g_ext4.alloc_bit_hint = (i + 1 >= limit) ? 0 : (i + 1);
            }

            fcnt--;
            gd->bg_free_blocks_count_lo = (uint16_t)(fcnt & 0xFFFF);
            if (g_ext4.is_64bit) gd->bg_free_blocks_count_hi = (uint16_t)(fcnt >> 16);
            if (g_ext4.gds) {
                g_ext4.gd_dirty[g] = true;
            } else {
                ext4_write_group_desc(g, gd);
            }
            if (g_ext4.free_blocks > 0) g_ext4.free_blocks--;

            bcache_buf_t *db = full_overwrite
                               ? bcache_get_overwrite(g_ext4.dev, found_pblk)
                               : bcache_get_zero(g_ext4.dev, found_pblk);
            if (out_buf) {
                *out_buf = db;
            } else if (db) {
                bcache_put(db);
            }
            return found_pblk;
        }
        bcache_put(b);
    }
    return 0;
}

static uint64_t ext4_alloc_block(void) {
    return ext4_alloc_block_ex(false, NULL, NULL);
}

static void ext4_free_block_range(uint64_t pblk0, uint32_t count) {
    if (count == 0) return;
    uint64_t cur = pblk0;
    uint32_t rem = count;
    while (rem > 0) {
        if (cur == 0 || cur >= g_ext4.total_blocks) {
            cur++;
            rem--;
            continue;
        }
        uint32_t g = (uint32_t)(cur / g_ext4.blocks_per_group);
        uint32_t i = (uint32_t)(cur % g_ext4.blocks_per_group);
        uint32_t chunk = MIN(rem, g_ext4.blocks_per_group - i);
        if (cur + chunk > g_ext4.total_blocks) {
            chunk = (uint32_t)(g_ext4.total_blocks - cur);
        }
        struct ext4_group_desc gd_local;
        struct ext4_group_desc *gd = NULL;
        if (g_ext4.gds && g < g_ext4.num_groups) {
            gd = &g_ext4.gds[g];
        } else {
            if (ext4_read_group_desc(g, &gd_local) < 0) {
                cur += chunk;
                rem -= chunk;
                continue;
            }
            gd = &gd_local;
        }
        bcache_buf_t *b = bcache_get(g_ext4.dev, gd_block_bitmap(gd));
        if (!b) {
            cur += chunk;
            rem -= chunk;
            continue;
        }
        uint32_t freed = 0;
        uint32_t first_freed = i;
        for (uint32_t k = 0; k < chunk; k++) {
            uint32_t bit = i + k;
            bcache_discard(g_ext4.dev, cur + k);
            uint8_t mask = (uint8_t)(1U << (bit & 7U));
            if (b->data[bit >> 3] & mask) {
                b->data[bit >> 3] &= (uint8_t)~mask;
                if (freed == 0) first_freed = bit;
                freed++;
            }
        }
        if (freed > 0) {
            bcache_mark_dirty(b);
            uint32_t fcnt = gd->bg_free_blocks_count_lo;
            if (g_ext4.is_64bit) fcnt |= ((uint32_t)gd->bg_free_blocks_count_hi << 16);
            fcnt += freed;
            gd->bg_free_blocks_count_lo = (uint16_t)(fcnt & 0xFFFF);
            if (g_ext4.is_64bit) gd->bg_free_blocks_count_hi = (uint16_t)(fcnt >> 16);
            if (g_ext4.gds) {
                g_ext4.gd_dirty[g] = true;
            } else {
                ext4_write_group_desc(g, gd);
            }
            g_ext4.free_blocks += freed;
            g_ext4.alloc_group_hint = g;
            g_ext4.alloc_bit_hint = first_freed;
        }
        bcache_put(b);
        cur += chunk;
        rem -= chunk;
    }
}

static void ext4_free_block(uint64_t pblk) {
    ext4_free_block_range(pblk, 1);
}

static void ext4_free_extent_node(const void *node_buf, int depth_guard) {
    if (depth_guard > 4) return;
    const struct ext4_extent_header *eh = (const struct ext4_extent_header *)node_buf;
    if (eh->eh_magic != EXT4_EXT_MAGIC) return;

    if (eh->eh_depth == 0) {
        const struct ext4_extent *ex = (const struct ext4_extent *)(eh + 1);
        for (uint16_t i = 0; i < eh->eh_entries; i++) {
            uint32_t len = ex[i].ee_len;
            if (len > 32768) len -= 32768;
            if (len == 0) continue;
            uint64_t pblk = ext4_pblock_hi_lo(ex[i].ee_start_hi, ex[i].ee_start_lo);
            ext4_free_block_range(pblk, len);
        }
        return;
    }

    const struct ext4_extent_idx *idx = (const struct ext4_extent_idx *)(eh + 1);
    for (uint16_t i = 0; i < eh->eh_entries; i++) {
        uint64_t child_blk = ext4_pblock_hi_lo(idx[i].ei_leaf_hi, idx[i].ei_leaf_lo);
        if (!child_blk) continue;
        bcache_buf_t *b = bcache_get(g_ext4.dev, child_blk);
        if (b) {
            ext4_free_extent_node(b->data, depth_guard + 1);
            bcache_put(b);
        }
        ext4_free_block_range(child_blk, 1);
    }
}

static void ext4_free_inode_blocks(ext4_vnode_data_t *ed) {
    if (!ed) return;
    ed->ext_cache_len = 0;
    ed->alloc_goal_pblk = 0;
    ext4_bc_cache_invalidate(ed);
    if (ed->raw.i_flags & EXT4_EXTENTS_FL) {
        ext4_free_extent_node(ed->raw.i_block, 0);
    } else {
        uint32_t ptrs = g_ext4.block_size / 4;
        for (int i = 0; i < 12; i++) {
            if (ed->raw.i_block[i]) {
                ext4_free_block_range(ed->raw.i_block[i], 1);
            }
        }
        if (ed->raw.i_block[12]) {
            bcache_buf_t *b = bcache_get(g_ext4.dev, ed->raw.i_block[12]);
            if (b) {
                uint32_t *p = (uint32_t *)b->data;
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (p[i]) ext4_free_block_range(p[i], 1);
                }
                bcache_put(b);
            }
            ext4_free_block_range(ed->raw.i_block[12], 1);
        }
        if (ed->raw.i_block[13]) {
            bcache_buf_t *b1 = bcache_get(g_ext4.dev, ed->raw.i_block[13]);
            if (b1) {
                uint32_t *p1 = (uint32_t *)b1->data;
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (!p1[i]) continue;
                    bcache_buf_t *b2 = bcache_get(g_ext4.dev, p1[i]);
                    if (b2) {
                        uint32_t *p2 = (uint32_t *)b2->data;
                        for (uint32_t j = 0; j < ptrs; j++) {
                            if (p2[j]) ext4_free_block_range(p2[j], 1);
                        }
                        bcache_put(b2);
                    }
                    ext4_free_block_range(p1[i], 1);
                }
                bcache_put(b1);
            }
            ext4_free_block_range(ed->raw.i_block[13], 1);
        }
    }
    ed->raw.i_flags |= EXT4_EXTENTS_FL;
    memset(ed->raw.i_block, 0, sizeof(ed->raw.i_block));
    struct ext4_extent_header *eh = (struct ext4_extent_header *)ed->raw.i_block;
    eh->eh_magic   = EXT4_EXT_MAGIC;
    eh->eh_entries = 0;
    eh->eh_max     = 4;
    eh->eh_depth   = 0;
    ed->raw.i_blocks_lo   = 0;
    ed->raw.i_blocks_high = 0;
}

static uint32_t ext4_alloc_inode(void) {
    for (uint32_t g = 0; g < g_ext4.num_groups; g++) {
        struct ext4_group_desc gd;
        if (ext4_read_group_desc(g, &gd) < 0) continue;
        uint32_t fcnt = gd.bg_free_inodes_count_lo;
        if (g_ext4.is_64bit) fcnt |= ((uint32_t)gd.bg_free_inodes_count_hi << 16);
        if (fcnt == 0) continue;

        bcache_buf_t *b = bcache_get(g_ext4.dev, gd_inode_bitmap(&gd));
        if (!b) continue;
        uint32_t start = (g == 0) ? 16 : 0;
        for (uint32_t i = start; i < g_ext4.inodes_per_group; i++) {
            if ((b->data[i >> 3] & (1U << (i & 7))) == 0) {
                b->data[i >> 3] |= (uint8_t)(1U << (i & 7));
                bcache_mark_dirty(b);
                bcache_put(b);
                fcnt--;
                gd.bg_free_inodes_count_lo = (uint16_t)(fcnt & 0xFFFF);
                if (g_ext4.is_64bit) gd.bg_free_inodes_count_hi = (uint16_t)(fcnt >> 16);
                ext4_write_group_desc(g, &gd);
                if (g_ext4.free_inodes > 0) g_ext4.free_inodes--;
                return g * g_ext4.inodes_per_group + i + 1;
            }
        }
        bcache_put(b);
    }
    return 0;
}

/* Map logical block number to physical block number (read-only lookup) */
static uint64_t ext4_extent_lookup_ex(const void *node_buf, uint32_t lblock,
                                      uint32_t *out_lblk, uint32_t *out_len, uint64_t *out_pblk) {
    const struct ext4_extent_header *eh = (const struct ext4_extent_header *)node_buf;
    if (eh->eh_magic != EXT4_EXT_MAGIC) return 0;

    if (eh->eh_depth == 0) {
        const struct ext4_extent *ex = (const struct ext4_extent *)(eh + 1);
        for (uint16_t i = 0; i < eh->eh_entries; i++) {
            uint32_t len = ex[i].ee_len;
            bool uninit = false;
            if (len > 32768) { len -= 32768; uninit = true; }
            if (lblock >= ex[i].ee_block && lblock < ex[i].ee_block + len) {
                if (uninit) return 0; /* Unwritten extent reads as zeros */
                uint64_t base = ext4_pblock_hi_lo(ex[i].ee_start_hi, ex[i].ee_start_lo);
                if (out_lblk) *out_lblk = ex[i].ee_block;
                if (out_len)  *out_len  = len;
                if (out_pblk) *out_pblk = base;
                return base + (lblock - ex[i].ee_block);
            }
        }
        return 0;
    }

    /* Internal index node: find last index with ei_block <= lblock */
    const struct ext4_extent_idx *idx = (const struct ext4_extent_idx *)(eh + 1);
    int chosen = -1;
    for (uint16_t i = 0; i < eh->eh_entries; i++) {
        if (idx[i].ei_block <= lblock) chosen = i;
        else break;
    }
    if (chosen < 0) return 0;
    uint64_t child_blk = ext4_pblock_hi_lo(idx[chosen].ei_leaf_hi, idx[chosen].ei_leaf_lo);
    bcache_buf_t *b = bcache_get(g_ext4.dev, child_blk);
    if (!b) return 0;
    uint64_t res = ext4_extent_lookup_ex(b->data, lblock, out_lblk, out_len, out_pblk);
    bcache_put(b);
    return res;
}

static uint64_t ext4_extent_lookup(const void *node_buf, uint32_t lblock) {
    return ext4_extent_lookup_ex(node_buf, lblock, NULL, NULL, NULL);
}

static uint64_t ext4_bmap_read(const struct ext4_inode *in, uint32_t lblock) {
    if (in->i_flags & EXT4_EXTENTS_FL) {
        return ext4_extent_lookup(in->i_block, lblock);
    }
    /* Legacy direct / indirect block map */
    if (lblock < 12) return in->i_block[lblock];
    lblock -= 12;
    uint32_t ptrs = g_ext4.block_size / 4;
    if (lblock < ptrs) {
        if (!in->i_block[12]) return 0;
        bcache_buf_t *b = bcache_get(g_ext4.dev, in->i_block[12]);
        if (!b) return 0;
        uint32_t pb = ((uint32_t *)b->data)[lblock];
        bcache_put(b);
        return pb;
    }
    lblock -= ptrs;
    if (lblock < ptrs * ptrs) {
        if (!in->i_block[13]) return 0;
        bcache_buf_t *b1 = bcache_get(g_ext4.dev, in->i_block[13]);
        if (!b1) return 0;
        uint32_t ind = ((uint32_t *)b1->data)[lblock / ptrs];
        bcache_put(b1);
        if (!ind) return 0;
        bcache_buf_t *b2 = bcache_get(g_ext4.dev, ind);
        if (!b2) return 0;
        uint32_t pb = ((uint32_t *)b2->data)[lblock % ptrs];
        bcache_put(b2);
        return pb;
    }
    return 0;
}

static inline uint64_t ext4_bmap_read_cached(ext4_vnode_data_t *ed, uint32_t lblock,
                                             uint32_t *run_len_out) {
    if (ed->ext_cache_len != 0 &&
        lblock >= ed->ext_cache_lblk &&
        lblock < ed->ext_cache_lblk + ed->ext_cache_len) {
        uint32_t delta = lblock - ed->ext_cache_lblk;
        if (run_len_out) *run_len_out = ed->ext_cache_len - delta;
        return ed->ext_cache_pblk + delta;
    }
    if (ed->raw.i_flags & EXT4_EXTENTS_FL) {
        uint32_t clblk = 0, clen = 0;
        uint64_t cpblk = 0;
        uint64_t res = ext4_extent_lookup_ex(ed->raw.i_block, lblock, &clblk, &clen, &cpblk);
        if (res != 0 && clen > 0) {
            ed->ext_cache_lblk = clblk;
            ed->ext_cache_len  = clen;
            ed->ext_cache_pblk = cpblk;
            if (run_len_out) *run_len_out = clen - (lblock - clblk);
        } else if (run_len_out) {
            *run_len_out = 0;
        }
        return res;
    }
    uint64_t res = ext4_bmap_read(&ed->raw, lblock);
    if (run_len_out) *run_len_out = res ? 1 : 0;
    return res;
}

static inline void ext4_ext_cache_record(ext4_vnode_data_t *ed, uint32_t lblock, uint64_t pblk) {
    if (ed->ext_cache_len != 0 &&
        ed->ext_cache_lblk + ed->ext_cache_len == lblock &&
        ed->ext_cache_pblk + ed->ext_cache_len == pblk) {
        ed->ext_cache_len++;
    } else {
        ed->ext_cache_lblk = lblock;
        ed->ext_cache_len  = 1;
        ed->ext_cache_pblk = pblk;
    }
}

/* Insert a single (lblock -> pblk) mapping into an extent leaf or grow tree depth 0 -> 1 */
static int ext4_extent_insert_leaf(struct ext4_extent_header *eh, uint32_t lblock, uint64_t pblk) {
    struct ext4_extent *ex = (struct ext4_extent *)(eh + 1);
    /* Try coalescing with existing adjacent extent */
    for (uint16_t i = 0; i < eh->eh_entries; i++) {
        uint64_t ex_start = ext4_pblock_hi_lo(ex[i].ee_start_hi, ex[i].ee_start_lo);
        if (ex[i].ee_len < 32767 &&
            ex[i].ee_block + ex[i].ee_len == lblock &&
            ex_start + ex[i].ee_len == pblk) {
            ex[i].ee_len++;
            return 0;
        }
    }
    if (eh->eh_entries >= eh->eh_max) return -ENOSPC;
    /* Insert sorted by ee_block */
    uint16_t pos = eh->eh_entries;
    while (pos > 0 && ex[pos - 1].ee_block > lblock) {
        ex[pos] = ex[pos - 1];
        pos--;
    }
    ex[pos].ee_block    = lblock;
    ex[pos].ee_len      = 1;
    ex[pos].ee_start_lo = (uint32_t)(pblk & 0xFFFFFFFFULL);
    ex[pos].ee_start_hi = (uint16_t)(pblk >> 32);
    eh->eh_entries++;
    return 0;
}

static uint64_t ext4_bmap_alloc_ex(ext4_vnode_data_t *ed, uint32_t lblock,
                                   bool full_overwrite, bcache_buf_t **out_buf) {
    if (out_buf) *out_buf = NULL;
    uint64_t existing = ext4_bmap_read_cached(ed, lblock, NULL);
    if (existing) {
        if (out_buf) {
            *out_buf = full_overwrite
                       ? bcache_get_overwrite(g_ext4.dev, existing)
                       : bcache_get(g_ext4.dev, existing);
        }
        return existing;
    }

    if (ed->alloc_goal_pblk == 0 && ed->ext_cache_len > 0 &&
        lblock == ed->ext_cache_lblk + ed->ext_cache_len) {
        ed->alloc_goal_pblk = ed->ext_cache_pblk + ed->ext_cache_len;
    }

    bcache_buf_t *db = NULL;
    uint64_t pblk = ext4_alloc_block_ex(full_overwrite, out_buf ? &db : NULL, &ed->alloc_goal_pblk);
    if (!pblk) return 0;

    if (!(ed->raw.i_flags & EXT4_EXTENTS_FL)) {
        /* Legacy direct/indirect allocation */
        if (lblock < 12) {
            ed->raw.i_block[lblock] = (uint32_t)pblk;
            ed->raw.i_blocks_lo += g_ext4.block_size / 512;
            ed->dirty = true;
            if (out_buf) *out_buf = db;
            return pblk;
        }
        /* Convert empty legacy inode or fall through to indirect */
        uint32_t il = lblock - 12;
        uint32_t ptrs = g_ext4.block_size / 4;
        if (il < ptrs) {
            if (!ed->raw.i_block[12]) {
                uint64_t ib = ext4_alloc_block();
                if (!ib) {
                    if (db) bcache_put(db);
                    ext4_free_block(pblk);
                    return 0;
                }
                ed->raw.i_block[12] = (uint32_t)ib;
                ed->raw.i_blocks_lo += g_ext4.block_size / 512;
            }
            bcache_buf_t *b = bcache_get(g_ext4.dev, ed->raw.i_block[12]);
            if (!b) {
                if (db) bcache_put(db);
                ext4_free_block(pblk);
                return 0;
            }
            ((uint32_t *)b->data)[il] = (uint32_t)pblk;
            bcache_mark_dirty(b);
            bcache_put(b);
            ed->raw.i_blocks_lo += g_ext4.block_size / 512;
            ed->dirty = true;
            if (out_buf) *out_buf = db;
            return pblk;
        }
        if (db) bcache_put(db);
        ext4_free_block(pblk);
        return 0;
    }

    struct ext4_extent_header *root = (struct ext4_extent_header *)ed->raw.i_block;
    if (root->eh_magic != EXT4_EXT_MAGIC) {
        root->eh_magic   = EXT4_EXT_MAGIC;
        root->eh_entries = 0;
        root->eh_max     = 4;
        root->eh_depth   = 0;
        root->eh_generation = 0;
    }

    if (root->eh_depth == 0) {
        if (ext4_extent_insert_leaf(root, lblock, pblk) == 0) {
            ed->raw.i_blocks_lo += g_ext4.block_size / 512;
            ed->dirty = true;
            ext4_ext_cache_record(ed, lblock, pblk);
            if (out_buf) *out_buf = db;
            return pblk;
        }
        /* Promote depth 0 -> depth 1 by moving 4 extents into a new leaf block */
        uint64_t leaf_blk = ext4_alloc_block();
        if (!leaf_blk) {
            if (db) bcache_put(db);
            ext4_free_block(pblk);
            return 0;
        }
        bcache_buf_t *lb = bcache_get(g_ext4.dev, leaf_blk);
        if (!lb) {
            if (db) bcache_put(db);
            ext4_free_block(pblk);
            return 0;
        }
        struct ext4_extent_header *lh = (struct ext4_extent_header *)lb->data;
        lh->eh_magic = EXT4_EXT_MAGIC;
        lh->eh_entries = root->eh_entries;
        lh->eh_max = (uint16_t)((g_ext4.block_size - sizeof(*lh)) / sizeof(struct ext4_extent));
        lh->eh_depth = 0;
        lh->eh_generation = 0;
        memcpy(lh + 1, root + 1, root->eh_entries * sizeof(struct ext4_extent));
        struct ext4_extent *first_ex = (struct ext4_extent *)(lh + 1);
        uint32_t first_lblk = first_ex[0].ee_block;
        ext4_extent_insert_leaf(lh, lblock, pblk);
        if (lblock < first_lblk) first_lblk = lblock;
        bcache_mark_dirty(lb);
        bcache_put(lb);

        root->eh_depth = 1;
        root->eh_entries = 1;
        struct ext4_extent_idx *ridx = (struct ext4_extent_idx *)(root + 1);
        ridx[0].ei_block   = first_lblk;
        ridx[0].ei_leaf_lo = (uint32_t)(leaf_blk & 0xFFFFFFFFULL);
        ridx[0].ei_leaf_hi = (uint16_t)(leaf_blk >> 32);
        ridx[0].ei_unused  = 0;
        ed->raw.i_blocks_lo += (g_ext4.block_size / 512) * 2;
        ed->dirty = true;
        ext4_ext_cache_record(ed, lblock, pblk);
        if (out_buf) *out_buf = db;
        return pblk;
    }

    if (root->eh_depth == 1) {
        struct ext4_extent_idx *ridx = (struct ext4_extent_idx *)(root + 1);
        int chosen = 0;
        for (int i = 0; i < root->eh_entries; i++) {
            if (ridx[i].ei_block <= lblock) chosen = i;
            else break;
        }
        uint64_t leaf_blk = ext4_pblock_hi_lo(ridx[chosen].ei_leaf_hi, ridx[chosen].ei_leaf_lo);
        bcache_buf_t *lb = bcache_get(g_ext4.dev, leaf_blk);
        if (!lb) {
            if (db) bcache_put(db);
            ext4_free_block(pblk);
            return 0;
        }
        struct ext4_extent_header *lh = (struct ext4_extent_header *)lb->data;
        if (ext4_extent_insert_leaf(lh, lblock, pblk) == 0) {
            if (lblock < ridx[chosen].ei_block) ridx[chosen].ei_block = lblock;
            bcache_mark_dirty(lb);
            bcache_put(lb);
            ed->raw.i_blocks_lo += g_ext4.block_size / 512;
            ed->dirty = true;
            ext4_ext_cache_record(ed, lblock, pblk);
            if (out_buf) *out_buf = db;
            return pblk;
        }
        bcache_put(lb);
        /* Add a new leaf block to root index if space permits */
        if (root->eh_entries < root->eh_max) {
            uint64_t nleaf = ext4_alloc_block();
            if (!nleaf) {
                if (db) bcache_put(db);
                ext4_free_block(pblk);
                return 0;
            }
            bcache_buf_t *nlb = bcache_get(g_ext4.dev, nleaf);
            if (!nlb) {
                if (db) bcache_put(db);
                ext4_free_block(pblk);
                return 0;
            }
            struct ext4_extent_header *nlh = (struct ext4_extent_header *)nlb->data;
            nlh->eh_magic = EXT4_EXT_MAGIC;
            nlh->eh_entries = 0;
            nlh->eh_max = (uint16_t)((g_ext4.block_size - sizeof(*nlh)) / sizeof(struct ext4_extent));
            nlh->eh_depth = 0;
            ext4_extent_insert_leaf(nlh, lblock, pblk);
            bcache_mark_dirty(nlb);
            bcache_put(nlb);

            uint16_t pos = root->eh_entries;
            while (pos > 0 && ridx[pos - 1].ei_block > lblock) {
                ridx[pos] = ridx[pos - 1];
                pos--;
            }
            ridx[pos].ei_block   = lblock;
            ridx[pos].ei_leaf_lo = (uint32_t)(nleaf & 0xFFFFFFFFULL);
            ridx[pos].ei_leaf_hi = (uint16_t)(nleaf >> 32);
            ridx[pos].ei_unused  = 0;
            root->eh_entries++;
            ed->raw.i_blocks_lo += (g_ext4.block_size / 512) * 2;
            ed->dirty = true;
            ext4_ext_cache_record(ed, lblock, pblk);
            if (out_buf) *out_buf = db;
            return pblk;
        }
    }

    if (db) bcache_put(db);
    ext4_free_block(pblk);
    return 0;
}

static uint64_t ext4_bmap_alloc(ext4_vnode_data_t *ed, uint32_t lblock) {
    return ext4_bmap_alloc_ex(ed, lblock, false, NULL);
}

static uint64_t inode_get_size(const struct ext4_inode *in) {
    uint64_t sz = in->i_size_lo;
    if (S_ISREG(in->i_mode)) {
        sz |= ((uint64_t)in->i_size_high << 32);
    }
    return sz;
}

static void inode_set_size(struct ext4_inode *in, uint64_t sz) {
    in->i_size_lo = (uint32_t)(sz & 0xFFFFFFFFULL);
    if (S_ISREG(in->i_mode)) {
        in->i_size_high = (uint32_t)(sz >> 32);
    }
}

static void sync_vnode_to_disk(vnode_t *vn) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    if (!ed || !ed->dirty) return;
    ed->raw.i_mode        = (uint16_t)vn->mode;
    ed->raw.i_links_count = (uint16_t)vn->nlink;
    ed->raw.i_atime       = (uint32_t)vn->atime;
    ed->raw.i_mtime       = (uint32_t)vn->mtime;
    ed->raw.i_ctime       = (uint32_t)vn->ctime;
    inode_set_size(&ed->raw, (uint64_t)vn->size);
    ext4_write_raw_inode(ed->ino, &ed->raw);
    ed->dirty = false;
}

static vnode_t *ext4_get_vnode(uint32_t ino) {
    uint32_t h = ino % INODE_CACHE_BUCKETS;
    for (ino_cache_node_t *n = ino_cache[h]; n; n = n->next) {
        if (n->vn->ino == ino) {
            vnode_ref(n->vn);
            return n->vn;
        }
    }

    struct ext4_inode raw;
    if (ext4_read_raw_inode(ino, &raw) < 0) return NULL;

    vnode_t *vn = (vnode_t *)kzalloc(sizeof(vnode_t));
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)kzalloc(sizeof(ext4_vnode_data_t));
    ino_cache_node_t *cn = (ino_cache_node_t *)kzalloc(sizeof(ino_cache_node_t));
    if (!vn || !ed || !cn) {
        if (vn) kfree(vn);
        if (ed) kfree(ed);
        if (cn) kfree(cn);
        return NULL;
    }

    ed->ino = ino;
    ed->raw = raw;
    ed->dirty = false;

    vn->ino      = ino;
    vn->mode     = raw.i_mode;
    vn->nlink    = raw.i_links_count;
    vn->uid      = raw.i_uid | ((uint32_t)raw.i_uid_high << 16);
    vn->gid      = raw.i_gid | ((uint32_t)raw.i_gid_high << 16);
    vn->dev      = 1;
    vn->size     = (int64_t)inode_get_size(&raw);
    vn->atime    = raw.i_atime;
    vn->mtime    = raw.i_mtime;
    vn->ctime    = raw.i_ctime;
    vn->refcount = 2; /* 1 for cache + 1 for caller */
    vn->ops      = &g_ext4_vnode_ops;
    vn->fs_data  = ed;

    cn->vn = vn;
    cn->next = ino_cache[h];
    ino_cache[h] = cn;
    return vn;
}

static ssize_t ext4_vn_read(vnode_t *vn, void *buf, size_t len, off_t off) {
    if (off < 0) return -EINVAL;
    if (off >= vn->size || len == 0) return 0;
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    size_t remain = MIN(len, (size_t)(vn->size - off));
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;

    while (done < remain) {
        uint64_t pos  = (uint64_t)(off + (off_t)done);
        uint32_t lblk = (uint32_t)(pos >> 12);
        uint32_t boff = (uint32_t)(pos & 4095ULL);
        uint32_t run_blks = 0;
        uint64_t pblk = ext4_bmap_read_cached(ed, lblk, &run_blks);
        if (pblk == 0) {
            size_t chunk = MIN(remain - done, (size_t)(4096U - boff));
            memset(dst + done, 0, chunk);
            done += chunk;
        } else {
            if (run_blks == 0) run_blks = 1;
            for (uint32_t r = 0; r < run_blks && done < remain; r++) {
                size_t chunk = MIN(remain - done, (size_t)(4096U - boff));
                bcache_buf_t *b = bcache_get_ra(g_ext4.dev, pblk + r, run_blks - r);
                if (!b) return done > 0 ? (ssize_t)done : -EIO;
                memcpy(dst + done, b->data + boff, chunk);
                bcache_put(b);
                done += chunk;
                boff = 0;
            }
        }
    }
    return (ssize_t)done;
}

static ssize_t ext4_vn_write(vnode_t *vn, const void *buf, size_t len, off_t off) {
    if (off < 0) return -EINVAL;
    if (len == 0) return 0;
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;

    while (done < len) {
        uint64_t pos  = (uint64_t)(off + (off_t)done);
        uint32_t lblk = (uint32_t)(pos >> 12);
        uint32_t boff = (uint32_t)(pos & 4095ULL);
        uint32_t run_blks = 0;
        uint64_t pblk = ext4_bmap_read_cached(ed, lblk, &run_blks);
        if (pblk != 0) {
            if (run_blks == 0) run_blks = 1;
            for (uint32_t r = 0; r < run_blks && done < len; r++) {
                size_t chunk = MIN(len - done, (size_t)(4096U - boff));
                bool full_blk = (boff == 0 && chunk == 4096U);
                bcache_buf_t *b = full_blk
                                  ? bcache_get_overwrite(g_ext4.dev, pblk + r)
                                  : bcache_get(g_ext4.dev, pblk + r);
                if (!b) {
                    if (done > 0) goto finish_vn_write;
                    return -EIO;
                }
                memcpy(b->data + boff, src + done, chunk);
                bcache_mark_dirty(b);
                bcache_put(b);
                done += chunk;
                boff = 0;
            }
            continue;
        }
        size_t chunk = MIN(len - done, (size_t)(4096U - boff));
        bool full_blk = (boff == 0 && chunk == 4096U);
        bcache_buf_t *b = NULL;
        pblk = ext4_bmap_alloc_ex(ed, lblk, full_blk, &b);
        if (pblk == 0) {
            if (done > 0) goto finish_vn_write;
            return -ENOSPC;
        }
        if (!b) {
            if (done > 0) goto finish_vn_write;
            return -EIO;
        }
        memcpy(b->data + boff, src + done, chunk);
        bcache_mark_dirty(b);
        bcache_put(b);
        done += chunk;
    }

finish_vn_write:
    if (done > 0) {
        if (off + (off_t)done > vn->size) {
            vn->size = off + (off_t)done;
        }
        vn->mtime = vn->ctime = clock_realtime_sec();
        ed->dirty = true;
        mm_invalidate_vnode_range(vn, off, done);
    }
    return (ssize_t)done;
}

bool vnode_is_ext4(const vnode_t *vn) {
    return vn && vn->ops == &g_ext4_vnode_ops;
}

static const uint8_t g_ext4_zero_page[4096];

ssize_t ext4_read_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off) {
    if (__builtin_expect(off < 0, 0)) return -EINVAL;
    if (__builtin_expect(off >= vn->size || len == 0, 0)) return 0;

    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    size_t remain = MIN(len, (size_t)(vn->size - off));
    size_t done = 0;
    bool uok = (ubuf >= PAGE_SIZE && ubuf < USER_VA_MAX && remain <= USER_VA_MAX - ubuf);
    uint64_t cur_gen = g_bcache_evict_gen;

    /* Single-block direct bcache fast path (dominant for 1 KiB..4 KiB sequential/random reads) */
    uint32_t lblk0 = (uint32_t)((uint64_t)off >> 12);
    uint32_t boff0 = (uint32_t)((uint64_t)off & 4095ULL);
    if (__builtin_expect(uok && boff0 + remain <= 4096U &&
                         ed->bc_gen == cur_gen && lblk0 < ed->bc_cap, 1)) {
        bcache_buf_t *b = ed->bc_ptrs[lblk0];
        if (__builtin_expect(b != NULL, 1)) {
            if (__builtin_expect(arch_uaccess_copy((void *)ubuf, b->data + boff0, remain) == 0, 1)) {
                return (ssize_t)remain;
            }
            if (copy_to_user(ubuf, b->data + boff0, remain) < 0) return -EFAULT;
            return (ssize_t)remain;
        }
    }

    while (done < remain) {
        uint64_t pos  = (uint64_t)(off + (off_t)done);
        uint32_t lblk = (uint32_t)(pos >> 12);
        uint32_t boff = (uint32_t)(pos & 4095ULL);
        size_t chunk0 = MIN(remain - done, (size_t)(4096U - boff));
        if (__builtin_expect(uok && ed->bc_gen == cur_gen && lblk < ed->bc_cap, 1)) {
            bcache_buf_t *b = ed->bc_ptrs[lblk];
            if (__builtin_expect(b != NULL, 1)) {
                if (__builtin_expect(arch_uaccess_copy((void *)(ubuf + done), b->data + boff, chunk0) == 0, 1)) {
                    done += chunk0;
                    continue;
                }
                bcache_buf_t *pinned = bcache_get(g_ext4.dev, b->block_no);
                if (!pinned) return done > 0 ? (ssize_t)done : -EIO;
                int crc = copy_to_user(ubuf + done, pinned->data + boff, chunk0);
                bcache_put(pinned);
                if (crc < 0) return done > 0 ? (ssize_t)done : -EFAULT;
                ext4_bc_cache_put(ed, lblk, pinned);
                cur_gen = g_bcache_evict_gen;
                done += chunk0;
                continue;
            }
        }
        uint32_t run_blks = 0;
        uint64_t pblk = ext4_bmap_read_cached(ed, lblk, &run_blks);
        if (pblk == 0) {
            if (copy_to_user(ubuf + done, g_ext4_zero_page, chunk0) < 0) {
                return done > 0 ? (ssize_t)done : -EFAULT;
            }
            done += chunk0;
        } else {
            if (run_blks == 0) run_blks = 1;
            for (uint32_t r = 0; r < run_blks && done < remain; r++) {
                size_t chunk = MIN(remain - done, (size_t)(4096U - boff));
                bcache_buf_t *b = bcache_get(g_ext4.dev, pblk + r);
                if (!b) return done > 0 ? (ssize_t)done : -EIO;
                int crc = (uok && arch_uaccess_copy((void *)(ubuf + done), b->data + boff, chunk) == 0)
                          ? 0
                          : copy_to_user(ubuf + done, b->data + boff, chunk);
                bcache_put(b);
                if (crc < 0) return done > 0 ? (ssize_t)done : -EFAULT;
                ext4_bc_cache_put(ed, lblk + r, b);
                cur_gen = g_bcache_evict_gen;
                done += chunk;
                boff = 0;
            }
        }
    }
    return (ssize_t)done;
}

ssize_t ext4_write_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off) {
    if (__builtin_expect(off < 0, 0)) return -EINVAL;
    if (__builtin_expect(len == 0, 0)) return 0;

    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    size_t done = 0;
    bool uok = (ubuf >= PAGE_SIZE && ubuf < USER_VA_MAX && len <= USER_VA_MAX - ubuf);
    uint64_t cur_gen = g_bcache_evict_gen;

    /* Single-block direct bcache fast path (dominant for 1 KiB..4 KiB sequential/random writes) */
    uint32_t lblk0 = (uint32_t)((uint64_t)off >> 12);
    uint32_t boff0 = (uint32_t)((uint64_t)off & 4095ULL);
    if (__builtin_expect(uok && boff0 + len <= 4096U &&
                         ed->bc_gen == cur_gen && lblk0 < ed->bc_cap, 1)) {
        bcache_buf_t *b = ed->bc_ptrs[lblk0];
        if (__builtin_expect(b != NULL, 1)) {
            if (__builtin_expect(arch_uaccess_copy(b->data + boff0, (const void *)ubuf, len) == 0, 1)) {
                bcache_mark_dirty_fast(b);
                if (off + (off_t)len > vn->size) vn->size = off + (off_t)len;
                vn->mtime = vn->ctime = ext4_rt_sec_fast();
                ed->dirty = true;
                if (__builtin_expect(vn->ro_cached || vn->shared_map_pages != 0, 0)) {
                    mm_invalidate_vnode_range(vn, off, len);
                }
                return (ssize_t)len;
            }
        }
    }

    while (done < len) {
        uint64_t pos  = (uint64_t)(off + (off_t)done);
        uint32_t lblk = (uint32_t)(pos >> 12);
        uint32_t boff = (uint32_t)(pos & 4095ULL);
        size_t chunk0 = MIN(len - done, (size_t)(4096U - boff));
        if (__builtin_expect(uok && ed->bc_gen == cur_gen && lblk < ed->bc_cap, 1)) {
            bcache_buf_t *b = ed->bc_ptrs[lblk];
            if (__builtin_expect(b != NULL, 1)) {
                if (__builtin_expect(arch_uaccess_copy(b->data + boff, (const void *)(ubuf + done), chunk0) == 0, 1)) {
                    bcache_mark_dirty_fast(b);
                    done += chunk0;
                    continue;
                }
            }
        }
        uint32_t run_blks = 0;
        uint64_t pblk = ext4_bmap_read_cached(ed, lblk, &run_blks);
        if (pblk != 0) {
            if (run_blks == 0) run_blks = 1;
            for (uint32_t r = 0; r < run_blks && done < len; r++) {
                size_t chunk = MIN(len - done, (size_t)(4096U - boff));
                bool full_blk = (boff == 0 && chunk == 4096U);
                bcache_buf_t *b = full_blk
                                  ? bcache_get_overwrite(g_ext4.dev, pblk + r)
                                  : bcache_get(g_ext4.dev, pblk + r);
                if (!b) {
                    if (done > 0) goto finish_user_write;
                    return -EIO;
                }
                int crc = (uok && arch_uaccess_copy(b->data + boff, (const void *)(ubuf + done), chunk) == 0)
                          ? 0
                          : copy_from_user(b->data + boff, ubuf + done, chunk);
                if (crc < 0) {
                    if (full_blk && b->access_cnt == 1) {
                        b->dirty = false;
                        bcache_put(b);
                        bcache_discard(g_ext4.dev, pblk + r);
                    } else {
                        bcache_put(b);
                    }
                    if (done > 0) goto finish_user_write;
                    return -EFAULT;
                }
                bcache_mark_dirty_fast(b);
                bcache_put(b);
                ext4_bc_cache_put(ed, lblk + r, b);
                cur_gen = g_bcache_evict_gen;
                done += chunk;
                boff = 0;
            }
            continue;
        }
        size_t chunk = chunk0;
        bool full_blk = (boff == 0 && chunk == 4096U);
        bcache_buf_t *b = NULL;
        pblk = ext4_bmap_alloc_ex(ed, lblk, full_blk, &b);
        if (pblk == 0) {
            if (done > 0) goto finish_user_write;
            return -ENOSPC;
        }
        if (!b) {
            if (done > 0) goto finish_user_write;
            return -EIO;
        }
        int crc = (uok && arch_uaccess_copy(b->data + boff, (const void *)(ubuf + done), chunk) == 0)
                  ? 0
                  : copy_from_user(b->data + boff, ubuf + done, chunk);
        if (crc < 0) {
            if (full_blk) {
                memset(b->data, 0, 4096U);
                bcache_mark_dirty(b);
            }
            bcache_put(b);
            if (done > 0) goto finish_user_write;
            return -EFAULT;
        }
        bcache_mark_dirty_fast(b);
        bcache_put(b);
        ext4_bc_cache_put(ed, lblk, b);
        cur_gen = g_bcache_evict_gen;
        done += chunk;
    }

finish_user_write:
    if (done > 0) {
        if (off + (off_t)done > vn->size) {
            vn->size = off + (off_t)done;
        }
        vn->mtime = vn->ctime = ext4_rt_sec_fast();
        ed->dirty = true;
        if (__builtin_expect(vn->ro_cached || vn->shared_map_pages != 0, 0)) {
            mm_invalidate_vnode_range(vn, off, done);
        }
    }
    return (ssize_t)done;
}

ssize_t ext4_readv2_user(vnode_t *vn, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1, off_t off) {
    if (__builtin_expect(off < 0 || l0 + l1 < l0, 0)) return -1;
    size_t total = l0 + l1;
    if (__builtin_expect(total == 0 || off >= vn->size || total > (size_t)(vn->size - off), 0)) {
        return -1;
    }
    uint32_t lblk0 = (uint32_t)((uint64_t)off >> 12);
    uint32_t boff0 = (uint32_t)((uint64_t)off & 4095ULL);
    if (__builtin_expect(boff0 + total > 4096U, 0)) return -1;
    if (__builtin_expect(u0 < PAGE_SIZE || u0 >= USER_VA_MAX || l0 > USER_VA_MAX - u0 ||
                         u1 < PAGE_SIZE || u1 >= USER_VA_MAX || l1 > USER_VA_MAX - u1, 0)) {
        return -1;
    }
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    if (__builtin_expect(ed->bc_gen != g_bcache_evict_gen || lblk0 >= ed->bc_cap, 0)) return -1;
    bcache_buf_t *b = ed->bc_ptrs[lblk0];
    if (__builtin_expect(!b, 0)) return -1;
    if (__builtin_expect(arch_uaccess_copy((void *)u0, b->data + boff0, l0) != 0, 0)) return -1;
    if (__builtin_expect(arch_uaccess_copy((void *)u1, b->data + boff0 + l0, l1) != 0, 0)) return -1;
    return (ssize_t)total;
}

ssize_t ext4_writev2_user(vnode_t *vn, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1, off_t off) {
    if (__builtin_expect(off < 0 || l0 + l1 < l0, 0)) return -1;
    size_t total = l0 + l1;
    if (__builtin_expect(total == 0 || vn->ro_cached || vn->shared_map_pages != 0, 0)) return -1;
    uint32_t lblk0 = (uint32_t)((uint64_t)off >> 12);
    uint32_t boff0 = (uint32_t)((uint64_t)off & 4095ULL);
    if (__builtin_expect(boff0 + total > 4096U, 0)) return -1;
    if (__builtin_expect(u0 < PAGE_SIZE || u0 >= USER_VA_MAX || l0 > USER_VA_MAX - u0 ||
                         u1 < PAGE_SIZE || u1 >= USER_VA_MAX || l1 > USER_VA_MAX - u1, 0)) {
        return -1;
    }
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    if (__builtin_expect(ed->bc_gen != g_bcache_evict_gen || lblk0 >= ed->bc_cap, 0)) return -1;
    bcache_buf_t *b = ed->bc_ptrs[lblk0];
    if (__builtin_expect(!b, 0)) return -1;
    if (__builtin_expect(arch_uaccess_copy(b->data + boff0, (const void *)u0, l0) != 0, 0)) return -1;
    if (__builtin_expect(arch_uaccess_copy(b->data + boff0 + l0, (const void *)u1, l1) != 0, 0)) return -1;
    bcache_mark_dirty_fast(b);
    if (off + (off_t)total > vn->size) vn->size = off + (off_t)total;
    vn->mtime = vn->ctime = ext4_rt_sec_fast();
    ed->dirty = true;
    return (ssize_t)total;
}

static uint8_t ext4_ft_to_dt(uint8_t ft) {
    switch (ft) {
    case EXT4_FT_REG_FILE: return DT_REG;
    case EXT4_FT_DIR:      return DT_DIR;
    case EXT4_FT_CHRDEV:   return DT_CHR;
    case EXT4_FT_BLKDEV:   return DT_BLK;
    case EXT4_FT_FIFO:     return DT_FIFO;
    case EXT4_FT_SOCK:     return DT_SOCK;
    case EXT4_FT_SYMLINK:  return DT_LNK;
    default:               return DT_UNKNOWN;
    }
}

static uint8_t mode_to_ext4_ft(mode_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG:  return EXT4_FT_REG_FILE;
    case S_IFDIR:  return EXT4_FT_DIR;
    case S_IFCHR:  return EXT4_FT_CHRDEV;
    case S_IFBLK:  return EXT4_FT_BLKDEV;
    case S_IFIFO:  return EXT4_FT_FIFO;
    case S_IFSOCK: return EXT4_FT_SOCK;
    case S_IFLNK:  return EXT4_FT_SYMLINK;
    default:       return EXT4_FT_UNKNOWN;
    }
}

static int ext4_vn_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)dir->fs_data;
    size_t nlen = strlen(name);
    uint64_t dir_sz = (uint64_t)dir->size;

    for (uint64_t pos = 0; pos < dir_sz; ) {
        uint32_t lblk = (uint32_t)(pos / g_ext4.block_size);
        uint32_t boff = (uint32_t)(pos % g_ext4.block_size);
        uint64_t pblk = ext4_bmap_read(&ed->raw, lblk);
        if (!pblk) {
            pos = ((uint64_t)lblk + 1) * g_ext4.block_size;
            continue;
        }
        bcache_buf_t *b = bcache_get(g_ext4.dev, pblk);
        if (!b) return -EIO;

        while (boff + 8 <= g_ext4.block_size) {
            struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)(b->data + boff);
            if (de->rec_len < 8 || boff + de->rec_len > g_ext4.block_size) {
                boff = g_ext4.block_size;
                break;
            }
            if (de->inode != 0 && de->file_type != 0xDE &&
                de->name_len == nlen && memcmp(de->name, name, nlen) == 0) {
                uint32_t found_ino = de->inode;
                bcache_put(b);
                vnode_t *child = ext4_get_vnode(found_ino);
                if (!child) return -ENOENT;
                *out = child;
                return 0;
            }
            boff += de->rec_len;
        }
        bcache_put(b);
        pos = ((uint64_t)lblk + 1) * g_ext4.block_size;
    }
    return -ENOENT;
}

static int ext4_vn_readdir(vnode_t *dir, off_t *off, char *name_out, size_t name_max,
                           ino_t *ino_out, uint8_t *type_out) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)dir->fs_data;
    uint64_t pos = (uint64_t)*off;
    uint64_t dir_sz = (uint64_t)dir->size;

    while (pos < dir_sz) {
        uint32_t lblk = (uint32_t)(pos / g_ext4.block_size);
        uint32_t boff = (uint32_t)(pos % g_ext4.block_size);
        uint64_t pblk = ext4_bmap_read(&ed->raw, lblk);
        if (!pblk) {
            pos = ((uint64_t)lblk + 1) * g_ext4.block_size;
            continue;
        }
        bcache_buf_t *b = bcache_get(g_ext4.dev, pblk);
        if (!b) return -EIO;

        while (boff + 8 <= g_ext4.block_size) {
            struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)(b->data + boff);
            if (de->rec_len < 8 || boff + de->rec_len > g_ext4.block_size) {
                boff = g_ext4.block_size;
                break;
            }
            uint32_t next_boff = boff + de->rec_len;
            if (de->inode != 0 && de->file_type != 0xDE && de->name_len > 0) {
                size_t copy_len = MIN((size_t)de->name_len, name_max - 1);
                memcpy(name_out, de->name, copy_len);
                name_out[copy_len] = '\0';
                *ino_out = de->inode;
                *type_out = ext4_ft_to_dt(de->file_type);
                *off = (off_t)((uint64_t)lblk * g_ext4.block_size + next_boff);
                bcache_put(b);
                return 1;
            }
            boff = next_boff;
        }
        bcache_put(b);
        pos = ((uint64_t)lblk + 1) * g_ext4.block_size;
    }
    *off = (off_t)dir_sz;
    return 0;
}

static int ext4_dir_add_entry(vnode_t *dir, const char *name, uint32_t child_ino, uint8_t ft) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)dir->fs_data;
    size_t nlen = strlen(name);
    uint16_t needed = (uint16_t)ALIGN_UP(8 + nlen, 4);
    uint64_t dir_sz = (uint64_t)dir->size;
    uint32_t nblocks = (uint32_t)((dir_sz + g_ext4.block_size - 1) / g_ext4.block_size);

    for (uint32_t lblk = 0; lblk < nblocks; lblk++) {
        uint64_t pblk = ext4_bmap_read(&ed->raw, lblk);
        if (!pblk) continue;
        bcache_buf_t *b = bcache_get(g_ext4.dev, pblk);
        if (!b) return -EIO;
        uint32_t boff = 0;
        while (boff + 8 <= g_ext4.block_size) {
            struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)(b->data + boff);
            if (de->rec_len < 8 || boff + de->rec_len > g_ext4.block_size) break;
            if (de->file_type == 0xDE) break; /* Don't overwrite csum tail */

            if (de->inode == 0 && de->rec_len >= needed) {
                de->inode = child_ino;
                de->name_len = (uint8_t)nlen;
                de->file_type = ft;
                memcpy(de->name, name, nlen);
                bcache_mark_dirty(b);
                bcache_put(b);
                return 0;
            }
            uint16_t actual = (uint16_t)ALIGN_UP(8 + de->name_len, 4);
            if (de->inode != 0 && de->rec_len >= actual + needed) {
                uint16_t rem = (uint16_t)(de->rec_len - actual);
                de->rec_len = actual;
                struct ext4_dir_entry_2 *nde = (struct ext4_dir_entry_2 *)(b->data + boff + actual);
                nde->inode = child_ino;
                nde->rec_len = rem;
                nde->name_len = (uint8_t)nlen;
                nde->file_type = ft;
                memcpy(nde->name, name, nlen);
                bcache_mark_dirty(b);
                bcache_put(b);
                return 0;
            }
            boff += de->rec_len;
        }
        bcache_put(b);
    }

    /* Allocate a new directory block */
    uint64_t pblk = ext4_bmap_alloc(ed, nblocks);
    if (!pblk) return -ENOSPC;
    bcache_buf_t *b = bcache_get(g_ext4.dev, pblk);
    if (!b) return -EIO;
    memset(b->data, 0, g_ext4.block_size);
    struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)b->data;
    de->inode = child_ino;
    de->rec_len = (uint16_t)g_ext4.block_size;
    de->name_len = (uint8_t)nlen;
    de->file_type = ft;
    memcpy(de->name, name, nlen);
    bcache_mark_dirty(b);
    bcache_put(b);

    dir->size = (int64_t)((uint64_t)(nblocks + 1) * g_ext4.block_size);
    dir->mtime = dir->ctime = clock_realtime_sec();
    ed->dirty = true;
    sync_vnode_to_disk(dir);
    return 0;
}

static int ext4_dir_remove_entry(vnode_t *dir, const char *name, uint32_t *removed_ino) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)dir->fs_data;
    size_t nlen = strlen(name);
    uint64_t dir_sz = (uint64_t)dir->size;
    uint32_t nblocks = (uint32_t)((dir_sz + g_ext4.block_size - 1) / g_ext4.block_size);

    for (uint32_t lblk = 0; lblk < nblocks; lblk++) {
        uint64_t pblk = ext4_bmap_read(&ed->raw, lblk);
        if (!pblk) continue;
        bcache_buf_t *b = bcache_get(g_ext4.dev, pblk);
        if (!b) return -EIO;
        uint32_t boff = 0;
        struct ext4_dir_entry_2 *prev = NULL;
        while (boff + 8 <= g_ext4.block_size) {
            struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)(b->data + boff);
            if (de->rec_len < 8 || boff + de->rec_len > g_ext4.block_size) break;
            if (de->inode != 0 && de->file_type != 0xDE &&
                de->name_len == nlen && memcmp(de->name, name, nlen) == 0) {
                if (removed_ino) *removed_ino = de->inode;
                if (prev && prev->file_type != 0xDE) {
                    prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
                } else {
                    de->inode = 0;
                }
                bcache_mark_dirty(b);
                bcache_put(b);
                return 0;
            }
            prev = de;
            boff += de->rec_len;
        }
        bcache_put(b);
    }
    return -ENOENT;
}

static int ext4_create_node(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    vnode_t *existing = NULL;
    if (ext4_vn_lookup(dir, name, &existing) == 0) {
        vnode_unref(existing);
        return -EEXIST;
    }

    uint32_t ino = ext4_alloc_inode();
    if (!ino) return -ENOSPC;

    struct ext4_inode raw;
    memset(&raw, 0, sizeof(raw));
    uint32_t now = (uint32_t)clock_realtime_sec();
    proc_t *cur = proc_current();
    raw.i_mode        = (uint16_t)mode;
    raw.i_uid         = cur ? (uint16_t)cur->fsuid : 0;
    raw.i_gid         = cur ? (uint16_t)cur->fsgid : 0;
    raw.i_links_count = S_ISDIR(mode) ? 2 : 1;
    raw.i_atime = raw.i_mtime = raw.i_ctime = now;
    raw.i_flags = EXT4_EXTENTS_FL;

    struct ext4_extent_header *eh = (struct ext4_extent_header *)raw.i_block;
    eh->eh_magic = EXT4_EXT_MAGIC;
    eh->eh_entries = 0;
    eh->eh_max = 4;
    eh->eh_depth = 0;

    if (ext4_write_raw_inode(ino, &raw) < 0) return -EIO;

    vnode_t *vn = ext4_get_vnode(ino);
    if (!vn) return -ENOMEM;

    if (S_ISDIR(mode)) {
        ext4_vnode_data_t *ced = (ext4_vnode_data_t *)vn->fs_data;
        uint64_t pblk = ext4_bmap_alloc(ced, 0);
        if (!pblk) { vnode_unref(vn); return -ENOSPC; }
        bcache_buf_t *b = bcache_get(g_ext4.dev, pblk);
        if (!b) { vnode_unref(vn); return -EIO; }
        memset(b->data, 0, g_ext4.block_size);
        struct ext4_dir_entry_2 *dot = (struct ext4_dir_entry_2 *)b->data;
        dot->inode = ino;
        dot->rec_len = 12;
        dot->name_len = 1;
        dot->file_type = EXT4_FT_DIR;
        dot->name[0] = '.';

        struct ext4_dir_entry_2 *dotdot = (struct ext4_dir_entry_2 *)(b->data + 12);
        dotdot->inode = (uint32_t)dir->ino;
        dotdot->rec_len = (uint16_t)(g_ext4.block_size - 12);
        dotdot->name_len = 2;
        dotdot->file_type = EXT4_FT_DIR;
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';

        bcache_mark_dirty(b);
        bcache_put(b);
        vn->size = (int64_t)g_ext4.block_size;
        ced->dirty = true;
        sync_vnode_to_disk(vn);

        dir->nlink++;
        ((ext4_vnode_data_t *)dir->fs_data)->dirty = true;
        sync_vnode_to_disk(dir);
    }

    int rc = ext4_dir_add_entry(dir, name, ino, mode_to_ext4_ft(mode));
    if (rc < 0) {
        vnode_unref(vn);
        return rc;
    }
    vfs_dcache_invalidate();
    *out = vn;
    return 0;
}

static int ext4_vn_create(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    return ext4_create_node(dir, name, S_IFREG | (mode & 07777), out);
}

static int ext4_vn_mkdir(vnode_t *dir, const char *name, mode_t mode, vnode_t **out) {
    return ext4_create_node(dir, name, S_IFDIR | (mode & 07777), out);
}

static int ext4_vn_link(vnode_t *dir, const char *name, vnode_t *target) {
    vnode_t *existing = NULL;
    if (ext4_vn_lookup(dir, name, &existing) == 0) {
        vnode_unref(existing);
        return -EEXIST;
    }
    int rc = ext4_dir_add_entry(dir, name, (uint32_t)target->ino, mode_to_ext4_ft(target->mode));
    if (rc < 0) return rc;
    target->nlink++;
    ((ext4_vnode_data_t *)target->fs_data)->dirty = true;
    sync_vnode_to_disk(target);
    vfs_dcache_invalidate();
    return 0;
}

static int ext4_vn_symlink(vnode_t *dir, const char *name, const char *target) {
    vnode_t *vn = NULL;
    int rc = ext4_create_node(dir, name, S_IFLNK | 0777, &vn);
    if (rc < 0) return rc;
    size_t tlen = strlen(target);
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    if (tlen < 60) {
        ed->raw.i_flags &= ~EXT4_EXTENTS_FL;
        memset(ed->raw.i_block, 0, sizeof(ed->raw.i_block));
        memcpy(ed->raw.i_block, target, tlen);
        vn->size = (int64_t)tlen;
        ed->dirty = true;
        sync_vnode_to_disk(vn);
    } else {
        ext4_vn_write(vn, target, tlen, 0);
    }
    vnode_unref(vn);
    return 0;
}

static int ext4_vn_unlink(vnode_t *dir, const char *name, bool is_dir) {
    vnode_t *child = NULL;
    int rc = ext4_vn_lookup(dir, name, &child);
    if (rc < 0) return rc;
    if (is_dir && !S_ISDIR(child->mode)) { vnode_unref(child); return -ENOTDIR; }
    if (!is_dir && S_ISDIR(child->mode)) { vnode_unref(child); return -EISDIR; }
    if (is_dir) {
        off_t doff = 0;
        char dname[MAX_NAME + 1];
        ino_t dino = 0;
        uint8_t dtype = 0;
        while (ext4_vn_readdir(child, &doff, dname, sizeof(dname), &dino, &dtype) > 0) {
            if (strcmp(dname, ".") != 0 && strcmp(dname, "..") != 0) {
                vnode_unref(child);
                return -ENOTEMPTY;
            }
        }
    }

    rc = ext4_dir_remove_entry(dir, name, NULL);
    if (rc == 0) {
        vfs_dcache_invalidate();
        mm_invalidate_vnode_cache(child);
        if (child->nlink > 0) child->nlink--;
        if (!is_dir && S_ISREG(child->mode) && child->nlink == 0 && child->refcount == 2) {
            ext4_free_inode_blocks((ext4_vnode_data_t *)child->fs_data);
            child->size = 0;
        }
        ((ext4_vnode_data_t *)child->fs_data)->dirty = true;
        sync_vnode_to_disk(child);
        if (is_dir && dir->nlink > 2) {
            dir->nlink--;
            ((ext4_vnode_data_t *)dir->fs_data)->dirty = true;
            sync_vnode_to_disk(dir);
        }
    }
    vnode_unref(child);
    return rc;
}

static int ext4_vn_rename(vnode_t *old_dir, const char *old_name,
                          vnode_t *new_dir, const char *new_name) {
    vnode_t *src = NULL;
    int rc = ext4_vn_lookup(old_dir, old_name, &src);
    if (rc < 0) return rc;

    /* Remove existing destination if present */
    vnode_t *dst = NULL;
    if (ext4_vn_lookup(new_dir, new_name, &dst) == 0) {
        ext4_dir_remove_entry(new_dir, new_name, NULL);
        vnode_unref(dst);
        vfs_dcache_invalidate();
    }

    rc = ext4_dir_add_entry(new_dir, new_name, (uint32_t)src->ino, mode_to_ext4_ft(src->mode));
    if (rc == 0) {
        ext4_dir_remove_entry(old_dir, old_name, NULL);
        vfs_dcache_invalidate();
    }
    vnode_unref(src);
    return rc;
}

static int ext4_vn_readlink(vnode_t *vn, char *buf, size_t max_len) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    size_t sz = (size_t)vn->size;
    size_t n = MIN(sz, max_len);
    if (sz <= 60 && ed->raw.i_blocks_lo == 0) {
        memcpy(buf, ed->raw.i_block, n);
        return (int)n;
    }
    ssize_t r = ext4_vn_read(vn, buf, n, 0);
    return (int)r;
}

static int ext4_vn_truncate(vnode_t *vn, off_t new_size) {
    if (new_size < 0) return -EINVAL;
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    if (new_size < vn->size) {
        ed->ext_cache_len = 0;
        ext4_bc_cache_invalidate(ed);
    }
    vn->size = new_size;
    if (new_size == 0 && S_ISREG(vn->mode)) {
        /* Free and discard old blocks so bcache & disk space are immediately reclaimed */
        ext4_free_inode_blocks(ed);
    }
    vn->mtime = vn->ctime = clock_realtime_sec();
    ed->dirty = true;
    mm_invalidate_vnode_cache(vn);
    sync_vnode_to_disk(vn);
    return 0;
}

static int ext4_vn_stat(vnode_t *vn, struct kstat *st) {
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
    st->st_dev        = vn->dev;
    st->st_ino        = vn->ino;
    st->st_mode       = vn->mode;
    st->st_nlink      = vn->nlink;
    st->st_uid        = vn->uid;
    st->st_gid        = vn->gid;
    st->st_rdev       = vn->rdev;
    st->__pad1        = 0;
    st->st_size       = vn->size;
    st->st_blksize    = (int32_t)g_ext4.block_size;
    st->__pad2        = 0;
    st->st_blocks     = ed ? ed->raw.i_blocks_lo : ((vn->size + 511) / 512);
    st->st_atime_sec  = vn->atime;
    st->st_atime_nsec = 0;
    st->st_mtime_sec  = vn->mtime;
    st->st_mtime_nsec = 0;
    st->st_ctime_sec  = vn->ctime;
    st->st_ctime_nsec = 0;
    st->__unused[0]   = 0;
    st->__unused[1]   = 0;
    return 0;
}

static void ext4_vn_release(vnode_t *vn) {
    if (!vn) return;
    if (vn->fs_data) {
        sync_vnode_to_disk(vn);
        ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;
        if (ed->bc_ptrs) {
            kfree(ed->bc_ptrs);
            ed->bc_ptrs = NULL;
        }
        kfree(vn->fs_data);
    }
    kfree(vn);
}

const vnode_ops_t g_ext4_vnode_ops = {
    .read     = ext4_vn_read,
    .write    = ext4_vn_write,
    .lookup   = ext4_vn_lookup,
    .create   = ext4_vn_create,
    .mkdir    = ext4_vn_mkdir,
    .unlink   = ext4_vn_unlink,
    .link     = ext4_vn_link,
    .symlink  = ext4_vn_symlink,
    .rename   = ext4_vn_rename,
    .readdir  = ext4_vn_readdir,
    .readlink = ext4_vn_readlink,
    .truncate = ext4_vn_truncate,
    .stat     = ext4_vn_stat,
    .release  = ext4_vn_release,
};

vnode_t *ext4_mount(blk_dev_t *dev) {
    if (!dev) return NULL;
    memset(&g_ext4, 0, sizeof(g_ext4));
    memset(ino_cache, 0, sizeof(ino_cache));

    /* Superblock is at byte offset 1024 (inside block 0 for 4 KiB blocks) */
    bcache_buf_t *b0 = bcache_get(dev, 0);
    if (!b0) return NULL;
    struct ext4_super_block sb;
    memcpy(&sb, b0->data + 1024, sizeof(sb));
    bcache_put(b0);

    if (sb.s_magic != EXT4_SUPER_MAGIC) {
        kprintf("[ext4] Invalid superblock magic: 0x%x\n", sb.s_magic);
        return NULL;
    }

    g_ext4.dev              = dev;
    g_ext4.block_size       = 1024U << sb.s_log_block_size;
    g_ext4.inode_size       = (sb.s_rev_level >= 1 && sb.s_inode_size) ? sb.s_inode_size : 128;
    g_ext4.is_64bit         = (sb.s_feature_incompat & 0x80U) != 0;
    g_ext4.desc_size        = (g_ext4.is_64bit && sb.s_desc_size >= 64) ? sb.s_desc_size : 32;
    g_ext4.blocks_per_group = sb.s_blocks_per_group;
    g_ext4.inodes_per_group = sb.s_inodes_per_group;
    g_ext4.total_blocks     = sb.s_blocks_count_lo | (g_ext4.is_64bit ? ((uint64_t)sb.s_blocks_count_hi << 32) : 0);
    g_ext4.free_blocks      = sb.s_free_blocks_count_lo | (g_ext4.is_64bit ? ((uint64_t)sb.s_free_blocks_count_hi << 32) : 0);
    g_ext4.total_inodes     = sb.s_inodes_count;
    g_ext4.free_inodes      = sb.s_free_inodes_count;
    g_ext4.num_groups       = (uint32_t)((g_ext4.total_blocks + g_ext4.blocks_per_group - 1) / g_ext4.blocks_per_group);
    g_ext4.gdt_block        = (g_ext4.block_size == 1024) ? 2 : 1;

    ASSERT(g_ext4.block_size == BCACHE_BLOCK_SIZE);

    if (g_ext4.num_groups > 0) {
        g_ext4.gds = (struct ext4_group_desc *)kzalloc(g_ext4.num_groups * sizeof(struct ext4_group_desc));
        g_ext4.gd_dirty = (bool *)kzalloc(g_ext4.num_groups * sizeof(bool));
        if (g_ext4.gds && g_ext4.gd_dirty) {
            for (uint32_t g = 0; g < g_ext4.num_groups; g++) {
                ext4_read_group_desc_disk(g, &g_ext4.gds[g]);
            }
        } else {
            if (g_ext4.gds) kfree(g_ext4.gds);
            if (g_ext4.gd_dirty) kfree(g_ext4.gd_dirty);
            g_ext4.gds = NULL;
            g_ext4.gd_dirty = NULL;
        }
    }

    kprintf("[ext4] Mounted EXT4: %lu blocks (%lu MiB), block_size=%u, inodes=%u, groups=%u, 64bit=%d\n",
            g_ext4.total_blocks,
            (g_ext4.total_blocks * g_ext4.block_size) / (1024ULL * 1024ULL),
            g_ext4.block_size, g_ext4.total_inodes, g_ext4.num_groups, g_ext4.is_64bit);

    return ext4_get_vnode(EXT4_ROOT_INO);
}

static void ext4_sync_extent_node(const void *node_data, int depth_guard) {
    if (depth_guard > 4) return;
    const struct ext4_extent_header *eh = (const struct ext4_extent_header *)node_data;
    if (eh->eh_magic != EXT4_EXT_MAGIC) return;
    if (eh->eh_depth == 0) {
        const struct ext4_extent *ex = (const struct ext4_extent *)(eh + 1);
        for (uint16_t i = 0; i < eh->eh_entries; i++) {
            uint32_t len = ex[i].ee_len & 0x7FFFU;
            uint64_t pblk = ext4_pblock_hi_lo(ex[i].ee_start_hi, ex[i].ee_start_lo);
            if (pblk && len) bcache_flush_range(g_ext4.dev, pblk, len);
        }
        return;
    }
    const struct ext4_extent_idx *idx = (const struct ext4_extent_idx *)(eh + 1);
    for (uint16_t i = 0; i < eh->eh_entries; i++) {
        uint64_t child_blk = ext4_pblock_hi_lo(idx[i].ei_leaf_hi, idx[i].ei_leaf_lo);
        if (!child_blk) continue;
        bcache_buf_t *b = bcache_get(g_ext4.dev, child_blk);
        if (b) {
            ext4_sync_extent_node(b->data, depth_guard + 1);
            bcache_put(b);
        }
        bcache_flush_range(g_ext4.dev, child_blk, 1);
    }
}

void ext4_sync_vnode(vnode_t *vn, bool data_only) {
    (void)data_only;
    if (!vn || !vnode_is_ext4(vn) || !vn->fs_data) return;
    ext4_vnode_data_t *ed = (ext4_vnode_data_t *)vn->fs_data;

    if (ed->raw.i_flags & EXT4_EXTENTS_FL) {
        ext4_sync_extent_node(ed->raw.i_block, 0);
    } else {
        uint32_t ptrs = g_ext4.block_size / 4;
        for (int i = 0; i < 12; i++) {
            if (ed->raw.i_block[i]) bcache_flush_range(g_ext4.dev, ed->raw.i_block[i], 1);
        }
        if (ed->raw.i_block[12]) {
            bcache_buf_t *b = bcache_get(g_ext4.dev, ed->raw.i_block[12]);
            if (b) {
                uint32_t *p = (uint32_t *)b->data;
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (p[i]) bcache_flush_range(g_ext4.dev, p[i], 1);
                }
                bcache_put(b);
            }
            bcache_flush_range(g_ext4.dev, ed->raw.i_block[12], 1);
        }
        if (ed->raw.i_block[13]) {
            bcache_buf_t *b1 = bcache_get(g_ext4.dev, ed->raw.i_block[13]);
            if (b1) {
                uint32_t *p1 = (uint32_t *)b1->data;
                for (uint32_t i = 0; i < ptrs; i++) {
                    if (!p1[i]) continue;
                    bcache_buf_t *b2 = bcache_get(g_ext4.dev, p1[i]);
                    if (b2) {
                        uint32_t *p2 = (uint32_t *)b2->data;
                        for (uint32_t j = 0; j < ptrs; j++) {
                            if (p2[j]) bcache_flush_range(g_ext4.dev, p2[j], 1);
                        }
                        bcache_put(b2);
                    }
                    bcache_flush_range(g_ext4.dev, p1[i], 1);
                }
                bcache_put(b1);
            }
            bcache_flush_range(g_ext4.dev, ed->raw.i_block[13], 1);
        }
    }

    sync_vnode_to_disk(vn);
    if (ed->ino > 0 && ed->ino <= g_ext4.total_inodes) {
        uint32_t group = (ed->ino - 1) / g_ext4.inodes_per_group;
        uint32_t idx   = (ed->ino - 1) % g_ext4.inodes_per_group;
        struct ext4_group_desc gd;
        if (ext4_read_group_desc(group, &gd) == 0) {
            uint64_t itable = gd_inode_table(&gd);
            uint64_t iblk = itable + ((uint64_t)idx * g_ext4.inode_size) / g_ext4.block_size;
            bcache_flush_range(g_ext4.dev, iblk, 1);
        }
    }

    if (g_ext4.gds && g_ext4.gd_dirty) {
        uint64_t last_gdt_blk = 0;
        for (uint32_t g = 0; g < g_ext4.num_groups; g++) {
            if (g_ext4.gd_dirty[g]) {
                ext4_write_group_desc_disk(g, &g_ext4.gds[g]);
                g_ext4.gd_dirty[g] = false;
                uint64_t gdt_blk = g_ext4.gdt_block + ((uint64_t)g * g_ext4.desc_size) / g_ext4.block_size;
                if (gdt_blk != last_gdt_blk) {
                    bcache_flush_range(g_ext4.dev, gdt_blk, 1);
                    last_gdt_blk = gdt_blk;
                }
                uint64_t bmp_blk = gd_block_bitmap(&g_ext4.gds[g]);
                bcache_flush_range(g_ext4.dev, bmp_blk, 1);
            }
        }
    }
}

void ext4_sync(void) {
    if (g_ext4.gds && g_ext4.gd_dirty) {
        for (uint32_t g = 0; g < g_ext4.num_groups; g++) {
            if (g_ext4.gd_dirty[g]) {
                ext4_write_group_desc_disk(g, &g_ext4.gds[g]);
                g_ext4.gd_dirty[g] = false;
            }
        }
    }
    for (int i = 0; i < INODE_CACHE_BUCKETS; i++) {
        for (ino_cache_node_t *n = ino_cache[i]; n; n = n->next) {
            sync_vnode_to_disk(n->vn);
        }
    }
    bcache_sync_all();
}

int ext4_statfs(struct linux_statfs *st) {
    memset(st, 0, sizeof(*st));
    st->f_type    = 0xEF53;
    st->f_bsize   = g_ext4.block_size;
    st->f_frsize  = g_ext4.block_size;
    st->f_blocks  = g_ext4.total_blocks;
    st->f_bfree   = g_ext4.free_blocks;
    st->f_bavail  = g_ext4.free_blocks;
    st->f_files   = g_ext4.total_inodes;
    st->f_ffree   = g_ext4.free_inodes;
    st->f_namelen = 255;
    return 0;
}
