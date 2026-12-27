#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <android/log.h>

#define LOG_TAG "libion_shim"
#define LOGE(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) __android_log_print(ANDROID_LOG_WARN, "libion_mtk_shim", fmt, ##__VA_ARGS__)

#define MAX_HANDLES 4096 /* valid handles: 1..4095 */

struct dma_heap_allocation_data {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};

#define DMA_HEAP_IOC_MAGIC 'H'
#define DMA_HEAP_IOCTL_ALLOC _IOWR(DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_allocation_data)

struct dma_buf_sync {
    uint64_t flags;
};

#define DMA_BUF_BASE 'b'
#define DMA_BUF_IOCTL_SYNC _IOW(DMA_BUF_BASE, 0, struct dma_buf_sync)
#define DMA_BUF_SYNC_READ  (1 << 0)
#define DMA_BUF_SYNC_WRITE (2 << 0)
#define DMA_BUF_SYNC_RW    (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START (0 << 2)
#define DMA_BUF_SYNC_END   (1 << 2)

struct cam_mem_ion_node {
    int32_t mem_id;
    uint32_t pad;
    uint64_t dma_pa;
    char username[64];
    uint8_t need_sec_handle;
    uint8_t pad2[3];
    uint32_t sec_handle;
};

#define CAM_MEM_MAGIC 'I'
#define CAM_MEM_ION_MAP_PA   _IOWR(CAM_MEM_MAGIC, 0, struct cam_mem_ion_node)
#define CAM_MEM_ION_UNMAP_PA _IOW(CAM_MEM_MAGIC, 1, struct cam_mem_ion_node)

struct ion_heap_data {
    char name[32];
    uint32_t type;
    uint32_t heap_id;
    uint32_t reserved0;
    uint32_t reserved1;
    uint32_t reserved2;
};

#define ION_HEAP_MULTIMEDIA_SEC_MASK (1u << 13)

struct wv_fd_to_sec_handle_v1 {
    int32_t share_fd;
    uint32_t sec_handle;
};

#define WV_IOC_MAGIC 'W'
#define WV_IOC_GET_SEC_HANDLE_V1 _IOR(WV_IOC_MAGIC, 1, struct wv_fd_to_sec_handle_v1)

struct handle_entry {
    int refcnt;
    int fd;
    size_t size;
    int flags;
    int is_sec;
    int mapped;
    int has_stat;
    uint64_t iova;
    dev_t dev;
    ino_t ino;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct handle_entry g_handles[MAX_HANDLES];
static int g_high_water = 0;
static int g_cam_mem_fd = -1;
static int g_wv_fd = -1;
static int g_heap_fd_cached = -1;
static int g_heap_fd_uncached = -1;
static int g_heap_fd_svp = -1;

static int open_wv_locked(void) {
    if (g_wv_fd >= 0) return g_wv_fd;
    int fd = open("/dev/drm_wv", O_RDWR | O_CLOEXEC);
    if (fd < 0) fd = open("/dev/drm_wv", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        LOGE("failed to open /dev/drm_wv: errno=%d", errno);
        return -1;
    }
    g_wv_fd = fd;
    return fd;
}

static int open_cam_mem_locked(void) {
    if (g_cam_mem_fd >= 0) return g_cam_mem_fd;
    int fd = open("/dev/camera-mem", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOGE("failed to open /dev/camera-mem");
        return -1;
    }
    g_cam_mem_fd = fd;
    return fd;
}

static int alloc_dmabuf(size_t len, unsigned int heap_mask, unsigned int flags,
                        int *out_fd, size_t *out_len) {
    size_t aligned = (len + 0xfffu) & ~(size_t)0xfffu;
    if (aligned == 0) aligned = 4096;

    int is_sec = (heap_mask & ION_HEAP_MULTIMEDIA_SEC_MASK) != 0;
    int is_cached = (flags & 1u) != 0;
    pthread_mutex_lock(&g_lock);
    int *cache_slot = is_sec ? &g_heap_fd_svp
                             : (is_cached ? &g_heap_fd_cached : &g_heap_fd_uncached);
    int heap_fd = *cache_slot;
    if (heap_fd < 0) {
        if (is_sec) {
            heap_fd = open("/dev/dma_heap/mtk_svp_region-aligned", O_RDONLY | O_CLOEXEC);
            if (heap_fd < 0)
                heap_fd = open("/dev/dma_heap/mtk_svp_region", O_RDONLY | O_CLOEXEC);
        } else {
            const char *primary = is_cached ? "/dev/dma_heap/mtk_mm" : "/dev/dma_heap/mtk_mm-uncached";
            heap_fd = open(primary, O_RDONLY | O_CLOEXEC);
            if (heap_fd < 0) heap_fd = open("/dev/dma_heap/mtk_mm", O_RDONLY | O_CLOEXEC);
            if (heap_fd < 0) heap_fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
        }
        if (heap_fd < 0) {
            pthread_mutex_unlock(&g_lock);
            LOGE("failed to open dma_heap (heap_mask=0x%x flags=0x%x)", heap_mask, flags);
            return -ENODEV;
        }
        *cache_slot = heap_fd;
    }
    pthread_mutex_unlock(&g_lock);

    struct dma_heap_allocation_data data;
    memset(&data, 0, sizeof(data));
    data.len = aligned;
    data.fd_flags = O_RDWR | O_CLOEXEC;
    data.heap_flags = 0;

    if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
        LOGE("DMA_HEAP_IOCTL_ALLOC failed len=%zu heap_mask=0x%x flags=0x%x errno=%d",
             aligned, heap_mask, flags, errno);
        return -ENOMEM;
    }
    *out_fd = (int)data.fd;
    if (out_len) *out_len = aligned;
    return 0;
}

int ion_shim_get_info(int handle, int *out_fd, size_t *out_len) {
    if (handle < 1 || handle >= MAX_HANDLES) return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct handle_entry *e = &g_handles[handle];
    if (e->refcnt <= 0) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;
    }
    if (out_fd) *out_fd = e->fd;
    if (out_len) *out_len = e->size;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int ion_shim_map_iova(int handle, uint64_t *out_pa, size_t *out_len) {
    if (handle < 1 || handle >= MAX_HANDLES) return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct handle_entry *e = &g_handles[handle];
    if (e->refcnt <= 0) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;
    }
    if (e->mapped) {
        if (out_pa) *out_pa = e->iova;
        if (out_len) *out_len = e->size;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    int fd = e->fd;
    size_t sz = e->size;
    int is_sec = e->is_sec;
    int wv_fd = is_sec ? open_wv_locked() : -1;
    int cm_fd = is_sec ? -1 : open_cam_mem_locked();
    pthread_mutex_unlock(&g_lock);

    uint64_t resolved_pa = 0;
    if (is_sec) {
        if (wv_fd < 0) return -ENODEV;
        struct wv_fd_to_sec_handle_v1 req;
        memset(&req, 0, sizeof(req));
        req.share_fd = fd;
        if (ioctl(wv_fd, WV_IOC_GET_SEC_HANDLE_V1, &req) < 0 || req.sec_handle == 0) {
            LOGE("WV_IOC_GET_SEC_HANDLE_V1 failed handle=%d fd=%d errno=%d sec=0x%x",
                 handle, fd, errno, req.sec_handle);
            return -EINVAL;
        }
        resolved_pa = (uint64_t)req.sec_handle;
    } else {
        if (cm_fd < 0) return -ENODEV;

        struct cam_mem_ion_node node;
        memset(&node, 0, sizeof(node));
        node.mem_id = fd;
        memcpy(node.username, "ion_shim", 9);

        if (ioctl(cm_fd, CAM_MEM_ION_MAP_PA, &node) < 0) {
            LOGE("CAM_MEM_ION_MAP_PA failed handle=%d fd=%d", handle, fd);
            return -EINVAL;
        }
        resolved_pa = node.dma_pa;
    }

    pthread_mutex_lock(&g_lock);
    e = &g_handles[handle];
    if (e->refcnt > 0 && e->fd == fd) {
        e->mapped = 1;
        e->iova = resolved_pa;
    }
    pthread_mutex_unlock(&g_lock);

    if (out_pa) *out_pa = resolved_pa;
    if (out_len) *out_len = sz;
    return 0;
}

int ion_shim_sync_handle(int handle, uint64_t sync_flags) {
    if (handle < 1 || handle >= MAX_HANDLES) return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct handle_entry *e = &g_handles[handle];
    if (e->refcnt <= 0) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;
    }
    if (e->is_sec) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    int fd = e->fd;
    pthread_mutex_unlock(&g_lock);

    struct dma_buf_sync sync = { .flags = sync_flags };
    return ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0 ? -EINVAL : 0;
}

int ion_shim_open(void) {
    return open("/dev/null", O_RDONLY | O_CLOEXEC);
}

int ion_shim_close(int fd) {
    return fd < 0 ? -EBADF : close(fd);
}

int ion_shim_is_legacy(int fd) {
    (void)fd;
    return 1;
}

int ion_shim_is_using_modular_heaps(int fd) {
    (void)fd;
    return 0;
}

int ion_shim_alloc(int fd, size_t len, size_t align, unsigned int heap_mask,
                   unsigned int flags, int *handle) {
    (void)fd; (void)align;
    if (!handle) return -EINVAL;

    int is_sec = (heap_mask & ION_HEAP_MULTIMEDIA_SEC_MASK) != 0;
    int dmabuf_fd = -1;
    size_t aligned = 0;
    int ret = alloc_dmabuf(len, heap_mask, flags, &dmabuf_fd, &aligned);
    if (ret < 0) return ret;

    struct stat st;
    int has_stat = (fstat(dmabuf_fd, &st) == 0);

    pthread_mutex_lock(&g_lock);
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (g_handles[i].refcnt == 0) {
            g_handles[i].refcnt = 1;
            g_handles[i].fd = dmabuf_fd;
            g_handles[i].size = aligned;
            g_handles[i].flags = (int)flags;
            g_handles[i].is_sec = is_sec;
            g_handles[i].mapped = 0;
            g_handles[i].iova = 0;
            g_handles[i].has_stat = has_stat;
            g_handles[i].dev = has_stat ? st.st_dev : 0;
            g_handles[i].ino = has_stat ? st.st_ino : 0;
            if (i > g_high_water) g_high_water = i;
            *handle = i;
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    LOGE("handle table full!");
    close(dmabuf_fd);
    return -ENOMEM;
}

int ion_shim_alloc_fd(int fd, size_t len, size_t align, unsigned int heap_mask,
                      unsigned int flags, int *handle_fd) {
    (void)fd; (void)align;
    if (!handle_fd) return -EINVAL;
    return alloc_dmabuf(len, heap_mask, flags, handle_fd, NULL);
}

int ion_shim_free(int fd, int handle) {
    (void)fd;
    if (handle < 1 || handle >= MAX_HANDLES) return -EINVAL;

    int close_fd = -1;
    int was_mapped = 0;
    int was_sec = 0;
    int cm_fd = -1;

    pthread_mutex_lock(&g_lock);
    struct handle_entry *e = &g_handles[handle];
    if (e->refcnt <= 0) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;
    }
    if (e->refcnt > 1) {
        e->refcnt--;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    close_fd = e->fd;
    was_mapped = e->mapped;
    was_sec = e->is_sec;
    if (was_mapped && !was_sec) cm_fd = g_cam_mem_fd;
    memset(e, 0, sizeof(*e));
    if (handle == g_high_water) {
        while (g_high_water > 0 && g_handles[g_high_water].refcnt == 0) {
            g_high_water--;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (was_mapped && !was_sec && cm_fd >= 0 && close_fd >= 0) {
        struct cam_mem_ion_node node;
        memset(&node, 0, sizeof(node));
        node.mem_id = close_fd;
        ioctl(cm_fd, CAM_MEM_ION_UNMAP_PA, &node);
    }
    if (close_fd >= 0) close(close_fd);
    return 0;
}

int ion_shim_share(int fd, int handle, int *share_fd) {
    (void)fd;
    if (!share_fd || handle < 1 || handle >= MAX_HANDLES) return -EINVAL;

    pthread_mutex_lock(&g_lock);
    struct handle_entry *e = &g_handles[handle];
    if (e->refcnt <= 0) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;
    }
    int src_fd = e->fd;
    pthread_mutex_unlock(&g_lock);

    int new_fd = dup(src_fd);
    if (new_fd < 0) return -EBADF;
    *share_fd = new_fd;
    return 0;
}

int ion_shim_import(int fd, int share_fd, int *handle) {
    (void)fd;
    if (share_fd < 0 || !handle) return -EINVAL;

    struct stat st;
    int has_stat = (fstat(share_fd, &st) == 0);

    if (has_stat) {
        pthread_mutex_lock(&g_lock);
        for (int i = 1; i <= g_high_water; i++) {
            struct handle_entry *e = &g_handles[i];
            if (e->refcnt > 0 && e->has_stat &&
                e->dev == st.st_dev && e->ino == st.st_ino) {
                e->refcnt++;
                *handle = i;
                pthread_mutex_unlock(&g_lock);
                return 0;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }

    int dup_fd = dup(share_fd);
    if (dup_fd < 0) return -EBADF;

    off_t end = lseek(dup_fd, 0, SEEK_END);
    size_t sz = 0;
    if (end >= 0) {
        sz = (size_t)end;
        lseek(dup_fd, 0, SEEK_SET);
    }

    pthread_mutex_lock(&g_lock);
    if (has_stat) {
        /* Re-check after reacquiring lock to avoid duplicate slots under race. */
        for (int i = 1; i <= g_high_water; i++) {
            struct handle_entry *e = &g_handles[i];
            if (e->refcnt > 0 && e->has_stat &&
                e->dev == st.st_dev && e->ino == st.st_ino) {
                e->refcnt++;
                *handle = i;
                pthread_mutex_unlock(&g_lock);
                close(dup_fd);
                return 0;
            }
        }
    }
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (g_handles[i].refcnt == 0) {
            g_handles[i].refcnt = 1;
            g_handles[i].fd = dup_fd;
            g_handles[i].size = sz;
            g_handles[i].flags = 0;
            g_handles[i].mapped = 0;
            g_handles[i].iova = 0;
            g_handles[i].has_stat = has_stat;
            g_handles[i].dev = has_stat ? st.st_dev : 0;
            g_handles[i].ino = has_stat ? st.st_ino : 0;
            if (i > g_high_water) g_high_water = i;
            *handle = i;
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
    LOGE("handle table full!");
    close(dup_fd);
    return -ENOMEM;
}

int ion_shim_map(int fd, int handle, size_t length, int prot, int flags,
                 off_t offset, unsigned char **ptr, int *map_fd) {
    (void)fd;
    if (handle < 1 || handle >= MAX_HANDLES || !ptr || !map_fd) return -EINVAL;

    pthread_mutex_lock(&g_lock);
    struct handle_entry *e = &g_handles[handle];
    if (e->refcnt <= 0) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;
    }
    int src_fd = e->fd;
    pthread_mutex_unlock(&g_lock);

    int dup_fd = dup(src_fd);
    if (dup_fd < 0) return -EBADF;

    void *p = mmap(NULL, length, prot, flags, dup_fd, offset);
    if (p == MAP_FAILED) {
        close(dup_fd);
        return -ENOMEM;
    }
    *map_fd = dup_fd;
    *ptr = (unsigned char *)p;
    return 0;
}

int ion_shim_sync_fd(int fd, int handle_fd) {
    (void)fd;
    if (handle_fd < 0) return -EBADF;
    struct dma_buf_sync s = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };
    ioctl(handle_fd, DMA_BUF_IOCTL_SYNC, &s);
    s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
    ioctl(handle_fd, DMA_BUF_IOCTL_SYNC, &s);
    return 0;
}

int ion_shim_query_heap_cnt(int fd, int *cnt) {
    (void)fd;
    if (!cnt) return -EINVAL;
    *cnt = 2;
    return 0;
}

int ion_shim_query_get_heaps(int fd, int cnt, void *buffers) {
    (void)fd;
    if (cnt < 1) return -EINVAL;
    if (!buffers) return 0;

    struct ion_heap_data *heaps = (struct ion_heap_data *)buffers;
    memset(heaps, 0, (size_t)cnt * sizeof(struct ion_heap_data));
    memcpy(heaps[0].name, "ion_mm_heap", 12);
    heaps[0].type = 10;
    heaps[0].heap_id = 10;
    if (cnt >= 2) {
        memcpy(heaps[1].name, "ion_camera_heap", 16);
        heaps[1].type = 12;
        heaps[1].heap_id = 12;
    }
    return 0;
}

/* Public AOSP libion aliases */
int ion_open(void) __attribute__((alias("ion_shim_open")));
int ion_close(int fd) __attribute__((alias("ion_shim_close")));
int ion_is_legacy(int fd) __attribute__((alias("ion_shim_is_legacy")));
int ion_is_using_modular_heaps(int fd) __attribute__((alias("ion_shim_is_using_modular_heaps")));
int ion_alloc(int fd, size_t len, size_t align, unsigned int heap_mask,
              unsigned int flags, int *handle) __attribute__((alias("ion_shim_alloc")));
int ion_alloc_fd(int fd, size_t len, size_t align, unsigned int heap_mask,
                 unsigned int flags, int *handle_fd) __attribute__((alias("ion_shim_alloc_fd")));
int ion_free(int fd, int handle) __attribute__((alias("ion_shim_free")));
int ion_share(int fd, int handle, int *share_fd) __attribute__((alias("ion_shim_share")));
int ion_import(int fd, int share_fd, int *handle) __attribute__((alias("ion_shim_import")));
int ion_map(int fd, int handle, size_t length, int prot, int flags,
            off_t offset, unsigned char **ptr, int *map_fd) __attribute__((alias("ion_shim_map")));
int ion_sync_fd(int fd, int handle_fd) __attribute__((alias("ion_shim_sync_fd")));
int ion_query_heap_cnt(int fd, int *cnt) __attribute__((alias("ion_shim_query_heap_cnt")));
int ion_query_get_heaps(int fd, int cnt, void *buffers) __attribute__((alias("ion_shim_query_get_heaps")));

/* MTK extensions */
int ion_set_client_name(int fd, const char *name) {
    (void)fd; (void)name;
    return 0;
}

int mt_ion_open(const char *name) {
    (void)name;
    return ion_shim_open();
}

int mt_ion_close(int fd) {
    return ion_shim_close(fd);
}

int ion_alloc_mm(int fd, size_t len, size_t align, unsigned int flags, int *handle) {
    return ion_shim_alloc(fd, len, align, 0x400u, flags, handle);
}

int ion_alloc_camera(int fd, size_t len, size_t align, unsigned int flags, int *handle) {
    return ion_shim_alloc(fd, len, align, 0x1000u, flags, handle);
}

int ion_alloc_syscontig(int fd, size_t len, size_t align, unsigned int flags, int *handle) {
    return ion_shim_alloc(fd, len, align, 0x2u, flags, handle);
}

int ion_alloc_camera_pool(int fd, size_t len, size_t align, unsigned int flags,
                          unsigned int *ret, int cache_pool_cmd) {
    (void)fd; (void)len; (void)align; (void)flags; (void)cache_pool_cmd;
    if (ret) *ret = 0;
    return 0;
}

void *ion_mmap(int fd, void *addr, size_t length, int prot, int flags,
               int share_fd, off_t offset) {
    (void)fd;
    return mmap(addr, length, prot, flags, share_fd, offset);
}

int ion_munmap(int fd, void *addr, size_t length) {
    (void)fd;
    return munmap(addr, length);
}

int ion_share_close(int fd, int share_fd) {
    (void)fd;
    return close(share_fd);
}

int ion_custom_ioctl(int fd, unsigned int cmd, void *arg) {
    (void)fd;
    if (!arg) return -EINVAL;

    if (cmd == 0) {
        uint32_t sub = *(uint32_t *)arg;
        int handle = *(int32_t *)((uint8_t *)arg + 0x8);
        if (sub == 0) {
            if (handle < 1) return 0;
            ion_shim_sync_handle(handle, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
            ion_shim_sync_handle(handle, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
            return 0;
        } else if (sub == 1) {
            uint64_t pa = 0;
            size_t len = 0;
            int ret = ion_shim_map_iova(handle, &pa, &len);
            if (ret < 0) return ret;
#if defined(__LP64__)
            *(uint64_t *)((uint8_t *)arg + 0x10) = pa;
            *(uint64_t *)((uint8_t *)arg + 0x18) = (uint64_t)len;
#else
            *(uint32_t *)((uint8_t *)arg + 0x0c) = (uint32_t)pa;
            *(uint32_t *)((uint8_t *)arg + 0x10) = (uint32_t)len;
#endif
            return 0;
        } else if (sub == 5) {
            if (handle < 1) return 0;
#if defined(__LP64__)
            uint32_t dma_type = *(uint32_t *)((uint8_t *)arg + 0x1c);
            uint32_t dma_dir = *(uint32_t *)((uint8_t *)arg + 0x20);
#else
            uint32_t dma_type = *(uint32_t *)((uint8_t *)arg + 0x14);
            uint32_t dma_dir = *(uint32_t *)((uint8_t *)arg + 0x18);
#endif
            uint64_t sflags = (dma_dir == 0) ? DMA_BUF_SYNC_READ :
                              (dma_dir == 1) ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_RW;
            if (dma_type == 1) {
                ion_shim_sync_handle(handle, DMA_BUF_SYNC_START | sflags);
            } else if (dma_type == 0) {
                ion_shim_sync_handle(handle, DMA_BUF_SYNC_END | sflags);
            } else {
                ion_shim_sync_handle(handle, DMA_BUF_SYNC_START | sflags);
                ion_shim_sync_handle(handle, DMA_BUF_SYNC_END | sflags);
            }
            return 0;
        }
        return 0;
    }

    if (cmd == 1) {
        uint32_t sub = *(uint32_t *)arg;
        if (sub > 9) {
            LOGW("unhandled mm_cmd=%u", sub);
            return 0;
        }
        /* Match original shim bitmask: 1,2,3,4,6,7 are no-ops; 0,5 map only; 8,9 map+write back */
        if ((0xdeu >> sub) & 1u) return 0;
        int handle = *(int32_t *)((uint8_t *)arg + 0x8);
        uint64_t pa = 0;
        size_t len = 0;
        if ((0x21u >> sub) & 1u) {
            return ion_shim_map_iova(handle, &pa, &len);
        }
        int ret = ion_shim_map_iova(handle, &pa, &len);
        if (ret < 0) return ret;
#if defined(__LP64__)
        *(uint64_t *)((uint8_t *)arg + 0x28) = pa;
        *(uint64_t *)((uint8_t *)arg + 0x30) = (uint64_t)len;
#else
        *(uint64_t *)((uint8_t *)arg + 0x20) = pa;
        *(uint32_t *)((uint8_t *)arg + 0x28) = (uint32_t)len;
#endif
        return 0;
    }

    return 0;
}

int _ZN15BufferAllocator15CheckIonSupportEv(void) {
    return 1;
}

int ion_cache_sync_flush_all(int fd) { (void)fd; return 0; }
int ion_cache_sync_flush_range(int fd) { (void)fd; return 0; }
int ion_cache_sync_flush_range_va(int fd, void *addr, size_t len) { (void)fd; (void)addr; (void)len; return 0; }
int ion_dma_map_area(int fd, int handle, int dir) { (void)fd; (void)handle; (void)dir; return 0; }
int ion_dma_unmap_area(int fd, int handle, int dir) { (void)fd; (void)handle; (void)dir; return 0; }
int ion_dma_map_area_va(int fd, void *addr, size_t len, int dir) { (void)fd; (void)addr; (void)len; (void)dir; return 0; }
int ion_dma_unmap_area_va(int fd, void *addr, size_t len, int dir) { (void)fd; (void)addr; (void)len; (void)dir; return 0; }
