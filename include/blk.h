#ifndef ASTRA_BLK_H
#define ASTRA_BLK_H

#include "types.h"

#define BLK_SECTOR_SIZE 512

typedef struct blk_dev {
    const char *name;
    uint64_t    capacity_sectors;
    int (*read_sectors)(struct blk_dev *dev, uint64_t lba, uint32_t count, void *buf);
    int (*write_sectors)(struct blk_dev *dev, uint64_t lba, uint32_t count, const void *buf);
    void *priv;
} blk_dev_t;

void       blk_register(blk_dev_t *dev);
blk_dev_t *blk_get_primary(void);
int        blk_read(blk_dev_t *dev, uint64_t lba, uint32_t count, void *buf);
int        blk_write(blk_dev_t *dev, uint64_t lba, uint32_t count, const void *buf);

extern uint64_t g_blk_iowait_ns;
extern uint64_t g_blk_iowait_start_ns;
uint64_t        blk_iowait_ns(void);

#endif /* ASTRA_BLK_H */
