/*
 * test_hw_render.cpp — Live AMD Radeon 780M (GFX11.0.3 / Phoenix) hardware
 *                      graphics rendering to a real macOS IOSurface!
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO Metal framework. ZERO legacy_translator.
 * ZERO legacy_llvm. Links ONLY libz, libSystem, libc++, IOKit, CoreFoundation, IOSurface.
 *
 * Usage:
 *   ./test_hw_render [--stage safe|s1|ctxctl|sh|ctx|ucfg|pps|meta|acq|preamble|s3_nopws|r1_nopws|r2_nopws|r1_only|r2_only] [--low-all]
 *
 * Default (--stage safe) runs atomic non-PWS bisection stages up through both
 * live render tests (RGB gradient triangle + 4-quadrant textured quad), stopping
 * immediately on the first timeout, pixel mismatch, or hang_kills increment.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <sys/sysctl.h>

#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include "ninpia_metal/gfx11_gfx.h"
#include "ninpia_metal/ninpia_gfx_compiler.h"
#include "ninpia_metal/ninpia_planner.h"
#include "ninpia_metal/ninpia_transport.h"

namespace {

constexpr uint32_t kWidth      = 256u;
constexpr uint32_t kHeight     = 256u;
constexpr uint32_t kPitchBytes = kWidth * 4u; /* 1024 B (multiple of 256) */
constexpr uint32_t kClearBGRA  = 0xFF102030u; /* A=FF, R=10, G=20, B=30 */
constexpr uint32_t kAttrRingSz = 1024u * 1024u; /* 1 MiB (64 KiB aligned) */

uint64_t now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

void print_gpu_diag(const char *label) {
    static const char *const kNames[] = {
        "debug.ninpia_vm_diag",
        "debug.ninpia_gcfault_stat",
        "debug.ninpia_hang_stat",
    };
    for (const char *name : kNames) {
        char buf[512] = {};
        size_t sz = sizeof(buf) - 1u;
        if (sysctlbyname(name, buf, &sz, nullptr, 0) == 0) {
            printf("[%s] %s: %s\n", label, name, buf);
        }
    }
    fflush(stdout);
}

uint32_t get_hang_kills() {
    char buf[512] = {};
    size_t sz = sizeof(buf) - 1u;
    if (sysctlbyname("debug.ninpia_hang_stat", buf, &sz, nullptr, 0) == 0) {
        const char *p = strstr(buf, "kills=");
        if (p) {
            return static_cast<uint32_t>(strtoul(p + 6, nullptr, 10));
        }
    }
    return 0u;
}

/* Build GFX11 128-bit NGG Attribute Ring Buffer SRD matching Mesa
 * ac_build_attr_ring_descriptor(GFX11, has_desc_resource_level=0, va, size, 0, desc). */
void make_attr_ring_srd(uint32_t srd[4], uint64_t va, uint32_t size_bytes) {
    const uint64_t cva = ninpia_va_canonical(va);
    srd[0] = static_cast<uint32_t>(cva);
    srd[1] = (static_cast<uint32_t>(cva >> 32) & 0xFFFFu) | (3u << 30);
    srd[2] = size_bytes;
    srd[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) |
             (63u << 12) | (2u << 21) | (0u << 28);
}

/* Emit GFX11 GE Attribute Ring UCONFIG setup matching Mesa ac_cmdbuf_cp.c:294-308. */
int emit_gfx11_attr_ring(pm4_cmdbuf_t *cb, uint64_t attr_va, uint32_t attr_size,
                         bool use_pws) {
    if ((attr_va & 0xFFFFu) != 0u || (attr_va >> 32) != 0u ||
        attr_size < 65536u || attr_size > 16u * 1024u * 1024u ||
        (attr_size & 0xFFFFu) != 0u) {
        return -EINVAL;
    }
    int rc = 0;
    if (use_pws) {
        const uint32_t rel_op =
            GFX11_REL_EVENT_TYPE(GFX11_EVENT_BOTTOM_OF_PIPE_TS) |
            GFX11_REL_EVENT_INDEX(5u) |
            GFX11_REL_PWS_ENABLE;
        const uint32_t acq_ctrl =
            GFX11_ACQ_PWS_STAGE_SEL(GFX11_ACQ_PWS_STAGE_CP_ME) |
            GFX11_ACQ_PWS_COUNTER_SEL(GFX11_ACQ_PWS_COUNTER_TS) |
            GFX11_ACQ_PWS_ENA2 |
            GFX11_ACQ_PWS_COUNT(0u);
        const uint32_t pws_wait[16] = {
            GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u),
            rel_op,
            0u, 0u, 0u, 0u, 0u, 0u,
            GFX11_PKT3(GFX11_PKT3_ACQUIRE_MEM, 6u, 0u),
            acq_ctrl,
            0xFFFFFFFFu,
            0x01FFFFFFu,
            0u, 0u,
            GFX11_ACQ_POLL_PWS_ENA,
            0u,
        };
        rc = pm4_emit_raw(cb, pws_wait, 16u);
    } else {
        rc = pm4_emit_event_write(cb, GFX11_EVENT_PS_PARTIAL_FLUSH, 4u);
        if (rc == 0) rc = pm4_emit_event_write(cb, GFX11_EVENT_VS_PARTIAL_FLUSH, 4u);
        if (rc == 0) rc = pm4_emit_acquire_mem_gfx11(cb, GFX11_GCR_CNTL_COMPUTE_ALL);
    }
    if (rc != 0) {
        return rc;
    }
    const uint32_t regs[4] = {
        0x12355123u,                           /* 0x31110 SPI_GS_THROTTLE_CNTL1 */
        0x0001544Du,                           /* 0x31114 SPI_GS_THROTTLE_CNTL2 */
        static_cast<uint32_t>(attr_va >> 16),  /* 0x31118 SPI_ATTRIBUTE_RING_BASE */
        ((attr_size >> 16) - 1u) | (1u << 17), /* 0x3111C SPI_ATTRIBUTE_RING_SIZE (L1_POLICY=1) */
    };
    rc = pm4_emit_set_uconfig_reg(cb, 0x31110u, regs, 4u);
    if (rc != 0) {
        return rc;
    }
    /* M13D: Populate persistent 4-SGPR-aligned attribute-ring SRD in USER_DATA_GS_8..11. */
    uint32_t attr_srd[4] = {};
    make_attr_ring_srd(attr_srd, attr_va, attr_size);
    return pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + 8u * 4u, attr_srd, 4u);
}

/* Filter exact packets emitted by pm4_emit_gfx11_preamble() by IT opcode. */
int emit_preamble_subset(pm4_cmdbuf_t *cb, uint32_t match_opcode) {
    uint32_t tmp[512];
    pm4_cmdbuf_t pcb;
    pm4_init(&pcb, tmp, 512u);
    int rc = pm4_emit_gfx11_preamble(&pcb);
    if (rc != 0) {
        return rc;
    }
    uint32_t i = 0u;
    uint32_t matched = 0u;
    while (i < pcb.len_dw) {
        const uint32_t hdr = tmp[i];
        const uint32_t count = (hdr >> 16) & 0x3FFFu;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t pkt_dw = (hdr == GFX11_PKT3_NOP_PAD) ? 1u : (count + 2u);
        if (pkt_dw > (pcb.len_dw - i)) {
            return -EPROTO;
        }
        if (op == match_opcode) {
            rc = pm4_emit_raw(cb, &tmp[i], pkt_dw);
            if (rc != 0) return rc;
            matched++;
        }
        i += pkt_dw;
    }
    return matched > 0u ? 0 : -ENOENT;
}

IOSurfaceRef create_bgra_iosurface(uint32_t w, uint32_t h, uint32_t bpr) {
    const int32_t iw = static_cast<int32_t>(w);
    const int32_t ih = static_cast<int32_t>(h);
    const int32_t ibpr = static_cast<int32_t>(bpr);
    const int32_t ibpe = 4;
    const int32_t ifmt = static_cast<int32_t>('BGRA');
    const int32_t ialloc = static_cast<int32_t>(bpr * h);

    CFNumberRef n_w = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iw);
    CFNumberRef n_h = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ih);
    CFNumberRef n_bpr = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ibpr);
    CFNumberRef n_bpe = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ibpe);
    CFNumberRef n_fmt = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ifmt);
    CFNumberRef n_alloc = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ialloc);

    const void *keys[] = {
        kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow,
        kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, kIOSurfaceAllocSize,
    };
    const void *vals[] = { n_w, n_h, n_bpr, n_bpe, n_fmt, n_alloc };
    CFDictionaryRef props = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 6,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surf = IOSurfaceCreate(props);
    CFRelease(props);
    CFRelease(n_w); CFRelease(n_h); CFRelease(n_bpr);
    CFRelease(n_bpe); CFRelease(n_fmt); CFRelease(n_alloc);
    return surf;
}

int submit_gfx_and_wait(ninpia_dev_t *dev, uint64_t ib_va, pm4_cmdbuf_t *cb,
                        uint64_t *out_us) {
    int rc = pm4_pad_ib_8dw(cb);
    if (rc != 0) {
        fprintf(stderr, "pm4_pad_ib_8dw failed: rc=%d\n", rc);
        return rc;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    ninpia_ib_t ib{};
    ib.va_start = ib_va;
    ib.ib_bytes = pm4_bytes(cb);
    ib.flags = 0u;
    uint64_t seq = 0, retired = 0;
    const uint64_t t0 = now_ns();
    rc = ninpia_submit_ibs(dev, NINPIA_AMDGPU_HW_IP_GFX, &ib, 1u, &seq);
    if (rc != 0) {
        fprintf(stderr, "ninpia_submit_ibs(GFX) failed: rc=%d (%s)\n", rc, strerror(rc));
        return rc;
    }
    rc = ninpia_wait_seq(dev, seq, NINPIAN_WAIT_CAP_NS, &retired);
    const uint64_t t1 = now_ns();
    if (rc != 0) {
        fprintf(stderr, "ninpia_wait_seq(GFX seq=%" PRIu64 ") failed: rc=%d (%s), retired=%" PRIu64 "\n",
                seq, rc, strerror(rc), retired);
        return rc;
    }
    if (out_us) *out_us = (t1 - t0) / 1000ull;
    return 0;
}

void fill_ngg_state(gfx11_ngg_state_t *gs, const ninpia_compiled_vs_t *vs,
                    uint64_t vs_va, uint64_t res_table_va) {
    memset(gs, 0, sizeof(*gs));
    gs->pgm_va = vs_va;
    gs->pgm_rsrc1 = vs->rsrc1;
    gs->pgm_rsrc2 = vs->rsrc2;
    gs->pgm_rsrc3 = vs->rsrc3;
    gs->pgm_rsrc4 = vs->rsrc4;
    gs->max_vert_out = vs->vgt_gs_max_vert_out;
    gs->ge_max_output_per_subgroup = vs->ge_max_output_per_subgroup;
    gs->ge_ngg_subgrp_cntl = vs->ge_ngg_subgrp_cntl;
    gs->ge_cntl = vs->ge_cntl;
    gs->ge_pc_alloc = vs->ge_pc_alloc;
    gs->pa_cl_vs_out_cntl = vs->pa_cl_vs_out_cntl;
    gs->spi_vs_out_config = vs->spi_vs_out_config;
    gs->spi_shader_pos_format = vs->spi_shader_pos_format;
    gs->vgt_gs_out_prim_type = GFX11_OUTPRIM_TRISTRIP;
    gs->wave32 = true;
    gs->passthrough = (!vs->is_mesh && vs->ngg_passthrough);
    gs->passthrough_no_msg = gs->passthrough;
    gs->user_data[0] = static_cast<uint32_t>(res_table_va & 0xFFFFFFFFu);
    gs->user_data[1] = static_cast<uint32_t>(res_table_va >> 32);
    gs->num_user_data = 2u;
}

void fill_ps_state(gfx11_ps_state_t *ps_st, const ninpia_compiled_ps_t *ps,
                   uint64_t ps_va, uint64_t res_table_va) {
    memset(ps_st, 0, sizeof(*ps_st));
    ps_st->pgm_va = ps_va;
    ps_st->pgm_rsrc1 = ps->rsrc1;
    ps_st->pgm_rsrc2 = ps->rsrc2;
    ps_st->pgm_rsrc3 = ps->rsrc3;
    ps_st->pgm_rsrc4 = ps->rsrc4;
    ps_st->spi_ps_input_ena = ps->spi_ps_input_ena;
    ps_st->spi_ps_input_addr = ps->spi_ps_input_addr;
    ps_st->spi_ps_in_control = ps->spi_ps_in_control;
    ps_st->num_ps_inputs = ps->num_ps_inputs;
    for (uint32_t i = 0; i < ps->num_ps_inputs && i < 32u; ++i) {
        ps_st->ps_input_cntl[i] = ps->spi_ps_input_cntl[i];
    }
    ps_st->spi_shader_z_format = ps->spi_shader_z_format;
    ps_st->spi_shader_col_format = ps->spi_shader_col_format;
    ps_st->cb_shader_mask = ps->cb_shader_mask;
    ps_st->db_shader_control = ps->db_shader_control;
    ps_st->user_data[0] = static_cast<uint32_t>(res_table_va & 0xFFFFFFFFu);
    ps_st->user_data[1] = static_cast<uint32_t>(res_table_va >> 32);
    ps_st->num_user_data = 2u;
}

bool want_stage(const char *sel, const char *name) {
    if (strcmp(sel, "safe") == 0) {
        return true;
    }
    if (strcmp(sel, "r1_only") == 0) {
        return strcmp(name, "r1_nopws") == 0;
    }
    if (strcmp(sel, "r2_only") == 0) {
        return strcmp(name, "r2_nopws") == 0;
    }
    return strcmp(sel, name) == 0;
}

} // namespace

int main(int argc, char **argv) {
    const char *stage_sel = "safe";
    bool low_all = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--stage") == 0 && i + 1 < argc) {
            stage_sel = argv[++i];
        } else if (strcmp(argv[i], "--low-all") == 0) {
            low_all = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--stage safe|s1|ctxctl|sh|ctx|ucfg|pps|meta|acq|preamble|s3_nopws|r1_nopws|r2_nopws|r1_only|r2_only] [--low-all]\n", argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown arg: %s\n", argv[i]);
            return 2;
        }
    }

    printf("=== NinpiaMetal M3: Live Radeon 780M GFX11 Render (stage=%s) ===\n", stage_sel);
    print_gpu_diag("pre");
    const uint32_t pre_kills = get_hang_kills();

    ninpia_dev_t *dev = nullptr;
    int rc = ninpia_dev_open(&dev);
    if (rc != 0) {
        fprintf(stderr, "ninpia_dev_open failed: %d (%s)\n", rc, strerror(rc));
        return 1;
    }

    IOSurfaceRef surf = create_bgra_iosurface(kWidth, kHeight, kPitchBytes);
    if (!surf) {
        fprintf(stderr, "IOSurfaceCreate failed\n");
        ninpia_dev_close(dev);
        return 2;
    }
    if (IOSurfaceLock(surf, 0, nullptr) != kIOReturnSuccess) {
        fprintf(stderr, "IOSurfaceLock failed\n");
        CFRelease(surf);
        ninpia_dev_close(dev);
        return 2;
    }
    void *surf_base = IOSurfaceGetBaseAddress(surf);
    const size_t surf_bpr = IOSurfaceGetBytesPerRow(surf);
    const size_t surf_sz = IOSurfaceGetAllocSize(surf);
    printf("IOSurface: %ux%u bpr=%zu alloc=%zu base=%p\n",
           kWidth, kHeight, surf_bpr, surf_sz, surf_base);
    if (!surf_base || (reinterpret_cast<uintptr_t>(surf_base) & 0xFFFu) != 0u ||
        surf_bpr != kPitchBytes || (surf_sz & 0xFFFu) != 0u) {
        fprintf(stderr, "IOSurface alignment/stride mismatch\n");
        IOSurfaceUnlock(surf, 0, nullptr);
        CFRelease(surf);
        ninpia_dev_close(dev);
        return 2;
    }

    ninpia_bo_t *rt_bo = nullptr;
    ninpia_bo_t *ib_bo = nullptr;
    ninpia_bo_t *ring_bo = nullptr;
    ninpia_bo_t *attr_bo = nullptr;
    ninpia_bo_t *tex_bo = nullptr;
    ninpia_bo_t *vs_bo = nullptr;
    ninpia_bo_t *ps_bo = nullptr;
    ninpia_compiled_vs_t vs{};
    ninpia_compiled_ps_t ps{};
    ninpia_hazard_tracker_t planner{};
    ninpia_ring_alloc_t ring{};
    pm4_cmdbuf_t cb{};
    uint32_t ret = 0;

    const uint64_t gtt = NINPIA_AMDGPU_GEM_DOMAIN_GTT;
    const uint64_t cpu_acc = NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;

    const uint64_t opt_low = low_all ? NINPIA_BO_LOW_VA : 0u;
    if ((rc = ninpia_bo_import_host(dev, surf_base, surf_sz, 0u, opt_low, &rt_bo)) != 0 ||
        (rc = ninpia_bo_alloc(dev, 65536u, 4096u, gtt, cpu_acc, NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | opt_low, 0u, &ib_bo)) != 0 ||
        (rc = ninpia_bo_alloc(dev, 65536u, 4096u, gtt, cpu_acc, NINPIA_BO_CPU_MAP | opt_low, 0u, &ring_bo)) != 0 ||
        (rc = ninpia_bo_alloc(dev, kAttrRingSz, 65536u, gtt, cpu_acc, NINPIA_BO_CPU_MAP | NINPIA_BO_LOW_VA, 0u, &attr_bo)) != 0 ||
        (rc = ninpia_bo_alloc(dev, 64u * 64u * 4u, 4096u, gtt, cpu_acc, NINPIA_BO_CPU_MAP | opt_low, 0u, &tex_bo)) != 0 ||
        (rc = ninpia_bo_alloc(dev, 65536u, 4096u, gtt, cpu_acc, NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | NINPIA_BO_LOW_VA, 0u, &vs_bo)) != 0 ||
        (rc = ninpia_bo_alloc(dev, 65536u, 4096u, gtt, cpu_acc, NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | NINPIA_BO_LOW_VA, 0u, &ps_bo)) != 0) {
        fprintf(stderr, "BO alloc/import failed: rc=%d (%s)\n", rc, strerror(rc));
        ret = 3;
        goto cleanup;
    }

    if ((attr_bo->gpu_va & 0xFFFFu) != 0u || (attr_bo->gpu_va >> 32) != 0u ||
        (vs_bo->gpu_va >> 32) != 0u || (ps_bo->gpu_va >> 32) != 0u) {
        fprintf(stderr, "low VA constraint failed (attr=0x%016" PRIx64 " vs=0x%016" PRIx64 " ps=0x%016" PRIx64 ")\n",
                attr_bo->gpu_va, vs_bo->gpu_va, ps_bo->gpu_va);
        ret = 3;
        goto cleanup;
    }
    printf("VAs: rt=0x%016" PRIx64 " ib=0x%016" PRIx64 " ring=0x%016" PRIx64
           " attr=0x%016" PRIx64 " tex=0x%016" PRIx64 " vs=0x%016" PRIx64
           " ps=0x%016" PRIx64 "\n",
           rt_bo->gpu_va, ib_bo->gpu_va, ring_bo->gpu_va,
           attr_bo->gpu_va, tex_bo->gpu_va, vs_bo->gpu_va, ps_bo->gpu_va);
    fflush(stdout);

    if ((rc = ninpia_planner_init(&planner, 64u)) != 0 ||
        (rc = ninpia_ring_init(&ring, ring_bo->cpu_ptr, ring_bo->gpu_va, ring_bo->size)) != 0) {
        fprintf(stderr, "planner/ring init failed: rc=%d\n", rc);
        ret = 4;
        goto cleanup;
    }

    pm4_init(&cb, static_cast<uint32_t *>(ib_bo->cpu_ptr), static_cast<uint32_t>(ib_bo->size / 4u));

    {
    /* Dedicated, never-reused 2 KiB-aligned slot in ib_bo per GFX submission
     * (NinpiaKMD only emits ACQUIRE_MEM(0xC3B1) before compute IBs, not GFX IBs,
     * so reusing an IB address on gq[1] risks reading stale GL2/GLK cachelines). */
    constexpr uint32_t kIbSlotDw = 1024u; /* 4096 B, 256 B aligned (16 slots in 64 KiB ib_bo) */
    const uint32_t max_ib_slots = static_cast<uint32_t>(ib_bo->size / (static_cast<size_t>(kIbSlotDw) * 4u));
    uint32_t ib_slot = 0u;
    auto begin_ib_slot = [&](uint64_t *out_va) -> bool {
        if (ib_slot >= max_ib_slots) {
            fprintf(stderr, "IB slot overflow (%u >= %u)\n", ib_slot, max_ib_slots);
            return false;
        }
        const uint32_t off_dw = ib_slot * kIbSlotDw;
        ib_slot++;
        uint32_t *ptr = static_cast<uint32_t *>(ib_bo->cpu_ptr) + off_dw;
        pm4_init(&cb, ptr, kIbSlotDw);
        *out_va = ib_bo->gpu_va + static_cast<uint64_t>(off_dw) * 4ull;
        return true;
    };

    auto run_simple_stage = [&](const char *name, auto emit_fn) -> bool {
        if (!want_stage(stage_sel, name)) return true;
        uint64_t ib_va = 0;
        if (!begin_ib_slot(&ib_va)) {
            ret = 4;
            return false;
        }
        int erc = emit_fn(&cb);
        if (erc != 0) {
            fprintf(stderr, "[FAIL] Stage %s: emit rc=%d\n", name, erc);
            ret = 4;
            return false;
        }
        uint64_t us = 0;
        erc = submit_gfx_and_wait(dev, ib_va, &cb, &us);
        const uint32_t kills = get_hang_kills();
        if (erc != 0 || kills != pre_kills) {
            fprintf(stderr, "[FAIL] Stage %s: rc=%d kills=%u (pre=%u)\n", name, erc, kills, pre_kills);
            print_gpu_diag(name);
            ret = 4;
            return false;
        }
        printf("[PASS] Stage %s (%" PRIu64 " us, %u dw, ib=0x%016" PRIx64 ")\n", name, us, cb.len_dw, ib_va);
        fflush(stdout);
        return true;
    };

    /* Stage S1: GFX queue DMA_DATA fill on rt_bo */
    if (want_stage(stage_sel, "s1")) {
        memset(surf_base, 0, surf_sz);
        if (!run_simple_stage("s1", [&](pm4_cmdbuf_t *c) {
                return pm4_emit_dma_data_fill(c, rt_bo->gpu_va, kClearBGRA, kWidth * kHeight * 4u);
            })) {
            goto cleanup;
        }
        const uint32_t px0 = static_cast<const volatile uint32_t *>(surf_base)[0];
        if (px0 != kClearBGRA) {
            fprintf(stderr, "[FAIL] Stage s1: px0=0x%08x (expected 0x%08x)\n", px0, kClearBGRA);
            ret = 4;
            goto cleanup;
        }
        printf("  s1 verified px0=0x%08x\n", px0);
        fflush(stdout);
    }

    /* Atomic S2 packet-group bisection stages (exact packets from pm4_emit_gfx11_preamble) */
    if (!run_simple_stage("ctxctl", [&](pm4_cmdbuf_t *c) { return emit_preamble_subset(c, GFX11_PKT3_CONTEXT_CONTROL); })) goto cleanup;
    if (!run_simple_stage("sh",     [&](pm4_cmdbuf_t *c) { return emit_preamble_subset(c, GFX11_PKT3_SET_SH_REG); })) goto cleanup;
    if (!run_simple_stage("ctx",    [&](pm4_cmdbuf_t *c) { return emit_preamble_subset(c, GFX11_PKT3_SET_CONTEXT_REG); })) goto cleanup;
    if (!run_simple_stage("ucfg",   [&](pm4_cmdbuf_t *c) { return emit_preamble_subset(c, GFX11_PKT3_SET_UCONFIG_REG); })) goto cleanup;
    if (!run_simple_stage("pps",    [&](pm4_cmdbuf_t *c) { return emit_preamble_subset(c, GFX11_PKT3_EVENT_WRITE); })) goto cleanup;
    if (!run_simple_stage("meta",   [&](pm4_cmdbuf_t *c) { return pm4_emit_event_write(c, GFX11_EVENT_FLUSH_AND_INV_CB_META, 0u); })) goto cleanup;
    if (!run_simple_stage("acq",    [&](pm4_cmdbuf_t *c) { return pm4_emit_acquire_mem_gfx11(c, GFX11_GCR_CNTL_COMPUTE_ALL); })) goto cleanup;
    if (!run_simple_stage("preamble", [&](pm4_cmdbuf_t *c) { return pm4_emit_gfx11_preamble(c); })) goto cleanup;

    /* Stage S3 (non-PWS): preamble + attr_ring + viewport + color_target0 + flush */
    if (!run_simple_stage("s3_nopws", [&](pm4_cmdbuf_t *c) {
            int erc = pm4_emit_gfx11_preamble(c);
            if (erc == 0) erc = emit_gfx11_attr_ring(c, attr_bo->gpu_va, kAttrRingSz, false);
            if (erc == 0) erc = pm4_emit_gfx11_viewport_scissor(c, kWidth, kHeight, false);
            gfx11_color_target_t ct{};
            ct.base_va = rt_bo->gpu_va;
            ct.width = kWidth;
            ct.height = kHeight;
            ct.pitch_pixels = kWidth;
            ct.format = GFX11_FMT_BGRA8_UNORM;
            if (erc == 0) erc = pm4_emit_gfx11_color_target0(c, &ct);
            if (erc == 0) erc = pm4_emit_gfx_flush_cb_db(c);
            return erc;
        })) {
        goto cleanup;
    }

    /* Render Test 1 (non-PWS): NGG VS + PS RGB Gradient Triangle -> IOSurface */
    if (want_stage(stage_sel, "r1_nopws")) {
        rc = ninpia_compile_builtin_triangle_vs_ps(false, &vs, &ps);
        if (rc != 0) {
            fprintf(stderr, "[R1] compile triangle failed: %d (%s / %s)\n", rc, vs.error_msg, ps.error_msg);
            ret = 5;
            goto cleanup;
        }
        constexpr size_t kShaderSlotBytes = 4096u;
        if (static_cast<size_t>(vs.code_dw) * 4u > kShaderSlotBytes ||
            static_cast<size_t>(ps.code_dw) * 4u > kShaderSlotBytes) {
            fprintf(stderr, "[R1] shader exceeds 4 KiB slot (vs=%u dw, ps=%u dw)\n",
                    vs.code_dw, ps.code_dw);
            ret = 5;
            goto cleanup;
        }
        memcpy(vs_bo->cpu_ptr, vs.code, static_cast<size_t>(vs.code_dw) * 4u);
        memcpy(ps_bo->cpu_ptr, ps.code, static_cast<size_t>(ps.code_dw) * 4u);

        void *rtbl_cpu = nullptr;
        uint64_t rtbl_va = 0;
        rc = ninpia_ring_alloc(&ring, NINPIA_RES_TABLE_MIN_BYTES, 256u, &rtbl_cpu, &rtbl_va);
        if (rc != 0) { ret = 5; goto cleanup; }
        memset(rtbl_cpu, 0, NINPIA_RES_TABLE_MIN_BYTES);
        uint32_t attr_srd[4];
        make_attr_ring_srd(attr_srd, attr_bo->gpu_va, kAttrRingSz);
        memcpy(static_cast<uint8_t *>(rtbl_cpu) + NINPIA_RES_TABLE_ATTR_SRD_OFF, attr_srd, 16u);
        printf("[R1] rtbl_va=0x%016" PRIx64 " (canon=0x%016" PRIx64 ") attr_srd={0x%08x,0x%08x,0x%08x,0x%08x}\n",
               rtbl_va, ninpia_va_canonical(rtbl_va),
               attr_srd[0], attr_srd[1], attr_srd[2], attr_srd[3]);
        printf("[R1] vs_dw=%u ps_dw=%u rsrc_gs={0x%08x,0x%08x,0x%08x,0x%08x} rsrc_ps={0x%08x,0x%08x,0x%08x}\n",
               vs.code_dw, ps.code_dw, vs.rsrc1, vs.rsrc2, vs.rsrc3, vs.rsrc4,
               ps.rsrc1, ps.rsrc2, ps.rsrc3);
        fflush(stdout);

        memset(surf_base, 0, surf_sz);
        uint64_t r1_ib_va = 0;
        if (!begin_ib_slot(&r1_ib_va)) { ret = 5; goto cleanup; }

        const uint64_t kRtId = 1ull;
        uint32_t bar = 0;
        (void)ninpia_planner_transition(&planner, kRtId, NINPIA_USAGE_DMA_WRITE, &bar);
        rc = pm4_emit_dma_data_fill(&cb, rt_bo->gpu_va, kClearBGRA, kWidth * kHeight * 4u);
        if (rc == 0) {
            (void)ninpia_planner_transition(&planner, kRtId, NINPIA_USAGE_CB_WRITE, &bar);
            if (bar & (NINPIA_BARRIER_GCR_INV_L0_L1 | NINPIA_BARRIER_GCR_WB_L2 | NINPIA_BARRIER_GCR_INV_L2)) {
                rc = pm4_emit_acquire_mem_gfx11(&cb, ninpia_planner_barrier_to_gcr_cntl(bar));
            }
        }
        if (rc == 0) rc = pm4_emit_gfx11_preamble(&cb);
        if (rc == 0) rc = emit_gfx11_attr_ring(&cb, attr_bo->gpu_va, kAttrRingSz, false);
        if (rc == 0) rc = pm4_emit_gfx11_viewport_scissor(&cb, kWidth, kHeight, false);

        gfx11_color_target_t ct{};
        ct.base_va = rt_bo->gpu_va;
        ct.width = kWidth;
        ct.height = kHeight;
        ct.pitch_pixels = kWidth;
        ct.format = GFX11_FMT_BGRA8_UNORM;
        if (rc == 0) rc = pm4_emit_gfx11_color_target0(&cb, &ct);

        gfx11_ngg_state_t gs{};
        fill_ngg_state(&gs, &vs, vs_bo->gpu_va, ninpia_va_canonical(rtbl_va));
        if (rc == 0) rc = pm4_emit_gfx11_ngg_state(&cb, &gs);

        gfx11_ps_state_t ps_st{};
        fill_ps_state(&ps_st, &ps, ps_bo->gpu_va, ninpia_va_canonical(rtbl_va));
        if (rc == 0) rc = pm4_emit_gfx11_ps_state(&cb, &ps_st);

        if (rc == 0) rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (rc == 0) rc = pm4_emit_gfx11_draw_index_auto(&cb, GFX11_PRIM_TRILIST, 3u, 1u);
        if (rc == 0) rc = pm4_emit_gfx_flush_cb_db(&cb);
        if (rc != 0) {
            fprintf(stderr, "[FAIL] Stage r1_nopws: emit rc=%d\n", rc);
            ret = 5;
            goto cleanup;
        }

        uint64_t us = 0;
        rc = submit_gfx_and_wait(dev, r1_ib_va, &cb, &us);
        const uint32_t kills = get_hang_kills();
        if (rc != 0 || kills != pre_kills) {
            fprintf(stderr, "[FAIL] Stage r1_nopws: rc=%d kills=%u (pre=%u)\n", rc, kills, pre_kills);
            print_gpu_diag("fail-r1_nopws");
            ret = 5;
            goto cleanup;
        }

        const volatile uint32_t *px = static_cast<const volatile uint32_t *>(surf_base);
        const uint32_t corner_tl = px[4u * kWidth + 4u];
        const uint32_t corner_tr = px[4u * kWidth + (kWidth - 5u)];
        const uint32_t corner_bl = px[(kHeight - 5u) * kWidth + 4u];
        const uint32_t center    = px[(kHeight / 2u) * kWidth + (kWidth / 2u)];
        const uint32_t s_top     = px[64u * kWidth + 128u];
        const uint32_t s_left    = px[176u * kWidth + 96u];
        const uint32_t s_right   = px[176u * kWidth + 160u];
        const uint8_t cr = static_cast<uint8_t>((center >> 16) & 0xFFu);
        const uint8_t cg = static_cast<uint8_t>((center >> 8) & 0xFFu);
        const uint8_t cb_c = static_cast<uint8_t>(center & 0xFFu);
        const uint8_t ca = static_cast<uint8_t>((center >> 24) & 0xFFu);

        printf("[R1] corner_tl=0x%08x corner_tr=0x%08x corner_bl=0x%08x center=0x%08x (RGBA=%u,%u,%u,%u) %" PRIu64 " us\n",
               corner_tl, corner_tr, corner_bl, center, cr, cg, cb_c, ca, us);
        printf("[R1] samples: top(128,64)=0x%08x left(96,176)=0x%08x right(160,176)=0x%08x\n",
               s_top, s_left, s_right);

        const uint8_t top_r = static_cast<uint8_t>((s_top >> 16) & 0xFFu);
        const uint8_t top_g = static_cast<uint8_t>((s_top >> 8) & 0xFFu);
        const uint8_t top_b = static_cast<uint8_t>(s_top & 0xFFu);
        const uint8_t left_r = static_cast<uint8_t>((s_left >> 16) & 0xFFu);
        const uint8_t left_g = static_cast<uint8_t>((s_left >> 8) & 0xFFu);
        const uint8_t left_b = static_cast<uint8_t>(s_left & 0xFFu);
        const uint8_t right_r = static_cast<uint8_t>((s_right >> 16) & 0xFFu);
        const uint8_t right_g = static_cast<uint8_t>((s_right >> 8) & 0xFFu);
        const uint8_t right_b = static_cast<uint8_t>(s_right & 0xFFu);
        if (corner_tl != kClearBGRA || corner_tr != kClearBGRA || corner_bl != kClearBGRA ||
            center == kClearBGRA || ca != 0xFFu ||
            !(top_r > top_g && top_r > top_b) ||
            !(left_g > left_r && left_g > left_b) ||
            !(right_b > right_r && right_b > right_g)) {
            fprintf(stderr, "[FAIL] Stage r1_nopws: unexpected triangle pixels!\n");
            print_gpu_diag("fail-r1_nopws-px");
            ret = 5;
            goto cleanup;
        }
        printf("[PASS] Stage r1_nopws: NGG VS + PS RGB Gradient Triangle -> IOSurface (%" PRIu64 " us)\n", us);
        fflush(stdout);
        ninpia_compiled_vs_free(&vs);
        ninpia_compiled_ps_free(&ps);
    }

    /* Render Test 2 (non-PWS): Textured Quad (256b Image SRD + 128b Sampler SRD) */
    if (want_stage(stage_sel, "r2_nopws")) {
        rc = ninpia_compile_builtin_textured_quad_vs_ps(false, &vs, &ps);
        if (rc != 0) {
            fprintf(stderr, "[R2] compile textured quad failed: %d (%s / %s)\n", rc, vs.error_msg, ps.error_msg);
            ret = 6;
            goto cleanup;
        }
        constexpr size_t kShaderSlotBytes = 4096u;
        if (static_cast<size_t>(vs.code_dw) * 4u > kShaderSlotBytes ||
            static_cast<size_t>(ps.code_dw) * 4u > kShaderSlotBytes ||
            4096u + kShaderSlotBytes > vs_bo->size ||
            4096u + kShaderSlotBytes > ps_bo->size) {
            fprintf(stderr, "[R2] shader exceeds 4 KiB slot (vs=%u dw, ps=%u dw)\n",
                    vs.code_dw, ps.code_dw);
            ret = 6;
            goto cleanup;
        }
        memcpy(static_cast<uint8_t *>(vs_bo->cpu_ptr) + 4096u, vs.code, static_cast<size_t>(vs.code_dw) * 4u);
        memcpy(static_cast<uint8_t *>(ps_bo->cpu_ptr) + 4096u, ps.code, static_cast<size_t>(ps.code_dw) * 4u);

        uint32_t *tex = static_cast<uint32_t *>(tex_bo->cpu_ptr);
        for (uint32_t y = 0; y < 64u; ++y) {
            for (uint32_t x = 0; x < 64u; ++x) {
                uint32_t col;
                if (y < 32u) col = (x < 32u) ? 0xFFFF0000u : 0xFF00FF00u;
                else         col = (x < 32u) ? 0xFF0000FFu : 0xFFFFFF00u;
                tex[y * 64u + x] = col;
            }
        }

        ninpia_planner_reset(&planner);

        void *rtbl_cpu = nullptr;
        uint64_t rtbl_va = 0;
        rc = ninpia_ring_alloc(&ring, NINPIA_RES_TABLE_MIN_BYTES, 256u, &rtbl_cpu, &rtbl_va);
        if (rc != 0) { ret = 6; goto cleanup; }
        memset(rtbl_cpu, 0, NINPIA_RES_TABLE_MIN_BYTES);

        uint32_t img_srd[8];
        gfx11_image2d_desc_t idesc{};
        idesc.base_va = tex_bo->gpu_va;
        idesc.width = 64u;
        idesc.height = 64u;
        idesc.pitch_pixels = 64u;
        idesc.format = GFX11_FMT_BGRA8_UNORM;
        rc = gfx11_make_image2d_srd(img_srd, &idesc);
        if (rc != 0) { fprintf(stderr, "[R2] make_image2d_srd rc=%d\n", rc); ret = 6; goto cleanup; }

        uint32_t samp_srd[4];
        gfx11_sampler_desc_t sdesc{};
        sdesc.min_filter = GFX11_FILTER_NEAREST;
        sdesc.mag_filter = GFX11_FILTER_NEAREST;
        sdesc.wrap_u = GFX11_WRAP_CLAMP_TO_EDGE;
        sdesc.wrap_v = GFX11_WRAP_CLAMP_TO_EDGE;
        rc = gfx11_make_sampler_srd(samp_srd, &sdesc);
        if (rc != 0) { fprintf(stderr, "[R2] make_sampler_srd rc=%d\n", rc); ret = 6; goto cleanup; }

        uint32_t attr_srd[4];
        make_attr_ring_srd(attr_srd, attr_bo->gpu_va, kAttrRingSz);

        uint8_t *rtbl_b = static_cast<uint8_t *>(rtbl_cpu);
        memcpy(rtbl_b + NINPIA_RES_TABLE_TEX_SRD_OFF, img_srd, 32u);
        memcpy(rtbl_b + NINPIA_RES_TABLE_SAMP_SRD_OFF, samp_srd, 16u);
        memcpy(rtbl_b + NINPIA_RES_TABLE_ATTR_SRD_OFF, attr_srd, 16u);

        uint64_t r2_ib_va = 0;
        if (!begin_ib_slot(&r2_ib_va)) { ret = 6; goto cleanup; }

        const uint64_t kRtId = 1ull;
        const uint64_t kTexId = 2ull;
        uint32_t bar = 0;
        uint32_t tex_bar = 0;
        if (ninpia_planner_transition(&planner, kTexId, NINPIA_USAGE_HOST_WRITE, &bar) != 0 ||
            ninpia_planner_transition(&planner, kTexId, NINPIA_USAGE_PS_READ, &tex_bar) != 0 ||
            ninpia_planner_transition(&planner, kRtId, NINPIA_USAGE_DMA_WRITE, &bar) != 0) {
            ret = 6;
            goto cleanup;
        }
        rc = pm4_emit_dma_data_fill(&cb, rt_bo->gpu_va, kClearBGRA, kWidth * kHeight * 4u);
        if (rc == 0) {
            uint32_t rt_bar = 0;
            if (ninpia_planner_transition(&planner, kRtId, NINPIA_USAGE_CB_WRITE, &rt_bar) != 0) {
                ret = 6;
                goto cleanup;
            }
            const uint32_t combined_bar = tex_bar | rt_bar;
            if (combined_bar & (NINPIA_BARRIER_GCR_INV_L0_L1 | NINPIA_BARRIER_GCR_WB_L2 | NINPIA_BARRIER_GCR_INV_L2)) {
                rc = pm4_emit_acquire_mem_gfx11(&cb, ninpia_planner_barrier_to_gcr_cntl(combined_bar));
            }
        }
        if (rc == 0) rc = pm4_emit_gfx11_preamble(&cb);
        if (rc == 0) rc = emit_gfx11_attr_ring(&cb, attr_bo->gpu_va, kAttrRingSz, false);
        if (rc == 0) rc = pm4_emit_gfx11_viewport_scissor(&cb, kWidth, kHeight, false);

        gfx11_color_target_t ct{};
        ct.base_va = rt_bo->gpu_va;
        ct.width = kWidth;
        ct.height = kHeight;
        ct.pitch_pixels = kWidth;
        ct.format = GFX11_FMT_BGRA8_UNORM;
        if (rc == 0) rc = pm4_emit_gfx11_color_target0(&cb, &ct);

        gfx11_ngg_state_t gs{};
        fill_ngg_state(&gs, &vs, vs_bo->gpu_va + 4096ull, ninpia_va_canonical(rtbl_va));
        if (rc == 0) rc = pm4_emit_gfx11_ngg_state(&cb, &gs);

        gfx11_ps_state_t ps_st{};
        fill_ps_state(&ps_st, &ps, ps_bo->gpu_va + 4096ull, ninpia_va_canonical(rtbl_va));
        if (rc == 0) rc = pm4_emit_gfx11_ps_state(&cb, &ps_st);

        if (rc == 0) rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
        if (rc == 0) rc = pm4_emit_gfx11_draw_index_auto(&cb, GFX11_PRIM_TRILIST, 6u, 1u);
        if (rc == 0) rc = pm4_emit_gfx_flush_cb_db(&cb);
        if (rc != 0) { fprintf(stderr, "[FAIL] Stage r2_nopws: emit rc=%d\n", rc); ret = 6; goto cleanup; }

        uint64_t us = 0;
        rc = submit_gfx_and_wait(dev, r2_ib_va, &cb, &us);
        const uint32_t kills = get_hang_kills();
        if (rc != 0 || kills != pre_kills) {
            fprintf(stderr, "[FAIL] Stage r2_nopws: rc=%d kills=%u (pre=%u)\n", rc, kills, pre_kills);
            print_gpu_diag("fail-r2_nopws");
            ret = 6;
            goto cleanup;
        }

        const volatile uint32_t *px = static_cast<const volatile uint32_t *>(surf_base);
        const uint32_t border = px[2u * kWidth + 2u];
        const uint32_t q_tl   = px[80u * kWidth + 80u];
        const uint32_t q_tr   = px[80u * kWidth + 176u];
        const uint32_t q_bl   = px[176u * kWidth + 80u];
        const uint32_t q_br   = px[176u * kWidth + 176u];

        printf("[R2] border=0x%08x q_tl=0x%08x q_tr=0x%08x q_bl=0x%08x q_br=0x%08x %" PRIu64 " us\n",
               border, q_tl, q_tr, q_bl, q_br, us);

        const bool match_norm = (q_tl == 0xFFFF0000u && q_tr == 0xFF00FF00u &&
                                 q_bl == 0xFF0000FFu && q_br == 0xFFFFFF00u);
        const bool match_flip = (q_tl == 0xFF0000FFu && q_tr == 0xFFFFFF00u &&
                                 q_bl == 0xFFFF0000u && q_br == 0xFF00FF00u);
        if (border != kClearBGRA || (!match_norm && !match_flip)) {
            fprintf(stderr, "[FAIL] Stage r2_nopws: textured quad quadrant mismatch!\n");
            print_gpu_diag("fail-r2_nopws-px");
            ret = 6;
            goto cleanup;
        }
        printf("[PASS] Stage r2_nopws: Textured Quad (256b Image + 128b Sampler SRD, %s) -> IOSurface (%" PRIu64 " us)\n",
               match_norm ? "top-down" : "bottom-up", us);
        fflush(stdout);
    }
    }

cleanup:
    ninpia_compiled_vs_free(&vs);
    ninpia_compiled_ps_free(&ps);
    ninpia_planner_destroy(&planner);
    ninpia_bo_free(dev, ps_bo);
    ninpia_bo_free(dev, vs_bo);
    ninpia_bo_free(dev, tex_bo);
    ninpia_bo_free(dev, attr_bo);
    ninpia_bo_free(dev, ring_bo);
    ninpia_bo_free(dev, ib_bo);
    ninpia_bo_free(dev, rt_bo);
    IOSurfaceUnlock(surf, 0, nullptr);
    CFRelease(surf);
    ninpia_dev_close(dev);
    print_gpu_diag("post");
    const uint32_t post_kills = get_hang_kills();
    printf("hang_kills delta: %u (pre=%u post=%u)\n", post_kills - pre_kills, pre_kills, post_kills);
    if (ret == 0 && post_kills == pre_kills) {
        printf("STAGE(%s) PASSED CLEANLY (ZERO VULKAN / ZERO NinpiaMTL / ZERO METAL / ZERO LLVM)\n", stage_sel);
    } else if (ret == 0 && post_kills != pre_kills) {
        fprintf(stderr, "FAIL: hang_kills increased during run!\n");
        ret = 7;
    }
    return static_cast<int>(ret);
}
