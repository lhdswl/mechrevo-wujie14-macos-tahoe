#ifndef PHX_VCN_CLIENT_H
#define PHX_VCN_CLIENT_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/time.h>
#include <pthread.h>
#include <notify.h>
#include <IOKit/IOKitLib.h>

/* Minimal self-contained PhxBringup N48N UserClient ABI (matching PhxNativeABI.h build 47) */
#define PHXN_UC_TYPE              0x4E34384Eu /* 'N48N' */
#define PHXN_ABI_VERSION          1u
#define PHXN_HELLO_F_MINOR        (1u << 8)
#define PHXN_INFO_VCN             (1u << 3)

#define PHXN_SEL_HELLO            0u
#define PHXN_SEL_QUERYINFO        1u
#define PHXN_SEL_BOCREATE         3u
#define PHXN_SEL_BOFREE           4u
#define PHXN_SEL_GEMVA            5u
#define PHXN_SEL_CTX              6u
#define PHXN_SEL_SUBMIT           7u
#define PHXN_SEL_WAITSEQ          8u
#define PHXN_SEL_BOIMPORTHOST     21u
/* Proxy selector remaps when opened through NMXAccel inside sandbox */
#define PHXN_SEL_PROXY_BOCREATE   15u
#define PHXN_SEL_PROXY_BOIMPORT   16u

#define PHX_AMDGPU_GEM_DOMAIN_GTT                0x2u
#define PHX_AMDGPU_GEM_DOMAIN_VRAM               0x4u
#define PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQ     (1u << 0)
#define PHX_AMDGPU_VA_OP_MAP                     1u
#define PHX_AMDGPU_VA_OP_UNMAP                   2u
#define PHX_AMDGPU_VM_PAGE_READABLE              (1u << 0)
#define PHX_AMDGPU_VM_PAGE_WRITEABLE             (1u << 1)
#define PHX_AMDGPU_VM_PAGE_EXECUTABLE            (1u << 2)
#define PHX_AMDGPU_VM_PAGE_EXEC_PHX              (1u << 3) /* PHX_AMDGPU_VM_PAGE_EXECUTABLE in PhxNativeABI.h */
#define PHX_AMDGPU_CTX_OP_ALLOC_CTX              1u
#define PHX_AMDGPU_CTX_OP_FREE_CTX               2u
#define PHX_AMDGPU_HW_IP_VCN_ENC                 7u

typedef struct phxn_gem_create_in {
    uint64_t bo_size, alignment, domains, domain_flags;
} phxn_gem_create_in;

typedef struct phxn_gem_va {
    uint32_t handle, _pad, operation, flags;
    uint64_t va_address, offset_in_bo, map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out, num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
} phxn_gem_va;

typedef struct phxn_ctx {
    uint32_t op, flags, ctx_id;
    int32_t  priority;
} phxn_ctx;

typedef struct phxn_cs_ib {
    uint32_t _pad, flags;
    uint64_t va_start;
    uint32_t ib_bytes, ip_type, ip_instance, ring;
} phxn_cs_ib;

typedef struct phxn_cs_in {
    uint32_t abi, ctx_id, num_ibs, flags;
    uint32_t fence_handle, fence_offset;
    uint64_t reserved;
} phxn_cs_in;

typedef struct phxn_info {
    uint32_t abi_version, kext_build, flags, vmid;
    uint32_t gb_addr_config, gc_version, ring_size_dw, max_ibs;
    uint64_t vram_vis_total, vram_vis_free;
    uint64_t vram_hi_total, vram_hi_free;
    uint64_t gtt_cap, gtt_used, gtt_max_bo;
    uint64_t pt_cap, pt_used;
    uint64_t seq_emitted, seq_retired;
    uint64_t va_low_first, va_low_last;
    uint64_t va_high_first, va_high_last;
    uint32_t max_bos, fence_slots;
    uint32_t reserved[8];
} phxn_info;

typedef struct PhxVcnBo {
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    void    *cpu_ptr;
} PhxVcnBo;

typedef struct PhxVcnClient {
    io_connect_t conn;
    bool         proxy;
    uint32_t     kext_build;
    uint32_t     info_flags;
    uint32_t     ctx_id;
    uint64_t     base_va;
    uint64_t     next_va;
    uint32_t     live_bos;
} PhxVcnClient;

static inline kern_return_t phx_vcn_call(PhxVcnClient *c, uint32_t sel,
                                         const uint64_t *sin, uint32_t nsin,
                                         const void *stin, size_t stinsz,
                                         uint64_t *sout, uint32_t *nsout,
                                         void *stout, size_t *stoutsz) {
    if (c->proxy) {
        if (sel == PHXN_SEL_BOCREATE) sel = PHXN_SEL_PROXY_BOCREATE;
        else if (sel == PHXN_SEL_BOIMPORTHOST) sel = PHXN_SEL_PROXY_BOIMPORT;
    }
    return IOConnectCallMethod(c->conn, sel, sin, nsin, stin, stinsz,
                               sout, nsout, stout, stoutsz);
}

static inline uint32_t phx_vcn_alloc_stream_handle(void) {
    static volatile uint32_t s_handle_seq = 0;
    uint32_t cnt = __atomic_add_fetch(&s_handle_seq, 1u, __ATOMIC_RELAXED);
    uint32_t pid = (uint32_t)getpid();
    uint32_t rev = 0u;
    for (int i = 0; i < 32; i++) {
        rev |= ((pid >> i) & 1u) << (31 - i);
    }
    uint32_t h = rev ^ cnt;
    /* Guarantee non-zero and never collide with 1 (vcn_up IB test) or small fixed IDs */
    if ((h & 0xFFFF8000u) == 0u) h |= 0x80000000u;
    return h;
}

static inline uint64_t phx_vcn_initial_va(void) {
    static volatile uint32_t s_va_slot = 0;
    uint32_t cnt = __atomic_add_fetch(&s_va_slot, 1u, __ATOMIC_RELAXED);
    uint32_t pid = (uint32_t)getpid();
    uint32_t slot = ((pid * 37u) ^ (cnt * 13u)) & 0xFFu;
    /* Unique 1 GiB-aligned base VA per client in [4 GiB .. 260 GiB] (within 40-bit VA, exact L30 boundary) */
    return 0x100000000ULL + ((uint64_t)(slot + 1u) << 30);
}

static inline int phx_vcn_open(PhxVcnClient *c) {
    memset(c, 0, sizeof(*c));
    c->base_va = phx_vcn_initial_va();
    c->next_va = c->base_va;
    kern_return_t kr = KERN_FAILURE;
    io_connect_t conn = 0;

    /* Try direct PhxBringup first */
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (svc) {
        kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &conn);
        IOObjectRelease(svc);
    }
    /* Sandbox fallback: reach PhxBringup through NMXAccel proxy */
    if (kr != KERN_SUCCESS) {
        io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
        if (acc) {
            kr = IOServiceOpen(acc, mach_task_self(), PHXN_UC_TYPE, &conn);
            IOObjectRelease(acc);
            if (kr == KERN_SUCCESS) c->proxy = true;
        }
    }
    if (kr != KERN_SUCCESS || !conn) return -1;
    c->conn = conn;

    /* HELLO */
    uint64_t h_in[2] = { PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR };
    uint64_t h_out[4] = { 0 };
    uint32_t h_nout = 4;
    kr = phx_vcn_call(c, PHXN_SEL_HELLO, h_in, 2, NULL, 0, h_out, &h_nout, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(c->conn);
        c->conn = 0;
        return -2;
    }
    c->kext_build = (uint32_t)h_out[1];

    /* QUERYINFO */
    phxn_info info;
    size_t isz = sizeof(info);
    memset(&info, 0, sizeof(info));
    kr = phx_vcn_call(c, PHXN_SEL_QUERYINFO, NULL, 0, NULL, 0, NULL, NULL, &info, &isz);
    if (kr == KERN_SUCCESS) {
        c->info_flags = info.flags;
    }

    /* ALLOC CTX */
    phxn_ctx cin = { PHX_AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, 0 };
    phxn_ctx cout;
    size_t csz = sizeof(cout);
    memset(&cout, 0, sizeof(cout));
    kr = phx_vcn_call(c, PHXN_SEL_CTX, NULL, 0, &cin, sizeof(cin), NULL, NULL, &cout, &csz);
    if (kr != KERN_SUCCESS || cout.op == 0) {
        IOServiceClose(c->conn);
        c->conn = 0;
        return -3;
    }
    c->ctx_id = cout.op;
    return 0;
}

static inline void phx_vcn_close(PhxVcnClient *c) {
    if (!c || !c->conn) return;
    if (c->ctx_id) {
        phxn_ctx cin = { PHX_AMDGPU_CTX_OP_FREE_CTX, 0, c->ctx_id, 0 };
        phxn_ctx cout;
        size_t csz = sizeof(cout);
        phx_vcn_call(c, PHXN_SEL_CTX, NULL, 0, &cin, sizeof(cin), NULL, NULL, &cout, &csz);
        c->ctx_id = 0;
    }
    IOServiceClose(c->conn);
    c->conn = 0;
}

static inline int phx_vcn_bo_alloc(PhxVcnClient *c, uint64_t size, PhxVcnBo *bo) {
    if (!bo) return -1;
    memset(bo, 0, sizeof(*bo));
    if (!c || !c->conn || size == 0 || size > (UINT64_MAX - 0xFFFFULL)) return -1;
    size = (size + 4095ULL) & ~4095ULL;
    uint64_t va_stride = (size + 0xFFFFULL) & ~0xFFFFULL;
    if (c->next_va > UINT64_MAX - va_stride) return -1;
    phxn_gem_create_in cin = {
        .bo_size = size,
        .alignment = 4096,
        .domains = PHX_AMDGPU_GEM_DOMAIN_GTT,
        .domain_flags = PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQ,
    };
    uint64_t sout[4] = { 0 };
    uint32_t nsout = 4;
    kern_return_t kr = phx_vcn_call(c, PHXN_SEL_BOCREATE, NULL, 0, &cin, sizeof(cin), sout, &nsout, NULL, NULL);
    if (kr != KERN_SUCCESS || sout[0] == 0) return -1;
    bo->handle = (uint32_t)sout[0];
    bo->size = size;

    mach_vm_address_t addr = 0;
    mach_vm_size_t msz = 0;
    kr = IOConnectMapMemory64(c->conn, bo->handle, mach_task_self(), &addr, &msz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || !addr) {
        uint64_t fin[1] = { bo->handle };
        phx_vcn_call(c, PHXN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
        bo->handle = 0;
        return -2;
    }
    bo->cpu_ptr = (void *)(uintptr_t)addr;

    uint64_t va = c->next_va;
    phxn_gem_va gv;
    memset(&gv, 0, sizeof(gv));
    gv.handle = bo->handle;
    gv.operation = PHX_AMDGPU_VA_OP_MAP;
    gv.flags = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE | PHX_AMDGPU_VM_PAGE_EXEC_PHX;
    gv.va_address = va;
    gv.offset_in_bo = 0;
    gv.map_size = size;
    kr = phx_vcn_call(c, PHXN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        IOConnectUnmapMemory64(c->conn, bo->handle, mach_task_self(), addr);
        uint64_t fin[1] = { bo->handle };
        phx_vcn_call(c, PHXN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
        memset(bo, 0, sizeof(*bo));
        return -3;
    }
    c->next_va = va + va_stride;
    c->live_bos++;
    bo->gpu_va = va;
    return 0;
}

static inline void phx_vcn_bo_free(PhxVcnClient *c, PhxVcnBo *bo) {
    if (!c || !c->conn || !bo || !bo->handle) return;
    if (bo->gpu_va) {
        phxn_gem_va gv;
        memset(&gv, 0, sizeof(gv));
        gv.handle = bo->handle;
        gv.operation = PHX_AMDGPU_VA_OP_UNMAP;
        gv.va_address = bo->gpu_va;
        gv.map_size = bo->size;
        phx_vcn_call(c, PHXN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
    }
    if (bo->cpu_ptr) {
        IOConnectUnmapMemory64(c->conn, bo->handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)bo->cpu_ptr);
    }
    uint64_t fin[1] = { bo->handle };
    phx_vcn_call(c, PHXN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
    if (c->live_bos > 0) c->live_bos--;
    if (c->live_bos == 0 && c->base_va) c->next_va = c->base_va;
    memset(bo, 0, sizeof(*bo));
}

static inline int phx_vcn_submit_and_wait(PhxVcnClient *c, uint64_t ib_va, uint32_t ib_bytes, uint64_t *seq_out) {
    struct {
        phxn_cs_in hdr;
        phxn_cs_ib ib;
    } pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.abi = PHXN_ABI_VERSION;
    pkt.hdr.ctx_id = c->ctx_id;
    pkt.hdr.num_ibs = 1;
    pkt.ib.va_start = ib_va;
    pkt.ib.ib_bytes = ib_bytes;
    pkt.ib.ip_type = PHX_AMDGPU_HW_IP_VCN_ENC;

    uint64_t seq = 0;
    uint32_t nsout = 1;
    kern_return_t kr = phx_vcn_call(c, PHXN_SEL_SUBMIT, NULL, 0, &pkt, sizeof(pkt), &seq, &nsout, NULL, NULL);
    if (kr != KERN_SUCCESS) return (int)kr;
    if (seq_out) *seq_out = seq;

    uint64_t win[3] = { seq, 1500000000ULL, 0 }; /* 1.5s timeout */
    uint64_t wout[3] = { 0 };
    uint32_t nwout = 3;
    kr = phx_vcn_call(c, PHXN_SEL_WAITSEQ, win, 3, NULL, 0, wout, &nwout, NULL, NULL);
    if (kr != KERN_SUCCESS) return (int)kr;
    if (nwout >= 1 && wout[0] != 0) return (int)kIOReturnTimeout;
    return 0;
}

static inline void phx_vcn_build_dec_ib(uint32_t *ib, uint64_t msg_va) {
    const uint32_t pack = 33 + 4 + 2; /* 39 dwords */
    ib[0] = 0x10;
    ib[1] = 0x30000002u; /* single queue checksum */
    ib[2] = 0;
    ib[3] = pack;
    ib[4] = 0x10;
    ib[5] = 0x30000001u; /* engine info */
    ib[6] = 0x3u;        /* decode engine */
    ib[7] = pack * 4;
    ib[8] = 33 * 4 + 8;
    ib[9] = 0x1u;        /* AMDGPU_VCN_IB_FLAG_DECODE_BUFFER */
    memset(&ib[10], 0, 33 * sizeof(uint32_t));
    ib[10] = 0x1u;       /* AMDGPU_VCN_CMD_FLAG_MSG_BUFFER */
    ib[11] = (uint32_t)(msg_va >> 32);
    ib[12] = (uint32_t)(msg_va & 0xFFFFFFFFu);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < pack; i++) sum += ib[4 + i];
    ib[2] = sum;
}

/* Smoke test: submit VCN 4.0.2 decode CREATE + DESTROY session IBs through GPUVM */
static inline int phx_vcn_smoke_test(PhxVcnClient *c, uint64_t *seq1_out, uint64_t *seq2_out) {
    if (!c || !c->conn || !(c->info_flags & PHXN_INFO_VCN)) return -10;
    PhxVcnBo bo;
    if (phx_vcn_bo_alloc(c, 16384, &bo) != 0) return -11;
    memset(bo.cpu_ptr, 0, 16384);

    /* Layout in 16 KiB BO: +0x0000 IB_CREATE, +0x1000 IB_DESTROY, +0x2000 MSG_CREATE, +0x3000 MSG_DESTROY */
    uint8_t *base = (uint8_t *)bo.cpu_ptr;
    uint32_t *msg_c = (uint32_t *)(base + 0x2000);
    uint32_t *msg_d = (uint32_t *)(base + 0x3000);
    uint32_t sh = phx_vcn_alloc_stream_handle();
    uint32_t c_tpl[14] = {
        0x28, 0x38, 0x1, 0x0, sh, 0x0, 0x1, 0x28, 0x10, 0x0, 0x7, 0x0, 0x780, 0x440
    };
    uint32_t d_tpl[6] = {
        0x28, 0x18, 0x0, 0x2, sh, 0x0
    };
    memcpy(msg_c, c_tpl, sizeof(c_tpl));
    memcpy(msg_d, d_tpl, sizeof(d_tpl));

    phx_vcn_build_dec_ib((uint32_t *)(base + 0x0000), bo.gpu_va + 0x2000);
    phx_vcn_build_dec_ib((uint32_t *)(base + 0x1000), bo.gpu_va + 0x3000);
    __sync_synchronize();

    int r1 = phx_vcn_submit_and_wait(c, bo.gpu_va + 0x0000, 43 * 4, seq1_out);
    int r2 = (r1 == 0) ? phx_vcn_submit_and_wait(c, bo.gpu_va + 0x1000, 43 * 4, seq2_out) : -12;
    phx_vcn_bo_free(c, &bo);
    return (r1 == 0 && r2 == 0) ? 0 : (r1 != 0 ? r1 : r2);
}

/*
 * Lightweight 250ms rate-limited live telemetry heartbeat for WujieBar.app.
 * 1) Publishes a packed 64-bit state via Darwin notify_set_state("com.wujie14.phxvcn.live")
 *    — works even from sandboxed VTDecoderXPCService / VTEncoderXPCService / MediaExtension!
 *    Bit layout:
 *      [3:0]   op (1=DEC, 2=ENC)
 *      [7:4]   codec (1=H.264, 2=HEVC, 3=VP9, 4=AV1)
 *      [11:8]  bit_depth (8 or 10)
 *      [25:12] width (14-bit)
 *      [39:26] height (14-bit)
 *      [63:40] timestamp in 0.25s ticks (mod 2^24)
 * 2) Also writes /Users/Shared/gpu/ctl/vcn-live when permitted (gives exact process name).
 */
static inline void phx_vcn_telemetry_ping(const char *op, const char *codec,
                                          uint32_t w, uint32_t h, uint32_t bd) {
    static uint64_t s_last_ms = 0;
    static int s_notify_tok = -1; /* -1=uninit, -2=init in progress, -3=failed */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t now_ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
    uint64_t prev_ms = __atomic_load_n(&s_last_ms, __ATOMIC_RELAXED);
    if (now_ms < prev_ms + 250ULL) return;
    if (!__atomic_compare_exchange_n(&s_last_ms, &prev_ms, now_ms, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;

    uint64_t op_id = (op && op[0] == 'E') ? 2ULL : 1ULL;
    uint64_t c_id = 0ULL;
    if (codec) {
        if (codec[0] == 'H' && codec[1] == '.')      c_id = 1ULL; /* H.264 */
        else if (codec[0] == 'H' && codec[1] == 'E') c_id = 2ULL; /* HEVC */
        else if (codec[0] == 'V')                    c_id = 3ULL; /* VP9 */
        else if (codec[0] == 'A')                    c_id = 4ULL; /* AV1 */
    }
    uint64_t bd_v = (bd >= 10u) ? 10ULL : 8ULL;
    uint64_t ticks250 = (now_ms / 250ULL) & 0xFFFFFFULL;
    uint64_t packed = (op_id & 0xFULL)
                    | ((c_id & 0xFULL) << 4)
                    | ((bd_v & 0xFULL) << 8)
                    | (((uint64_t)(w & 0x3FFFu)) << 12)
                    | (((uint64_t)(h & 0x3FFFu)) << 26)
                    | (ticks250 << 40);

    int tok = __atomic_load_n(&s_notify_tok, __ATOMIC_ACQUIRE);
    if (tok == -1) {
        int expected = -1;
        if (__atomic_compare_exchange_n(&s_notify_tok, &expected, -2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            int new_tok = -3;
            if (notify_register_check("com.wujie14.phxvcn.live", &new_tok) != NOTIFY_STATUS_OK) new_tok = -3;
            __atomic_store_n(&s_notify_tok, new_tok, __ATOMIC_RELEASE);
            tok = new_tok;
        } else {
            tok = expected;
        }
    }
    if (tok >= 0) {
        (void)notify_set_state(tok, packed);
        (void)notify_post("com.wujie14.phxvcn.live");
    }

    static int s_file_denied = 0;
    if (__atomic_load_n(&s_file_denied, __ATOMIC_ACQUIRE)) return;
    int fd = open("/Users/Shared/gpu/ctl/vcn-live", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        if (errno == EPERM || errno == EACCES || errno == ELOOP) {
            __atomic_store_n(&s_file_denied, 1, __ATOMIC_RELEASE);
        }
        return;
    }
    const char *pname = getprogname();
    if (!pname || !pname[0]) pname = "unknown";
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "ts_ms=%llu op=%s codec=%s w=%u h=%u bd=%u pid=%d proc=%s\n",
                     (unsigned long long)now_ms,
                     op ? op : "DEC",
                     codec ? codec : "VCN",
                     w, h, bd ? bd : 8u, (int)getpid(), pname);
    if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
    close(fd);
}

#endif /* PHX_VCN_CLIENT_H */
