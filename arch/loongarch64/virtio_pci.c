#include "arch.h"
#include "blk.h"
#include "mm.h"
#include "console.h"
#include "string.h"

/*
 * PCIe ECAM + Modern VirtIO-PCI Block Driver for QEMU LoongArch64 virt
 * ECAM base: 0x20000000, PCI MMIO32 window: 0x40000000..0x7FFFFFFF
 */

#define PCIE_ECAM_BASE    0x20000000ULL
#define PCIE_MMIO_ALLOC   0x40000000ULL

#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4

#define VIRTIO_STATUS_ACK         1
#define VIRTIO_STATUS_DRIVER      2
#define VIRTIO_STATUS_DRIVER_OK   4
#define VIRTIO_STATUS_FEATURES_OK 8

#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2

#define VIRTIO_BLK_T_IN  0
#define VIRTIO_BLK_T_OUT 1
#define QSIZE 16

struct virtio_pci_common_cfg {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t  device_status;
    uint8_t  config_generation;
    uint16_t queue_select;
    uint16_t queue_size;
    uint16_t queue_msix_vector;
    uint16_t queue_enable;
    uint16_t queue_notify_off;
    uint64_t queue_desc;
    uint64_t queue_driver;
    uint64_t queue_device;
} __attribute__((packed));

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

typedef struct virtio_pci_blk {
    volatile struct virtio_pci_common_cfg *common;
    volatile uint8_t  *notify_base;
    uint32_t           notify_off_mul;
    volatile uint8_t  *isr_cfg;
    volatile uint32_t *dev_cfg;
    uint16_t           q_notify_off;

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
} virtio_pci_blk_t;

static virtio_pci_blk_t g_vpblk;
static uint64_t g_mmio_cursor = PCIE_MMIO_ALLOC;

static inline void mb(void) {
    asm volatile("dbar 0" ::: "memory");
}

static inline volatile uint8_t *ecam_ptr(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off) {
    paddr_t pa = PCIE_ECAM_BASE | ((uint64_t)bus << 20) | ((uint64_t)dev << 15) | ((uint64_t)fn << 12) | off;
    return (volatile uint8_t *)mmio_va(pa);
}

static inline uint8_t pci_r8(uint8_t b, uint8_t d, uint8_t f, uint16_t off) {
    return *ecam_ptr(b, d, f, off);
}
static inline uint16_t pci_r16(uint8_t b, uint8_t d, uint8_t f, uint16_t off) {
    return *(volatile uint16_t *)ecam_ptr(b, d, f, off);
}
static inline uint32_t pci_r32(uint8_t b, uint8_t d, uint8_t f, uint16_t off) {
    return *(volatile uint32_t *)ecam_ptr(b, d, f, off);
}
static inline void pci_w16(uint8_t b, uint8_t d, uint8_t f, uint16_t off, uint16_t v) {
    *(volatile uint16_t *)ecam_ptr(b, d, f, off) = v;
}
static inline void pci_w32(uint8_t b, uint8_t d, uint8_t f, uint16_t off, uint32_t v) {
    *(volatile uint32_t *)ecam_ptr(b, d, f, off) = v;
}

static uint64_t pci_assign_bar(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t bar_idx, uint64_t bars[6]) {
    if (bar_idx >= 6) return 0;
    if (bars[bar_idx]) return bars[bar_idx];

    uint16_t off = (uint16_t)(0x10 + bar_idx * 4);
    uint32_t orig = pci_r32(bus, dev, fn, off);
    if (orig & 1U) {
        /* I/O BAR - skip */
        return 0;
    }
    bool is64 = ((orig >> 1) & 3U) == 2U;

    pci_w32(bus, dev, fn, off, 0xFFFFFFFFU);
    mb();
    uint32_t mask = pci_r32(bus, dev, fn, off) & ~0xFU;
    if (mask == 0) {
        pci_w32(bus, dev, fn, off, orig);
        return 0;
    }
    uint64_t size = (uint64_t)(~mask) + 1ULL;
    if (size < 0x1000) size = 0x1000;

    uint64_t addr = ALIGN_UP(g_mmio_cursor, size);
    g_mmio_cursor = addr + size;

    pci_w32(bus, dev, fn, off, (uint32_t)addr);
    if (is64 && bar_idx + 1 < 6) {
        pci_w32(bus, dev, fn, (uint16_t)(off + 4), (uint32_t)(addr >> 32));
    }
    mb();
    bars[bar_idx] = addr;
    return addr;
}

static int virtio_pci_rw(blk_dev_t *dev, uint64_t lba, uint32_t count, void *buf, bool write) {
    virtio_pci_blk_t *vb = (virtio_pci_blk_t *)dev->priv;
    uint8_t *ptr = (uint8_t *)buf;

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

        volatile uint16_t *notify = (volatile uint16_t *)(vb->notify_base + (uint64_t)vb->q_notify_off * vb->notify_off_mul);
        *notify = 0;
        mb();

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
        if (vb->isr_cfg) (void)*vb->isr_cfg;

        if (*vb->status_byte != 0) {
            kprintf("[virtio-pci] I/O error status=%u lba=%lu\n", *vb->status_byte, lba);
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

static int virtio_pci_read(blk_dev_t *dev, uint64_t lba, uint32_t count, void *buf) {
    return virtio_pci_rw(dev, lba, count, buf, false);
}

static int virtio_pci_write(blk_dev_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    return virtio_pci_rw(dev, lba, count, (void *)buf, true);
}

int arch_blk_init(void) {
    for (uint8_t dev = 0; dev < 32; dev++) {
        uint16_t vendor = pci_r16(0, dev, 0, 0x00);
        if (vendor == 0xFFFF) continue;
        uint16_t device = pci_r16(0, dev, 0, 0x02);
        if (vendor != 0x1AF4 || (device != 0x1001 && device != 0x1042)) continue;

        uint64_t bars[6] = {0};
        memset(&g_vpblk, 0, sizeof(g_vpblk));

        /* Walk PCI capabilities list */
        uint8_t cap = pci_r8(0, dev, 0, 0x34);
        while (cap) {
            uint8_t cap_id = pci_r8(0, dev, 0, cap);
            uint8_t next   = pci_r8(0, dev, 0, (uint16_t)(cap + 1));
            if (cap_id == 0x09) { /* Vendor-specific VirtIO cap */
                uint8_t cfg_type = pci_r8(0, dev, 0, (uint16_t)(cap + 3));
                uint8_t bar_idx  = pci_r8(0, dev, 0, (uint16_t)(cap + 4));
                uint32_t offset  = pci_r32(0, dev, 0, (uint16_t)(cap + 8));
                uint64_t bar_pa  = pci_assign_bar(0, dev, 0, bar_idx, bars);
                if (bar_pa) {
                    volatile void *va = mmio_va(bar_pa + offset);
                    if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG) {
                        g_vpblk.common = (volatile struct virtio_pci_common_cfg *)va;
                    } else if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
                        g_vpblk.notify_base = (volatile uint8_t *)va;
                        g_vpblk.notify_off_mul = pci_r32(0, dev, 0, (uint16_t)(cap + 16));
                    } else if (cfg_type == VIRTIO_PCI_CAP_ISR_CFG) {
                        g_vpblk.isr_cfg = (volatile uint8_t *)va;
                    } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG) {
                        g_vpblk.dev_cfg = (volatile uint32_t *)va;
                    }
                }
            }
            cap = next;
        }

        if (!g_vpblk.common || !g_vpblk.notify_base || !g_vpblk.dev_cfg) {
            continue;
        }

        /* Enable PCI Memory Space + Bus Master */
        uint16_t cmd = pci_r16(0, dev, 0, 0x04);
        pci_w16(0, dev, 0, 0x04, (uint16_t)(cmd | 0x06));
        mb();

        /* Reset and initialize modern VirtIO device */
        g_vpblk.common->device_status = 0;
        mb();
        uint8_t status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER;
        g_vpblk.common->device_status = status;
        mb();

        /* Negotiate VIRTIO_F_VERSION_1 (bit 32 = word 1 bit 0) */
        g_vpblk.common->driver_feature_select = 0;
        g_vpblk.common->driver_feature = 0;
        g_vpblk.common->driver_feature_select = 1;
        g_vpblk.common->driver_feature = 1; /* VIRTIO_F_VERSION_1 */
        mb();

        status |= VIRTIO_STATUS_FEATURES_OK;
        g_vpblk.common->device_status = status;
        mb();
        if (!(g_vpblk.common->device_status & VIRTIO_STATUS_FEATURES_OK)) {
            kprintf("[virtio-pci] FEATURES_OK rejected on dev %u\n", dev);
            continue;
        }

        /* Allocate virtqueue & DMA buffers */
        paddr_t qpa = pmm_alloc_pages(2);
        paddr_t aux_pa = pmm_alloc_page();
        paddr_t dma_pa = pmm_alloc_pages(16);
        if (!qpa || !aux_pa || !dma_pa) return -1;
        memset(pa_to_va(qpa), 0, 2 * PAGE_SIZE);
        memset(pa_to_va(aux_pa), 0, PAGE_SIZE);

        g_vpblk.desc  = (struct virtq_desc *)pa_to_va(qpa);
        g_vpblk.avail = (struct virtq_avail *)((uint8_t *)pa_to_va(qpa) + QSIZE * sizeof(struct virtq_desc));
        g_vpblk.used  = (struct virtq_used *)((uint8_t *)pa_to_va(qpa) + PAGE_SIZE);
        g_vpblk.last_used_idx = 0;

        g_vpblk.req_hdr     = (struct virtio_blk_req *)pa_to_va(aux_pa);
        g_vpblk.req_hdr_pa  = aux_pa;
        g_vpblk.status_byte = (uint8_t *)pa_to_va(aux_pa) + 64;
        g_vpblk.status_pa   = aux_pa + 64;
        g_vpblk.dma_buf     = (uint8_t *)pa_to_va(dma_pa);
        g_vpblk.dma_buf_pa  = dma_pa;

        paddr_t avail_pa = qpa + QSIZE * sizeof(struct virtq_desc);
        paddr_t used_pa  = qpa + PAGE_SIZE;

        g_vpblk.common->queue_select = 0;
        g_vpblk.common->queue_size   = QSIZE;
        g_vpblk.common->queue_desc   = qpa;
        g_vpblk.common->queue_driver = avail_pa;
        g_vpblk.common->queue_device = used_pa;
        g_vpblk.q_notify_off         = g_vpblk.common->queue_notify_off;
        g_vpblk.common->queue_enable = 1;
        mb();

        status |= VIRTIO_STATUS_DRIVER_OK;
        g_vpblk.common->device_status = status;
        mb();

        uint64_t cap_lo = g_vpblk.dev_cfg[0];
        uint64_t cap_hi = g_vpblk.dev_cfg[1];
        uint64_t sectors = cap_lo | (cap_hi << 32);

        g_vpblk.blk.name = "vda";
        g_vpblk.blk.capacity_sectors = sectors;
        g_vpblk.blk.read_sectors = virtio_pci_read;
        g_vpblk.blk.write_sectors = virtio_pci_write;
        g_vpblk.blk.priv = &g_vpblk;
        blk_register(&g_vpblk.blk);

        kprintf("[virtio-pci] Found virtio-blk PCI 00:%02x.0 (%lu MiB)\n",
                dev, (sectors * 512ULL) / (1024ULL * 1024ULL));
        return 0;
    }
    kprintf("[virtio-pci] No virtio-blk PCI device found!\n");
    return -1;
}
