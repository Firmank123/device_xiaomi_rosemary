// SPDX-License-Identifier: Apache-2.0
/*
 * MT6785 32-bit libvcodecdrv_v3a.so compatibility shim.
 *
 * Bridges sea's 32-bit v3avpud / libvpudv3a_vcodec.so (which answers Linux 6.6
 * mtk-vcodec's AP_IPIMSG_DEC_QUERY_CAP) to rosemary's stock MT6785 32-bit
 * libvcodecdrv_stock.so (whose Widevine L1 TA ABI matches 0706...7169.ta and
 * 0802...7169.ta and whose native MT6785 decoder avoids MT6781 regressions):
 *   - Routes all VDEC calls to libvcodecdrv_stock.so with VDEC_DRV_FRAMEBUF_T
 *     shadow translation (sea 0x1e0 / rSecMemHandle@+0x88 / planes@+0xa0 <->
 *     stock 0x1d0 / rSecMemHandle@+0x84 / planes@+0x90) and u4MaxBitDepth=10
 *     insertion in eVDecDrvQueryCapability.
 *   - Routes all VENC calls to libvcodecdrv_stock.so (native MT6785 encoder)
 *     and expands eVEncDrvQueryCapability case 11 (12->16 x 64) and case 12
 *     (36->40 x 64) with legacy 'H265' -> 'HEVC' fourcc remapping.
 */

#define _GNU_SOURCE
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>

#define LOG_TAG "vcodecdrv_v3a_shim"
#define LOGI(fmt, ...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, fmt, ##__VA_ARGS__)
#define LOGE(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, fmt, ##__VA_ARGS__)

typedef uint32_t u32;
typedef uintptr_t uptr;

#define SEA_FB_SIZE   0x1e0
#define STOCK_FB_SIZE 0x1d0
#define MAX_VDEC_CTX  32
#define MAX_FB_SLOTS  64

/* VDEC_DRV_GET_TYPE_* */
#define VDEC_DRV_GET_TYPE_DISP_FRAME_BUFFER 2
#define VDEC_DRV_GET_TYPE_FREE_FRAME_BUFFER 3

/* VDEC_DRV_SET_TYPE_* */
#define VDEC_DRV_SET_TYPE_SET_CALLBACK 20

typedef u32 (*pfn_get_fb_t)(uptr vpud_handle, u32 codec_id, void **ppfb, u32 flag);

struct fb_slot {
    int in_use;
    uint8_t *sea_fb;
    uint8_t stock_fb[STOCK_FB_SIZE] __attribute__((aligned(8)));
};

struct vdec_ctx {
    int active;
    uptr handle;
    u32 fmt;
    pfn_get_fb_t real_get_fb;
    struct fb_slot slots[MAX_FB_SLOTS];
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vdec_ctx g_ctx[MAX_VDEC_CTX];

static void *g_stock_lib = NULL;

static void *ensure_stock(void) {
    if (!g_stock_lib) {
        g_stock_lib = dlopen("libvcodecdrv_stock.so", RTLD_NOW | RTLD_LOCAL);
        if (!g_stock_lib)
            LOGE("dlopen libvcodecdrv_stock.so failed: %s", dlerror());
    }
    return g_stock_lib;
}

static void *resolve_stock(const char *name) {
    void *lib = ensure_stock();
    if (!lib) return NULL;
    void *sym = dlsym(lib, name);
    if (!sym) LOGE("stock dlsym(%s) failed: %s", name, dlerror());
    return sym;
}

/*
 * VDEC_DRV_FRAMEBUF_T layout diff (32-bit ARM, sea v3a 0x1e0 vs stock MT6785 0x1d0):
 *   [0x00 .. 0x83] (0x84 bytes): identical (rBaseAddr, rTimestamp @+0x58, u4FrameBufferStatus @+0x70)
 *   sea +0x88 (u64) <-> stock +0x84 (u32): rSecMemHandle
 *   sea +0xa0..+0x1df (0x140 bytes) <-> stock +0x90..+0x1cf (0x140 bytes):
 *     plane[0..3] VA/PA/Size/fd, u4NumPlanes (+0x1a0/+0x190), u4Index (+0x1a4/+0x194), meta (+0x1a8/+0x198)
 */
static void fb_sea_to_stock(uint8_t *dst_stock, const uint8_t *src_sea) {
    memcpy(dst_stock, src_sea, 0x84);
    uint32_t sec_h = 0;
    memcpy(&sec_h, src_sea + 0x88, sizeof(sec_h));
    memcpy(dst_stock + 0x84, &sec_h, sizeof(sec_h));
    memset(dst_stock + 0x88, 0, 8);
    memcpy(dst_stock + 0x90, src_sea + 0xa0, 0x140);
}

static void fb_stock_to_sea(uint8_t *dst_sea, const uint8_t *src_stock) {
    memcpy(dst_sea, src_stock, 0x84);
    /* Preserve dst_sea + 0x84..0x9f (64-bit rSecMemHandle etc.) */
    memcpy(dst_sea + 0xa0, src_stock + 0x90, 0x140);
}

static int find_ctx_idx_locked(uptr handle) {
    if (!handle) return -1;
    for (int i = 0; i < MAX_VDEC_CTX; i++) {
        if (g_ctx[i].active && g_ctx[i].handle == handle)
            return i;
    }
    return -1;
}

static uint8_t *ctx_map_in_fb(int ctx_idx, uint8_t *sea_fb) {
    if (!sea_fb || ctx_idx < 0 || ctx_idx >= MAX_VDEC_CTX) return sea_fb;
    pthread_mutex_lock(&g_lock);
    struct vdec_ctx *ctx = &g_ctx[ctx_idx];
    struct fb_slot *slot = NULL;
    for (int i = 0; i < MAX_FB_SLOTS; i++) {
        if (ctx->slots[i].in_use && ctx->slots[i].sea_fb == sea_fb) {
            slot = &ctx->slots[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < MAX_FB_SLOTS; i++) {
            if (!ctx->slots[i].in_use) {
                slot = &ctx->slots[i];
                slot->in_use = 1;
                slot->sea_fb = sea_fb;
                break;
            }
        }
    }
    uint8_t *ret = sea_fb;
    if (slot) {
        fb_sea_to_stock(slot->stock_fb, sea_fb);
        ret = slot->stock_fb;
    } else {
        LOGE("VDEC[%d] shadow FB table full!", ctx_idx);
    }
    pthread_mutex_unlock(&g_lock);
    return ret;
}

static uint8_t *ctx_map_out_fb(int ctx_idx, uint8_t *stock_fb, int release_slot) {
    if (!stock_fb || ctx_idx < 0 || ctx_idx >= MAX_VDEC_CTX) return stock_fb;
    pthread_mutex_lock(&g_lock);
    struct vdec_ctx *ctx = &g_ctx[ctx_idx];
    uint8_t *sea_fb = stock_fb;
    for (int i = 0; i < MAX_FB_SLOTS; i++) {
        if (ctx->slots[i].in_use && ctx->slots[i].stock_fb == stock_fb) {
            sea_fb = ctx->slots[i].sea_fb;
            fb_stock_to_sea(sea_fb, stock_fb);
            if (release_slot) {
                ctx->slots[i].in_use = 0;
                ctx->slots[i].sea_fb = NULL;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return sea_fb;
}

static u32 ctx_get_fb_common(int ctx_idx, uptr vpud_handle, u32 codec_id, void **ppfb, u32 flag) {
    pthread_mutex_lock(&g_lock);
    pfn_get_fb_t real_fn =
        (ctx_idx >= 0 && ctx_idx < MAX_VDEC_CTX) ? g_ctx[ctx_idx].real_get_fb : NULL;
    pthread_mutex_unlock(&g_lock);
    if (!real_fn) return (u32)-1;
    void *sea_fb = NULL;
    u32 ret = real_fn(vpud_handle, codec_id, &sea_fb, flag);
    if (ret == 0 && sea_fb != NULL && ppfb != NULL) {
        *ppfb = ctx_map_in_fb(ctx_idx, (uint8_t *)sea_fb);
    } else if (ppfb != NULL) {
        *ppfb = sea_fb;
    }
    return ret;
}

#define DEF_TRAMP(n) \
static u32 ctx_get_fb_tramp_##n(uptr h, u32 c, void **ppfb, u32 f) { \
    return ctx_get_fb_common(n, h, c, ppfb, f); \
}

DEF_TRAMP(0)  DEF_TRAMP(1)  DEF_TRAMP(2)  DEF_TRAMP(3)
DEF_TRAMP(4)  DEF_TRAMP(5)  DEF_TRAMP(6)  DEF_TRAMP(7)
DEF_TRAMP(8)  DEF_TRAMP(9)  DEF_TRAMP(10) DEF_TRAMP(11)
DEF_TRAMP(12) DEF_TRAMP(13) DEF_TRAMP(14) DEF_TRAMP(15)
DEF_TRAMP(16) DEF_TRAMP(17) DEF_TRAMP(18) DEF_TRAMP(19)
DEF_TRAMP(20) DEF_TRAMP(21) DEF_TRAMP(22) DEF_TRAMP(23)
DEF_TRAMP(24) DEF_TRAMP(25) DEF_TRAMP(26) DEF_TRAMP(27)
DEF_TRAMP(28) DEF_TRAMP(29) DEF_TRAMP(30) DEF_TRAMP(31)

static const pfn_get_fb_t g_tramps[MAX_VDEC_CTX] = {
    ctx_get_fb_tramp_0,  ctx_get_fb_tramp_1,  ctx_get_fb_tramp_2,  ctx_get_fb_tramp_3,
    ctx_get_fb_tramp_4,  ctx_get_fb_tramp_5,  ctx_get_fb_tramp_6,  ctx_get_fb_tramp_7,
    ctx_get_fb_tramp_8,  ctx_get_fb_tramp_9,  ctx_get_fb_tramp_10, ctx_get_fb_tramp_11,
    ctx_get_fb_tramp_12, ctx_get_fb_tramp_13, ctx_get_fb_tramp_14, ctx_get_fb_tramp_15,
    ctx_get_fb_tramp_16, ctx_get_fb_tramp_17, ctx_get_fb_tramp_18, ctx_get_fb_tramp_19,
    ctx_get_fb_tramp_20, ctx_get_fb_tramp_21, ctx_get_fb_tramp_22, ctx_get_fb_tramp_23,
    ctx_get_fb_tramp_24, ctx_get_fb_tramp_25, ctx_get_fb_tramp_26, ctx_get_fb_tramp_27,
    ctx_get_fb_tramp_28, ctx_get_fb_tramp_29, ctx_get_fb_tramp_30, ctx_get_fb_tramp_31,
};

/* --- VDEC API: all decoders route through native MT6785 libvcodecdrv_stock.so --- */

#define VDEC_CAP_MAX_ENTRIES 128
#define FOURCC_H265          0x35363248u /* 'H265' (Linux 4.19 stock VDEC) */
#define FOURCC_HEVC          0x43564548u /* 'HEVC' (Linux 6.6 V4L2_PIX_FMT_HEVC) */

static inline uint32_t remap_fourcc(uint32_t fourcc) {
    return (fourcc == FOURCC_H265) ? FOURCC_HEVC : fourcc;
}

static void expand_cap_fmt_table(void *buf, int count) {
    /*
     * Stock MT6785 mtk_video_fmt is 12 bytes (fourcc, type, num_planes)
     * without the trailing reserved u32 expected by Linux 6.6 / v3a
     * (16 bytes). Expand in-place from back to front and remap legacy
     * 'H265' fourcc to V4L2_PIX_FMT_HEVC ('HEVC').
     */
    uint32_t *w = (uint32_t *)buf;
    for (int i = count - 1; i >= 0; i--) {
        uint32_t fourcc     = remap_fourcc(w[i * 3 + 0]);
        uint32_t type       = w[i * 3 + 1];
        uint32_t num_planes = w[i * 3 + 2];
        w[i * 4 + 0] = fourcc;
        w[i * 4 + 1] = type;
        w[i * 4 + 2] = num_planes;
        w[i * 4 + 3] = 0;
    }
}

static void expand_cap_framesize_table(void *buf, int count) {
    /*
     * Stock MT6785 mtk_codec_framesizes is 36 bytes (fourcc, profile,
     * level, stepwise[6]) without the reserved u32 at +0x0c expected by
     * Linux 6.6 / v3a (40 bytes). Expand in-place from back to front and
     * remap legacy 'H265' fourcc to 'HEVC' so HEVC profiles and resolution
     * bounds register in C2MtkVdec/C2MtkVenc.
     */
    uint32_t *w = (uint32_t *)buf;
    for (int i = count - 1; i >= 0; i--) {
        uint32_t tmp[9];
        memcpy(tmp, &w[i * 9], sizeof(tmp));
        w[i * 10 + 0] = remap_fourcc(tmp[0]); /* fourcc */
        w[i * 10 + 1] = tmp[1];               /* profile */
        w[i * 10 + 2] = tmp[2];               /* level */
        w[i * 10 + 3] = 0;                    /* reserved */
        memcpy(&w[i * 10 + 4], &tmp[3], 6 * sizeof(uint32_t)); /* stepwise */
    }
}

u32 eVDecDrvQueryCapability(u32 a_eType, void *a_pvInParam, void *a_pvOutParam) {
    static u32 (*fn_stock)(u32, void *, void *);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvQueryCapability");
    if (!fn_stock) return 1;
    u32 ret = fn_stock(a_eType, a_pvInParam, a_pvOutParam);
    if (ret == 0 && a_pvOutParam != NULL) {
        if (a_eType == 1) {
            /* Stock MT6785 VDEC_DRV_QUERY_VIDEO_FORMAT_T lacks u4MaxBitDepth at +0x20. */
            uint32_t *w = (uint32_t *)a_pvOutParam;
            uint32_t old_20 = w[8];
            uint32_t old_24 = w[9];
            w[8]  = 10;
            w[9]  = old_20;
            w[10] = old_24;
        } else if (a_eType == 5) {
            expand_cap_fmt_table(a_pvOutParam, VDEC_CAP_MAX_ENTRIES);
        } else if (a_eType == 6) {
            expand_cap_framesize_table(a_pvOutParam, VDEC_CAP_MAX_ENTRIES);
        }
    }
    return ret;
}

u32 eVDecDrvCreate(uptr *a_phHandle, u32 a_eVideoFormat) {
    static u32 (*fn_stock)(uptr *, u32);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvCreate");
    if (!fn_stock) return 1;
    u32 ret = fn_stock(a_phHandle, a_eVideoFormat);
    if (ret == 0 && a_phHandle && *a_phHandle) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_VDEC_CTX; i++) {
            if (!g_ctx[i].active) {
                memset(&g_ctx[i], 0, sizeof(g_ctx[i]));
                g_ctx[i].active = 1;
                g_ctx[i].handle = *a_phHandle;
                g_ctx[i].fmt = a_eVideoFormat;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
    } else {
        LOGE("eVDecDrvCreate(fmt=%u) failed ret=%u", a_eVideoFormat, ret);
    }
    return ret;
}

u32 eVDecDrvRelease(uptr a_hVDec, u32 a_eVideoFormat) {
    static u32 (*fn_stock)(uptr, u32);
    pthread_mutex_lock(&g_lock);
    int idx = find_ctx_idx_locked(a_hVDec);
    if (idx >= 0) {
        g_ctx[idx].active = 0;
        g_ctx[idx].handle = 0;
        g_ctx[idx].real_get_fb = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvRelease");
    return fn_stock ? fn_stock(a_hVDec, a_eVideoFormat) : 1;
}

u32 eVDecDrvInit(uptr a_hVDec, void *a_prBitstream, void *a_prSeqinfo) {
    static u32 (*fn_stock)(uptr, void *, void *);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvInit");
    return fn_stock ? fn_stock(a_hVDec, a_prBitstream, a_prSeqinfo) : 1;
}

u32 eVDecDrvDeInit(uptr a_hVDec) {
    static u32 (*fn_stock)(uptr);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvDeInit");
    return fn_stock ? fn_stock(a_hVDec) : 1;
}

u32 eVDecDrvDecode(uptr a_hVDec, void *a_prBitstream, void *a_prFramebuf, uptr a_u4Flag) {
    static u32 (*fn_stock)(uptr, void *, void *, uptr);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvDecode");
    if (!fn_stock) return 1;
    pthread_mutex_lock(&g_lock);
    int idx = find_ctx_idx_locked(a_hVDec);
    pthread_mutex_unlock(&g_lock);
    void *fb_arg = (idx >= 0 && a_prFramebuf) ? ctx_map_in_fb(idx, (uint8_t *)a_prFramebuf) : a_prFramebuf;
    return fn_stock(a_hVDec, a_prBitstream, fb_arg, a_u4Flag);
}

u32 eVDecDrvDecodeEx(uptr a_hVDec, void *a_prBitstream, uptr a_u4Flag, void *a_pParam1, void *a_pParam2) {
    static u32 (*fn_stock)(uptr, void *, uptr, void *, void *);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvDecodeEx");
    return fn_stock ? fn_stock(a_hVDec, a_prBitstream, a_u4Flag, a_pParam1, a_pParam2) : 1;
}

u32 eVDecDrvGetParam(uptr a_hVDec, u32 a_eType, void *a_pvInParam, void *a_pvOutParam) {
    static u32 (*fn_stock)(uptr, u32, void *, void *);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvGetParam");
    if (!fn_stock) return 1;
    pthread_mutex_lock(&g_lock);
    int idx = find_ctx_idx_locked(a_hVDec);
    pthread_mutex_unlock(&g_lock);
    u32 ret = fn_stock(a_hVDec, a_eType, a_pvInParam, a_pvOutParam);
    if (ret == 0 && idx >= 0 && a_pvOutParam &&
        (a_eType == VDEC_DRV_GET_TYPE_DISP_FRAME_BUFFER ||
         a_eType == VDEC_DRV_GET_TYPE_FREE_FRAME_BUFFER)) {
        void **ppfb = (void **)a_pvOutParam;
        if (*ppfb) {
            int rel = (a_eType == VDEC_DRV_GET_TYPE_FREE_FRAME_BUFFER);
            *ppfb = ctx_map_out_fb(idx, (uint8_t *)(*ppfb), rel);
        }
    }
    return ret;
}

u32 eVDecDrvSetParam(uptr a_hVDec, u32 a_eType, void *a_pvInParam, void *a_pvOutParam) {
    static u32 (*fn_stock)(uptr, u32, void *, void *);
    if (!fn_stock) fn_stock = resolve_stock("eVDecDrvSetParam");
    if (!fn_stock) return 1;
    pthread_mutex_lock(&g_lock);
    int idx = find_ctx_idx_locked(a_hVDec);
    pthread_mutex_unlock(&g_lock);
    if (idx >= 0 && a_eType == VDEC_DRV_SET_TYPE_SET_CALLBACK && a_pvInParam) {
        uint64_t cb_copy[6];
        memcpy(cb_copy, a_pvInParam, sizeof(cb_copy));
        pfn_get_fb_t real_cb = (pfn_get_fb_t)(uptr)(uint32_t)cb_copy[2];
        pthread_mutex_lock(&g_lock);
        g_ctx[idx].real_get_fb = real_cb;
        pthread_mutex_unlock(&g_lock);
        if (real_cb)
            cb_copy[2] = (uint64_t)(uptr)g_tramps[idx];
        return fn_stock(a_hVDec, a_eType, cb_copy, a_pvOutParam);
    }
    return fn_stock(a_hVDec, a_eType, a_pvInParam, a_pvOutParam);
}

/* --- VENC API: route through native MT6785 libvcodecdrv_stock.so --- */

#define VENC_CAP_MAX_ENTRIES 64

u32 eVEncDrvQueryCapability(u32 a_eType, void *a_pvInParam, void *a_pvOutParam) {
    static u32 (*fn_stock)(u32, void *, void *);
    if (!fn_stock) fn_stock = resolve_stock("eVEncDrvQueryCapability");
    if (!fn_stock) return 1;
    u32 ret = fn_stock(a_eType, a_pvInParam, a_pvOutParam);
    if (ret == 0 && a_pvOutParam != NULL) {
        if (a_eType == 11) {
            /* Stock: 0x300 (12 x 64) -> Linux 6.6 / v3a: 0x400 (16 x 64). */
            expand_cap_fmt_table(a_pvOutParam, VENC_CAP_MAX_ENTRIES);
        } else if (a_eType == 12) {
            /* Stock: 0x900 (36 x 64) -> Linux 6.6 / v3a: 0xa00 (40 x 64). */
            expand_cap_framesize_table(a_pvOutParam, VENC_CAP_MAX_ENTRIES);
        }
    }
    return ret;
}

#define FWD_STOCK_2(name) \
u32 name(uptr a, uptr b) { \
    static u32 (*fn)(uptr, uptr); \
    if (!fn) fn = resolve_stock(#name); \
    return fn ? fn(a, b) : 1; \
}

#define FWD_STOCK_4(name) \
u32 name(uptr a, uptr b, uptr c, uptr d) { \
    static u32 (*fn)(uptr, uptr, uptr, uptr); \
    if (!fn) fn = resolve_stock(#name); \
    return fn ? fn(a, b, c, d) : 1; \
}

#define FWD_STOCK_5(name) \
u32 name(uptr a, uptr b, uptr c, uptr d, uptr e) { \
    static u32 (*fn)(uptr, uptr, uptr, uptr, uptr); \
    if (!fn) fn = resolve_stock(#name); \
    return fn ? fn(a, b, c, d, e) : 1; \
}

FWD_STOCK_2(eVEncDrvCreate)
FWD_STOCK_2(eVEncDrvRelease)
FWD_STOCK_2(eVEncDrvInit)
FWD_STOCK_2(eVEncDrvDeInit)
FWD_STOCK_5(eVEncDrvEncode)
FWD_STOCK_4(eVEncDrvGetParam)
FWD_STOCK_4(eVEncDrvSetParam)

/*
 * Compatibility exports for libvpudv3a_vcodec.so when paired with rosemary's
 * stock MT6785 libvcodec_utility.so (which lacks these two helpers present
 * in sea's libvcodec_utility_v3a.so).
 */
int eVideoGetPropertyNum(const char *key, int default_val) {
    char value[PROP_VALUE_MAX] = {0};
    if (!key || __system_property_get(key, value) <= 0)
        return default_val;
    char *end = NULL;
    long v = strtol(value, &end, 0);
    return (end != value) ? (int)v : default_val;
}

int64_t getTickCountMs(void) {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}
