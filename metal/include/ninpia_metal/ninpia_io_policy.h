// Pure C/C++ policy helpers for Metal 3 MTLIOCommandQueue / MTLIOCommandBuffer
// and Metal 3.2 MTLResidencySet (NinpiaMetal M16 / v64).
// Zero ObjC/Metal/GPU dependencies so host ASan+UBSan tests verify every boundary.
#ifndef NINPIA_IO_POLICY_H
#define NINPIA_IO_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NinpiaIoTexSpan {
    bool     valid;
    uint64_t bytes_per_row;
    uint64_t bytes_per_image;
    uint64_t total_bytes;
} NinpiaIoTexSpan;

static inline bool ninpia_io_add_overflow_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) {
        return true;
    }
    *out = a + b;
    return false;
}

static inline bool ninpia_io_mul_overflow_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) {
        return true;
    }
    *out = a * b;
    return false;
}

// Validate a buffer IO load span against both destination buffer capacity and source file length.
static inline bool ninpia_io_validate_buffer_span(uint64_t dst_offset,
                                               uint64_t size,
                                               uint64_t dst_buf_len,
                                               uint64_t src_offset,
                                               uint64_t src_file_size) {
    uint64_t dst_end = 0u;
    uint64_t src_end = 0u;
    if (ninpia_io_add_overflow_u64(dst_offset, size, &dst_end))
        return false;
    if (ninpia_io_add_overflow_u64(src_offset, size, &src_end))
        return false;
    if (dst_end > dst_buf_len)
        return false;
    if (src_end > src_file_size)
        return false;
    return true;
}

// Compute exact byte span to read from a file for MTLIOCommandBuffer loadTexture:...
// Supports both uncompressed (block_w=1, block_h=1) and block-compressed (e.g. BC 4x4) formats,
// 1D/2D/3D extents, and checks against source file size with full 64-bit overflow guards.
static inline NinpiaIoTexSpan ninpia_io_calc_texture_span(uint64_t width,
                                                    uint64_t height,
                                                    uint64_t depth,
                                                    uint32_t bytes_per_block,
                                                    uint32_t block_w,
                                                    uint32_t block_h,
                                                    uint64_t src_bpr,
                                                    uint64_t src_bpi,
                                                    uint64_t src_offset,
                                                    uint64_t src_file_size) {
    NinpiaIoTexSpan r;
    r.valid = false;
    r.bytes_per_row = 0u;
    r.bytes_per_image = 0u;
    r.total_bytes = 0u;

    if (width == 0u || height == 0u || depth == 0u ||
        bytes_per_block == 0u || block_w == 0u || block_h == 0u) {
        return r;
    }

    uint64_t bw_num = 0u, bh_num = 0u;
    if (ninpia_io_add_overflow_u64(width, block_w - 1u, &bw_num))
        return r;
    if (ninpia_io_add_overflow_u64(height, block_h - 1u, &bh_num))
        return r;
    const uint64_t blocks_x = bw_num / block_w;
    const uint64_t blocks_y = bh_num / block_h;

    uint64_t min_row_bytes = 0u;
    if (ninpia_io_mul_overflow_u64(blocks_x, bytes_per_block, &min_row_bytes))
        return r;

    const uint64_t bpr = (src_bpr > 0u) ? src_bpr : min_row_bytes;
    if (bpr < min_row_bytes)
        return r;

    uint64_t min_img_bytes = 0u;
    if (ninpia_io_mul_overflow_u64(bpr, blocks_y, &min_img_bytes))
        return r;

    const uint64_t bpi = (src_bpi > 0u) ? src_bpi : min_img_bytes;
    if (depth > 1u && bpi < min_img_bytes)
        return r;

    // Exact tight byte footprint needed in staging buffer & file read:
    //   depth == 1: (blocks_y - 1) * bpr + min_row_bytes (or full blocks_y * bpr when bpi==0;
    //               use full blocks_y * bpr so GPU blit copyFromBuffer never reads past staging!)
    //   depth >  1: (depth - 1) * bpi + min_img_bytes (use depth * bpi if bpi >= min_img_bytes)
    uint64_t total = 0u;
    if (depth == 1u) {
        total = min_img_bytes;
    } else {
        uint64_t lead = 0u;
        if (ninpia_io_mul_overflow_u64(depth - 1u, bpi, &lead))
            return r;
        if (ninpia_io_add_overflow_u64(lead, min_img_bytes, &total))
            return r;
    }

    uint64_t src_end = 0u;
    if (ninpia_io_add_overflow_u64(src_offset, total, &src_end))
        return r;
    if (src_end > src_file_size)
        return r;

    r.valid = true;
    r.bytes_per_row = bpr;
    r.bytes_per_image = (depth > 1u) ? bpi : min_img_bytes;
    r.total_bytes = total;
    return r;
}

// Validate copyStatusToBuffer:offset: destination bounds and return write width (8 bytes = sizeof(MTLIOStatus),
// or 4 bytes defensive fallback if caller passed a tight 4-byte slot, 0 = invalid).
static inline uint32_t ninpia_io_status_write_bytes(uint64_t dst_offset, uint64_t dst_buf_len) {
    uint64_t end8 = 0u;
    if (!ninpia_io_add_overflow_u64(dst_offset, 8u, &end8) && end8 <= dst_buf_len)
        return 8u;
    uint64_t end4 = 0u;
    if (!ninpia_io_add_overflow_u64(dst_offset, 4u, &end4) && end4 <= dst_buf_len)
        return 4u;
    return 0u;
}

/* ==========================================================================
 * Metal 3 Compressed MTLIOFileHandle Container Policy (v67)
 * Verified binary layout produced by Apple Metal MTLIOCreateCompressionContext:
 *   Header (24 B): uint32 magic (0xBADC0FEE), uint32 version (0),
 *                  uint64 chunk_size, uint64 num_chunks
 *   Table (num_chunks * 24 B):
 *     { uint64 is_compressed (0=raw, 1=compressed), uint64 file_offset, uint64 stored_size }
 * ========================================================================== */
#define NINPIA_MTLIO_COMP_MAGIC        0xBADC0FEEu
#define NINPIA_MTLIO_COMP_HEADER_BYTES 24u
#define NINPIA_MTLIO_COMP_ENTRY_BYTES  24u
#define NINPIA_MTLIO_COMP_MIN_CHUNK    4096ull
#define NINPIA_MTLIO_COMP_MAX_CHUNK    (64ull * 1024ull * 1024ull)
#define NINPIA_MTLIO_COMP_MAX_CHUNKS   (1ull << 20) /* 1M chunks max */

typedef struct NinpiaMtlioCompChunk {
    uint64_t is_compressed;
    uint64_t file_offset;
    uint64_t stored_size;
} NinpiaMtlioCompChunk;

typedef struct NinpiaMtlioCompHeader {
    bool     valid;
    uint64_t chunk_size;
    uint64_t num_chunks;
    uint64_t table_end;
} NinpiaMtlioCompHeader;

static inline uint32_t ninpia_io_rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t ninpia_io_rd_u64_le(const uint8_t *p) {
    return (uint64_t)ninpia_io_rd_u32_le(p) | ((uint64_t)ninpia_io_rd_u32_le(p + 4) << 32);
}

static inline NinpiaMtlioCompHeader ninpia_io_parse_comp_header(const uint8_t *hdr_bytes,
                                                          size_t hdr_len,
                                                          uint64_t raw_file_size) {
    NinpiaMtlioCompHeader out;
    out.valid = false;
    out.chunk_size = 0u;
    out.num_chunks = 0u;
    out.table_end = 0u;

    if (!hdr_bytes || hdr_len < NINPIA_MTLIO_COMP_HEADER_BYTES ||
        raw_file_size < NINPIA_MTLIO_COMP_HEADER_BYTES) {
        return out;
    }
    const uint32_t magic = ninpia_io_rd_u32_le(hdr_bytes + 0u);
    const uint32_t ver   = ninpia_io_rd_u32_le(hdr_bytes + 4u);
    const uint64_t chunk_sz   = ninpia_io_rd_u64_le(hdr_bytes + 8u);
    const uint64_t num_chunks = ninpia_io_rd_u64_le(hdr_bytes + 16u);
    if (magic != NINPIA_MTLIO_COMP_MAGIC || ver != 0u) {
        return out;
    }
    if (chunk_sz < NINPIA_MTLIO_COMP_MIN_CHUNK || chunk_sz > NINPIA_MTLIO_COMP_MAX_CHUNK) {
        return out;
    }
    if (num_chunks > NINPIA_MTLIO_COMP_MAX_CHUNKS) {
        return out;
    }
    uint64_t table_bytes = 0u;
    uint64_t table_end = 0u;
    if (ninpia_io_mul_overflow_u64(num_chunks, NINPIA_MTLIO_COMP_ENTRY_BYTES, &table_bytes) ||
        ninpia_io_add_overflow_u64(NINPIA_MTLIO_COMP_HEADER_BYTES, table_bytes, &table_end) ||
        table_end > raw_file_size) {
        return out;
    }
    out.valid = true;
    out.chunk_size = chunk_sz;
    out.num_chunks = num_chunks;
    out.table_end = table_end;
    return out;
}

static inline bool ninpia_io_validate_comp_chunk(const NinpiaMtlioCompChunk *c,
                                              uint64_t table_end,
                                              uint64_t raw_file_size,
                                              uint64_t chunk_size) {
    if (!c) return false;
    if (c->is_compressed > 1u) return false;
    if (c->file_offset < table_end) return false;
    uint64_t chunk_end = 0u;
    if (ninpia_io_add_overflow_u64(c->file_offset, c->stored_size, &chunk_end) ||
        chunk_end > raw_file_size) {
        return false;
    }
    if (c->is_compressed == 0u && c->stored_size > chunk_size) {
        return false;
    }
    /* Defensive bound for compressed chunk payload (incompressible data + framing). */
    if (c->stored_size > chunk_size + (1ull << 20)) {
        return false;
    }
    return true;
}

typedef struct NinpiaMtlioChunkSlice {
    bool     valid;
    uint64_t src_off;
    uint64_t dst_off;
    uint64_t copy_len;
} NinpiaMtlioChunkSlice;

static inline NinpiaMtlioChunkSlice ninpia_io_comp_chunk_slice(uint64_t chunk_idx,
                                                         uint64_t chunk_size,
                                                         uint64_t decoded_len,
                                                         uint64_t req_off,
                                                         uint64_t req_size) {
    NinpiaMtlioChunkSlice s;
    s.valid = false;
    s.src_off = 0u;
    s.dst_off = 0u;
    s.copy_len = 0u;
    if (chunk_size == 0u || req_size == 0u) return s;

    uint64_t chunk_base = 0u, chunk_end = 0u, req_end = 0u;
    if (ninpia_io_mul_overflow_u64(chunk_idx, chunk_size, &chunk_base) ||
        ninpia_io_add_overflow_u64(chunk_base, decoded_len, &chunk_end) ||
        ninpia_io_add_overflow_u64(req_off, req_size, &req_end)) {
        return s;
    }
    const uint64_t lo = (req_off > chunk_base) ? req_off : chunk_base;
    const uint64_t hi = (req_end < chunk_end) ? req_end : chunk_end;
    if (hi <= lo) return s;
    s.valid = true;
    s.src_off = lo - chunk_base;
    s.dst_off = lo - req_off;
    s.copy_len = hi - lo;
    return s;
}

/* ==========================================================================
 * Metal 3 Concurrent Shader Compilation Budget Policy (v67)
 * Aligns MTLDevice.maximumConcurrentCompilationTaskCount with M14A NinpiaCompileGate.
 * ========================================================================== */
static inline uint32_t ninpia_v67_concurrent_compile_tasks(bool maximize,
                                                        uint32_t phys_cpus,
                                                        bool serial_override,
                                                        uint32_t env_threads) {
    if (serial_override) return 1u;
    if (env_threads > 0u) {
        return (env_threads > 16u) ? 16u : env_threads;
    }
    uint32_t cpus = phys_cpus;
    if (cpus < 1u) cpus = 1u;
    if (cpus > 16u) cpus = 16u;
    if (maximize) {
        return cpus;
    }
    if (cpus == 1u) return 1u;
    const uint32_t half = cpus / 2u;
    return (half < 2u) ? 2u : half;
}

#ifdef __cplusplus
}
#endif

#endif // NINPIA_IO_POLICY_H
