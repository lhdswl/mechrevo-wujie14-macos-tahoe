/*
 * test_ninpia_htile_policy_unit.cpp — ASan+UBSan unit tests for GFX11 HTILE
 *                                     eligibility and fast-clear encoding policy.
 *
 * SPDX-License-Identifier: MIT
 */

#include "ninpia_metal/ninpia_htile_policy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

static int g_fail = 0;

#define EXPECT(cond, msg)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            ++g_fail;                                                           \
        }                                                                       \
    } while (0)

int main()
{
    /* 1. Exact GFX11 Z-only HTILE fast-clear dwords */
    EXPECT(ninpia_htile_clear_dword(1.0) == 0xFFFFFFF0u, "Z=1.0 -> 0xFFFFFFF0");
    EXPECT(ninpia_htile_clear_dword(0.0) == 0x00000000u, "Z=0.0 -> 0x00000000");
    EXPECT(ninpia_htile_clear_dword(0.5) == ((0x2000u << 18) | (0x2000u << 4)), "Z=0.5 exact q=0x2000");
    EXPECT(ninpia_htile_clear_dword(-0.5) == 0x00000000u, "Z<0 clamps to 0.0");
    EXPECT(ninpia_htile_clear_dword(2.5) == 0xFFFFFFF0u, "Z>1 clamps to 1.0");
    EXPECT(ninpia_htile_clear_dword(NAN) == 0xFFFFFFF0u, "NaN defaults to 1.0");
    EXPECT(NINPIA_HTILE_Z_UNCOMPRESSED == 0xFFFC000Fu, "Uncompressed HTILE dword");

    /* 2. Phoenix APU DB_RENDER_CONTROL / DB_RENDER_OVERRIDE2 helpers */
    EXPECT(ninpia_htile_max_tiles_in_wave(1u) == 0u, "1x max tiles == 0");
    EXPECT(ninpia_htile_max_tiles_in_wave(2u) == 0u, "2x max tiles == 0");
    EXPECT(ninpia_htile_max_tiles_in_wave(4u) == 15u, "4x max tiles == 15");
    EXPECT(ninpia_htile_max_tiles_in_wave(8u) == 7u, "8x max tiles == 7");
    EXPECT(ninpia_htile_db_render_override2(1u) == (1u << 27), "1x override2");
    EXPECT(ninpia_htile_db_render_override2(4u) == ((1u << 27) | (1u << 8)), "4x override2");
    EXPECT(ninpia_htile_db_render_override2(8u) == ((1u << 27) | (1u << 8)), "8x override2");

    /* 3. Strict eligibility matrix */
    ninpia_htile_elig_t base{};
    base.is_private = true;
    base.has_render_target = true;
    base.is_2d_or_msaa = true;
    base.fmt_supported = true;
    base.width = 1280u;
    base.height = 720u;
    base.mip_levels = 1u;
    base.array_layers = 1u;
    base.samples = 1u;

    EXPECT(ninpia_htile_is_eligible(&base), "Private RenderTarget-only 2D 1280x720 eligible");

    ninpia_htile_elig_t e = base;
    e.is_private = false;
    e.is_memoryless = true;
    e.samples = 4u;
    EXPECT(ninpia_htile_is_eligible(&e), "Memoryless 4x MSAA eligible");

    e = base; e.disabled = true;
    EXPECT(!ninpia_htile_is_eligible(&e), "kill-switch disables HTILE");

    e = base; e.is_private = false; e.is_memoryless = false;
    EXPECT(!ninpia_htile_is_eligible(&e), "Shared/Managed rejected");

    e = base; e.has_shader_read = true;
    EXPECT(!ninpia_htile_is_eligible(&e), "ShaderRead rejected");

    e = base; e.has_shader_write = true;
    EXPECT(!ninpia_htile_is_eligible(&e), "ShaderWrite rejected");

    e = base; e.has_pixel_fmt_view = true;
    EXPECT(!ninpia_htile_is_eligible(&e), "PixelFormatView rejected");

    e = base; e.usage_is_unknown = true;
    EXPECT(!ninpia_htile_is_eligible(&e), "Unknown usage rejected");

    e = base; e.is_heap_backed = true;
    EXPECT(!ninpia_htile_is_eligible(&e), "Heap-backed rejected");

    e = base; e.mip_levels = 2u;
    EXPECT(!ninpia_htile_is_eligible(&e), "Multi-mip rejected");

    e = base; e.array_layers = 2u;
    EXPECT(!ninpia_htile_is_eligible(&e), "Multi-slice rejected");

    e = base; e.width = 16u;
    EXPECT(!ninpia_htile_is_eligible(&e), "Sub-32px rejected");

    e = base; e.samples = 3u;
    EXPECT(!ninpia_htile_is_eligible(&e), "Invalid sample count rejected");

    if (g_fail != 0) {
        std::fprintf(stderr, "FAIL: test_ninpia_htile_policy_unit (%d failures)\n", g_fail);
        return 1;
    }
    std::printf("PASS: test_ninpia_htile_policy_unit (HTILE clear dwords, DB overrides, eligibility matrix)\n");
    return 0;
}
