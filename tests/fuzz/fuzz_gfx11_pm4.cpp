// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ninpia Contributors
//
// fuzz_gfx11_pm4.cpp — libFuzzer + ASan+UBSan structured command-stream fuzzer
// for AMD GFX11.0.3 PM4 emitters & SRD builders (gfx11_pm4.c + gfx11_gfx.c).
//
// Enforces five hard invariants on EVERY emitted operation:
//   1. Exact heap bounds (new uint32_t[cap_dw] -> ASan catches 1-dword overflow)
//   2. Atomic all-or-nothing ENOBUFS/EINVAL (failed call never advances cb.len_dw)
//   3. Sticky error discipline (once cb.err != 0, every call returns -cb.err)
//   4. Exact Type-3 PM4 packet framing on all non-raw emissions [old_len .. new_len)
//   5. pm4_bytes(&cb) == cb.len_dw * 4 && cb.len_dw <= cb.cap_dw && 8-dw pad alignment

#include "ninpia_metal/gfx11_gfx.h"
#include "ninpia_metal/gfx11_pm4.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {

class Cursor {
public:
    Cursor(const uint8_t *p, size_t n) : p_(p), n_(n), off_(0u) {}

    bool empty() const { return off_ >= n_; }
    size_t remaining() const { return n_ - off_; }

    uint8_t u8() {
        if (off_ >= n_) return 0u;
        return p_[off_++];
    }

    bool flag() { return (u8() & 1u) != 0u; }

    uint16_t u16() {
        uint16_t v = 0u;
        if (off_ + 2u <= n_) {
            std::memcpy(&v, p_ + off_, 2u);
            off_ += 2u;
        } else {
            v = u8();
            v |= static_cast<uint16_t>(u8()) << 8;
        }
        return v;
    }

    uint32_t u32() {
        uint32_t v = 0u;
        if (off_ + 4u <= n_) {
            std::memcpy(&v, p_ + off_, 4u);
            off_ += 4u;
        } else {
            for (unsigned i = 0; i < 4u; ++i) {
                v |= static_cast<uint32_t>(u8()) << (i * 8u);
            }
        }
        return v;
    }

    uint64_t u64() {
        uint64_t v = 0u;
        if (off_ + 8u <= n_) {
            std::memcpy(&v, p_ + off_, 8u);
            off_ += 8u;
        } else {
            for (unsigned i = 0; i < 8u; ++i) {
                v |= static_cast<uint64_t>(u8()) << (i * 8u);
            }
        }
        return v;
    }

    float f32() {
        const uint32_t bits = u32();
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }

    template <typename T>
    void fill_pod(T &dst) {
        std::memset(&dst, 0, sizeof(dst));
        const size_t avail = remaining();
        const size_t take = avail < sizeof(dst) ? avail : sizeof(dst);
        if (take > 0u) {
            std::memcpy(&dst, p_ + off_, take);
            off_ += take;
        }
    }

    // Generates either a valid canonical/aligned GPU VA or an adversarial edge VA.
    uint64_t gpu_va() {
        const uint8_t mode = u8() & 7u;
        switch (mode) {
        case 0: return 0ull;
        case 1: return (static_cast<uint64_t>(u32()) << 8) & 0x00007FFFFFFFFF00ull; // low canonical 256B-aligned
        case 2: return 0xFFFF800000000000ull | ((static_cast<uint64_t>(u32()) << 8) & 0x00007FFFFFFFFF00ull); // high canonical 256B
        case 3: return 0x00007FFFFFFFFFFCull; // right at 48-bit canonical hole
        case 4: return 0xFFFFFFFFFFFFFFF0ull; // near UINT64_MAX wrap
        case 5: return static_cast<uint64_t>(u32()) << 16; // 64KiB-aligned 32-bit VA (attr ring)
        case 6: return (static_cast<uint64_t>(u32()) << 2); // 4B-aligned
        default: return u64(); // completely arbitrary
        }
    }

private:
    const uint8_t *p_;
    size_t n_;
    size_t off_;
};

// Verify that [start_dw .. end_dw) is an exact sequence of valid GFX11 Type-3 PM4 packets.
void verify_pm4_framing(const uint32_t *buf, uint32_t start_dw, uint32_t end_dw, uint8_t op) {
    uint32_t i = start_dw;
    while (i < end_dw) {
        const uint32_t hdr = buf[i];
        // Must be Type-3 packet (bits [31:30] == 3).
        if ((hdr >> 30) != 3u) {
            std::fprintf(stderr, "PM4-ORACLE FAIL op=%u non-type3 hdr=0x%08x at dw=%u [%u..%u)\n",
                         op, hdr, i, start_dw, end_dw);
            std::abort();
        }
        if (hdr == GFX11_PKT3_NOP_PAD) {
            ++i;
            continue;
        }
        const uint32_t count = (hdr >> 16) & 0x3FFFu;
        // 0x3FFF is reserved for 1-dword NOP_PAD only.
        if (count == 0x3FFFu) {
            std::fprintf(stderr, "PM4-ORACLE FAIL op=%u reserved count=0x3FFF hdr=0x%08x\n", op, hdr);
            std::abort();
        }
        const uint32_t pkt_dw = 2u + count;
        if (pkt_dw > end_dw - i) {
            std::fprintf(stderr, "PM4-ORACLE FAIL op=%u truncated pkt hdr=0x%08x need=%u rem=%u\n",
                         op, hdr, pkt_dw, end_dw - i);
            std::abort();
        }
        i += pkt_dw;
    }
    if (i != end_dw) {
        std::fprintf(stderr, "PM4-ORACLE FAIL op=%u framing mismatch i=%u end=%u\n", op, i, end_dw);
        std::abort();
    }
}

void check_post_emit(const pm4_cmdbuf_t &cb, uint32_t old_len, int old_err,
                     int rc, bool check_framing, uint8_t op) {
    if (cb.len_dw > cb.cap_dw) {
        std::fprintf(stderr, "PM4-ORACLE FAIL op=%u len=%u > cap=%u\n", op, cb.len_dw, cb.cap_dw);
        std::abort();
    }
    if (pm4_bytes(&cb) != cb.len_dw * 4u) {
        std::fprintf(stderr, "PM4-ORACLE FAIL op=%u bytes=%u != len*4=%u\n", op, pm4_bytes(&cb), cb.len_dw * 4u);
        std::abort();
    }

    if (old_err != 0) {
        // Sticky error: must not mutate length or error code.
        if (rc != -old_err || cb.err != old_err || cb.len_dw != old_len) {
            std::fprintf(stderr, "PM4-ORACLE FAIL op=%u sticky-err violation: old_err=%d new_err=%d rc=%d old_len=%u new_len=%u\n",
                         op, old_err, cb.err, rc, old_len, cb.len_dw);
            std::abort();
        }
        return;
    }

    if (rc < 0) {
        // All-or-nothing failure: length must not advance, sticky err must match -rc.
        if (cb.len_dw != old_len) {
            std::fprintf(stderr, "PM4-ORACLE FAIL op=%u partial write on err=%d: old_len=%u new_len=%u\n",
                         op, rc, old_len, cb.len_dw);
            std::abort();
        }
        if (cb.buf != nullptr && (cb.err == 0 || rc != -cb.err)) {
            std::fprintf(stderr, "PM4-ORACLE FAIL op=%u err mismatch: rc=%d cb.err=%d cap=%u\n",
                         op, rc, cb.err, cb.cap_dw);
            std::abort();
        }
        return;
    }

    if (rc != 0 || cb.err != 0 || cb.len_dw < old_len) {
        std::fprintf(stderr, "PM4-ORACLE FAIL op=%u bad success: rc=%d cb.err=%d old_len=%u new_len=%u\n",
                     op, rc, cb.err, old_len, cb.len_dw);
        std::abort();
    }
    if (check_framing && cb.len_dw > old_len) {
        verify_pm4_framing(cb.buf, old_len, cb.len_dw, op);
    }
}

inline void fix_bool(bool &b) {
    uint8_t raw = 0u;
    std::memcpy(&raw, &b, sizeof(raw));
    b = (raw & 1u) != 0u;
}

template <typename EnumT>
inline void fix_enum(EnumT &e, uint32_t mod) {
    uint32_t raw = 0u;
    std::memcpy(&raw, &e, sizeof(raw));
    raw %= mod;
    std::memcpy(&e, &raw, sizeof(raw));
}

void sanitize_bool_fields(gfx11_compute_state_t &st) {
    fix_bool(st.emit_static_mgmt);
}
void sanitize_bool_fields(gfx11_color_target_t &ct) {
    fix_bool(ct.dcc_enabled);
    fix_enum(ct.format, 64u);
}
void sanitize_bool_fields(gfx11_ngg_state_t &gs) {
    fix_bool(gs.wave32);
    fix_bool(gs.passthrough);
    fix_bool(gs.passthrough_no_msg);
    fix_bool(gs.is_mesh);
}
void sanitize_bool_fields(gfx11_blend_state_t &bs) {
    fix_bool(bs.enable);
    fix_bool(bs.emit_const_color);
    fix_bool(bs.force_opt_none);
}
void sanitize_bool_fields(gfx11_depth_target_t &dt) {
    fix_bool(dt.z_read_only);
    fix_bool(dt.s_read_only);
    fix_bool(dt.htile_enabled);
    fix_bool(dt.htile_decompress);
}
void sanitize_bool_fields(gfx11_depth_stencil_state_t &ds) {
    fix_bool(ds.z_test_enable);
    fix_bool(ds.z_write_enable);
    fix_bool(ds.stencil_enable);
    fix_bool(ds.backface_enable);
    fix_bool(ds.has_back_masks);
}
void sanitize_bool_fields(gfx11_image2d_desc_t &d) {
    fix_bool(d.is_array);
    fix_bool(d.dcc_enabled);
    fix_bool(d.dcc_write_compress_enable);
    fix_bool(d.uav3d);
    fix_bool(d.is_storage);
    fix_bool(d.has_swizzle);
    fix_enum(d.format, 64u);
    fix_enum(d.dim, 12u);
}
void sanitize_bool_fields(gfx11_sampler_desc_t &d) {
    fix_bool(d.unnormalized_coords);
    fix_bool(d.has_wrap_w);
    fix_bool(d.has_lod_clamp);
    fix_bool(d.enable_cube_wrap);
    fix_bool(d.compare_enable);
    fix_enum(d.min_filter, 3u);
    fix_enum(d.mag_filter, 3u);
    fix_enum(d.wrap_u, 6u);
    fix_enum(d.wrap_v, 6u);
    fix_enum(d.wrap_w, 6u);
    fix_enum(d.border_color, 5u);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!data || size == 0u) return 0;

    Cursor cur(data, size);

    // Choose exact heap capacity (includes 0, tiny boundary sizes, and medium IBs up to 4096 dw).
    const uint8_t cap_sel = cur.u8();
    uint32_t cap_dw = 0u;
    if (cap_sel < 64u) cap_dw = cap_sel;                       // 0..63 (hits exact ENOBUFS boundaries!)
    else if (cap_sel < 128u) cap_dw = 256u + (cap_sel - 64u);  // 256..319 (preamble boundaries!)
    else cap_dw = static_cast<uint32_t>(cur.u16() % 4096u);    // 0..4095

    std::unique_ptr<uint32_t[]> storage;
    uint32_t *raw_buf = nullptr;
    if (cap_dw > 0u) {
        storage.reset(new uint32_t[cap_dw]);
        raw_buf = storage.get();
        std::memset(raw_buf, 0xCC, static_cast<size_t>(cap_dw) * sizeof(uint32_t));
    }

    pm4_cmdbuf_t cb{};
    pm4_init(&cb, raw_buf, cap_dw);

    bool have_prev_ngg = false;
    gfx11_ngg_state_t prev_ngg{};
    bool have_prev_ps = false;
    gfx11_ps_state_t prev_ps{};

    // Drive up to 32 operations per fuzz input.
    for (int step = 0; step < 32 && !cur.empty(); ++step) {
        const uint8_t op = cur.u8() % 38u;
        const uint32_t old_len = cb.len_dw;
        const int old_err = cb.err;
        int rc = 0;
        bool check_framing = true;

        switch (op) {
        case 0: { // pm4_reset (allows exercising post-error recovery + fresh capacity tests)
            pm4_reset(&cb);
            continue;
        }
        case 1: { // pm4_emit_raw
            uint32_t cnt = cur.u8() % 32u;
            uint32_t tmp[32];
            for (uint32_t i = 0; i < cnt; ++i) tmp[i] = cur.u32();
            rc = pm4_emit_raw(&cb, cur.flag() ? tmp : nullptr, cnt);
            check_framing = false;
            break;
        }
        case 2: { // pm4_emit_nop
            const uint32_t pad = cur.flag() ? (cur.u16() & 0x400Fu) : (cur.u8() % 16u);
            rc = pm4_emit_nop(&cb, pad);
            break;
        }
        case 3: { // pm4_emit_set_sh_reg
            const uint32_t off = cur.flag() ? (0xB000u + (cur.u16() & 0x0FFCu)) : cur.u32();
            const uint32_t cnt = cur.u8() % 18u;
            uint32_t vals[18];
            for (uint32_t i = 0; i < cnt; ++i) vals[i] = cur.u32();
            rc = pm4_emit_set_sh_reg(&cb, off, cur.flag() ? vals : nullptr, cnt);
            break;
        }
        case 4: { // pm4_emit_load_sh_reg_index
            const uint64_t va = cur.gpu_va();
            const uint32_t off = cur.flag() ? (0xB000u + (cur.u16() & 0x0FFCu)) : cur.u32();
            const uint32_t cnt = cur.u8() % 20u;
            rc = pm4_emit_load_sh_reg_index(&cb, va, off, cnt);
            break;
        }
        case 5: { // pm4_emit_write_data_mem
            const uint64_t va = cur.gpu_va();
            const uint32_t cnt = cur.u8() % 18u;
            uint32_t vals[18];
            for (uint32_t i = 0; i < cnt; ++i) vals[i] = cur.u32();
            rc = pm4_emit_write_data_mem(&cb, va, cur.flag() ? vals : nullptr, cnt, cur.flag());
            break;
        }
        case 6: { // pm4_emit_dma_data_copy
            const uint64_t dst = cur.gpu_va();
            const uint64_t src = cur.gpu_va();
            const uint32_t bytes = cur.flag() ? cur.u32() : static_cast<uint32_t>(cur.u16()) * 4u;
            rc = pm4_emit_dma_data_copy(&cb, dst, src, bytes);
            break;
        }
        case 7: { // pm4_emit_dma_data_fill
            const uint64_t dst = cur.gpu_va();
            const uint32_t val = cur.u32();
            const uint32_t bytes = cur.flag() ? cur.u32() : static_cast<uint32_t>(cur.u16()) * 4u;
            rc = pm4_emit_dma_data_fill(&cb, dst, val, bytes);
            break;
        }
        case 8: { // pm4_emit_acquire_mem_gfx11
            const uint32_t gcr = cur.flag() ? (cur.u32() & GFX11_GCR_CNTL_MASK) : cur.u32();
            rc = pm4_emit_acquire_mem_gfx11(&cb, gcr);
            break;
        }
        case 9: { // pm4_emit_compute_state
            gfx11_compute_state_t st{};
            cur.fill_pod(st);
            sanitize_bool_fields(st);
            if (cur.flag()) {
                st.pgm_va = cur.gpu_va();
                st.num_thread_x = 1u + (st.num_thread_x % 1024u);
                st.num_thread_y = 1u + (st.num_thread_y % 64u);
                st.num_thread_z = 1u + (st.num_thread_z % 64u);
                st.num_user_data = st.num_user_data % 18u;
                st.partial_thread_x &= 0xFFFFu;
                st.partial_thread_y &= 0xFFFFu;
                st.partial_thread_z &= 0xFFFFu;
                if (st.tmpring_size == 0u) st.scratch_va = 0u;
                else st.scratch_va &= ~0xFFull;
            }
            rc = pm4_emit_compute_state(&cb, &st);
            break;
        }
        case 10: { // pm4_emit_compute_user_data
            uint32_t ud[18];
            const uint32_t cnt = cur.u8() % 18u;
            for (uint32_t i = 0; i < cnt; ++i) ud[i] = cur.u32();
            rc = pm4_emit_compute_user_data(&cb, cur.flag() ? ud : nullptr, cnt);
            break;
        }
        case 11: { // pm4_emit_cs_partial_flush
            rc = pm4_emit_cs_partial_flush(&cb);
            break;
        }
        case 12: { // pm4_emit_timestamp_top / eop
            const uint64_t va = cur.gpu_va();
            rc = cur.flag() ? pm4_emit_timestamp_top(&cb, va) : pm4_emit_timestamp_eop(&cb, va);
            break;
        }
        case 13: { // pm4_emit_dispatch_direct / indirect
            if (cur.flag()) {
                rc = pm4_emit_dispatch_direct(&cb, cur.u16(), cur.u16(), cur.u16(), cur.u32());
            } else {
                rc = pm4_emit_dispatch_indirect(&cb, cur.gpu_va(), cur.u32());
            }
            break;
        }
        case 14: { // pm4_emit_set_context_reg / uconfig_reg
            const uint32_t cnt = cur.u8() % 16u;
            uint32_t vals[16];
            for (uint32_t i = 0; i < cnt; ++i) vals[i] = cur.u32();
            if (cur.flag()) {
                const uint32_t off = cur.flag() ? (0x28000u + (cur.u16() & 0x0FFCu)) : cur.u32();
                rc = pm4_emit_set_context_reg(&cb, off, vals, cnt);
            } else {
                const uint32_t off = cur.flag() ? (0x30000u + (cur.u16() & 0x3FFCu)) : cur.u32();
                rc = pm4_emit_set_uconfig_reg(&cb, off, vals, cnt);
            }
            break;
        }
        case 15: { // context_control / clear_state / event_write / pfp_sync_me
            const uint8_t sub = cur.u8() & 3u;
            if (sub == 0u) rc = pm4_emit_context_control(&cb, cur.flag(), cur.flag());
            else if (sub == 1u) rc = pm4_emit_clear_state(&cb);
            else if (sub == 2u) rc = pm4_emit_event_write(&cb, cur.u8() & 0x7Fu, cur.u8() & 0x1Fu);
            else rc = pm4_emit_pfp_sync_me(&cb);
            break;
        }
        case 16: { // CB/DB flushes (PWS + mem + hot_gl2)
            const uint8_t sub = cur.u8() & 3u;
            if (sub == 0u) rc = pm4_emit_gfx_flush_cb_db(&cb);
            else if (sub == 1u) rc = pm4_emit_gfx_flush_cb_db_hot_gl2(&cb);
            else if (sub == 2u) rc = pm4_emit_gfx_flush_cb_db_mem(&cb, cur.gpu_va(), cur.u32());
            else rc = pm4_emit_gfx_flush_cb_db_mem_hot_gl2(&cb, cur.gpu_va(), cur.u32());
            break;
        }
        case 17: { // pm4_emit_gfx11_attr_ring_eop
            const uint64_t ava = cur.gpu_va();
            const uint32_t asz = cur.flag() ? (static_cast<uint32_t>(cur.u8() & 0xFFu) << 16) : cur.u32();
            rc = pm4_emit_gfx11_attr_ring_eop(&cb, ava, asz, cur.gpu_va(), cur.u32());
            break;
        }
        case 18: { // pm4_pad_ib_8dw
            rc = pm4_pad_ib_8dw(&cb);
            if (rc == 0 && (cb.len_dw & 7u) != 0u) std::abort();
            break;
        }
        case 19: { // pm4_emit_gfx11_preamble
            rc = pm4_emit_gfx11_preamble(&cb);
            break;
        }
        case 20: { // pm4_emit_gfx11_border_color_base / compute_border_color_base
            const uint64_t va = cur.gpu_va();
            rc = cur.flag() ? pm4_emit_gfx11_border_color_base(&cb, va)
                            : pm4_emit_compute_border_color_base(&cb, va);
            break;
        }
        case 21: { // pm4_emit_gfx11_viewport_scissor
            rc = pm4_emit_gfx11_viewport_scissor(&cb, cur.u16(), cur.u16(), cur.flag());
            break;
        }
        case 22: { // pm4_emit_gfx11_color_target_mrt
            const uint32_t mrt = cur.u8() % 10u;
            gfx11_color_target_t ct{};
            cur.fill_pod(ct);
            sanitize_bool_fields(ct);
            if (cur.flag()) {
                ct.base_va = cur.gpu_va();
                ct.format = static_cast<gfx11_color_format_t>(cur.u8() % 64u);
                ct.width = 1u + (cur.u16() % 4096u);
                ct.height = 1u + (cur.u16() % 4096u);
                ct.swizzle_mode = cur.u8() % 33u;
                ct.pitch_pixels = (ct.swizzle_mode == 0u) ? ((ct.width + 63u) & ~63u) : 0u;
                ct.num_samples = 1u << (cur.u8() & 3u);
                ct.mip_level = cur.u8() % 16u;
                ct.max_mip = cur.u8() % 16u;
                ct.slice_start = cur.u16() % 8200u;
                ct.slice_max = cur.u16() % 8200u;
                ct.tile_swizzle &= 0xFFFCu;
                if (ct.dcc_enabled) {
                    ct.dcc_meta_va = cur.gpu_va();
                    ct.dcc_meta_alignment = 256ull << (cur.u8() & 7u);
                    ct.dcc_max_comp_block = cur.u8() & 3u;
                }
            }
            rc = pm4_emit_gfx11_color_target_mrt(&cb, mrt, &ct);
            break;
        }
        case 23: { // pm4_emit_gfx11_ngg_state / diff
            gfx11_ngg_state_t gs{};
            cur.fill_pod(gs);
            sanitize_bool_fields(gs);
            if (cur.flag()) {
                gs.pgm_va = cur.gpu_va();
                gs.num_user_data = cur.u8() % 18u;
                gs.max_vert_out = cur.u16() & 0x0FFFu;
                gs.vgt_gs_out_prim_type = cur.u8() & 0x7Fu;
            }
            const bool use_diff = have_prev_ngg && cur.flag();
            rc = pm4_emit_gfx11_ngg_state_diff(&cb, &gs, use_diff ? &prev_ngg : nullptr);
            if (rc == 0) {
                prev_ngg = gs;
                have_prev_ngg = true;
            }
            break;
        }
        case 24: { // pm4_emit_gfx11_ps_state / diff
            gfx11_ps_state_t ps{};
            cur.fill_pod(ps);
            if (cur.flag()) {
                ps.pgm_va = cur.gpu_va();
                ps.num_user_data = cur.u8() % 18u;
                ps.num_ps_inputs = cur.u8() % 34u;
                ps.spi_shader_z_format = cur.u8() & 0x1Fu;
            }
            const bool use_diff = have_prev_ps && cur.flag();
            rc = pm4_emit_gfx11_ps_state_diff(&cb, &ps, use_diff ? &prev_ps : nullptr);
            if (rc == 0) {
                prev_ps = ps;
                have_prev_ps = true;
            }
            break;
        }
        case 25: { // draw_index_auto_ex / draw_indexed_ex
            const uint32_t pt = cur.u8() % 32u;
            if (cur.flag()) {
                rc = pm4_emit_gfx11_draw_index_auto_ex(&cb, pt, cur.u32(), cur.u32(),
                                                       cur.flag(), cur.flag());
            } else {
                const bool u32_idx = cur.flag();
                const uint64_t iva = cur.gpu_va();
                const uint32_t icnt = cur.u16();
                const uint32_t max_icnt = cur.flag() ? (icnt + cur.u16()) : cur.u16();
                rc = pm4_emit_gfx11_draw_indexed_ex(&cb, pt, u32_idx, iva, max_icnt,
                                                    icnt, cur.u16(),
                                                    cur.flag(), cur.flag(), cur.flag(), cur.flag());
            }
            break;
        }
        case 26: { // draw_indirect / draw_indexed_indirect (_ex and legacy)
            const uint32_t pt = cur.u8() % 32u;
            const uint64_t ind_va = cur.gpu_va();
            const uint32_t r0 = cur.flag() ? (0xB000u + (cur.u16() & 0x0FFCu)) : (cur.flag() ? 0u : cur.u32());
            const uint32_t r1 = cur.flag() ? (0xB000u + (cur.u16() & 0x0FFCu)) : (cur.flag() ? 0u : cur.u32());
            const uint8_t sub = cur.u8() & 3u;
            if (sub == 0u) {
                rc = pm4_emit_gfx11_draw_indirect_ex(&cb, pt, ind_va, r0, r1);
            } else if (sub == 1u) {
                rc = pm4_emit_gfx11_draw_indexed_indirect_ex(&cb, pt, cur.flag(), cur.gpu_va(),
                                                             cur.u32(), ind_va, r0, r1);
            } else if (sub == 2u) {
                rc = pm4_emit_gfx11_draw_indirect(&cb, pt, ind_va, r0, cur.flag());
            } else {
                rc = pm4_emit_gfx11_draw_indexed_indirect(&cb, pt, cur.flag(), cur.gpu_va(),
                                                          cur.u32(), ind_va, r0, cur.flag());
            }
            break;
        }
        case 27: { // dispatch_mesh_direct / indirect
            if (cur.flag()) {
                rc = pm4_emit_gfx11_dispatch_mesh_direct(&cb, cur.u16(), cur.u16(), cur.u16());
            } else {
                const uint32_t reg = cur.flag() ? (0xB000u + (cur.u16() & 0x0FFCu)) : 0u;
                rc = pm4_emit_gfx11_dispatch_mesh_indirect(&cb, cur.gpu_va(), reg);
            }
            break;
        }
        case 28: { // pm4_emit_gfx11_blend_state_mrt
            const uint32_t nm = cur.u8() % 10u;
            gfx11_blend_state_t bs[8]{};
            for (uint32_t i = 0; i < (nm <= 8u ? nm : 8u); ++i) {
                cur.fill_pod(bs[i]);
                sanitize_bool_fields(bs[i]);
            }
            rc = pm4_emit_gfx11_blend_state_mrt(&cb, bs, nm);
            break;
        }
        case 29: { // pm4_emit_gfx11_rbplus_state_mrt
            const uint32_t nm = cur.u8() % 10u;
            gfx11_rbplus_mrt_t mrts[8]{};
            for (uint32_t i = 0; i < (nm <= 8u ? nm : 8u); ++i) {
                mrts[i].has_rt = cur.flag();
                mrts[i].format = static_cast<gfx11_color_format_t>(cur.u8() % 64u);
                mrts[i].write_mask = cur.u8();
            }
            rc = pm4_emit_gfx11_rbplus_state_mrt(&cb, mrts, nm, cur.u32());
            break;
        }
        case 30: { // pm4_emit_gfx11_msaa_state_ex + gfx11_pa_sc_aa_config_for_samples_ex
            const uint32_t samples = cur.flag() ? (1u << (cur.u8() & 3u)) : cur.u8();
            ninpia_custom_msaa_t custom{};
            cur.fill_pod(custom);
            const ninpia_custom_msaa_t *cptr = cur.flag() ? &custom : nullptr;
            volatile uint32_t cfg = gfx11_pa_sc_aa_config_for_samples_ex(samples, cptr);
            (void)cfg;
            rc = pm4_emit_gfx11_msaa_state_ex(&cb, samples, cptr);
            break;
        }
        case 31: { // pm4_emit_gfx11_depth_target
            gfx11_depth_target_t dt{};
            cur.fill_pod(dt);
            sanitize_bool_fields(dt);
            if (cur.flag()) {
                dt.z_va = cur.gpu_va();
                dt.s_va = cur.gpu_va();
                dt.htile_va = cur.gpu_va();
                dt.z_format = cur.u8() % 5u;
                dt.s_format = cur.u8() % 3u;
                dt.z_swizzle_mode = cur.u8() % 33u;
                dt.s_swizzle_mode = cur.u8() % 33u;
                dt.width = 1u + (cur.u16() % 4096u);
                dt.height = 1u + (cur.u16() % 4096u);
                dt.num_samples = 1u << (cur.u8() & 3u);
                dt.mip_level = cur.u8() % 16u;
                dt.max_mip = cur.u8() % 16u;
                dt.slice_start = cur.u16() % 8200u;
                dt.slice_max = cur.u16() % 8200u;
            }
            rc = pm4_emit_gfx11_depth_target(&cb, &dt);
            break;
        }
        case 32: { // pm4_emit_gfx11_depth_stencil_state
            gfx11_depth_stencil_state_t ds{};
            cur.fill_pod(ds);
            sanitize_bool_fields(ds);
            rc = pm4_emit_gfx11_depth_stencil_state(&cb, &ds);
            break;
        }
        case 33: { // gfx11_make_buffer_srd (pure SRD builder, no cmdbuf mutation)
            uint32_t srd[4] = {};
            gfx11_make_buffer_srd(srd, cur.gpu_va(), cur.u32(), cur.u32());
            volatile uint32_t sink = srd[0] ^ srd[1] ^ srd[2] ^ srd[3];
            (void)sink;
            continue;
        }
        case 34: { // gfx11_make_image2d_srd
            gfx11_image2d_desc_t d{};
            cur.fill_pod(d);
            sanitize_bool_fields(d);
            if (cur.flag()) {
                d.base_va = cur.gpu_va();
                d.format = static_cast<gfx11_color_format_t>(cur.u8() % 64u);
                d.dim = static_cast<gfx11_img_dim_t>(cur.u8() % 10u);
                d.width = 1u + (cur.u16() % 4096u);
                d.height = (d.dim == GFX11_IMG_DIM_1D || d.dim == GFX11_IMG_DIM_1D_ARRAY)
                               ? 1u
                               : (1u + (cur.u16() % 4096u));
                d.swizzle_mode = cur.u8() % 33u;
                d.pitch_pixels = (d.swizzle_mode == 0u) ? ((d.width + 63u) & ~63u) : 0u;
                d.array_layers = cur.u8();
                d.depth = cur.u8();
                d.base_array = cur.u16() % 16400u;
                d.num_levels = cur.u8() % 16u;
                d.base_level = cur.u8() % 16u;
                d.last_level = cur.u8() % 16u;
                d.num_samples = (d.dim == GFX11_IMG_DIM_2D_MSAA) ? (1u << (cur.u8() & 3u)) : 1u;
                d.tile_swizzle &= 0xFFFFu;
                if (d.dcc_enabled) {
                    d.dcc_meta_va = cur.gpu_va();
                    d.dcc_meta_alignment = 256ull << (cur.u8() & 7u);
                    d.dcc_max_comp_block = cur.u8() & 3u;
                }
            }
            uint32_t srd[8] = {};
            (void)gfx11_make_image2d_srd(srd, &d);
            volatile uint32_t sink = srd[0] ^ srd[7];
            (void)sink;
            continue;
        }
        case 35: { // gfx11_make_sampler_srd
            gfx11_sampler_desc_t d{};
            cur.fill_pod(d);
            sanitize_bool_fields(d);
            if (cur.flag()) {
                d.min_filter = static_cast<gfx11_sampler_filter_t>(cur.u8() % 3u);
                d.mag_filter = static_cast<gfx11_sampler_filter_t>(cur.u8() % 3u);
                d.wrap_u = static_cast<gfx11_sampler_wrap_t>(cur.u8() % 6u);
                d.wrap_v = static_cast<gfx11_sampler_wrap_t>(cur.u8() % 6u);
                d.wrap_w = static_cast<gfx11_sampler_wrap_t>(cur.u8() % 6u);
                d.border_color = static_cast<gfx11_sampler_border_t>(cur.u8() % 5u);
                d.min_lod = cur.f32();
                d.max_lod = cur.f32();
                d.mip_filter = cur.u8() % 4u;
                d.compare_func = cur.u8() % 10u;
                d.max_anisotropy = cur.u8() % 20u;
            }
            uint32_t srd[4] = {};
            (void)gfx11_make_sampler_srd(srd, &d);
            volatile uint32_t sink = srd[0] ^ srd[3];
            (void)sink;
            continue;
        }
        case 36: { // NULL cb / NULL desc defensive checks (must never crash)
            (void)pm4_emit_nop(nullptr, 0u);
            (void)pm4_emit_compute_state(nullptr, nullptr);
            (void)pm4_emit_gfx11_color_target0(nullptr, nullptr);
            (void)pm4_emit_gfx11_depth_target(nullptr, nullptr);
            (void)pm4_emit_gfx11_depth_stencil_state(nullptr, nullptr);
            (void)pm4_emit_gfx11_blend_state(nullptr, nullptr);
            (void)pm4_emit_gfx11_rbplus_state(nullptr, false, GFX11_FMT_BGRA8_UNORM, 0u, 0u);
            (void)pm4_emit_gfx11_ngg_state(nullptr, nullptr);
            (void)pm4_emit_gfx11_ps_state(nullptr, nullptr);
            (void)gfx11_make_image2d_srd(nullptr, nullptr);
            (void)gfx11_make_sampler_srd(nullptr, nullptr);
            gfx11_make_buffer_srd(nullptr, 0u, 0u, 0u);
            continue;
        }
        case 37: { // pm4_emit_gfx11_rbplus_state (1-MRT convenience wrapper)
            rc = pm4_emit_gfx11_rbplus_state(&cb, cur.flag(),
                                             static_cast<gfx11_color_format_t>(cur.u8() % 64u),
                                             cur.u32(), cur.u8());
            break;
        }
        default:
            continue;
        }

        check_post_emit(cb, old_len, old_err, rc, check_framing, op);
    }

    return 0;
}
