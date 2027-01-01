/*
 * ninpia_htile_expand.metal — Minimal fullscreen-triangle vertex + noop fragment
 *   shader used for GFX11 HTILE depth decompression prior to blit/copy reads.
 *
 * SPDX-License-Identifier: MIT
 */

#include <metal_stdlib>
using namespace metal;

vertex float4 ninpia_htile_expand_vs(uint vid [[vertex_id]]) {
    float2 pos = float2((vid == 1u) ? 3.0f : -1.0f,
                        (vid == 2u) ? 3.0f : -1.0f);
    return float4(pos, 0.0f, 1.0f);
}

fragment void ninpia_htile_expand_fs() {
}
