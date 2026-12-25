#include <metal_stdlib>
using namespace metal;

struct P {
    uint w;
    uint h;
    uint sx;
    uint sy;
    uint dx;
    uint dy;
    uint bpr;
    uint pad;
};

kernel void b2t_1(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]],
                  texture2d<uint, access::write> d [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(uint4(s[g.y * p.bpr + g.x], 0u, 0u, 0u), uint2(p.dx + g.x, p.dy + g.y));
}

kernel void b2t_2(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]],
                  texture2d<uint, access::write> d [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint o = g.y * p.bpr + g.x * 2u;
    d.write(uint4(uint(s[o]) | (uint(s[o + 1u]) << 8), 0u, 0u, 0u), uint2(p.dx + g.x, p.dy + g.y));
}

kernel void b2t_4(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]],
                  texture2d<uint, access::write> d [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(uint4(s[g.y * (p.bpr >> 2) + g.x], 0u, 0u, 0u), uint2(p.dx + g.x, p.dy + g.y));
}

kernel void b2t_8(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]],
                  texture2d<uint, access::write> d [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint o = g.y * (p.bpr >> 2) + g.x * 2u;
    d.write(uint4(s[o], s[o + 1u], 0u, 0u), uint2(p.dx + g.x, p.dy + g.y));
}

kernel void b2t_16(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]],
                   texture2d<uint, access::write> d [[texture(0)]],
                   uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint o = g.y * (p.bpr >> 2) + g.x * 4u;
    d.write(uint4(s[o], s[o + 1u], s[o + 2u], s[o + 3u]), uint2(p.dx + g.x, p.dy + g.y));
}

kernel void t2b_1(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]],
                  texture2d<uint, access::read> s [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d[g.y * p.bpr + g.x] = uchar(s.read(uint2(p.sx + g.x, p.sy + g.y)).x);
}

kernel void t2b_2(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]],
                  texture2d<uint, access::read> s [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint v = s.read(uint2(p.sx + g.x, p.sy + g.y)).x;
    uint o = g.y * p.bpr + g.x * 2u;
    d[o] = uchar(v);
    d[o + 1u] = uchar(v >> 8);
}

kernel void t2b_4(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]],
                  texture2d<uint, access::read> s [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d[g.y * (p.bpr >> 2) + g.x] = s.read(uint2(p.sx + g.x, p.sy + g.y)).x;
}

kernel void t2b_8(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]],
                  texture2d<uint, access::read> s [[texture(0)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint2 v = s.read(uint2(p.sx + g.x, p.sy + g.y)).xy;
    uint o = g.y * (p.bpr >> 2) + g.x * 2u;
    d[o] = v.x;
    d[o + 1u] = v.y;
}

kernel void t2b_16(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]],
                   texture2d<uint, access::read> s [[texture(0)]],
                   uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint4 v = s.read(uint2(p.sx + g.x, p.sy + g.y));
    uint o = g.y * (p.bpr >> 2) + g.x * 4u;
    d[o] = v.x;
    d[o + 1u] = v.y;
    d[o + 2u] = v.z;
    d[o + 3u] = v.w;
}

kernel void t2t_u(constant P &p [[buffer(0)]],
                  texture2d<uint, access::read> s [[texture(0)]],
                  texture2d<uint, access::write> d [[texture(1)]],
                  uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(s.read(uint2(p.sx + g.x, p.sy + g.y)), uint2(p.dx + g.x, p.dy + g.y));
}

kernel void clear_u(constant P &p [[buffer(0)]],
                    texture2d<uint, access::write> d [[texture(0)]],
                    uint2 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(uint4(p.sx, p.sy, p.dx, p.dy), uint2(g.x, g.y));
}
