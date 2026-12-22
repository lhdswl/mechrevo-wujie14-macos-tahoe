#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <os/log.h>
#include <IOSurface/IOSurface.h>
#if __has_include("../notes/avd_abi.h")
#include "../notes/avd_abi.h"
#else
#include "avd_abi.h"
#endif
#include "phx_vcn_client.h"
#include "phx_vcn_avc.h"
#include "phx_vcn_hevc.h"
#include "phx_vcn_vp9.h"
#include "phx_vcn_avc_enc.h"
#include "phx_vcn_hevc_enc.h"

_Static_assert(sizeof(AVD_BufferFormat) == 8, "AVD_BufferFormat size");
_Static_assert(sizeof(AVD_EngineInfo) == 0x98, "AVD_EngineInfo size");
_Static_assert(sizeof(AVD_FunctionInfo) == 0x438, "AVD_FunctionInfo size");
_Static_assert(sizeof(AVDAccelerator) == 0x88, "AVDAccelerator size");

/* Exact parameter structs verified from AMDRadeonVADriver2 disassembly */
typedef struct Phx_DriverContextInfo {
    uint32_t           num_contexts; /* +0x00 */
    uint32_t           pad04;        /* +0x04 */
    AVD_FunctionInfo **func_infos;   /* +0x08 */
    void             **out_handles;  /* +0x10 */
} Phx_DriverContextInfo;

typedef struct Phx_DriverContextInit {
    Phx_DriverContextInfo *info;     /* +0x00 */
    AVD_CapabilityHeader  *out_cap;  /* +0x08 */
} Phx_DriverContextInit;

typedef struct Phx_BitstreamPoolInfo {
    uint32_t  pool_type;  /* +0x00 (0, 5, 0x16) */
    uint32_t  unk04;      /* +0x04 */
    uint32_t  buf_size;   /* +0x08 */
    uint32_t  unk0c;      /* +0x0c */
    uint32_t  unk10;      /* +0x10 */
    uint32_t  count;      /* +0x14 (1..32) */
    void    **out_ptrs;   /* +0x18 */
} Phx_BitstreamPoolInfo;

typedef struct Phx_PixelReqInfo {
    uint32_t  func_id;       /* +0x00 */
    uint32_t  sub_id;        /* +0x04 */
    uint32_t  hw_id;         /* +0x08 */
    uint32_t  is_output;     /* +0x0c */
    uint32_t  width;         /* +0x10 */
    uint32_t  height;        /* +0x14 */
    uint32_t  fourcc;        /* +0x18 */
    uint32_t  pad1c;         /* +0x1c */
    uint32_t  num_planes;    /* +0x20 */
    uint32_t  pad24;         /* +0x24 */
    uint32_t *plane_widths;  /* +0x28 */
    uint32_t *plane_heights; /* +0x30 */
    uint32_t *plane_strides; /* +0x38 */
    uint32_t *plane_aligns;  /* +0x40 */
} Phx_PixelReqInfo;

typedef struct Phx_DriverParamItem {
    uint32_t id;
    uint32_t pad;
    void    *val;
} Phx_DriverParamItem;

typedef struct Phx_DriverParamList {
    uint32_t             count;
    uint32_t             pad;
    Phx_DriverParamItem *items;
} Phx_DriverParamList;

typedef struct Phx_CmdList {
    uint32_t  count;
    uint32_t  pad;
    void    **cmds;
} Phx_CmdList;

typedef struct Phx_RefConList {
    uint32_t  count;
    uint32_t  pad;
    void    **refcons;
} Phx_RefConList;

static int phxva_debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("PHXVA_DEBUG");
        cached = ((env && env[0] == '1') || access("/Library/GPUBundles/phxva-debug", R_OK) == 0) ? 1 : 0;
    }
    return cached;
}

static void phxva_write_debug_log(const char *buf) {
    int fd = open("/tmp/phxva_stub.log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        FILE *f = fdopen(fd, "a");
        if (f) {
            fprintf(f, "[pid=%d] %s", (int)getpid(), buf);
            fclose(f);
        } else {
            close(fd);
        }
    }
}

static void phxva_err(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    os_log_error(OS_LOG_DEFAULT, "%{public}s", buf);
    if (phxva_debug_enabled()) {
        fputs(buf, stderr);
        fflush(stderr);
        phxva_write_debug_log(buf);
    }
}

static void phxva_log(const char *fmt, ...) {
    if (!phxva_debug_enabled()) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    os_log_error(OS_LOG_DEFAULT, "%{public}s", buf);
    fputs(buf, stderr);
    fflush(stderr);
    phxva_write_debug_log(buf);
}

static void log_hex_line(const char *label, const void *ptr, int words) {
    if (!phxva_debug_enabled()) return;
    if (!ptr) {
        phxva_log("[PhxVA] %s = NULL\n", label);
        return;
    }
    char line[512];
    int pos = snprintf(line, sizeof(line), "[PhxVA] %s (%p):", label, ptr);
    const uint32_t *u = (const uint32_t *)ptr;
    if (words > 20) words = 20;
    for (int i = 0; i < words && pos < (int)sizeof(line) - 12; i++) {
        pos += snprintf(line + pos, sizeof(line) - pos, " %08x", u[i]);
    }
    phxva_log("%s\n", line);
}

/* ---------- Spec-accurate static AvdCapability ---------- */
#define PHX_NUM_ENGINES   2
#define PHX_MAX_FUNCS     16

static AVD_EngineInfo       g_engines[PHX_NUM_ENGINES];
static AVD_EngineInfo      *g_engine_ptrs[PHX_NUM_ENGINES];
static AVD_FunctionInfo     g_funcs[PHX_MAX_FUNCS];
static AVD_FunctionInfo    *g_func_ptrs[PHX_MAX_FUNCS];
static AVD_CapabilityHeader g_cap_hdr;
static pthread_mutex_t      g_cap_lock = PTHREAD_MUTEX_INITIALIZER;
static int                  g_cap_inited = 0;

static int phxva_enc_enabled(void) {
    if (access("/Library/GPUBundles/phxva-no-enc", R_OK) == 0) return 0;
    const char *env = getenv("PHXVA_DISABLE_ENC");
    if (env && env[0] == '1') return 0;
    return 1;
}

static void add_func(int idx, uint32_t func_id, uint64_t sub_id, uint32_t hw_id,
                     uint32_t in_fourcc, int out_kind) {
    AVD_FunctionInfo *f = &g_funcs[idx];
    memset(f, 0, sizeof(*f));
    f->func_id          = func_id;
    f->sub_id           = sub_id;
    f->hw_id            = hw_id;
    f->bandwidth_max    = 0x500000000ULL;
    f->bandwidth_avail  = 0x500000000ULL;
    f->num_in_formats   = 1;
    f->in_fmts[0].fourcc = in_fourcc;
    f->in_fmts[0].flags  = 1;
    if (out_kind == 0) {
        f->num_out_formats = 1;
        f->out_fmts[0] = (AVD_BufferFormat){ 0x4e563132u, 1 };
    } else if (out_kind == 1) {
        f->num_out_formats = 1;
        f->out_fmts[0] = (AVD_BufferFormat){ 0x72617762u, 1 };
    } else if (out_kind == 2) {
        f->num_out_formats = 4;
        f->out_fmts[0] = (AVD_BufferFormat){ 0x4e563132u, 1 };
        f->out_fmts[1] = (AVD_BufferFormat){ 0x78343230u, 1 };
        f->out_fmts[2] = (AVD_BufferFormat){ 0x34323066u, 1 };
        f->out_fmts[3] = (AVD_BufferFormat){ 0x78663230u, 1 };
    }
    f->buddy = NULL;
    g_func_ptrs[idx] = f;
}

static void phxva_init_capability(void) {
    pthread_mutex_lock(&g_cap_lock);
    if (g_cap_inited) {
        pthread_mutex_unlock(&g_cap_lock);
        return;
    }
    memset(g_engines, 0, sizeof(g_engines));
    g_engines[0].hw_id = 4;
    strncpy(g_engines[0].name, "vcn0 engine", sizeof(g_engines[0].name) - 1);
    g_engines[0].bandwidth = 0x500000000ULL;
    g_engine_ptrs[0] = &g_engines[0];

    g_engines[1].hw_id = 1;
    strncpy(g_engines[1].name, "graphics engine", sizeof(g_engines[1].name) - 1);
    g_engines[1].bandwidth = 0x500000000ULL;
    g_engine_ptrs[1] = &g_engines[1];

    int n = 0;
    add_func(n++, 0x0001, 0x00000008ULL, 4, 0x72617762u, 0); /* H.264 Decode */
    add_func(n++, 0x0001, 0x00000400ULL, 4, 0x72617762u, 0); /* HEVC 8-bit Decode */
    add_func(n++, 0x0001, 0x00000800ULL, 4, 0x72617762u, 2); /* HEVC 10-bit Decode */
    add_func(n++, 0x0001, 0x00001000ULL, 4, 0x72617762u, 2); /* VP9 8/10-bit Decode */

    if (phxva_enc_enabled()) {
        add_func(n++, 0x0020, 0x00000020ULL, 4, 0x4e563132u, 1); /* H.264 Encode (sub 0x20) */
        add_func(n++, 0x0020, 0x00000800ULL, 4, 0x4e563132u, 1); /* H.264 Encode (sub 0x800, VCN) */
        int hevc_enc_idx = n++;
        add_func(hevc_enc_idx, 0x0020, 0x00001000ULL, 4, 0x4e563132u, 1); /* HEVC Encode (sub 0x1000, VCN) */
        g_funcs[hevc_enc_idx].num_in_formats = 4;
        g_funcs[hevc_enc_idx].in_fmts[1] = (AVD_BufferFormat){ 0x78343230u, 1 }; /* x420 (10-bit video range) */
        g_funcs[hevc_enc_idx].in_fmts[2] = (AVD_BufferFormat){ 0x34323066u, 1 }; /* 420f (8-bit full range) */
        g_funcs[hevc_enc_idx].in_fmts[3] = (AVD_BufferFormat){ 0x78663230u, 1 }; /* xf20 (10-bit full range) */
    }

    int buddy_idx = n;
    add_func(n++, 0x0010, 0x00000001ULL, 4, 0x4e563132u, 0); /* VCN CSC/Scale (buddy target!) */
    add_func(n++, 0x0002, 0x00000020ULL, 1, 0x4e563132u, 0); /* GFX PP 0x20 */
    add_func(n++, 0x0002, 0x00000040ULL, 1, 0x4e563132u, 0); /* GFX PP 0x40 */
    add_func(n++, 0x0002, 0x00000010ULL, 1, 0x4e563132u, 0); /* GFX PP 0x10 */
    add_func(n++, 0x0002, 0x80000000ULL, 1, 0x4e563132u, 0); /* GFX PP 0x80000000 */

    /* Link decode functions -> VCN CSC/Scale buddy (exact match to AMDRadeonVADriver2 getAVDFuncGetBuddyIndex) */
    g_funcs[0].buddy = &g_funcs[buddy_idx];
    g_funcs[1].buddy = &g_funcs[buddy_idx];
    g_funcs[2].buddy = &g_funcs[buddy_idx];
    g_funcs[3].buddy = &g_funcs[buddy_idx];

    g_cap_hdr.num_engines   = PHX_NUM_ENGINES;
    g_cap_hdr.engines       = g_engine_ptrs;
    g_cap_hdr.num_functions = (uint32_t)n;
    g_cap_hdr.functions     = g_func_ptrs;
    g_cap_inited = 1;
    pthread_mutex_unlock(&g_cap_lock);
}

/* ---------- Per-driver state tracking allocated bitstream & pixel pools + live VCN 4.0.2 client ---------- */
typedef struct PhxDriverState {
    pthread_mutex_t    lock;
    void              *bs_pools[2][32];
    uint32_t           bs_counts[2];
    uint32_t           bs_sizes[2];
    void              *px_pools[2][32];
    uint32_t           px_counts[2];
    uint32_t           next_ctx_id;
    uint32_t           next_ref_id;
    PhxVcnClient       vcn;
    PhxVcnAvcSession    avc_sess;
    PhxVcnHevcSession   hevc_sess;
    PhxVcnVp9Session    vp9_sess;
    PhxVcnAvcEncSession avc_enc_sess;
    PhxVcnHevcEncSession hevc_enc_sess;
    int                vcn_opened;
    int                vcn_open_rc;
} PhxDriverState;

static int ensure_vcn_open_locked(PhxDriverState *st) {
    if (st->vcn_opened && st->vcn_open_rc == 0) return 0;
    if (st->vcn.conn) phx_vcn_close(&st->vcn);
    st->vcn_opened = 0;
    st->vcn_open_rc = phx_vcn_open(&st->vcn);
    if (st->vcn_open_rc != 0 || !(st->vcn.info_flags & PHXN_INFO_VCN)) {
        phxva_err("[PhxVA] lazy phx_vcn_open failed rc=%d proxy=%d build=%u vcn_ready=%d\n",
                  st->vcn_open_rc, st->vcn.proxy ? 1 : 0, st->vcn.kext_build,
                  (st->vcn.info_flags & PHXN_INFO_VCN) ? 1 : 0);
        if (st->vcn.conn) phx_vcn_close(&st->vcn);
        if (st->vcn_open_rc == 0) st->vcn_open_rc = -19;
        return st->vcn_open_rc;
    }
    st->vcn_opened = 1;
    phxva_log("[PhxVA] lazy phx_vcn_open OK proxy=%d build=%u vcn_ready=1\n",
              st->vcn.proxy ? 1 : 0, st->vcn.kext_build);
    return 0;
}

static int stub_CreateDriver(void **driver, AVD_DriverCreate *c) {
    PhxDriverState *st = (PhxDriverState *)calloc(1, sizeof(PhxDriverState));
    if (!st) return 7;
    pthread_mutex_init(&st->lock, NULL);
    st->next_ctx_id = 0x10000;
    st->next_ref_id = 0x20000;
    st->vcn_open_rc = -1;
    phxva_log("[PhxVA] >>> CreateDriver -> state=%p (create=%p, lazy VCN)\n",
              (void *)st, (void *)c);
    if (driver) *driver = st;
    return 0;
}

static int stub_DeleteDriver(void *driver) {
    PhxDriverState *st = (PhxDriverState *)driver;
    phxva_log("[PhxVA] >>> DeleteDriver(state=%p)\n", driver);
    if (st) {
        pthread_mutex_lock(&st->lock);
        phx_vcn_avc_destroy(&st->vcn, &st->avc_sess);
        phx_vcn_hevc_destroy(&st->vcn, &st->hevc_sess);
        phx_vcn_vp9_destroy(&st->vcn, &st->vp9_sess);
        phx_vcn_avc_enc_destroy(&st->vcn, &st->avc_enc_sess);
        phx_vcn_hevc_enc_destroy(&st->vcn, &st->hevc_enc_sess);
        if (st->vcn_opened) phx_vcn_close(&st->vcn);
        for (int p = 0; p < 2; p++) {
            for (uint32_t i = 0; i < st->bs_counts[p]; i++) free(st->bs_pools[p][i]);
            for (uint32_t i = 0; i < st->px_counts[p]; i++) free(st->px_pools[p][i]);
        }
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_destroy(&st->lock);
        free(st);
    }
    return 0;
}

static int stub_CreateContexts(void *driver, AVD_DriverContextInit *init_raw) {
    PhxDriverState *st = (PhxDriverState *)driver;
    Phx_DriverContextInit *init = (Phx_DriverContextInit *)init_raw;
    if (!st || !init || !init->info) return 5;
    Phx_DriverContextInfo *info = init->info;
    pthread_mutex_lock(&st->lock);
    phxva_log("[PhxVA] >>> CreateContexts(num=%u, func_infos=%p, out_handles=%p)\n",
              info->num_contexts, (void *)info->func_infos, (void *)info->out_handles);
    for (uint32_t i = 0; i < info->num_contexts && i < 16; i++) {
        AVD_FunctionInfo *f = info->func_infos ? info->func_infos[i] : NULL;
        if (f) {
            phxva_log("[PhxVA]   ctx[%u]: func=0x%x sub=0x%llx hw=%u in=0x%x out=0x%x\n",
                      i, f->func_id, (unsigned long long)f->sub_id, f->hw_id,
                      f->in_fmts[0].fourcc, f->out_fmts[0].fourcc);
            if (f->func_id == 0x0001 || f->func_id == 0x0020) {
                if (ensure_vcn_open_locked(st) != 0) {
                    pthread_mutex_unlock(&st->lock);
                    return 5;
                }
            }
        }
        if (info->out_handles) {
            info->out_handles[i] = (void *)(uintptr_t)(++st->next_ctx_id);
        }
    }
    init->out_cap = &g_cap_hdr;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int stub_DeleteContexts(void *driver, AVD_DriverContextDelete *del) {
    PhxDriverState *st = (PhxDriverState *)driver;
    phxva_log("[PhxVA] >>> DeleteContexts(driver=%p, del=%p)\n", driver, (void *)del);
    if (st) {
        /* Immediately release VCN DPB / work GTT BOs when a video context closes (lazy re-init on next use) */
        pthread_mutex_lock(&st->lock);
        phx_vcn_avc_destroy(&st->vcn, &st->avc_sess);
        phx_vcn_hevc_destroy(&st->vcn, &st->hevc_sess);
        phx_vcn_vp9_destroy(&st->vcn, &st->vp9_sess);
        phx_vcn_avc_enc_destroy(&st->vcn, &st->avc_enc_sess);
        phx_vcn_hevc_enc_destroy(&st->vcn, &st->hevc_enc_sess);
        pthread_mutex_unlock(&st->lock);
    }
    return 0;
}

static int stub_GetBitstreamBufferInfo(void *d, AVD_DriverBitstreamBufferRequirementInfo *raw) {
    if (!d || !raw) return 5;
    uint8_t *b = (uint8_t *)raw;
    uint32_t func = *(uint32_t *)(b + 0x00);
    uint32_t sub  = *(uint32_t *)(b + 0x04);
    uint32_t is_out = *(uint32_t *)(b + 0x0c);
    uint32_t sz   = *(uint32_t *)(b + 0x10);
    phxva_log("[PhxVA] >>> GetBitstreamBufferInfo(func=0x%x sub=0x%x is_out=%u sz=0x%x)\n",
              func, sub, is_out, sz);
    if (func == 0x20) {
        *(uint32_t *)(b + 0x1c) = 8;
        *(uint32_t *)(b + 0x20) = 8;
        memset(b + 0x24, 0, 16);
        return 0;
    }
    if (func == 1 || func == 2 || func == 0x80) {
        if (is_out == 1) return 1;
        *(uint32_t *)(b + 0x1c) = 0x40;
        *(uint32_t *)(b + 0x20) = 0x80;
        *(uint32_t *)(b + 0x2c) = 0;
        *(uint32_t *)(b + 0x30) = 0x80;
        return 0;
    }
    return 1;
}

static int stub_AllocateBitstreamBufferPool(void *d, AVD_DriverBitstreamBufferPoolInfo *raw) {
    PhxDriverState *st = (PhxDriverState *)d;
    Phx_BitstreamPoolInfo *p = (Phx_BitstreamPoolInfo *)raw;
    if (!st || !p || !p->out_ptrs || p->count == 0 || p->count > 32) return 5;
    int slot = (p->pool_type == 5) ? 1 : 0;
    pthread_mutex_lock(&st->lock);
    phxva_log("[PhxVA] >>> AllocateBitstreamBufferPool(type=%u buf_size=0x%x count=%u slot=%d)\n",
              p->pool_type, p->buf_size, p->count, slot);
    for (uint32_t i = 0; i < st->bs_counts[slot]; i++) {
        free(st->bs_pools[slot][i]);
        st->bs_pools[slot][i] = NULL;
    }
    st->bs_counts[slot] = 0;
    st->bs_sizes[slot] = 0;
    size_t sz = p->buf_size ? p->buf_size : 0x200000;
    if (sz > 64u * 1024u * 1024u) {
        pthread_mutex_unlock(&st->lock);
        return 5;
    }
    for (uint32_t i = 0; i < p->count; i++) {
        void *mem = NULL;
        if (posix_memalign(&mem, 4096, sz) != 0 || !mem) {
            for (uint32_t j = 0; j < i; j++) {
                free(st->bs_pools[slot][j]);
                st->bs_pools[slot][j] = NULL;
                p->out_ptrs[j] = NULL;
            }
            pthread_mutex_unlock(&st->lock);
            return 7;
        }
        memset(mem, 0, sz);
        st->bs_pools[slot][i] = mem;
        p->out_ptrs[i] = mem;
    }
    st->bs_counts[slot] = p->count;
    st->bs_sizes[slot] = (uint32_t)sz;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int stub_FreeBitstreamBufferPool(void *d, uint32_t id) {
    PhxDriverState *st = (PhxDriverState *)d;
    phxva_log("[PhxVA] >>> FreeBitstreamBufferPool(id=%u)\n", id);
    if (st && id < 2) {
        pthread_mutex_lock(&st->lock);
        for (uint32_t i = 0; i < st->bs_counts[id]; i++) {
            free(st->bs_pools[id][i]);
            st->bs_pools[id][i] = NULL;
        }
        st->bs_counts[id] = 0;
        pthread_mutex_unlock(&st->lock);
    }
    return 0;
}

static int stub_GetPixelBufferInfo(void *d, AVD_DriverBufferRequirementInfo *raw) {
    Phx_PixelReqInfo *r = (Phx_PixelReqInfo *)raw;
    if (!d || !r) return 5;
    phxva_log("[PhxVA] >>> GetPixelBufferInfo(func=0x%x sub=0x%x is_out=%u %ux%u fourcc=0x%x planes=%u)\n",
              r->func_id, r->sub_id, r->is_output, r->width, r->height, r->fourcc, r->num_planes);
    if (r->num_planes == 2 && r->plane_widths && r->plane_heights && r->plane_strides && r->plane_aligns) {
        uint32_t w = r->width;
        uint32_t h16 = (r->height + 15u) & ~15u;
        uint32_t align = 0x100u; /* VCN 256-byte pitch alignment */
        uint32_t bpp = (r->fourcc == 0x78343230u || r->fourcc == 0x78663230u || r->fourcc == 0x50303130u) ? 2u : 1u;
        uint32_t stride = (w * bpp + align - 1u) & ~(align - 1u);
        r->plane_widths[0]  = w;
        r->plane_widths[1]  = w >> 1;
        r->plane_heights[0] = h16;
        r->plane_heights[1] = h16 >> 1;
        r->plane_strides[0] = stride;
        r->plane_strides[1] = stride;
        r->plane_aligns[0]  = align;
        r->plane_aligns[1]  = align;
        return 0;
    }
    return 1;
}

typedef struct Phx_PixelPoolInfo {
    uint32_t  pool_type; /* +0x00 (0x0e or 0x1b) */
    uint32_t  unk04;     /* +0x04 */
    uint32_t  width;     /* +0x08 */
    uint32_t  height;    /* +0x0c */
    uint32_t  count;     /* +0x10 (1..32) */
    uint32_t  pad14;     /* +0x14 */
    uint64_t *entries;   /* +0x18 (stride 7*8=0x38 bytes; slot [6] at +0x30 is void **out_ptr) */
} Phx_PixelPoolInfo;

static int stub_AllocatePixelBufferPool(void *d, AVD_DriverBufferPoolInfo *raw) {
    PhxDriverState *st = (PhxDriverState *)d;
    Phx_PixelPoolInfo *p = (Phx_PixelPoolInfo *)raw;
    if (!st || !p || !p->entries || p->count == 0 || p->count > 32) return 5;
    if (p->pool_type != 0x0e && p->pool_type != 0x1b) return 5;
    if (p->width > 8192u || p->height > 4320u) return 5;
    pthread_mutex_lock(&st->lock);
    phxva_log("[PhxVA] >>> AllocatePixelBufferPool(type=0x%x %ux%u count=%u entries=%p)\n",
              p->pool_type, p->width, p->height, p->count, (void *)p->entries);
    for (uint32_t i = 0; i < st->px_counts[0]; i++) {
        free(st->px_pools[0][i]);
        st->px_pools[0][i] = NULL;
    }
    st->px_counts[0] = 0;
    size_t sz = (size_t)p->width * (size_t)p->height * 3u; /* covers NV12 (1.5 B/px) & 10-bit P010 (3 B/px) */
    if (sz < 4096) sz = 4096;
    for (uint32_t i = 0; i < p->count; i++) {
        void **out_slot = (void **)p->entries[i * 7 + 6];
        if (!out_slot) {
            for (uint32_t j = 0; j < i; j++) {
                free(st->px_pools[0][j]);
                st->px_pools[0][j] = NULL;
                void **prev_slot = (void **)p->entries[j * 7 + 6];
                if (prev_slot) *prev_slot = NULL;
            }
            pthread_mutex_unlock(&st->lock);
            return 5;
        }
        void *mem = NULL;
        if (posix_memalign(&mem, 4096, sz) != 0 || !mem) {
            for (uint32_t j = 0; j < i; j++) {
                free(st->px_pools[0][j]);
                st->px_pools[0][j] = NULL;
                void **prev_slot = (void **)p->entries[j * 7 + 6];
                if (prev_slot) *prev_slot = NULL;
            }
            pthread_mutex_unlock(&st->lock);
            return 7;
        }
        memset(mem, 0, sz);
        st->px_pools[0][i] = mem;
        *out_slot = mem;
    }
    st->px_counts[0] = p->count;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int stub_FreePixelBufferPool(void *d, uint32_t id) {
    PhxDriverState *st = (PhxDriverState *)d;
    phxva_log("[PhxVA] >>> FreePixelBufferPool(d=%p, id=%u)\n", d, id);
    if (st) {
        pthread_mutex_lock(&st->lock);
        for (uint32_t i = 0; i < st->px_counts[0]; i++) {
            free(st->px_pools[0][i]);
            st->px_pools[0][i] = NULL;
        }
        st->px_counts[0] = 0;
        pthread_mutex_unlock(&st->lock);
    }
    return 0;
}

typedef struct Phx_CmdInfo {
    uint32_t  func_id;          /* +0x00 (1=Dec, 2=PP, 0x10=CSC, 0x20=Enc, 0x80=Dec2) */
    uint32_t  pad04;            /* +0x04 */
    uint64_t  sub_id;           /* +0x08 (0x8=H264, 0x400/0x800=HEVC/Enc, etc.) */
    uint64_t  hw_id;            /* +0x10 */
    void     *ctx_handle;       /* +0x18 */
    void     *cmd_params;       /* +0x20 */
    void     *dep_cmd;          /* +0x28 */
    void     *out_surface_desc; /* +0x30 (H.264: *(desc+0x20)+0x10 -> IOSurfaceRef) */
} Phx_CmdInfo;

typedef struct Phx_QueryItem {
    void     *refcon;     /* +0x00 */
    uint32_t  pad08;      /* +0x08 */
    uint32_t  wait_flag;  /* +0x0c (0=poll, nonzero=wait) */
    uint32_t  status;     /* +0x10 (1=done, 2=busy, 3=err) */
    uint32_t  extra;      /* +0x14 */
} Phx_QueryItem;

typedef struct Phx_QueryList {
    uint32_t       count; /* +0x00 */
    uint32_t       pad04; /* +0x04 */
    Phx_QueryItem *items; /* +0x08 (stride 0x18) */
} Phx_QueryList;

typedef struct Phx_ContextParamItem {
    uint32_t  func_id;    /* +0x00 */
    uint32_t  pad04;      /* +0x04 */
    uint64_t  sub_id;     /* +0x08 */
    uint64_t  unk10;      /* +0x10 */
    void     *ctx_handle; /* +0x18 */
    uint32_t  param_id;   /* +0x20 */
    uint32_t  pad24;      /* +0x24 */
    void     *param_val;  /* +0x28 */
} Phx_ContextParamItem;

typedef struct Phx_ContextParamList {
    uint32_t              count; /* +0x00 */
    uint32_t              pad04; /* +0x04 */
    Phx_ContextParamItem *items; /* +0x08 (stride 0x30) */
} Phx_ContextParamList;

static int stub_ScheduleAVDCommands(void *d, AVD_CmdList *c_raw, AVD_RefConList *r_raw) {
    PhxDriverState *st = (PhxDriverState *)d;
    Phx_CmdList *c = (Phx_CmdList *)c_raw;
    Phx_RefConList *r = (Phx_RefConList *)r_raw;
    phxva_log("[PhxVA] >>> ScheduleAVDCommands HIT! count=%u ref_count=%u\n",
              c ? c->count : 0, r ? r->count : 0);
    if (!st || !c || !r || !c->cmds || !r->refcons || c->count != r->count || c->count > 64u) return 5;

    pthread_mutex_lock(&st->lock);
    int handled_decode = 0;
    int err_rc = 0;
    for (uint32_t i = 0; i < c->count; i++) {
        Phx_CmdInfo *ci = (Phx_CmdInfo *)c->cmds[i];
        if (!ci) continue;
        phxva_log("[PhxVA]   Cmd[%u]: func=0x%x sub=0x%llx ctx=%p params=%p dep=%p out_desc=%p\n",
                  i, ci->func_id, (unsigned long long)ci->sub_id,
                  ci->ctx_handle, ci->cmd_params, ci->dep_cmd, ci->out_surface_desc);

        if (ci->func_id == 0x1 && ci->sub_id == 0x8) {
            if (ensure_vcn_open_locked(st) != 0) { err_rc = 5; break; }
            IOSurfaceRef surf = NULL;
            if (ci->out_surface_desc) {
                void *wrap = *(void **)((uint8_t *)ci->out_surface_desc + 0x20);
                if (wrap) surf = *(IOSurfaceRef *)((uint8_t *)wrap + 0x10);
            }
            const uint8_t *bs_buf = NULL;
            uint32_t bs_buf_sz = 0;
            if (ci->cmd_params) {
                uint32_t pool_id = *(const uint32_t *)((const uint8_t *)ci->cmd_params + 0x270);
                uint32_t buf_idx = *(const uint32_t *)((const uint8_t *)ci->cmd_params + 0x274);
                int slot = (pool_id == 5) ? 1 : 0;
                if (buf_idx < st->bs_counts[slot]) {
                    bs_buf = (const uint8_t *)st->bs_pools[slot][buf_idx];
                    bs_buf_sz = st->bs_sizes[slot];
                }
            }
            uint32_t fb_st = 0, fb_err = 0, bs_len = 0;
            int drc = phx_vcn_avc_decode_frame(&st->vcn, &st->avc_sess, ci->cmd_params, bs_buf, bs_buf_sz, surf,
                                               &fb_st, &fb_err, &bs_len);
            if (drc != 0 || fb_err != 0) {
                phxva_err("[PhxVA] H264 VCN decode err rc=%d bs=%u fb_st=0x%x fb_err=0x%x\n",
                          drc, bs_len, fb_st, fb_err);
                if (drc != 0) { err_rc = 5; break; }
            } else {
                phx_vcn_telemetry_ping("DEC", "H.264", st->avc_sess.width, st->avc_sess.height, 8u);
                phxva_log("[PhxVA]   H264 VCN decode OK bs=%u fb_st=0x%x surf=%p\n",
                          bs_len, fb_st, (void *)surf);
            }
            r->refcons[i] = (void *)(uintptr_t)(++st->next_ref_id);
            handled_decode = 1;
        } else if (ci->func_id == 0x1 && ci->sub_id == 0x1000) {
            if (ensure_vcn_open_locked(st) != 0) { err_rc = 5; break; }
            IOSurfaceRef surf = NULL;
            const uint8_t *bs_buf = NULL;
            uint32_t bs_size = 0;
            if (ci->cmd_params) {
                const uint8_t *cp = (const uint8_t *)ci->cmd_params;
                bs_buf  = *(const uint8_t *const *)(cp + 0x00);
                bs_size = (uint32_t)(*(const uint64_t *)(cp + 0x08));
                surf    = *(IOSurfaceRef *)(cp + 0x1250);
                if (!bs_buf && st->bs_counts[0]) bs_buf = (const uint8_t *)st->bs_pools[0][0];
                if (phxva_debug_enabled() && bs_buf && bs_size >= 8) {
                    phxva_log("[PhxVA]   VP9 cmd: bs=%p sz=%u surf=%p bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                              (const void *)bs_buf, bs_size, (void *)surf,
                              bs_buf[0], bs_buf[1], bs_buf[2], bs_buf[3],
                              bs_buf[4], bs_buf[5], bs_buf[6], bs_buf[7]);
                }
            }
            uint32_t fb_st = 0, fb_err = 0;
            int drc = phx_vcn_vp9_decode_raw(&st->vcn, &st->vp9_sess, bs_buf, bs_size, surf, &fb_st, &fb_err);
            if (drc != 0 || fb_err != 0) {
                phxva_err("[PhxVA] VP9 VCN decode err rc=%d bs=%u fb_st=0x%x fb_err=0x%x\n",
                          drc, bs_size, fb_st, fb_err);
                if (drc != 0) { err_rc = 5; break; }
            } else {
                uint32_t vw = surf ? (uint32_t)IOSurfaceGetWidth(surf) : st->vp9_sess.max_w;
                uint32_t vh = surf ? (uint32_t)IOSurfaceGetHeight(surf) : st->vp9_sess.max_h;
                phx_vcn_telemetry_ping("DEC", "VP9", vw, vh, st->vp9_sess.bit_depth);
                phxva_log("[PhxVA]   VP9 VCN decode OK bs=%u fb_st=0x%x surf=%p\n",
                          bs_size, fb_st, (void *)surf);
            }
            r->refcons[i] = (void *)(uintptr_t)(++st->next_ref_id);
            handled_decode = 1;
        } else if (ci->func_id == 0x1 && (ci->sub_id == 0x800 || ci->sub_id == 0x400)) {
            if (ensure_vcn_open_locked(st) != 0) { err_rc = 5; break; }
            IOSurfaceRef surf = NULL;
            const uint8_t *bs_buf = NULL;
            uint32_t bs_buf_sz = 0;
            if (ci->cmd_params) {
                const uint8_t *cp = (const uint8_t *)ci->cmd_params;
                surf = *(IOSurfaceRef *)(cp + (ci->sub_id == 0x800 ? 0x10 : 0x00));
                const uint8_t *slices = *(const uint8_t *const *)(cp + 0x30);
                uint32_t buf_idx = slices ? *(const uint32_t *)(slices + 0x08) : 0u;
                if (buf_idx < st->bs_counts[0]) {
                    bs_buf = (const uint8_t *)st->bs_pools[0][buf_idx];
                    bs_buf_sz = st->bs_sizes[0];
                }
            }
            uint32_t fb_st = 0, fb_err = 0, bs_len = 0;
            int drc = phx_vcn_hevc_decode_frame(&st->vcn, &st->hevc_sess, ci->cmd_params, bs_buf, bs_buf_sz, surf,
                                                &fb_st, &fb_err, &bs_len);
            if (drc != 0 || fb_err != 0) {
                phxva_err("[PhxVA] HEVC VCN decode err rc=%d bs=%u fb_st=0x%x fb_err=0x%x\n",
                          drc, bs_len, fb_st, fb_err);
                if (drc != 0) { err_rc = 5; break; }
            } else {
                phx_vcn_telemetry_ping("DEC", "HEVC", st->hevc_sess.width, st->hevc_sess.height, st->hevc_sess.bit_depth);
                phxva_log("[PhxVA]   HEVC VCN decode OK bs=%u fb_st=0x%x surf=%p\n",
                          bs_len, fb_st, (void *)surf);
            }
            r->refcons[i] = (void *)(uintptr_t)(++st->next_ref_id);
            handled_decode = 1;
        } else if (ci->func_id == 0x20 && (ci->sub_id == 0x20 || ci->sub_id == 0x800)) {
            if (ensure_vcn_open_locked(st) != 0) { err_rc = 5; break; }
            uint8_t *bs_buf = NULL;
            uint32_t bs_buf_sz = 0;
            if (ci->cmd_params) {
                uint32_t pool_id = *(const uint32_t *)((const uint8_t *)ci->cmd_params + 0x00);
                uint32_t buf_idx = *(const uint32_t *)((const uint8_t *)ci->cmd_params + 0x04);
                int slot = (pool_id == 5) ? 1 : 0;
                if (buf_idx < st->bs_counts[slot]) {
                    bs_buf = (uint8_t *)st->bs_pools[slot][buf_idx];
                    bs_buf_sz = st->bs_sizes[slot];
                }
            }
            uint32_t enc_bytes = 0, fb_st = 0;
            int erc = phx_vcn_avc_enc_frame(&st->vcn, &st->avc_enc_sess, ci->cmd_params,
                                            bs_buf, bs_buf_sz, &enc_bytes, &fb_st);
            if (erc != 0) {
                phxva_err("[PhxVA] H264 VCN encode err rc=%d enc_bytes=%u fb_st=0x%x\n",
                          erc, enc_bytes, fb_st);
                err_rc = 5;
                break;
            } else {
                phx_vcn_telemetry_ping("ENC", "H.264", st->avc_enc_sess.width, st->avc_enc_sess.height, 8u);
                const uint8_t *cp = (const uint8_t *)ci->cmd_params;
                const uint8_t *pps = cp ? *(const uint8_t *const *)(cp + 0x2f8) : NULL;
                const uint8_t *const *sa = cp ? *(const uint8_t *const *const *)(cp + 0x318) : NULL;
                const uint8_t *sh = sa ? sa[0] : NULL;
                const uint32_t *rcp = cp ? *(const uint32_t *const *)(cp + 0x328) : NULL;
                const uint8_t *nh = cp ? *(const uint8_t *const *)(cp + 0x310) : NULL;
                phxva_log("[PhxVA]   H264 VCN encode OK bytes=%u fb_st=0x%x wptr=%u cur_slot=%u st=%u fn=%u poc=%d qp=%u nal=%u/%u cidc=%u dblk=%u/%u/%d/%d\n",
                          enc_bytes, fb_st, st->avc_enc_sess.ext_ring_wptr,
                          cp ? *(const uint32_t *)(cp + 0x2c) : 99u,
                          sh ? *(const uint32_t *)(sh + 0x08) : 99u,
                          sh ? *(const uint32_t *)(sh + 0x10) : 99u,
                          cp ? *(const int32_t *)(cp + 0x18) : 0,
                          rcp ? rcp[4] : 99u,
                          nh ? *(const uint32_t *)(nh + 0x08) : 99u,
                          nh ? *(const uint32_t *)(nh + 0x0c) : 99u,
                          sh ? *(const uint32_t *)(sh + 0xdf0) : 99u,
                          pps ? *(const uint32_t *)(pps + 0xac) : 99u,
                          sh ? *(const uint32_t *)(sh + 0xe00) : 99u,
                          sh ? *(const int32_t *)(sh + 0xe04) : 0,
                          sh ? *(const int32_t *)(sh + 0xe08) : 0);
            }
            r->refcons[i] = (void *)(uintptr_t)(++st->next_ref_id);
            handled_decode = 1;
        } else if (ci->func_id == 0x20 && ci->sub_id == 0x1000) {
            if (ensure_vcn_open_locked(st) != 0) { err_rc = 5; break; }
            uint8_t *bs_buf = NULL;
            uint32_t bs_buf_sz = 0;
            if (ci->cmd_params) {
                uint32_t pool_id = *(const uint32_t *)((const uint8_t *)ci->cmd_params + 0x398);
                uint32_t buf_idx = *(const uint32_t *)((const uint8_t *)ci->cmd_params + 0x39c);
                int slot = (pool_id == 5) ? 1 : 0;
                if (buf_idx < st->bs_counts[slot]) {
                    bs_buf = (uint8_t *)st->bs_pools[slot][buf_idx];
                    bs_buf_sz = st->bs_sizes[slot];
                }
            }
            uint32_t enc_bytes = 0, fb_st = 0;
            int erc = phx_vcn_hevc_enc_frame(&st->vcn, &st->hevc_enc_sess, ci->cmd_params,
                                             bs_buf, bs_buf_sz, &enc_bytes, &fb_st);
            if (erc != 0) {
                phxva_err("[PhxVA] HEVC VCN encode err rc=%d enc_bytes=%u fb_st=0x%x\n",
                          erc, enc_bytes, fb_st);
                err_rc = 5;
                break;
            } else {
                phx_vcn_telemetry_ping("ENC", "HEVC", st->hevc_enc_sess.width, st->hevc_enc_sess.height,
                                       st->hevc_enc_sess.bit_depth_minus8 ? 10u : 8u);
                const uint8_t *cp = (const uint8_t *)ci->cmd_params;
                const uint8_t *sh = cp ? *(const uint8_t *const *)(cp + 0x350) : NULL;
                const uint8_t *qpi = cp ? *(const uint8_t *const *)(cp + 0x3b0) : NULL;
                phxva_log("[PhxVA]   HEVC VCN encode OK bytes=%u fb_st=0x%x wptr=%u rec=%u ref=0x%x nal=%u st=%u poc=%u qp=%u\n",
                          enc_bytes, fb_st, st->hevc_enc_sess.ext_ring_wptr,
                          cp ? *(const uint32_t *)(cp + 0x380) : 99u,
                          cp ? *(const uint32_t *)(cp + 0x18) : 0xFFFFFFFFu,
                          cp ? *(const uint32_t *)(cp + 0x33c) : 99u,
                          sh ? *(const uint32_t *)(sh + 0x14) : 99u,
                          sh ? *(const uint32_t *)(sh + 0x20) : 0u,
                          qpi ? *(const uint32_t *)(qpi + 0x10) : 99u);
            }
            r->refcons[i] = (void *)(uintptr_t)(++st->next_ref_id);
            handled_decode = 1;
        }
    }
    pthread_mutex_unlock(&st->lock);
    if (err_rc != 0) return err_rc;
    return handled_decode ? 0 : 5;
}

static int stub_QueryAVDCommandStatus(void *d, AVD_QueryList *q_raw) {
    (void)d;
    Phx_QueryList *q = (Phx_QueryList *)q_raw;
    if (!q || !q->items) return 5;
    for (uint32_t i = 0; i < q->count; i++) {
        Phx_QueryItem *it = &q->items[i];
        phxva_log("[PhxVA] >>> QueryAVDCommandStatus[%u]: refcon=%p wait=%u -> DONE (status=1)\n",
                  i, it->refcon, it->wait_flag);
        it->status = 1; /* DONE */
        it->extra  = 0;
    }
    return 0;
}

static int stub_SetContextParameter(void *d, AVD_ContextParamList *p_raw) {
    PhxDriverState *st = (PhxDriverState *)d;
    Phx_ContextParamList *pl = (Phx_ContextParamList *)p_raw;
    phxva_log("[PhxVA] >>> SetContextParameter(d=%p, count=%u)\n", d, pl ? pl->count : 0);
    if (pl && pl->items) {
        if (st) pthread_mutex_lock(&st->lock);
        for (uint32_t i = 0; i < pl->count && i < 8; i++) {
            Phx_ContextParamItem *it = &pl->items[i];
            phxva_log("[PhxVA]   SetCtxParam[%u]: func=0x%x sub=0x%llx ctx=%p param_id=0x%x val=%p\n",
                      i, it->func_id, (unsigned long long)it->sub_id,
                      it->ctx_handle, it->param_id, it->param_val);
            if (st && it->func_id == 0x20 && it->sub_id == 0x1000 && it->param_id == 8 && it->param_val) {
                const uint32_t *u = (const uint32_t *)it->param_val;
                st->hevc_enc_sess.stats_compact_flag = (u[0] != 0u) ? 1u : 0u;
                st->hevc_enc_sess.emit_aud_flag      = (u[1] != 0u) ? 1u : 0u;
                phxva_log("[PhxVA]   HEVC SetCtxParam[8]: compact_stats=%u emit_aud=%u\n",
                          st->hevc_enc_sess.stats_compact_flag, st->hevc_enc_sess.emit_aud_flag);
            }
            if (it->param_val) {
                char tag[64];
                snprintf(tag, sizeof(tag), "SetCtxParam[%u].val", i);
                log_hex_line(tag, it->param_val, 8);
            }
        }
        if (st) pthread_mutex_unlock(&st->lock);
    }
    return 0;
}

static int stub_GetContextParameter(void *d, AVD_ContextParamList *p_raw) {
    Phx_ContextParamList *pl = (Phx_ContextParamList *)p_raw;
    phxva_log("[PhxVA] >>> GetContextParameter(d=%p, count=%u)\n", d, pl ? pl->count : 0);
    if (pl && pl->items) {
        for (uint32_t i = 0; i < pl->count && i < 8; i++) {
            Phx_ContextParamItem *it = &pl->items[i];
            phxva_log("[PhxVA]   GetCtxParam[%u]: func=0x%x sub=0x%llx ctx=%p param_id=0x%x val=%p\n",
                      i, it->func_id, (unsigned long long)it->sub_id,
                      it->ctx_handle, it->param_id, it->param_val);
        }
    }
    return 1;
}

static int stub_SetDriverParameter(void *d, AVD_DriverParamList *p) {
    phxva_log("[PhxVA] >>> SetDriverParameter(d=%p, p=%p)\n", d, (void *)p);
    log_hex_line("SetDriverParam", p, 12);
    return 0;
}

static int stub_GetDriverParameter(void *d, AVD_DriverParamList *raw) {
    (void)d;
    Phx_DriverParamList *pl = (Phx_DriverParamList *)raw;
    if (!pl || !pl->items) return 5;
    for (uint32_t i = 0; i < pl->count; i++) {
        uint32_t id = pl->items[i].id;
        phxva_log("[PhxVA] >>> GetDriverParameter[%u]: id=0x%x val=%p\n", i, id, pl->items[i].val);
        if (id == 0x0e) {
            pl->items[i].val = &g_cap_hdr;
        } else if (id == 0x0c) {
            return 1; /* AMDRadeonVADriver2 returns 1 for id 0x0c */
        } else {
            return 1;
        }
    }
    return 0;
}

__attribute__((constructor))
static void phxva_ctor(void) {
    phxva_log("[PhxVA] dlopen constructor HIT! pid=%d\n", (int)getpid());
}

static int stub_is_enabled(void) {
    /* Global instant kill-switch */
    if (access("/Library/GPUBundles/phxva-off", R_OK) == 0) return 0;
    const char *en = getenv("PHXVA_ENABLE_STUB");
    if (en && en[0] == '1') return 1;
    if (access("/Library/GPUBundles/phxva-stub-on", R_OK) == 0) return 1;

    /* Auto-enable when VCN 4.0.2 is active in PhxBringup */
    int v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname("debug.phxvcn", &v, &sz, NULL, 0) == 0) {
        phxva_log("[PhxVA] sysctl debug.phxvcn=%d\n", v);
        return (v == 1) ? 1 : 0;
    }

    /* Seatbelt fallback (if debug.* sysctl is denied in XPC sandbox): probe live PHXN_INFO_VCN & close immediately */
    int saved_errno = errno;
    PhxVcnClient tmp;
    int ok = 0;
    if (phx_vcn_open(&tmp) == 0) {
        ok = (tmp.info_flags & PHXN_INFO_VCN) ? 1 : 0;
        phx_vcn_close(&tmp);
    }
    phxva_log("[PhxVA] sysctl denied (errno=%d), live VCN probe -> ready=%d\n", saved_errno, ok);
    return ok;
}

__attribute__((visibility("default")))
int AVD_CreateAVDAccelerator(AVDAccelerator **out_accel, const void *arg2, AVD_AcceleratorInfo *out_info) {
    phxva_log("[PhxVA] AVD_CreateAVDAccelerator HIT! out=%p arg2=%p out_info=%p\n",
              (void *)out_accel, arg2, (void *)out_info);
    if (out_accel) *out_accel = NULL;
    if (!stub_is_enabled()) {
        phxva_log("[PhxVA] stub off -> returning 5 safely\n");
        return 5;
    }
    if (!out_accel || !arg2 || !out_info) return 5;
    phxva_init_capability();

    AVDAccelerator *acc = (AVDAccelerator *)calloc(1, sizeof(AVDAccelerator));
    if (!acc) return 1;

    acc->private_ctx                = &g_cap_hdr;
    acc->CreateDriver               = stub_CreateDriver;
    acc->DeleteDriver               = stub_DeleteDriver;
    acc->CreateContexts             = stub_CreateContexts;
    acc->DeleteContexts             = stub_DeleteContexts;
    acc->GetBitstreamBufferInfo     = stub_GetBitstreamBufferInfo;
    acc->AllocateBitstreamBufferPool= stub_AllocateBitstreamBufferPool;
    acc->FreeBitstreamBufferPool    = stub_FreeBitstreamBufferPool;
    acc->GetPixelBufferInfo         = stub_GetPixelBufferInfo;
    acc->AllocatePixelBufferPool    = stub_AllocatePixelBufferPool;
    acc->FreePixelBufferPool        = stub_FreePixelBufferPool;
    acc->ScheduleAVDCommands        = stub_ScheduleAVDCommands;
    acc->QueryAVDCommandStatus      = stub_QueryAVDCommandStatus;
    acc->SetContextParameter        = stub_SetContextParameter;
    acc->GetContextParameter        = stub_GetContextParameter;
    acc->SetDriverParameter         = stub_SetDriverParameter;
    acc->GetDriverParameter         = stub_GetDriverParameter;

    out_info->renderer_id    = 0x01020002;
    out_info->reserved_04    = 0;
    out_info->capability_ptr = &g_cap_hdr;
    out_info->version        = 1;
    out_info->reserved_18    = 0;
    memcpy(out_info->driver_name, "ATIAVDVADriver ", 16);

    *out_accel = acc;
    phxva_log("[PhxVA] Returned valid AvdCapability (%u engines, %u funcs) + 16-slot vtable @ %p\n",
              g_cap_hdr.num_engines, g_cap_hdr.num_functions, (void *)acc);
    return 0;
}

__attribute__((visibility("default")))
int AVD_DestroyAVDAccelerator(AVDAccelerator *accel) {
    phxva_log("[PhxVA] AVD_DestroyAVDAccelerator HIT! accel=%p\n", (void *)accel);
    free(accel);
    return 0;
}
