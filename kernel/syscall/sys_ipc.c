#include "syscall.h"
#include "mm.h"
#include "proc.h"
#include "arch.h"
#include "string.h"
#include "console.h"
#include "errno.h"

/*
 * Complete System V IPC Subsystem:
 *  - Shared Memory: shmget, shmat, shmdt, shmctl
 *  - Semaphores:    semget, semop, semtimedop, semctl (with SEM_UNDO)
 *  - Message Queues: msgget, msgsnd, msgrcv, msgctl
 *  - /proc/sysvipc/{shm,sem,msg} inspection helpers
 */

/* Common IPC constants */
#define IPC_PRIVATE   0
#define IPC_CREAT     01000
#define IPC_EXCL      02000
#define IPC_NOWAIT    04000

#define IPC_RMID      0
#define IPC_SET       1
#define IPC_STAT      2
#define IPC_INFO      3
#define IPC_64        0x0100

/* SHM constants */
#define SHM_RDONLY    010000
#define SHM_RND       020000
#define SHM_REMAP     040000
#define SHM_EXEC      0100000
#define SHM_DEST      01000
#define SHM_LOCKED    02000
#define SHM_LOCK      11
#define SHM_UNLOCK    12
#define SHM_STAT      13
#define SHM_INFO      14
#define SHM_STAT_ANY  15

#define SHMMIN        1UL
#define SHMMAX        33554432UL /* 32 MiB */
#define SHMALL        8192UL     /* pages */
#define SHMMNI        64
#define SHM_HUGETLB   04000

size_t g_shmmax = SHMMAX;
#define SHMSEG        64

/* SEM constants */
#define SEM_UNDO      010000
#define GETPID        11
#define GETVAL        12
#define GETALL        13
#define GETNCNT       14
#define GETZCNT       15
#define SETVAL        16
#define SETALL        17
#define SEM_STAT      18
#define SEM_INFO      19
#define SEM_STAT_ANY  20

#define SEMMSL        250
#define SEMMNI        64
#define SEMMNS        16000
#define SEMOPM        32
#define SEMVMX        32767
#define SEMAEM        32767

/* MSG constants */
#define MSG_NOERROR   010000
#define MSG_EXCEPT    020000
#define MSG_STAT      11
#define MSG_INFO      12
#define MSG_STAT_ANY  13

#define MSGMNI        64
#define MSGMAX        8192
#define MSGMNB        16384

/* Linux asm-generic 64-bit ABI structs (RV64 & LA64) */
struct linux_ipc64_perm {
    int32_t  key;
    uint32_t uid;
    uint32_t gid;
    uint32_t cuid;
    uint32_t cgid;
    uint32_t mode;
    uint16_t seq;
    uint16_t __pad2;
    uint64_t __unused1;
    uint64_t __unused2;
};

struct linux_shmid64_ds {
    struct linux_ipc64_perm shm_perm;
    size_t   shm_segsz;
    int64_t  shm_atime;
    int64_t  shm_dtime;
    int64_t  shm_ctime;
    int32_t  shm_cpid;
    int32_t  shm_lpid;
    uint64_t shm_nattch;
    uint64_t __unused4;
    uint64_t __unused5;
};

struct linux_shminfo64 {
    uint64_t shmmax;
    uint64_t shmmin;
    uint64_t shmmni;
    uint64_t shmseg;
    uint64_t shmall;
    uint64_t __unused1;
    uint64_t __unused2;
    uint64_t __unused3;
    uint64_t __unused4;
};

struct linux_shm_info {
    int32_t  used_ids;
    int32_t  __pad;
    uint64_t shm_tot;
    uint64_t shm_rss;
    uint64_t shm_swp;
    uint64_t swap_attempts;
    uint64_t swap_successes;
};

struct linux_semid64_ds {
    struct linux_ipc64_perm sem_perm;
    int64_t  sem_otime;
    int64_t  sem_ctime;
    uint64_t sem_nsems;
    uint64_t __unused3;
    uint64_t __unused4;
};

struct linux_seminfo {
    int32_t semmap;
    int32_t semmni;
    int32_t semmns;
    int32_t semmnu;
    int32_t semmsl;
    int32_t semopm;
    int32_t semume;
    int32_t semusz;
    int32_t semvmx;
    int32_t semaem;
};

struct linux_sembuf {
    uint16_t sem_num;
    int16_t  sem_op;
    int16_t  sem_flg;
};

struct linux_msqid64_ds {
    struct linux_ipc64_perm msg_perm;
    int64_t  msg_stime;
    int64_t  msg_rtime;
    int64_t  msg_ctime;
    uint64_t msg_cbytes;
    uint64_t msg_qnum;
    uint64_t msg_qbytes;
    int32_t  msg_lspid;
    int32_t  msg_lrpid;
    uint64_t __unused4;
    uint64_t __unused5;
};

struct linux_msginfo {
    int32_t  msgpool;
    int32_t  msgmap;
    int32_t  msgmax;
    int32_t  msgmnb;
    int32_t  msgmni;
    int32_t  msgssz;
    int32_t  msgtql;
    uint16_t msgseg;
};

static int64_t ipc_now_sec(void) {
    return (int64_t)(clock_realtime_ns() / 1000000000ULL);
}

static bool ipc_check_perm(const struct linux_ipc64_perm *perm, uint32_t want_bits) {
    proc_t *p = proc_current();
    if (!p || p->euid == 0) return true;
    uint32_t granted = perm->mode & 0777U;
    uint32_t req = want_bits & 0777U;
    if (p->euid == perm->uid || p->euid == perm->cuid) {
        req &= 0700U;
        return (granted & req) == req;
    }
    if (p->egid == perm->gid || p->egid == perm->cgid) {
        req = (req & 0700U) >> 3;
        return (granted & req) == req;
    }
    req = (req & 0700U) >> 6;
    return (granted & req) == req;
}

static bool ipc_is_owner_or_root(const struct linux_ipc64_perm *perm) {
    proc_t *p = proc_current();
    if (!p || p->euid == 0) return true;
    return (p->euid == perm->uid || p->euid == perm->cuid);
}

/* ============================================================================
 * System V Shared Memory (SHM)
 * ============================================================================ */

typedef struct shm_seg {
    bool                    used;
    bool                    marked_rmid;
    int32_t                 id;
    struct linux_ipc64_perm perm;
    size_t                  size;
    size_t                  num_pages;
    paddr_t                *pages;
    int64_t                 atime;
    int64_t                 dtime;
    int64_t                 ctime;
    pid_t                   cpid;
    pid_t                   lpid;
    uint64_t                nattch;
} shm_seg_t;

#define MAX_SHM_ATTACHES 512

typedef struct shm_attach {
    bool         used;
    mm_struct_t *mm;
    vaddr_t      addr;
    size_t       len;
    int          seg_idx;
} shm_attach_t;

static shm_seg_t    g_shm[SHMMNI];
static shm_attach_t g_shm_attaches[MAX_SHM_ATTACHES];
static uint16_t     g_shm_seq = 1;

static void shm_free_seg(shm_seg_t *seg) {
    if (seg->pages) {
        for (size_t k = 0; k < seg->num_pages; k++) {
            if (seg->pages[k]) pmm_ref_dec(seg->pages[k]);
        }
        kfree(seg->pages);
        seg->pages = NULL;
    }
    memset(seg, 0, sizeof(*seg));
}

static int shm_find_by_id(int32_t shmid) {
    if (shmid < 0) return -1;
    for (int i = 0; i < SHMMNI; i++) {
        if (g_shm[i].used && g_shm[i].id == shmid) return i;
    }
    return -1;
}

static size_t shm_total_pages(void) {
    size_t tot = 0;
    for (int i = 0; i < SHMMNI; i++) {
        if (g_shm[i].used) tot += g_shm[i].num_pages;
    }
    return tot;
}

static void shm_fill_ds(const shm_seg_t *seg, struct linux_shmid64_ds *ds) {
    memset(ds, 0, sizeof(*ds));
    ds->shm_perm   = seg->perm;
    if (seg->marked_rmid) ds->shm_perm.mode |= SHM_DEST;
    ds->shm_segsz  = seg->size;
    ds->shm_atime  = seg->atime;
    ds->shm_dtime  = seg->dtime;
    ds->shm_ctime  = seg->ctime;
    ds->shm_cpid   = seg->cpid;
    ds->shm_lpid   = seg->lpid;
    ds->shm_nattch = seg->nattch;
}

static int64_t do_shmget(int32_t key, size_t size, int flags) {
    proc_t *p = proc_current();
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < SHMMNI; i++) {
            if (g_shm[i].used && !g_shm[i].marked_rmid && g_shm[i].perm.key == key) {
                if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) {
                    return -EEXIST;
                }
                if (size > g_shm[i].size) return -EINVAL;
                if (!ipc_check_perm(&g_shm[i].perm, (uint32_t)(flags & 0777))) {
                    return -EACCES;
                }
                return g_shm[i].id;
            }
        }
        if (!(flags & IPC_CREAT)) return -ENOENT;
    }

    if (size < SHMMIN || size > g_shmmax) return -EINVAL;
    if (flags & SHM_HUGETLB) {
        return -EINVAL;
    }
    size_t npages = PAGE_ALIGN_UP(size) >> PAGE_SHIFT;
    if (npages == 0 || shm_total_pages() + npages > SHMALL) return -ENOSPC;

    int slot = -1;
    for (int i = 0; i < SHMMNI; i++) {
        if (!g_shm[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    paddr_t *arr = (paddr_t *)kzalloc(npages * sizeof(paddr_t));
    if (!arr) return -ENOMEM;
    for (size_t k = 0; k < npages; k++) {
        arr[k] = pmm_alloc_page();
        if (!arr[k]) {
            for (size_t j = 0; j < k; j++) pmm_ref_dec(arr[j]);
            kfree(arr);
            return -ENOMEM;
        }
        memset(pa_to_va(arr[k]), 0, PAGE_SIZE);
    }

    shm_seg_t *seg = &g_shm[slot];
    memset(seg, 0, sizeof(*seg));
    seg->used = true;
    uint16_t seq = g_shm_seq++;
    if (g_shm_seq == 0) g_shm_seq = 1;
    seg->id = ((int32_t)seq << 15) | slot;
    seg->perm.key  = key;
    seg->perm.uid  = p ? p->euid : 0;
    seg->perm.gid  = p ? p->egid : 0;
    seg->perm.cuid = p ? p->euid : 0;
    seg->perm.cgid = p ? p->egid : 0;
    seg->perm.mode = (uint32_t)(flags & 0777);
    seg->perm.seq  = seq;
    seg->size      = size;
    seg->num_pages = npages;
    seg->pages     = arr;
    seg->ctime     = ipc_now_sec();
    seg->cpid      = p ? p->tgid : 1;
    return seg->id;
}

static bool mm_range_overlaps(mm_struct_t *mm, vaddr_t start, vaddr_t end) {
    for (vma_t *v = mm->vmas; v; v = v->next) {
        if (v->end > start && v->start < end) return true;
    }
    return false;
}

static int64_t do_shmat(mm_struct_t *mm, int32_t shmid, vaddr_t shmaddr, int shmflg) {
    if (!mm) return -ENOMEM;
    proc_t *p = proc_current();
    int idx = shm_find_by_id(shmid);
    if (idx < 0) return -EINVAL;
    shm_seg_t *seg = &g_shm[idx];

    uint32_t want_perm = (shmflg & SHM_RDONLY) ? 0400U : 0600U;
    if (!ipc_check_perm(&seg->perm, want_perm)) return -EACCES;

    if ((shmflg & SHM_REMAP) && shmaddr == 0) return -EINVAL;

    size_t len = seg->num_pages * PAGE_SIZE;
    vaddr_t start = 0;
    if (shmaddr != 0) {
        if (shmflg & SHM_RND) {
            start = PAGE_ALIGN_DOWN(shmaddr);
        } else {
            if ((shmaddr & (PAGE_SIZE - 1)) != 0) return -EINVAL;
            start = shmaddr;
        }
        if (start < PAGE_SIZE || start + len <= start || start + len > USER_VA_MAX) {
            return -EINVAL;
        }
        if (!(shmflg & SHM_REMAP) && mm_range_overlaps(mm, start, start + len)) {
            return -EINVAL;
        }
    } else {
        start = mm_find_free_area(mm, len, 0);
        if (!start) return -ENOMEM;
    }

    int aslot = -1;
    for (int i = 0; i < MAX_SHM_ATTACHES; i++) {
        if (!g_shm_attaches[i].used) { aslot = i; break; }
    }
    if (aslot < 0) return -ENOMEM;

    uint32_t prot = VMA_PROT_READ;
    uint32_t pte_f = PTE_FLAG_U | PTE_FLAG_R | PTE_FLAG_SHARED;
    if (!(shmflg & SHM_RDONLY)) {
        prot |= VMA_PROT_WRITE;
        pte_f |= PTE_FLAG_W;
    }
    if (shmflg & SHM_EXEC) {
        prot |= VMA_PROT_EXEC;
        pte_f |= PTE_FLAG_X;
    }

    int rc = mm_add_vma(mm, start, start + len, prot,
                        VMA_MAP_SHARED | VMA_MAP_ANONYMOUS, NULL, 0, 0);
    if (rc < 0) return rc;

    for (size_t k = 0; k < seg->num_pages; k++) {
        pmm_ref_inc(seg->pages[k]);
        if (arch_mmu_map(mm->pgtbl_pa, start + k * PAGE_SIZE, seg->pages[k], pte_f) < 0) {
            pmm_ref_dec(seg->pages[k]);
            mm_remove_range(mm, start, start + len);
            return -ENOMEM;
        }
    }

    g_shm_attaches[aslot].used = true;
    g_shm_attaches[aslot].mm = mm;
    g_shm_attaches[aslot].addr = start;
    g_shm_attaches[aslot].len = len;
    g_shm_attaches[aslot].seg_idx = idx;

    seg->nattch++;
    seg->atime = ipc_now_sec();
    seg->lpid  = p ? p->tgid : 1;
    return (int64_t)start;
}

static int64_t do_shmdt(mm_struct_t *mm, vaddr_t shmaddr) {
    if (!mm) return -EINVAL;
    proc_t *p = proc_current();
    for (int i = 0; i < MAX_SHM_ATTACHES; i++) {
        if (g_shm_attaches[i].used && g_shm_attaches[i].mm == mm && g_shm_attaches[i].addr == shmaddr) {
            int idx = g_shm_attaches[i].seg_idx;
            size_t len = g_shm_attaches[i].len;
            g_shm_attaches[i].used = false;
            mm_remove_range(mm, shmaddr, shmaddr + len);
            if (idx >= 0 && idx < SHMMNI && g_shm[idx].used) {
                shm_seg_t *seg = &g_shm[idx];
                if (seg->nattch > 0) seg->nattch--;
                seg->dtime = ipc_now_sec();
                seg->lpid  = p ? p->tgid : 1;
                if (seg->marked_rmid && seg->nattch == 0) {
                    shm_free_seg(seg);
                }
            }
            return 0;
        }
    }
    return -EINVAL;
}

void shm_on_mm_clone(mm_struct_t *src, mm_struct_t *dst) {
    if (!src || !dst) return;
    for (int i = 0; i < MAX_SHM_ATTACHES; i++) {
        if (g_shm_attaches[i].used && g_shm_attaches[i].mm == src) {
            int idx = g_shm_attaches[i].seg_idx;
            for (int j = 0; j < MAX_SHM_ATTACHES; j++) {
                if (!g_shm_attaches[j].used) {
                    g_shm_attaches[j] = g_shm_attaches[i];
                    g_shm_attaches[j].mm = dst;
                    if (idx >= 0 && idx < SHMMNI && g_shm[idx].used) {
                        g_shm[idx].nattch++;
                    }
                    break;
                }
            }
        }
    }
}

void shm_on_mm_destroy(mm_struct_t *mm) {
    if (!mm) return;
    for (int i = 0; i < MAX_SHM_ATTACHES; i++) {
        if (g_shm_attaches[i].used && g_shm_attaches[i].mm == mm) {
            int idx = g_shm_attaches[i].seg_idx;
            g_shm_attaches[i].used = false;
            if (idx >= 0 && idx < SHMMNI && g_shm[idx].used) {
                shm_seg_t *seg = &g_shm[idx];
                if (seg->nattch > 0) seg->nattch--;
                seg->dtime = ipc_now_sec();
                if (seg->marked_rmid && seg->nattch == 0) {
                    shm_free_seg(seg);
                }
            }
        }
    }
}

static int64_t do_shmctl(int32_t shmid, int cmd, vaddr_t buf) {
    proc_t *p = proc_current();
    cmd &= ~IPC_64;

    if (cmd == IPC_INFO) {
        struct linux_shminfo64 info;
        memset(&info, 0, sizeof(info));
        info.shmmax = g_shmmax;
        info.shmmin = SHMMIN;
        info.shmmni = SHMMNI;
        info.shmseg = SHMSEG;
        info.shmall = SHMALL;
        if (copy_to_user(buf, &info, sizeof(info)) < 0) return -EFAULT;
        int max_idx = 0;
        for (int i = 0; i < SHMMNI; i++) if (g_shm[i].used) max_idx = i;
        return max_idx;
    }
    if (cmd == SHM_INFO) {
        struct linux_shm_info info;
        memset(&info, 0, sizeof(info));
        int max_idx = 0;
        for (int i = 0; i < SHMMNI; i++) {
            if (g_shm[i].used) {
                info.used_ids++;
                info.shm_tot += g_shm[i].num_pages;
                info.shm_rss += g_shm[i].num_pages;
                max_idx = i;
            }
        }
        if (copy_to_user(buf, &info, sizeof(info)) < 0) return -EFAULT;
        return max_idx;
    }
    if (cmd == SHM_STAT || cmd == SHM_STAT_ANY) {
        if (shmid < 0 || shmid >= SHMMNI || !g_shm[shmid].used) return -EINVAL;
        shm_seg_t *seg = &g_shm[shmid];
        if (cmd == SHM_STAT && !ipc_check_perm(&seg->perm, 0400U)) return -EACCES;
        struct linux_shmid64_ds ds;
        shm_fill_ds(seg, &ds);
        if (copy_to_user(buf, &ds, sizeof(ds)) < 0) return -EFAULT;
        return seg->id;
    }

    int idx = shm_find_by_id(shmid);
    if (idx < 0) return -EINVAL;
    shm_seg_t *seg = &g_shm[idx];

    switch (cmd) {
    case IPC_STAT: {
        if (!ipc_check_perm(&seg->perm, 0400U)) return -EACCES;
        struct linux_shmid64_ds ds;
        shm_fill_ds(seg, &ds);
        if (copy_to_user(buf, &ds, sizeof(ds)) < 0) return -EFAULT;
        return 0;
    }
    case IPC_SET: {
        if (!ipc_is_owner_or_root(&seg->perm)) return -EPERM;
        struct linux_shmid64_ds ds;
        if (copy_from_user(&ds, buf, sizeof(ds)) < 0) return -EFAULT;
        seg->perm.uid  = ds.shm_perm.uid;
        seg->perm.gid  = ds.shm_perm.gid;
        seg->perm.mode = (seg->perm.mode & ~0777U) | (ds.shm_perm.mode & 0777U);
        seg->ctime     = ipc_now_sec();
        return 0;
    }
    case IPC_RMID: {
        if (!ipc_is_owner_or_root(&seg->perm)) return -EPERM;
        seg->marked_rmid = true;
        seg->perm.key = IPC_PRIVATE;
        if (seg->nattch == 0) {
            shm_free_seg(seg);
        }
        return 0;
    }
    case SHM_LOCK:
    case SHM_UNLOCK:
        if (!p || p->euid != 0) return -EPERM;
        if (cmd == SHM_LOCK) seg->perm.mode |= SHM_LOCKED;
        else seg->perm.mode &= ~SHM_LOCKED;
        return 0;
    default:
        return -EINVAL;
    }
}

void shm_cleanup_all(void) {
    for (int i = 0; i < MAX_SHM_ATTACHES; i++) g_shm_attaches[i].used = false;
    for (int i = 0; i < SHMMNI; i++) {
        if (g_shm[i].used) shm_free_seg(&g_shm[i]);
    }
}

/* ============================================================================
 * System V Semaphores (SEM)
 * ============================================================================ */

typedef struct sem_entry {
    int16_t val;
    pid_t   pid;
    int32_t ncnt;
    int32_t zcnt;
} sem_entry_t;

typedef struct sem_set {
    bool                    used;
    int32_t                 id;
    struct linux_ipc64_perm perm;
    uint16_t                nsems;
    sem_entry_t            *sems;
    int64_t                 otime;
    int64_t                 ctime;
} sem_set_t;

#define MAX_SEM_UNDOS 512

typedef struct sem_undo {
    bool    used;
    pid_t   tgid;
    int32_t semid;
    uint16_t semnum;
    int16_t adj;
} sem_undo_t;

static sem_set_t  g_sem[SEMMNI];
static sem_undo_t g_sem_undos[MAX_SEM_UNDOS];
static uint16_t   g_sem_seq = 1;

static int sem_find_by_id(int32_t semid) {
    if (semid < 0) return -1;
    for (int i = 0; i < SEMMNI; i++) {
        if (g_sem[i].used && g_sem[i].id == semid) return i;
    }
    return -1;
}

static size_t sem_total_count(void) {
    size_t tot = 0;
    for (int i = 0; i < SEMMNI; i++) {
        if (g_sem[i].used) tot += g_sem[i].nsems;
    }
    return tot;
}

static void sem_clear_undos(int32_t semid, int semnum) {
    for (int i = 0; i < MAX_SEM_UNDOS; i++) {
        if (g_sem_undos[i].used && g_sem_undos[i].semid == semid &&
            (semnum < 0 || g_sem_undos[i].semnum == (uint16_t)semnum)) {
            g_sem_undos[i].used = false;
        }
    }
}

static int sem_add_undo(pid_t tgid, int32_t semid, uint16_t semnum, int32_t delta) {
    int free_slot = -1;
    for (int i = 0; i < MAX_SEM_UNDOS; i++) {
        if (g_sem_undos[i].used && g_sem_undos[i].tgid == tgid &&
            g_sem_undos[i].semid == semid && g_sem_undos[i].semnum == semnum) {
            int32_t nv = (int32_t)g_sem_undos[i].adj + delta;
            if (nv > SEMAEM || nv < -SEMAEM) return -ERANGE;
            g_sem_undos[i].adj = (int16_t)nv;
            if (g_sem_undos[i].adj == 0) g_sem_undos[i].used = false;
            return 0;
        }
        if (!g_sem_undos[i].used && free_slot < 0) free_slot = i;
    }
    if (delta == 0) return 0;
    if (delta > SEMAEM || delta < -SEMAEM) return -ERANGE;
    if (free_slot < 0) return -ENOSPC;
    g_sem_undos[free_slot].used = true;
    g_sem_undos[free_slot].tgid = tgid;
    g_sem_undos[free_slot].semid = semid;
    g_sem_undos[free_slot].semnum = semnum;
    g_sem_undos[free_slot].adj = (int16_t)delta;
    return 0;
}

static void sem_fill_ds(const sem_set_t *set, struct linux_semid64_ds *ds) {
    memset(ds, 0, sizeof(*ds));
    ds->sem_perm  = set->perm;
    ds->sem_otime = set->otime;
    ds->sem_ctime = set->ctime;
    ds->sem_nsems = set->nsems;
}

static int64_t do_semget(int32_t key, int nsems, int flags) {
    proc_t *p = proc_current();
    if (nsems < 0 || nsems > SEMMSL) return -EINVAL;

    if (key != IPC_PRIVATE) {
        for (int i = 0; i < SEMMNI; i++) {
            if (g_sem[i].used && g_sem[i].perm.key == key) {
                if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) {
                    return -EEXIST;
                }
                if (nsems > (int)g_sem[i].nsems) return -EINVAL;
                if (!ipc_check_perm(&g_sem[i].perm, (uint32_t)(flags & 0777))) {
                    return -EACCES;
                }
                return g_sem[i].id;
            }
        }
        if (!(flags & IPC_CREAT)) return -ENOENT;
    }

    if (nsems <= 0) return -EINVAL;
    if (sem_total_count() + (size_t)nsems > SEMMNS) return -ENOSPC;

    int slot = -1;
    for (int i = 0; i < SEMMNI; i++) {
        if (!g_sem[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    sem_entry_t *arr = (sem_entry_t *)kzalloc((size_t)nsems * sizeof(sem_entry_t));
    if (!arr) return -ENOMEM;

    sem_set_t *set = &g_sem[slot];
    memset(set, 0, sizeof(*set));
    set->used = true;
    uint16_t seq = g_sem_seq++;
    if (g_sem_seq == 0) g_sem_seq = 1;
    set->id = ((int32_t)seq << 15) | slot;
    set->perm.key  = key;
    set->perm.uid  = p ? p->euid : 0;
    set->perm.gid  = p ? p->egid : 0;
    set->perm.cuid = p ? p->euid : 0;
    set->perm.cgid = p ? p->egid : 0;
    set->perm.mode = (uint32_t)(flags & 0777);
    set->perm.seq  = seq;
    set->nsems     = (uint16_t)nsems;
    set->sems      = arr;
    set->ctime     = ipc_now_sec();
    return set->id;
}

static int64_t do_semtimedop(int32_t semid, vaddr_t sops_uptr, size_t nsops, vaddr_t timeout_uptr) {
    proc_t *p = proc_current();
    if (semid < 0 || nsops == 0) return -EINVAL;
    if (nsops > SEMOPM) return -E2BIG;

    struct linux_sembuf ops[SEMOPM];
    if (copy_from_user(ops, sops_uptr, nsops * sizeof(struct linux_sembuf)) < 0) return -EFAULT;

    bool has_timeout = false;
    uint64_t deadline = 0;
    if (timeout_uptr != 0) {
        struct timespec ts;
        if (copy_from_user(&ts, timeout_uptr, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -EINVAL;
        has_timeout = true;
        uint64_t dur = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        deadline = arch_time_ns() + dur;
    }

    int idx = sem_find_by_id(semid);
    if (idx < 0) return -EINVAL;
    sem_set_t *set = &g_sem[idx];

    uint32_t need_perm = 0;
    for (size_t i = 0; i < nsops; i++) {
        if (ops[i].sem_num >= set->nsems) return -EFBIG;
        need_perm |= (ops[i].sem_op != 0) ? 0200U : 0400U;
    }
    if (!ipc_check_perm(&set->perm, need_perm)) return -EACCES;

    for (;;) {
        if (!set->used || set->id != semid) return -EIDRM;

        /* Dry-run atomic check */
        int32_t tmp_vals[SEMMSL];
        for (uint16_t k = 0; k < set->nsems; k++) tmp_vals[k] = set->sems[k].val;

        bool can_proceed = true;
        bool nowait_fail = false;
        int  block_idx   = -1;
        bool block_zero  = false;

        for (size_t i = 0; i < nsops; i++) {
            uint16_t sn = ops[i].sem_num;
            int32_t op = ops[i].sem_op;
            if (op == 0) {
                if (tmp_vals[sn] != 0) {
                    can_proceed = false;
                    if (ops[i].sem_flg & IPC_NOWAIT) nowait_fail = true;
                    block_idx = (int)sn;
                    block_zero = true;
                    break;
                }
            } else if (op < 0) {
                if (tmp_vals[sn] + op < 0) {
                    can_proceed = false;
                    if (ops[i].sem_flg & IPC_NOWAIT) nowait_fail = true;
                    block_idx = (int)sn;
                    block_zero = false;
                    break;
                }
                tmp_vals[sn] += op;
            } else {
                if (tmp_vals[sn] + op > SEMVMX) return -ERANGE;
                tmp_vals[sn] += op;
            }
        }

        if (can_proceed) {
            /* Validate undo limits first */
            for (size_t i = 0; i < nsops; i++) {
                if ((ops[i].sem_flg & SEM_UNDO) && ops[i].sem_op != 0) {
                    int rc = sem_add_undo(p ? p->tgid : 1, semid, ops[i].sem_num, -ops[i].sem_op);
                    if (rc < 0) {
                        /* Rollback previous undo adjustments */
                        for (size_t j = 0; j < i; j++) {
                            if ((ops[j].sem_flg & SEM_UNDO) && ops[j].sem_op != 0) {
                                sem_add_undo(p ? p->tgid : 1, semid, ops[j].sem_num, ops[j].sem_op);
                            }
                        }
                        return rc;
                    }
                }
            }
            for (uint16_t k = 0; k < set->nsems; k++) {
                if (set->sems[k].val != (int16_t)tmp_vals[k]) {
                    set->sems[k].val = (int16_t)tmp_vals[k];
                    set->sems[k].pid = p ? p->tgid : 1;
                }
            }
            for (size_t i = 0; i < nsops; i++) {
                set->sems[ops[i].sem_num].pid = p ? p->tgid : 1;
            }
            set->otime = ipc_now_sec();
            sched_wake(set);
            return 0;
        }

        if (nowait_fail) return -EAGAIN;

        uint64_t sleep_ns = 0;
        if (has_timeout) {
            uint64_t now = arch_time_ns();
            if (now >= deadline) return -EAGAIN;
            sleep_ns = deadline - now;
        }

        if (block_idx >= 0 && block_idx < (int)set->nsems) {
            if (block_zero) set->sems[block_idx].zcnt++;
            else set->sems[block_idx].ncnt++;
        }
        sched_sleep(set, sleep_ns);
        if (set->used && set->id == semid && block_idx >= 0 && block_idx < (int)set->nsems) {
            if (block_zero) set->sems[block_idx].zcnt--;
            else set->sems[block_idx].ncnt--;
        }

        if (!set->used || set->id != semid) return -EIDRM;
        if (proc_has_deliverable_signal(p)) return -EINTR;
    }
}

static int64_t do_semctl(int32_t semid, int semnum, int cmd, uint64_t arg) {
    cmd &= ~IPC_64;

    if (cmd == IPC_INFO || cmd == SEM_INFO) {
        struct linux_seminfo info;
        info.semmap = SEMMNS;
        info.semmni = SEMMNI;
        info.semmns = SEMMNS;
        info.semmnu = MAX_SEM_UNDOS;
        info.semmsl = SEMMSL;
        info.semopm = SEMOPM;
        info.semume = SEMOPM;
        info.semusz = sizeof(sem_undo_t);
        info.semvmx = SEMVMX;
        info.semaem = SEMAEM;
        if (cmd == SEM_INFO) {
            int used_sets = 0;
            int tot_sems = 0;
            for (int i = 0; i < SEMMNI; i++) {
                if (g_sem[i].used) { used_sets++; tot_sems += g_sem[i].nsems; }
            }
            info.semusz = used_sets;
            info.semaem = tot_sems;
        }
        if (copy_to_user((vaddr_t)arg, &info, sizeof(info)) < 0) return -EFAULT;
        int max_idx = 0;
        for (int i = 0; i < SEMMNI; i++) if (g_sem[i].used) max_idx = i;
        return max_idx;
    }

    if (cmd == SEM_STAT || cmd == SEM_STAT_ANY) {
        if (semid < 0 || semid >= SEMMNI || !g_sem[semid].used) return -EINVAL;
        sem_set_t *set = &g_sem[semid];
        if (cmd == SEM_STAT && !ipc_check_perm(&set->perm, 0400U)) return -EACCES;
        struct linux_semid64_ds ds;
        sem_fill_ds(set, &ds);
        if (copy_to_user((vaddr_t)arg, &ds, sizeof(ds)) < 0) return -EFAULT;
        return set->id;
    }

    int idx = sem_find_by_id(semid);
    if (idx < 0) return -EINVAL;
    sem_set_t *set = &g_sem[idx];

    switch (cmd) {
    case IPC_STAT: {
        if (!ipc_check_perm(&set->perm, 0400U)) return -EACCES;
        struct linux_semid64_ds ds;
        sem_fill_ds(set, &ds);
        if (copy_to_user((vaddr_t)arg, &ds, sizeof(ds)) < 0) return -EFAULT;
        return 0;
    }
    case IPC_SET: {
        if (!ipc_is_owner_or_root(&set->perm)) return -EPERM;
        struct linux_semid64_ds ds;
        if (copy_from_user(&ds, (vaddr_t)arg, sizeof(ds)) < 0) return -EFAULT;
        set->perm.uid  = ds.sem_perm.uid;
        set->perm.gid  = ds.sem_perm.gid;
        set->perm.mode = (set->perm.mode & ~0777U) | (ds.sem_perm.mode & 0777U);
        set->ctime     = ipc_now_sec();
        return 0;
    }
    case IPC_RMID: {
        if (!ipc_is_owner_or_root(&set->perm)) return -EPERM;
        sem_clear_undos(set->id, -1);
        set->used = false;
        set->id = -1;
        if (set->sems) { kfree(set->sems); set->sems = NULL; }
        sched_wake(set);
        return 0;
    }
    case GETVAL:
    case GETPID:
    case GETNCNT:
    case GETZCNT:
        if (semnum < 0 || semnum >= (int)set->nsems) return -EINVAL;
        if (!ipc_check_perm(&set->perm, 0400U)) return -EACCES;
        if (cmd == GETVAL)  return set->sems[semnum].val;
        if (cmd == GETPID)  return set->sems[semnum].pid;
        if (cmd == GETNCNT) return set->sems[semnum].ncnt;
        return set->sems[semnum].zcnt;
    case SETVAL: {
        if (semnum < 0 || semnum >= (int)set->nsems) return -EINVAL;
        if (!ipc_check_perm(&set->perm, 0200U)) return -EACCES;
        int32_t val = (int32_t)arg;
        if (val < 0 || val > SEMVMX) return -ERANGE;
        set->sems[semnum].val = (int16_t)val;
        set->sems[semnum].pid = proc_current() ? proc_current()->tgid : 1;
        set->ctime = ipc_now_sec();
        sem_clear_undos(set->id, semnum);
        sched_wake(set);
        return 0;
    }
    case GETALL: {
        if (!ipc_check_perm(&set->perm, 0400U)) return -EACCES;
        uint16_t vals[SEMMSL];
        for (uint16_t k = 0; k < set->nsems; k++) vals[k] = (uint16_t)set->sems[k].val;
        if (copy_to_user((vaddr_t)arg, vals, set->nsems * sizeof(uint16_t)) < 0) return -EFAULT;
        return 0;
    }
    case SETALL: {
        if (!ipc_check_perm(&set->perm, 0200U)) return -EACCES;
        uint16_t vals[SEMMSL];
        if (copy_from_user(vals, (vaddr_t)arg, set->nsems * sizeof(uint16_t)) < 0) return -EFAULT;
        for (uint16_t k = 0; k < set->nsems; k++) {
            if (vals[k] > SEMVMX) return -ERANGE;
        }
        pid_t tgid = proc_current() ? proc_current()->tgid : 1;
        for (uint16_t k = 0; k < set->nsems; k++) {
            set->sems[k].val = (int16_t)vals[k];
            set->sems[k].pid = tgid;
        }
        set->ctime = ipc_now_sec();
        sem_clear_undos(set->id, -1);
        sched_wake(set);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

/* ============================================================================
 * System V Message Queues (MSG)
 * ============================================================================ */

typedef struct msg_node {
    int64_t          mtype;
    size_t           size;
    uint8_t         *data;
    struct msg_node *next;
} msg_node_t;

typedef struct msg_queue {
    bool                    used;
    int32_t                 id;
    struct linux_ipc64_perm perm;
    msg_node_t             *head;
    msg_node_t             *tail;
    uint64_t                cbytes;
    uint64_t                qnum;
    uint64_t                qbytes;
    pid_t                   lspid;
    pid_t                   lrpid;
    int64_t                 stime;
    int64_t                 rtime;
    int64_t                 ctime;
} msg_queue_t;

static msg_queue_t g_msg[MSGMNI];
static uint16_t    g_msg_seq = 1;

static int msg_find_by_id(int32_t msqid) {
    if (msqid < 0) return -1;
    for (int i = 0; i < MSGMNI; i++) {
        if (g_msg[i].used && g_msg[i].id == msqid) return i;
    }
    return -1;
}

static void msg_free_queue(msg_queue_t *q) {
    msg_node_t *n = q->head;
    while (n) {
        msg_node_t *nx = n->next;
        if (n->data) kfree(n->data);
        kfree(n);
        n = nx;
    }
    q->head = q->tail = NULL;
    q->cbytes = 0;
    q->qnum = 0;
    q->used = false;
    q->id = -1;
}

static void msg_fill_ds(const msg_queue_t *q, struct linux_msqid64_ds *ds) {
    memset(ds, 0, sizeof(*ds));
    ds->msg_perm   = q->perm;
    ds->msg_stime  = q->stime;
    ds->msg_rtime  = q->rtime;
    ds->msg_ctime  = q->ctime;
    ds->msg_cbytes = q->cbytes;
    ds->msg_qnum   = q->qnum;
    ds->msg_qbytes = q->qbytes;
    ds->msg_lspid  = q->lspid;
    ds->msg_lrpid  = q->lrpid;
}

static int64_t do_msgget(int32_t key, int flags) {
    proc_t *p = proc_current();
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < MSGMNI; i++) {
            if (g_msg[i].used && g_msg[i].perm.key == key) {
                if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) {
                    return -EEXIST;
                }
                if (!ipc_check_perm(&g_msg[i].perm, (uint32_t)(flags & 0777))) {
                    return -EACCES;
                }
                return g_msg[i].id;
            }
        }
        if (!(flags & IPC_CREAT)) return -ENOENT;
    }

    int slot = -1;
    for (int i = 0; i < MSGMNI; i++) {
        if (!g_msg[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    msg_queue_t *q = &g_msg[slot];
    memset(q, 0, sizeof(*q));
    q->used = true;
    uint16_t seq = g_msg_seq++;
    if (g_msg_seq == 0) g_msg_seq = 1;
    q->id = ((int32_t)seq << 15) | slot;
    q->perm.key  = key;
    q->perm.uid  = p ? p->euid : 0;
    q->perm.gid  = p ? p->egid : 0;
    q->perm.cuid = p ? p->euid : 0;
    q->perm.cgid = p ? p->egid : 0;
    q->perm.mode = (uint32_t)(flags & 0777);
    q->perm.seq  = seq;
    q->qbytes    = MSGMNB;
    q->ctime     = ipc_now_sec();
    return q->id;
}

static int64_t do_msgsnd(int32_t msqid, vaddr_t msgp, size_t msgsz, int msgflg) {
    proc_t *p = proc_current();
    if (msqid < 0 || (int64_t)msgsz < 0 || msgsz > MSGMAX) return -EINVAL;

    int64_t mtype = 0;
    if (copy_from_user(&mtype, msgp, sizeof(mtype)) < 0) return -EFAULT;
    if (mtype <= 0) return -EINVAL;

    uint8_t *payload = NULL;
    if (msgsz > 0) {
        payload = (uint8_t *)kmalloc(msgsz);
        if (!payload) return -ENOMEM;
        if (copy_from_user(payload, msgp + sizeof(int64_t), msgsz) < 0) {
            kfree(payload);
            return -EFAULT;
        }
    }

    int idx = msg_find_by_id(msqid);
    if (idx < 0) {
        if (payload) kfree(payload);
        return -EINVAL;
    }
    msg_queue_t *q = &g_msg[idx];
    if (!ipc_check_perm(&q->perm, 0200U)) {
        if (payload) kfree(payload);
        return -EACCES;
    }

    for (;;) {
        if (!q->used || q->id != msqid) {
            if (payload) kfree(payload);
            return -EIDRM;
        }
        if (q->cbytes + msgsz <= q->qbytes && q->qnum + 1 <= q->qbytes) {
            break;
        }
        if (msgflg & IPC_NOWAIT) {
            if (payload) kfree(payload);
            return -EAGAIN;
        }
        sched_sleep(q, 0);
        if (!q->used || q->id != msqid) {
            if (payload) kfree(payload);
            return -EIDRM;
        }
        if (proc_has_deliverable_signal(p)) {
            if (payload) kfree(payload);
            return -EINTR;
        }
    }

    msg_node_t *node = (msg_node_t *)kzalloc(sizeof(msg_node_t));
    if (!node) {
        if (payload) kfree(payload);
        return -ENOMEM;
    }
    node->mtype = mtype;
    node->size  = msgsz;
    node->data  = payload;

    if (q->tail) q->tail->next = node;
    else q->head = node;
    q->tail = node;
    q->cbytes += msgsz;
    q->qnum++;
    q->lspid = p ? p->tgid : 1;
    q->stime = ipc_now_sec();
    sched_wake(q);
    return 0;
}

static int64_t do_msgrcv(int32_t msqid, vaddr_t msgp, size_t msgsz, int64_t msgtyp, int msgflg) {
    proc_t *p = proc_current();
    if (msqid < 0 || (int64_t)msgsz < 0) return -EINVAL;

    int idx = msg_find_by_id(msqid);
    if (idx < 0) return -EINVAL;
    msg_queue_t *q = &g_msg[idx];
    if (!ipc_check_perm(&q->perm, 0400U)) return -EACCES;

    for (;;) {
        if (!q->used || q->id != msqid) return -EIDRM;

        msg_node_t *best = NULL, *best_prev = NULL;
        msg_node_t *prev = NULL;
        for (msg_node_t *cur = q->head; cur; prev = cur, cur = cur->next) {
            if (msgtyp == 0) {
                best = cur; best_prev = prev; break;
            } else if (msgtyp > 0) {
                bool match = (msgflg & MSG_EXCEPT) ? (cur->mtype != msgtyp) : (cur->mtype == msgtyp);
                if (match) { best = cur; best_prev = prev; break; }
            } else {
                int64_t lim = -msgtyp;
                if (cur->mtype <= lim) {
                    if (!best || cur->mtype < best->mtype) {
                        best = cur; best_prev = prev;
                    }
                }
            }
        }

        if (best) {
            if (best->size > msgsz && !(msgflg & MSG_NOERROR)) return -E2BIG;
            size_t copysz = MIN(best->size, msgsz);
            if (copy_to_user(msgp, &best->mtype, sizeof(best->mtype)) < 0) return -EFAULT;
            if (copysz > 0 && copy_to_user(msgp + sizeof(int64_t), best->data, copysz) < 0) {
                return -EFAULT;
            }

            /* Unlink node */
            if (best_prev) best_prev->next = best->next;
            else q->head = best->next;
            if (q->tail == best) q->tail = best_prev;
            q->cbytes -= best->size;
            q->qnum--;
            q->lrpid = p ? p->tgid : 1;
            q->rtime = ipc_now_sec();

            if (best->data) kfree(best->data);
            kfree(best);
            sched_wake(q);
            return (int64_t)copysz;
        }

        if (msgflg & IPC_NOWAIT) return -ENOMSG;
        sched_sleep(q, 0);
        if (!q->used || q->id != msqid) return -EIDRM;
        if (proc_has_deliverable_signal(p)) return -EINTR;
    }
}

static int64_t do_msgctl(int32_t msqid, int cmd, vaddr_t buf) {
    proc_t *p = proc_current();
    cmd &= ~IPC_64;

    if (cmd == IPC_INFO || cmd == MSG_INFO) {
        struct linux_msginfo info;
        memset(&info, 0, sizeof(info));
        info.msgpool = MSGMNI * MSGMNB / 1024;
        info.msgmap  = MSGMNB;
        info.msgmax  = MSGMAX;
        info.msgmnb  = MSGMNB;
        info.msgmni  = MSGMNI;
        info.msgssz  = 16;
        info.msgtql  = 1024;
        info.msgseg  = 0xFFFF;
        if (cmd == MSG_INFO) {
            int used_q = 0;
            uint64_t tot_msgs = 0, tot_bytes = 0;
            for (int i = 0; i < MSGMNI; i++) {
                if (g_msg[i].used) {
                    used_q++;
                    tot_msgs += g_msg[i].qnum;
                    tot_bytes += g_msg[i].cbytes;
                }
            }
            info.msgpool = used_q;
            info.msgmap  = (int32_t)tot_msgs;
            info.msgtql  = (int32_t)tot_bytes;
        }
        if (copy_to_user(buf, &info, sizeof(info)) < 0) return -EFAULT;
        int max_idx = 0;
        for (int i = 0; i < MSGMNI; i++) if (g_msg[i].used) max_idx = i;
        return max_idx;
    }

    if (cmd == MSG_STAT || cmd == MSG_STAT_ANY) {
        if (msqid < 0 || msqid >= MSGMNI || !g_msg[msqid].used) return -EINVAL;
        msg_queue_t *q = &g_msg[msqid];
        if (cmd == MSG_STAT && !ipc_check_perm(&q->perm, 0400U)) return -EACCES;
        struct linux_msqid64_ds ds;
        msg_fill_ds(q, &ds);
        if (copy_to_user(buf, &ds, sizeof(ds)) < 0) return -EFAULT;
        return q->id;
    }

    int idx = msg_find_by_id(msqid);
    if (idx < 0) return -EINVAL;
    msg_queue_t *q = &g_msg[idx];

    switch (cmd) {
    case IPC_STAT: {
        if (!ipc_check_perm(&q->perm, 0400U)) return -EACCES;
        struct linux_msqid64_ds ds;
        msg_fill_ds(q, &ds);
        if (copy_to_user(buf, &ds, sizeof(ds)) < 0) return -EFAULT;
        return 0;
    }
    case IPC_SET: {
        if (!ipc_is_owner_or_root(&q->perm)) return -EPERM;
        struct linux_msqid64_ds ds;
        if (copy_from_user(&ds, buf, sizeof(ds)) < 0) return -EFAULT;
        if (ds.msg_qbytes > MSGMNB && (!p || p->euid != 0)) return -EPERM;
        q->perm.uid  = ds.msg_perm.uid;
        q->perm.gid  = ds.msg_perm.gid;
        q->perm.mode = (q->perm.mode & ~0777U) | (ds.msg_perm.mode & 0777U);
        q->qbytes    = ds.msg_qbytes;
        q->ctime     = ipc_now_sec();
        sched_wake(q);
        return 0;
    }
    case IPC_RMID: {
        if (!ipc_is_owner_or_root(&q->perm)) return -EPERM;
        msg_free_queue(q);
        sched_wake(q);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

/* ============================================================================
 * Lifecycle, /proc/sysvipc entries & Dispatch
 * ============================================================================ */

void ipc_proc_exit(pid_t tgid) {
    for (int i = 0; i < MAX_SEM_UNDOS; i++) {
        if (g_sem_undos[i].used && g_sem_undos[i].tgid == tgid) {
            int idx = sem_find_by_id(g_sem_undos[i].semid);
            if (idx >= 0) {
                sem_set_t *set = &g_sem[idx];
                uint16_t sn = g_sem_undos[i].semnum;
                if (sn < set->nsems) {
                    int32_t nv = (int32_t)set->sems[sn].val + (int32_t)g_sem_undos[i].adj;
                    if (nv < 0) nv = 0;
                    if (nv > SEMVMX) nv = SEMVMX;
                    set->sems[sn].val = (int16_t)nv;
                    sched_wake(set);
                }
            }
            g_sem_undos[i].used = false;
        }
    }
}

void ipc_cleanup_all(void) {
    shm_cleanup_all();
    for (int i = 0; i < MAX_SEM_UNDOS; i++) g_sem_undos[i].used = false;
    for (int i = 0; i < SEMMNI; i++) {
        if (g_sem[i].used) {
            if (g_sem[i].sems) { kfree(g_sem[i].sems); g_sem[i].sems = NULL; }
            g_sem[i].used = false;
        }
    }
    for (int i = 0; i < MSGMNI; i++) {
        if (g_msg[i].used) msg_free_queue(&g_msg[i]);
    }
}

size_t procfs_dump_sysvipc_shm(char *buf, size_t cap) {
    size_t pos = (size_t)ksnprintf(buf, cap,
        "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime                   rss                  swap\n");
    for (int i = 0; i < SHMMNI && pos + 160 < cap; i++) {
        if (!g_shm[i].used) continue;
        shm_seg_t *s = &g_shm[i];
        pos += (size_t)ksnprintf(buf + pos, cap - pos,
            "%10d %10d  %4o %21lu %5d %5d %6lu %5u %5u %5u %5u %10ld %10ld %10ld %21lu %21lu\n",
            s->perm.key, s->id, s->perm.mode & 07777U, (unsigned long)s->size,
            s->cpid, s->lpid, (unsigned long)s->nattch,
            s->perm.uid, s->perm.gid, s->perm.cuid, s->perm.cgid,
            (long)s->atime, (long)s->dtime, (long)s->ctime,
            (unsigned long)(s->num_pages * PAGE_SIZE), 0UL);
    }
    return pos;
}

size_t procfs_dump_sysvipc_sem(char *buf, size_t cap) {
    size_t pos = (size_t)ksnprintf(buf, cap,
        "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
    for (int i = 0; i < SEMMNI && pos + 120 < cap; i++) {
        if (!g_sem[i].used) continue;
        sem_set_t *s = &g_sem[i];
        pos += (size_t)ksnprintf(buf + pos, cap - pos,
            "%10d %10d  %4o %10u %5u %5u %5u %5u %10ld %10ld\n",
            s->perm.key, s->id, s->perm.mode & 0777U, (unsigned)s->nsems,
            s->perm.uid, s->perm.gid, s->perm.cuid, s->perm.cgid,
            (long)s->otime, (long)s->ctime);
    }
    return pos;
}

size_t procfs_dump_sysvipc_msg(char *buf, size_t cap) {
    size_t pos = (size_t)ksnprintf(buf, cap,
        "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n");
    for (int i = 0; i < MSGMNI && pos + 140 < cap; i++) {
        if (!g_msg[i].used) continue;
        msg_queue_t *q = &g_msg[i];
        pos += (size_t)ksnprintf(buf + pos, cap - pos,
            "%10d %10d  %4o %11lu %10lu %5d %5d %5u %5u %5u %5u %10ld %10ld %10ld\n",
            q->perm.key, q->id, q->perm.mode & 0777U,
            (unsigned long)q->cbytes, (unsigned long)q->qnum,
            q->lspid, q->lrpid,
            q->perm.uid, q->perm.gid, q->perm.cuid, q->perm.cgid,
            (long)q->stime, (long)q->rtime, (long)q->ctime);
    }
    return pos;
}

int64_t sys_ipc_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5, bool *handled) {
    (void)a4; (void)a5;
    proc_t *p = proc_current();
    mm_struct_t *mm = p ? p->mm : NULL;
    *handled = true;

    switch (nr) {
    case SYS_shmget:
        return do_shmget((int32_t)a0, (size_t)a1, (int)(int32_t)a2);
    case SYS_shmat:
        return do_shmat(mm, (int32_t)a0, (vaddr_t)a1, (int)(int32_t)a2);
    case SYS_shmdt:
        return do_shmdt(mm, (vaddr_t)a0);
    case SYS_shmctl:
        return do_shmctl((int32_t)a0, (int)(int32_t)a1, (vaddr_t)a2);

    case SYS_semget:
        return do_semget((int32_t)a0, (int)(int32_t)a1, (int)(int32_t)a2);
    case SYS_semop:
        return do_semtimedop((int32_t)a0, (vaddr_t)a1, (size_t)a2, 0);
    case SYS_semtimedop:
        return do_semtimedop((int32_t)a0, (vaddr_t)a1, (size_t)a2, (vaddr_t)a3);
    case SYS_semctl:
        return do_semctl((int32_t)a0, (int)(int32_t)a1, (int)(int32_t)a2, a3);

    case SYS_msgget:
        return do_msgget((int32_t)a0, (int)(int32_t)a1);
    case SYS_msgsnd:
        return do_msgsnd((int32_t)a0, (vaddr_t)a1, (size_t)a2, (int)(int32_t)a3);
    case SYS_msgrcv:
        return do_msgrcv((int32_t)a0, (vaddr_t)a1, (size_t)a2, (int64_t)a3, (int)(int32_t)a4);
    case SYS_msgctl:
        return do_msgctl((int32_t)a0, (int)(int32_t)a1, (vaddr_t)a2);

    default:
        *handled = false;
        return -ENOSYS;
    }
}
