// Host ASan+UBSan unit test for Metal 3 MTLIO policy helpers (M16 / v64).
#include "ninpia_metal/ninpia_io_policy.h"

#include <cassert>
#include <cstdio>

static void test_buffer_span_bounds() {
    assert(ninpia_io_validate_buffer_span(0, 4096, 4096, 0, 8192));
    assert(ninpia_io_validate_buffer_span(1024, 3072, 4096, 512, 3584));
    assert(ninpia_io_validate_buffer_span(0, 0, 0, 0, 0));
    // OOB destination
    assert(!ninpia_io_validate_buffer_span(1024, 4096, 4096, 0, 8192));
    // OOB source file (EOF overrun)
    assert(!ninpia_io_validate_buffer_span(0, 4096, 8192, 5000, 8192));
    // Overflow attacks
    assert(!ninpia_io_validate_buffer_span(UINT64_MAX - 16, 32, UINT64_MAX, 0, UINT64_MAX));
    assert(!ninpia_io_validate_buffer_span(0, 32, UINT64_MAX, UINT64_MAX - 16, UINT64_MAX));
}

static void test_texture_span_uncompressed_and_bc() {
    // 256x128 RGBA8 (4 Bpp, 1x1 block), tight pitch = 1024, total = 131072
    NinpiaIoTexSpan s2d = ninpia_io_calc_texture_span(256, 128, 1, 4, 1, 1, 1024, 0, 64, 200000);
    assert(s2d.valid);
    assert(s2d.bytes_per_row == 1024);
    assert(s2d.bytes_per_image == 131072);
    assert(s2d.total_bytes == 131072);

    // Padded row pitch (2048 > 1024)
    NinpiaIoTexSpan sPad = ninpia_io_calc_texture_span(256, 128, 1, 4, 1, 1, 2048, 0, 0, 262144);
    assert(sPad.valid && sPad.bytes_per_row == 2048 && sPad.total_bytes == 262144);

    // Row pitch smaller than active row width MUST be rejected
    NinpiaIoTexSpan sBadPitch = ninpia_io_calc_texture_span(256, 128, 1, 4, 1, 1, 512, 0, 0, 1000000);
    assert(!sBadPitch.valid);

    // 3D texture: 16x16x4 RGBA16F (8 Bpp), bpr=128, bpi=4096 (padded > 2048)
    // Total needed = 3*4096 + 2048 = 14336
    NinpiaIoTexSpan s3d = ninpia_io_calc_texture_span(16, 16, 4, 8, 1, 1, 128, 4096, 0, 14336);
    assert(s3d.valid && s3d.bytes_per_row == 128 && s3d.bytes_per_image == 4096 && s3d.total_bytes == 14336);
    // 1 byte short in file -> rejected!
    assert(!ninpia_io_calc_texture_span(16, 16, 4, 8, 1, 1, 128, 4096, 0, 14335).valid);

    // BC7 4x4 block-compressed non-multiple-of-4 mip (10x6 -> 3x2 blocks, 16 B/block -> bpr=48, total=96)
    NinpiaIoTexSpan sBc7 = ninpia_io_calc_texture_span(10, 6, 1, 16, 4, 4, 48, 0, 0, 96);
    assert(sBc7.valid && sBc7.bytes_per_row == 48 && sBc7.total_bytes == 96);

    // Zero dims & overflow rejected
    assert(!ninpia_io_calc_texture_span(0, 16, 1, 4, 1, 1, 64, 0, 0, 4096).valid);
    assert(!ninpia_io_calc_texture_span(16, 16, 0, 4, 1, 1, 64, 0, 0, 4096).valid);
    assert(!ninpia_io_calc_texture_span(UINT64_MAX, 16, 1, 4, 1, 1, 64, 0, 0, UINT64_MAX).valid);
}

static void test_status_write_bytes() {
    assert(ninpia_io_status_write_bytes(0, 8) == 8u);
    assert(ninpia_io_status_write_bytes(8, 16) == 8u);
    assert(ninpia_io_status_write_bytes(0, 4) == 4u);
    assert(ninpia_io_status_write_bytes(1, 4) == 0u);
    assert(ninpia_io_status_write_bytes(UINT64_MAX - 2, UINT64_MAX) == 0u);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    put_u32_le(p, (uint32_t)(v & 0xFFFFFFFFull));
    put_u32_le(p + 4, (uint32_t)(v >> 32));
}

static void test_compressed_mtlio_policy() {
    uint8_t hdr[24] = {0};
    put_u32_le(hdr + 0, NINPIA_MTLIO_COMP_MAGIC);
    put_u32_le(hdr + 4, 0u);
    put_u64_le(hdr + 8, 65536ull);
    put_u64_le(hdr + 16, 2ull);

    // Valid header: table_end = 24 + 2*24 = 72
    NinpiaMtlioCompHeader h = ninpia_io_parse_comp_header(hdr, sizeof(hdr), 4096ull);
    assert(h.valid && h.chunk_size == 65536ull && h.num_chunks == 2ull && h.table_end == 72ull);

    // Truncated file rejected
    assert(!ninpia_io_parse_comp_header(hdr, sizeof(hdr), 71ull).valid);

    // Bad magic rejected
    uint8_t bad[24] = {0};
    put_u32_le(bad, 0xDEADBEEFu);
    put_u64_le(bad + 8, 65536ull);
    assert(!ninpia_io_parse_comp_header(bad, sizeof(bad), 4096ull).valid);

    // Bad version rejected
    put_u32_le(bad, NINPIA_MTLIO_COMP_MAGIC);
    put_u32_le(bad + 4, 1u);
    assert(!ninpia_io_parse_comp_header(bad, sizeof(bad), 4096ull).valid);

    // Chunk validation: compressed & raw valid, OOB / bad flag / raw>chunk rejected
    NinpiaMtlioCompChunk okC{1ull, 72ull, 1200ull};
    assert(ninpia_io_validate_comp_chunk(&okC, 72ull, 4096ull, 65536ull));
    NinpiaMtlioCompChunk okRaw{0ull, 72ull, 4000ull};
    assert(ninpia_io_validate_comp_chunk(&okRaw, 72ull, 8192ull, 65536ull));
    NinpiaMtlioCompChunk badFlag{2ull, 72ull, 100ull};
    assert(!ninpia_io_validate_comp_chunk(&badFlag, 72ull, 4096ull, 65536ull));
    NinpiaMtlioCompChunk badOff{1ull, 64ull, 100ull};
    assert(!ninpia_io_validate_comp_chunk(&badOff, 72ull, 4096ull, 65536ull));
    NinpiaMtlioCompChunk badEof{1ull, 4000ull, 200ull};
    assert(!ninpia_io_validate_comp_chunk(&badEof, 72ull, 4096ull, 65536ull));
    NinpiaMtlioCompChunk badRawBig{0ull, 72ull, 70000ull};
    assert(!ninpia_io_validate_comp_chunk(&badRawBig, 72ull, 100000ull, 65536ull));

    // Cross-chunk partial slicing: request [60000 .. 70000) across chunk 0 (65536B) and chunk 1 (12345B)
    NinpiaMtlioChunkSlice s0 = ninpia_io_comp_chunk_slice(0ull, 65536ull, 65536ull, 60000ull, 10000ull);
    assert(s0.valid && s0.src_off == 60000ull && s0.dst_off == 0ull && s0.copy_len == 5536ull);
    NinpiaMtlioChunkSlice s1 = ninpia_io_comp_chunk_slice(1ull, 65536ull, 12345ull, 60000ull, 10000ull);
    assert(s1.valid && s1.src_off == 0ull && s1.dst_off == 5536ull && s1.copy_len == 4464ull);
    // Disjoint chunk -> invalid
    assert(!ninpia_io_comp_chunk_slice(2ull, 65536ull, 65536ull, 60000ull, 10000ull).valid);
}

static void test_v67_concurrent_compile_policy() {
    // 8-core Ryzen 7840HS: default=4, maximize=8
    assert(ninpia_v67_concurrent_compile_tasks(false, 8u, false, 0u) == 4u);
    assert(ninpia_v67_concurrent_compile_tasks(true, 8u, false, 0u) == 8u);
    // NINPIA_SERIAL_COMPILE=1 forces 1 regardless of maximize
    assert(ninpia_v67_concurrent_compile_tasks(true, 8u, true, 0u) == 1u);
    assert(ninpia_v67_concurrent_compile_tasks(true, 8u, true, 12u) == 1u);
    // NINPIA_COMPILE_THREADS override clamped to [1, 16]
    assert(ninpia_v67_concurrent_compile_tasks(false, 8u, false, 6u) == 6u);
    assert(ninpia_v67_concurrent_compile_tasks(false, 8u, false, 99u) == 16u);
    // Low/high core edge cases
    assert(ninpia_v67_concurrent_compile_tasks(false, 1u, false, 0u) == 1u);
    assert(ninpia_v67_concurrent_compile_tasks(false, 2u, false, 0u) == 2u);
    assert(ninpia_v67_concurrent_compile_tasks(true, 32u, false, 0u) == 16u);
}

int main() {
    test_buffer_span_bounds();
    test_texture_span_uncompressed_and_bc();
    test_status_write_bytes();
    test_compressed_mtlio_policy();
    test_v67_concurrent_compile_policy();
    std::printf("PASS: test_ninpia_io_policy_unit (buffer/texture spans, compressed MTLIO container & slicing, concurrent compile budget)\n");
    return 0;
}
