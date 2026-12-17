#ifndef ASTRA_EXT4_H
#define ASTRA_EXT4_H

#include "types.h"
#include "blk.h"
#include "fs.h"

/* Native Read/Write EXT4 Filesystem Driver */
vnode_t *ext4_mount(blk_dev_t *dev);
void     ext4_sync(void);
int      ext4_statfs(struct linux_statfs *st);

#endif /* ASTRA_EXT4_H */
