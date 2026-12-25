#include "arch.h"
#include "blk.h"
#include "mm.h"
#include "console.h"
#include "string.h"

/*
 * VirtIO-blk MMIO Driver (supports both Legacy v1 and Modern v2)
 * Scans QEMU virt slots 0x10001000 .. 0x10008000 for DeviceID == 2 (block).
 */

#define VIRTIO_MMIO_MAGIC         0x000
#define VIRTIO_MMIO_VERSION       0x004
#define VIRTIO_MMIO_DEVICE_ID     0x008
#define VIRTIO_MMIO_VENDOR_ID     0x00c
#define VIRTIO_MMIO_DEV_FEATURES  0x010
#define VIRTIO_MMIO_DRV_FEATURES  0x020
#define VIRTIO_MMIO_GUEST_PGSZ    0x028 /* Legacy v1 */
#define VIRTIO_MMIO_QUEUE_SEL     0x030
#define VIRTIO_MMIO_QUEUE_NUM_MAX 0x034
#define VIRTIO_MMIO_QUEUE_NUM     0x038
#define VIRTIO_MMIO_QUEUE_ALIGN   0x03c /* Legacy v1 */
#define VIRTIO_MMIO_QUEUE_PFN     0x040 /* Legacy v1 */
#define VIRTIO_MMIO_QUEUE_READY   0x044 /* Modern v2 */
#define VIRTIO_MMIO_QUEUE_NOTIFY  0x050
#define VIRTIO_MMIO_INT_STATUS    0x060
#define VIRTIO_MMIO_INT_ACK       0x064
#define VIRTIO_MMIO_STATUS        0x070
#define VIRTIO_MMIO_QUEUE_DESC_LO 0x080 /* Modern v2 */
#define VIRTIO_MMIO_QUEUE_DESC_HI 0x084
#define VIRTIO_MMIO_QUEUE_DRV_LO  0x090
#define VIRTIO_MMIO_QUEUE_DRV_HI  0x094
#define VIRTIO_MMIO_QUEUE_DEV_LO  0x0a0
#define VIRTIO_MMIO_QUEUE_DEV_HI  0x0a4
#define VIRTIO_MMIO_CONFIG        0x100

#define VIRTIO_STATUS_ACK        1
#define VIRTIO_STATUS_DRIVER     2
#define VIRTIO_STATUS_DRIVER_OK  4
#define VIRTIO_STATUS_FEATURES_OK 8

#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2

#define VIRTIO_BLK_T_IN  0
#define VIRTIO_BLK_T_OUT 1

#define QSIZE 16

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[QSIZE];
    uint16_t used_event;
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[QSIZE];
    uint16_t avail_event;
} __attribute__((packed));

struct virtio_blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

typedef struct virtio_mmio_blk {
    volatile uint32_t *base;
    uint32_t           version;
    paddr_t            queue_pa;
    struct virtq_desc  *desc;
    struct virtq_avail *avail;
    struct virtq_used  *used;
    uint16_t           last_used_idx;
    struct virtio_blk_req *req_hdr;
    paddr_t            req_hdr_pa;
    uint8_t           *status_byte;
    paddr_t            status_pa;
    uint8_t           *dma_buf;
    paddr_t            dma_buf_pa;
    blk_dev_t          blk;
} virtio_mmio_blk_t;

static virtio_mmio_blk_t g_vblk;

static inline uint32_t vreg_r(volatile uint32_t *base, uint32_t off) {
    return base[off >> 2];
}

static inline void vreg_w(volatile uint32_t *base, uint32_t off, uint32_t val) {
    base[off >> 2] = val;
}

static inline void mb(void) {
    asm volatile("fence iorw, iorw" ::: "memory");
}

static int virtio_mmio_rw(blk_dev_t *dev, uint64_t lba, uint32_t count, void *buf, bool write) {
    virtio_mmio_blk_t *vb = (virtio_mmio_blk_t *)dev->priv;
    uint8_t *ptr = (uint8_t *)buf;

    /* Transfer up to 128 sectors (64 KiB) per DMA request using bounce buffer */
    while (count > 0) {
        uint32_t chunk = (count > 128) ? 128 : count;
        uint32_t bytes = chunk * BLK_SECTOR_SIZE;

        if (write) {
            memcpy(vb->dma_buf, ptr, bytes);
        }

        vb->req_hdr->type = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
        vb->req_hdr->reserved = 0;
        vb->req_hdr->sector = lba;
        *vb->status_byte = 0xFF;

        vb->desc[0].addr  = vb->req_hdr_pa;
        vb->desc[0].len   = sizeof(struct virtio_blk_req);
        vb->desc[0].flags = VRING_DESC_F_NEXT;
        vb->desc[0].next  = 1;

        vb->desc[1].addr  = vb->dma_buf_pa;
        vb->desc[1].len   = bytes;
        vb->desc[1].flags = VRING_DESC_F_NEXT | (write ? 0 : VRING_DESC_F_WRITE);
        vb->desc[1].next  = 2;

        vb->desc[2].addr  = vb->status_pa;
        vb->desc[2].len   = 1;
        vb->desc[2].flags = VRING_DESC_F_WRITE;
        vb->desc[2].next  = 0;

        mb();
        uint16_t aidx = vb->avail->idx;
        vb->avail->ring[aidx % QSIZE] = 0;
        mb();
        vb->avail->idx = aidx + 1;
        mb();
        vreg_w(vb->base, VIRTIO_MMIO_QUEUE_NOTIFY, 0);

        uint16_t target = vb->last_used_idx + 1;
        if (*(volatile uint16_t *)&vb->used->idx != target) {
            uint64_t t_io0 = arch_time_ns();
            g_blk_iowait_start_ns = t_io0 ? t_io0 : 1ULL;
            while (*(volatile uint16_t *)&vb->used->idx != target) {
                mb();
            }
            uint64_t t_io1 = arch_time_ns();
            g_blk_iowait_start_ns = 0;
            if (t_io1 > t_io0) g_blk_iowait_ns += (t_io1 - t_io0);
        }
        vb->last_used_idx = target;
        vreg_w(vb->base, VIRTIO_MMIO_INT_ACK, vreg_r(vb->base, VIRTIO_MMIO_INT_STATUS));

        if (*vb->status_byte != 0) {
            kprintf("[virtio-mmio] I/O error status=%u lba=%lu\n", *vb->status_byte, lba);
            return -1;
        }
        if (!write) {
            memcpy(ptr, vb->dma_buf, bytes);
        }
        ptr += bytes;
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

static int virtio_mmio_read(blk_dev_t *dev, uint64_t lba, uint32_t count, void *buf) {
    return virtio_mmio_rw(dev, lba, count, buf, false);
}

static int virtio_mmio_write(blk_dev_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    return virtio_mmio_rw(dev, lba, count, (void *)buf, true);
}

int arch_blk_init(void) {
    for (int slot = 0; slot < 8; slot++) {
        paddr_t pa = 0x10001000ULL + (uint64_t)slot * 0x1000ULL;
        volatile uint32_t *base = (volatile uint32_t *)mmio_va(pa);
        uint32_t magic = vreg_r(base, VIRTIO_MMIO_MAGIC);
        uint32_t version = vreg_r(base, VIRTIO_MMIO_VERSION);
        uint32_t devid = vreg_r(base, VIRTIO_MMIO_DEVICE_ID);
        if (magic != 0x74726976U || devid != 2) continue;

        /* Reset device */
        vreg_w(base, VIRTIO_MMIO_STATUS, 0);
        mb();
        uint32_t status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER;
        vreg_w(base, VIRTIO_MMIO_STATUS, status);

        if (version == 1) {
            vreg_w(base, VIRTIO_MMIO_DRV_FEATURES, 0);
            vreg_w(base, VIRTIO_MMIO_GUEST_PGSZ, PAGE_SIZE);
        } else {
            vreg_w(base, VIRTIO_MMIO_DRV_FEATURES, 0);
            status |= VIRTIO_STATUS_FEATURES_OK;
            vreg_w(base, VIRTIO_MMIO_STATUS, status);
            if (!(vreg_r(base, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
                continue;
            }
        }

        /* Allocate 2 contiguous pages for virtqueue (desc+avail in page 0, used in page 1) */
        paddr_t qpa = pmm_alloc_pages(2);
        if (!qpa) return -1;
        memset(pa_to_va(qpa), 0, 2 * PAGE_SIZE);

        paddr_t aux_pa = pmm_alloc_page();
        paddr_t dma_pa = pmm_alloc_pages(16);
        if (!aux_pa || !dma_pa) return -1;
        memset(pa_to_va(aux_pa), 0, PAGE_SIZE);

        g_vblk.base = base;
        g_vblk.version = version;
        g_vblk.queue_pa = qpa;
        g_vblk.desc  = (struct virtq_desc *)pa_to_va(qpa);
        g_vblk.avail = (struct virtq_avail *)((uint8_t *)pa_to_va(qpa) + QSIZE * sizeof(struct virtq_desc));
        g_vblk.used  = (struct virtq_used *)((uint8_t *)pa_to_va(qpa) + PAGE_SIZE);
        g_vblk.last_used_idx = 0;

        g_vblk.req_hdr    = (struct virtio_blk_req *)pa_to_va(aux_pa);
        g_vblk.req_hdr_pa = aux_pa;
        g_vblk.status_byte = (uint8_t *)pa_to_va(aux_pa) + 64;
        g_vblk.status_pa   = aux_pa + 64;
        g_vblk.dma_buf     = (uint8_t *)pa_to_va(dma_pa);
        g_vblk.dma_buf_pa  = dma_pa;

        vreg_w(base, VIRTIO_MMIO_QUEUE_SEL, 0);
        vreg_w(base, VIRTIO_MMIO_QUEUE_NUM, QSIZE);
        if (version == 1) {
            vreg_w(base, VIRTIO_MMIO_QUEUE_ALIGN, PAGE_SIZE);
            vreg_w(base, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(qpa >> 12));
        } else {
            paddr_t avail_pa = qpa + QSIZE * sizeof(struct virtq_desc);
            paddr_t used_pa  = qpa + PAGE_SIZE;
            vreg_w(base, VIRTIO_MMIO_QUEUE_DESC_LO, (uint32_t)qpa);
            vreg_w(base, VIRTIO_MMIO_QUEUE_DESC_HI, (uint32_t)(qpa >> 32));
            vreg_w(base, VIRTIO_MMIO_QUEUE_DRV_LO, (uint32_t)avail_pa);
            vreg_w(base, VIRTIO_MMIO_QUEUE_DRV_HI, (uint32_t)(avail_pa >> 32));
            vreg_w(base, VIRTIO_MMIO_QUEUE_DEV_LO, (uint32_t)used_pa);
            vreg_w(base, VIRTIO_MMIO_QUEUE_DEV_HI, (uint32_t)(used_pa >> 32));
            vreg_w(base, VIRTIO_MMIO_QUEUE_READY, 1);
        }

        status |= VIRTIO_STATUS_DRIVER_OK;
        vreg_w(base, VIRTIO_MMIO_STATUS, status);
        mb();

        uint64_t cap_lo = vreg_r(base, VIRTIO_MMIO_CONFIG);
        uint64_t cap_hi = vreg_r(base, VIRTIO_MMIO_CONFIG + 4);
        uint64_t cap = cap_lo | (cap_hi << 32);

        g_vblk.blk.name = "vda";
        g_vblk.blk.capacity_sectors = cap;
        g_vblk.blk.read_sectors = virtio_mmio_read;
        g_vblk.blk.write_sectors = virtio_mmio_write;
        g_vblk.blk.priv = &g_vblk;
        blk_register(&g_vblk.blk);

        kprintf("[virtio-mmio] Found virtio-blk v%u at 0x%lx (%lu MiB)\n",
                version, pa, (cap * 512ULL) / (1024ULL * 1024ULL));
        return 0;
    }
    kprintf("[virtio-mmio] No virtio-blk device found!\n");
    return -1;
}
