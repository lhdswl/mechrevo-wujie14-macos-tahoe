/*
 * test_ninpia_ucode_hdr_unit.c — ASan+UBSan unit test for AMD Phoenix microcode header parser.
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "ninpia_ucode_hdr.h"

static void wr32(uint8_t *buf, size_t off, uint32_t v) {
    buf[off + 0] = (uint8_t)(v & 0xFFu);
    buf[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    buf[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    buf[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void test_synthetic_versions(void) {
    uint8_t hdr[256];
    memset(hdr, 0, sizeof(hdr));

    /* 1. Common header (PFP / VCN / TOC / DMCUB) */
    wr32(hdr, 20, 403600u);
    wr32(hdr, 24, 256u);
    size_t off = 0, sz = 0;
    assert(ninpia_ucode_parse_common(hdr, sizeof(hdr), 403856u, &off, &sz));
    assert(off == 256u && sz == 403600u);
    /* Truncated file rejected */
    assert(!ninpia_ucode_parse_common(hdr, sizeof(hdr), 400000u, &off, &sz));

    /* 2. MES v1.0 — verify BOTH legacy 263,616 B and newer linux-firmware HEAD 266,976 B! */
    memset(hdr, 0, sizeof(hdr));
    wr32(hdr, 24, 256u);
    wr32(hdr, 36, 135648u); wr32(hdr, 40, 256u);
    wr32(hdr, 48, 131072u); wr32(hdr, 52, 135904u);
    ninpia_fw_slice_t mes[2];
    assert(ninpia_ucode_parse_mes(hdr, sizeof(hdr), 266976u, 33u, 0x400000ull, 34u, 0x440000ull, mes));
    assert(mes[0].off == 256u && mes[0].size == 135648u && mes[0].fw_type == 33u);
    assert(mes[1].off == 135904u && mes[1].size == 131072u && mes[1].fw_type == 34u);
    /* Overflow rejected */
    assert(!ninpia_ucode_parse_mes(hdr, sizeof(hdr), 263616u, 33u, 0x400000ull, 34u, 0x440000ull, mes));

    /* 3. SDMA v2.0 */
    memset(hdr, 0, sizeof(hdr));
    wr32(hdr, 24, 256u);
    wr32(hdr, 36, 17408u);
    wr32(hdr, 48, 17664u); wr32(hdr, 52, 16896u);
    ninpia_fw_slice_t sdma[2];
    assert(ninpia_ucode_parse_sdma(hdr, sizeof(hdr), 34560u, sdma));
    assert(sdma[0].off == 256u && sdma[0].size == 17408u && sdma[0].fw_type == 71u);
    assert(sdma[1].off == 17664u && sdma[1].size == 16896u && sdma[1].fw_type == 72u);

    /* 4. IMU v1.0 (relative offsets 0 / 66048) */
    memset(hdr, 0, sizeof(hdr));
    wr32(hdr, 24, 256u);
    wr32(hdr, 32, 66048u); wr32(hdr, 36, 0u);
    wr32(hdr, 40, 66048u); wr32(hdr, 44, 66048u);
    ninpia_fw_slice_t imu[2];
    assert(ninpia_ucode_parse_imu(hdr, sizeof(hdr), 132352u, imu));
    assert(imu[0].off == 256u && imu[0].size == 66048u && imu[0].fw_type == 68u);
    assert(imu[1].off == 66304u && imu[1].size == 66048u && imu[1].fw_type == 69u);

    /* 5. RLC v2.2 */
    memset(hdr, 0, sizeof(hdr));
    wr32(hdr, 20, 25088u); wr32(hdr, 24, 256u);
    wr32(hdr, 132, 2560u);  wr32(hdr, 136, 25344u);
    wr32(hdr, 148, 21104u); wr32(hdr, 152, 27904u);
    wr32(hdr, 156, 66048u); wr32(hdr, 160, 49008u);
    wr32(hdr, 164, 33280u); wr32(hdr, 168, 115056u);
    wr32(hdr, 180, 8704u);  wr32(hdr, 184, 148336u);
    ninpia_fw_slice_t rlc[6];
    assert(ninpia_ucode_parse_rlc(hdr, sizeof(hdr), 157040u, rlc));
    assert(rlc[0].off == 25344u && rlc[0].size == 2560u  && rlc[0].fw_type == 20u);
    assert(rlc[1].off == 27904u && rlc[1].size == 21104u && rlc[1].fw_type == 21u);
    assert(rlc[2].off == 49008u && rlc[2].size == 66048u && rlc[2].fw_type == 26u);
    assert(rlc[3].off == 115056u && rlc[3].size == 33280u && rlc[3].fw_type == 48u);
    assert(rlc[4].off == 148336u && rlc[4].size == 8704u && rlc[4].fw_type == 25u);
    assert(rlc[5].off == 256u   && rlc[5].size == 25088u && rlc[5].fw_type == 8u);
}

static void test_live_fw_if_present(void) {
    const char *dir = "/Users/Shared/ninpia/fw";
    char p[256];
    snprintf(p, sizeof(p), "%s/gc_11_0_1_rlc.bin", dir);
    struct stat st;
    if (stat(p, &st) != 0) return;

    FILE *f = fopen(p, "rb");
    assert(f != NULL);
    uint8_t hdr[256];
    assert(fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
    fclose(f);
    ninpia_fw_slice_t rlc[6];
    assert(ninpia_ucode_parse_rlc(hdr, sizeof(hdr), (size_t)st.st_size, rlc));

    snprintf(p, sizeof(p), "%s/gc_11_0_1_mes_2.bin", dir);
    assert(stat(p, &st) == 0);
    f = fopen(p, "rb");
    assert(f != NULL && fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
    fclose(f);
    ninpia_fw_slice_t mes[2];
    assert(ninpia_ucode_parse_mes(hdr, sizeof(hdr), (size_t)st.st_size, 33u, 0x400000ull, 34u, 0x440000ull, mes));
}

int main(void) {
    test_synthetic_versions();
    test_live_fw_if_present();
    printf("PASS: test_ninpia_ucode_hdr_unit (common/SDMA/MES/IMU/RLC + bounds)\n");
    return 0;
}
