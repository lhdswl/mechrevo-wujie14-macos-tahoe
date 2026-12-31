/*
 * ninpia_ucode_hdr.h — Header-driven AMD microcode binary slice parser.
 *
 * Parses standard MIT AMD firmware headers (common_firmware_header,
 * sdma_firmware_header_v2_0, mes_firmware_header_v1_0, imu_firmware_header_v1_0,
 * rlc_firmware_header_v2_2) so ninpiabringup works cleanly across ANY upstream
 * linux-firmware/amdgpu release without hardcoded byte offsets.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_UCODE_HDR_H
#define NINPIA_UCODE_HDR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t   off;
    size_t   size;
    uint32_t fw_type;
    uint64_t stage_off;
} ninpia_fw_slice_t;

static inline uint32_t ninpia_u32_le(const uint8_t *buf, size_t off) {
    return (uint32_t)buf[off]
         | ((uint32_t)buf[off + 1] << 8)
         | ((uint32_t)buf[off + 2] << 16)
         | ((uint32_t)buf[off + 3] << 24);
}

static inline bool ninpia_slice_valid(size_t off, size_t sz, size_t file_len) {
    return sz > 0 && off >= 32 && off < file_len && sz <= (file_len - off);
}

/* common_firmware_header: +20 ucode_size_bytes, +24 ucode_array_offset_bytes */
static inline bool ninpia_ucode_parse_common(const uint8_t *hdr, size_t hdr_len,
                                             size_t file_len, size_t *out_off, size_t *out_sz) {
    if (!hdr || hdr_len < 32 || file_len < 64) return false;
    size_t sz  = ninpia_u32_le(hdr, 20);
    size_t off = ninpia_u32_le(hdr, 24);
    if (!ninpia_slice_valid(off, sz, file_len)) return false;
    *out_off = off;
    *out_sz  = sz;
    return true;
}

/* sdma_firmware_header_v2_0: ctx at common uoff with +36 size; ctl at +48 off, +52 size */
static inline bool ninpia_ucode_parse_sdma(const uint8_t *hdr, size_t hdr_len, size_t file_len,
                                           ninpia_fw_slice_t out[2]) {
    if (!hdr || hdr_len < 64 || file_len < 256) return false;
    size_t uoff   = ninpia_u32_le(hdr, 24);
    size_t ctx_sz = ninpia_u32_le(hdr, 36);
    size_t ctl_of = ninpia_u32_le(hdr, 48);
    size_t ctl_sz = ninpia_u32_le(hdr, 52);
    if (!ninpia_slice_valid(uoff, ctx_sz, file_len) ||
        !ninpia_slice_valid(ctl_of, ctl_sz, file_len)) {
        return false;
    }
    out[0] = (ninpia_fw_slice_t){ uoff,   ctx_sz, 71u, 0x380000ull };
    out[1] = (ninpia_fw_slice_t){ ctl_of, ctl_sz, 72u, 0x3C0000ull };
    return true;
}

/* mes_firmware_header_v1_0: +36 code_sz, +40 code_off, +48 data_sz, +52 data_off */
static inline bool ninpia_ucode_parse_mes(const uint8_t *hdr, size_t hdr_len, size_t file_len,
                                          uint32_t code_ty, uint64_t code_stage,
                                          uint32_t data_ty, uint64_t data_stage,
                                          ninpia_fw_slice_t out[2]) {
    if (!hdr || hdr_len < 64 || file_len < 256) return false;
    size_t code_sz = ninpia_u32_le(hdr, 36);
    size_t code_of = ninpia_u32_le(hdr, 40);
    size_t data_sz = ninpia_u32_le(hdr, 48);
    size_t data_of = ninpia_u32_le(hdr, 52);
    if (!ninpia_slice_valid(code_of, code_sz, file_len) ||
        !ninpia_slice_valid(data_of, data_sz, file_len)) {
        return false;
    }
    out[0] = (ninpia_fw_slice_t){ code_of, code_sz, code_ty, code_stage };
    out[1] = (ninpia_fw_slice_t){ data_of, data_sz, data_ty, data_stage };
    return true;
}

/* imu_firmware_header_v1_0: +32 iram_sz, +36 iram_off, +40 dram_sz, +44 dram_off (relative to uoff) */
static inline bool ninpia_ucode_parse_imu(const uint8_t *hdr, size_t hdr_len, size_t file_len,
                                          ninpia_fw_slice_t out[2]) {
    if (!hdr || hdr_len < 64 || file_len < 256) return false;
    size_t uoff    = ninpia_u32_le(hdr, 24);
    size_t iram_sz = ninpia_u32_le(hdr, 32);
    size_t iram_of = ninpia_u32_le(hdr, 36);
    size_t dram_sz = ninpia_u32_le(hdr, 40);
    size_t dram_of = ninpia_u32_le(hdr, 44);
    if (iram_of < uoff) {
        iram_of += uoff;
        dram_of += uoff;
    }
    if (!ninpia_slice_valid(iram_of, iram_sz, file_len) ||
        !ninpia_slice_valid(dram_of, dram_sz, file_len)) {
        return false;
    }
    out[0] = (ninpia_fw_slice_t){ iram_of, iram_sz, 68u, 0x500000ull };
    out[1] = (ninpia_fw_slice_t){ dram_of, dram_sz, 69u, 0x600000ull };
    return true;
}

/* rlc_firmware_header_v2_2 (GC 11.0.1): IRAM(20), DRAM(21), RLCP(26), RLCV(48), GTAP(25), RLC_G(8) */
static inline bool ninpia_ucode_parse_rlc(const uint8_t *hdr, size_t hdr_len, size_t file_len,
                                          ninpia_fw_slice_t out[6]) {
    if (!hdr || hdr_len < 192 || file_len < 256) return false;
    ninpia_fw_slice_t tmp[6] = {
        { ninpia_u32_le(hdr, 136), ninpia_u32_le(hdr, 132), 20u, 0x700000ull },
        { ninpia_u32_le(hdr, 152), ninpia_u32_le(hdr, 148), 21u, 0x720000ull },
        { ninpia_u32_le(hdr, 160), ninpia_u32_le(hdr, 156), 26u, 0x800000ull },
        { ninpia_u32_le(hdr, 168), ninpia_u32_le(hdr, 164), 48u, 0x840000ull },
        { ninpia_u32_le(hdr, 184), ninpia_u32_le(hdr, 180), 25u, 0x880000ull },
        { ninpia_u32_le(hdr, 24),  ninpia_u32_le(hdr, 20),   8u, 0x300000ull },
    };
    for (int i = 0; i < 6; i++) {
        if (!ninpia_slice_valid(tmp[i].off, tmp[i].size, file_len)) return false;
        out[i] = tmp[i];
    }
    return true;
}

#endif /* NINPIA_UCODE_HDR_H */
