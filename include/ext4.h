#ifndef ASTRA_EXT4_H
#define ASTRA_EXT4_H

#include "types.h"
#include "blk.h"
#include "fs.h"

/* Native Read/Write EXT4 Filesystem Driver */
vnode_t *ext4_mount(blk_dev_t *dev);
void     ext4_sync(void);
void     ext4_sync_vnode(vnode_t *vn, bool data_only);
int      ext4_statfs(struct linux_statfs *st);
bool     vnode_is_ext4(const vnode_t *vn);
extern const vnode_ops_t g_ext4_vnode_ops;
ssize_t  ext4_read_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off);
ssize_t  ext4_write_user(vnode_t *vn, vaddr_t ubuf, size_t len, off_t off);
ssize_t  ext4_readv2_user(vnode_t *vn, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1, off_t off);
ssize_t  ext4_writev2_user(vnode_t *vn, vaddr_t u0, size_t l0, vaddr_t u1, size_t l1, off_t off);

#endif /* ASTRA_EXT4_H */
