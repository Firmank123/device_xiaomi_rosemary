// SPDX-License-Identifier: Apache-2.0
/*
 * libgp49.so - Compatibility & GpuAuxBlitAHardwareBuffer implementation
 * for Mali r49p1-03bet0 on MediaTek MT6785 (rosemary) stock libgpu_aux.so.
 */
#include <stdint.h>
#include <stddef.h>

#define EXPORT __attribute__((visibility("default"), used))

extern void *dlopen(const char *filename, int flags);
extern void *dlsym(void *handle, const char *symbol);
extern int pthread_mutex_lock(void *mutex);
extern int pthread_mutex_unlock(void *mutex);

#define RTLD_NOW 2
#define RTLD_NOLOAD 4

#define ANDROID_LOG_WARN 5
#define ANDROID_LOG_ERROR 6
#define HAL_PIXEL_FORMAT_YCrCb_420_SP 0x11u

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;

/* AArch64 ANativeWindowBuffer layout (matches libgpu_aux.so offsets). */
typedef struct {
    int32_t magic;
    int32_t version;
    void *reserved[4];
    void (*incRef)(void *);
    void (*decRef)(void *);
} android_native_base_t;

typedef struct {
    android_native_base_t common;
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t format;
    int32_t usage_deprecated;
    int32_t pad0;
    void *reserved_proc[2];
    const void *handle;
} ANativeWindowBuffer_t;

typedef void (*PFN_AHB_describe)(const void *buffer, AHardwareBuffer_Desc *outDesc);
typedef const void *(*PFN_AHB_getNativeHandle)(const void *buffer);
typedef void *(*PFN_GuiExtAuxCreateBufferQueue)(int w, int h, int fmt, int num_bufs);
typedef int (*PFN_GuiExtAuxDoConversionIfNeedV2)(void *bq, void *dst_anw, void *src_anw,
                                                 int crop_w, int crop_h, int is_video);
typedef int (*PFN_android_log_print)(int prio, const char *tag, const char *fmt, ...);

/* Bionic AArch64 PTHREAD_MUTEX_INITIALIZER is 40 zero bytes. */
static struct { uint64_t opaque[5]; } g_init_lock = {{0, 0, 0, 0, 0}};
static int g_init_done = 0;
static int g_init_ok = 0;

static PFN_AHB_describe g_ahb_describe = NULL;
static PFN_AHB_getNativeHandle g_ahb_get_handle = NULL;
static PFN_GuiExtAuxCreateBufferQueue g_create_bq = NULL;
static PFN_GuiExtAuxDoConversionIfNeedV2 g_do_conv_v2 = NULL;
static PFN_android_log_print g_log_print = NULL;
static void *g_aux_bq = NULL;

static void *open_loaded_or_path(const char *soname, const char *fullpath)
{
    void *h = dlopen(soname, RTLD_NOLOAD | RTLD_NOW);
    if (!h && fullpath)
        h = dlopen(fullpath, RTLD_NOW);
    if (!h)
        h = dlopen(soname, RTLD_NOW);
    return h;
}

static int ensure_init(void)
{
    if (__atomic_load_n(&g_init_done, __ATOMIC_ACQUIRE))
        return g_init_ok;

    pthread_mutex_lock(&g_init_lock);
    if (!g_init_done) {
        void *liblog = open_loaded_or_path("liblog.so", NULL);
        if (liblog)
            g_log_print = (PFN_android_log_print)dlsym(liblog, "__android_log_print");

        void *libnw = open_loaded_or_path("libnativewindow.so", NULL);
        void *libaux = open_loaded_or_path("libgpu_aux.so", "/vendor/lib64/libgpu_aux.so");

        if (libnw && libaux) {
            g_ahb_describe = (PFN_AHB_describe)dlsym(libnw, "AHardwareBuffer_describe");
            g_ahb_get_handle = (PFN_AHB_getNativeHandle)dlsym(libnw, "AHardwareBuffer_getNativeHandle");
            g_create_bq = (PFN_GuiExtAuxCreateBufferQueue)dlsym(libaux, "GuiExtAuxCreateBufferQueue");
            g_do_conv_v2 = (PFN_GuiExtAuxDoConversionIfNeedV2)dlsym(libaux, "GuiExtAuxDoConversionIfNeedV2");

            if (g_ahb_describe && g_ahb_get_handle && g_create_bq && g_do_conv_v2) {
                g_aux_bq = g_create_bq(0, 0, (int)HAL_PIXEL_FORMAT_YCrCb_420_SP, 1);
                if (g_aux_bq) {
                    g_init_ok = 1;
                } else if (g_log_print) {
                    g_log_print(ANDROID_LOG_ERROR, "gp49", "GuiExtAuxCreateBufferQueue returned NULL");
                }
            } else if (g_log_print) {
                g_log_print(ANDROID_LOG_ERROR, "gp49",
                            "dlsym failed: desc=%p hdl=%p cbq=%p conv=%p",
                            (void *)g_ahb_describe, (void *)g_ahb_get_handle,
                            (void *)g_create_bq, (void *)g_do_conv_v2);
            }
        } else if (g_log_print) {
            g_log_print(ANDROID_LOG_ERROR, "gp49", "dlopen failed: libnw=%p libaux=%p", libnw, libaux);
        }
        __atomic_store_n(&g_init_done, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_init_lock);
    return g_init_ok;
}

static ANativeWindowBuffer_t *ahb_to_anw(const void *ahb, AHardwareBuffer_Desc *out_desc)
{
    AHardwareBuffer_Desc desc = {0};
    g_ahb_describe(ahb, &desc);
    const void *expected_handle = g_ahb_get_handle(ahb);
    if (!expected_handle || desc.width == 0 || desc.height == 0)
        return NULL;

    /* Android GraphicBuffer inherits RefBase (16 bytes) before ANativeWindowBuffer. */
    ANativeWindowBuffer_t *anw = (ANativeWindowBuffer_t *)((const uint8_t *)ahb + 0x10);
    if ((uint32_t)anw->width != desc.width ||
        (uint32_t)anw->height != desc.height ||
        (uint32_t)anw->format != desc.format ||
        anw->handle != expected_handle) {
        if (g_log_print) {
            g_log_print(ANDROID_LOG_ERROR, "gp49",
                        "ANativeWindowBuffer layout mismatch: ahb=%p (%ux%u fmt=0x%x h=%p) vs anw (%dx%d fmt=0x%x h=%p)",
                        ahb, desc.width, desc.height, desc.format, expected_handle,
                        anw->width, anw->height, anw->format, anw->handle);
        }
        return NULL;
    }

    if (out_desc)
        *out_desc = desc;
    return anw;
}

EXPORT int GpuAuxBlitAHardwareBuffer(void *src_ahb, void *dst_ahb)
{
    if (!src_ahb || !dst_ahb)
        return -1;

    if (!ensure_init())
        return -1;

    AHardwareBuffer_Desc src_desc = {0};
    AHardwareBuffer_Desc dst_desc = {0};
    ANativeWindowBuffer_t *src_anw = ahb_to_anw(src_ahb, &src_desc);
    ANativeWindowBuffer_t *dst_anw = ahb_to_anw(dst_ahb, &dst_desc);
    if (!src_anw || !dst_anw)
        return -1;

    int rc = g_do_conv_v2(g_aux_bq, dst_anw, src_anw,
                          (int)src_desc.width, (int)src_desc.height, 1);
    if (rc != 0) {
        if (g_log_print) {
            g_log_print(ANDROID_LOG_WARN, "gp49",
                        "GuiExtAuxDoConversionIfNeedV2 rc=%d src=0x%x(%ux%u) dst=0x%x(%ux%u)",
                        rc, src_desc.format, src_desc.width, src_desc.height,
                        dst_desc.format, dst_desc.width, dst_desc.height);
        }
        return -1;
    }
    return 0;
}

EXPORT void ged_fr_swd_mark_frame(int a, int b, void *c, void *d)
{
    (void)a;
    (void)b;
    (void)c;
    (void)d;
}

EXPORT void ged_fr_swd_frame_destroy(void)
{
}
