#include <metal_stdlib>
using namespace metal;

struct P {
    uint w; uint h; uint d;
    uint bpr; uint bpi;
    uint sx; uint sy; uint sz;
    uint dx; uint dy; uint dz;
    uint c0; uint c1; uint c2; uint c3;
    uint sw; uint sh; uint sd;
    uint p0; uint p1;
};

/* 1D b2t / t2b */
kernel void b2t_1d_1(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture1d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; d.write(uint4(s[g.x], 0u, 0u, 0u), p.dx + g.x);
}
kernel void b2t_1d_2(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture1d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint o = g.x * 2u; d.write(uint4(uint(s[o]) | (uint(s[o+1u]) << 8), 0u, 0u, 0u), p.dx + g.x);
}
kernel void b2t_1d_4(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture1d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; d.write(uint4(s[g.x], 0u, 0u, 0u), p.dx + g.x);
}
kernel void b2t_1d_8(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture1d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint o = g.x * 2u; d.write(uint4(s[o], s[o+1u], 0u, 0u), p.dx + g.x);
}
kernel void b2t_1d_16(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture1d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint o = g.x * 4u; d.write(uint4(s[o], s[o+1u], s[o+2u], s[o+3u]), p.dx + g.x);
}
kernel void t2b_1d_1(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture1d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; d[g.x] = uchar(s.read(p.sx + g.x).x);
}
kernel void t2b_1d_2(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture1d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint v = s.read(p.sx + g.x).x; uint o = g.x * 2u; d[o] = uchar(v); d[o+1u] = uchar(v >> 8);
}
kernel void t2b_1d_4(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture1d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; d[g.x] = s.read(p.sx + g.x).x;
}
kernel void t2b_1d_8(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture1d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint2 v = s.read(p.sx + g.x).xy; uint o = g.x * 2u; d[o] = v.x; d[o+1u] = v.y;
}
kernel void t2b_1d_16(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture1d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint4 v = s.read(p.sx + g.x); uint o = g.x * 4u; d[o] = v.x; d[o+1u] = v.y; d[o+2u] = v.z; d[o+3u] = v.w;
}

/* 1DArray b2t / t2b (g.y = slice index) */
kernel void b2t_1da_1(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture1d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; d.write(uint4(s[g.y * p.bpi + g.x], 0u, 0u, 0u), p.dx + g.x, p.dz + g.y);
}
kernel void b2t_1da_2(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture1d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint o = g.y * p.bpi + g.x * 2u; d.write(uint4(uint(s[o]) | (uint(s[o+1u]) << 8), 0u, 0u, 0u), p.dx + g.x, p.dz + g.y);
}
kernel void b2t_1da_4(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture1d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; d.write(uint4(s[g.y * (p.bpi >> 2) + g.x], 0u, 0u, 0u), p.dx + g.x, p.dz + g.y);
}
kernel void b2t_1da_8(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture1d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint o = g.y * (p.bpi >> 2) + g.x * 2u; d.write(uint4(s[o], s[o+1u], 0u, 0u), p.dx + g.x, p.dz + g.y);
}
kernel void b2t_1da_16(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture1d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint o = g.y * (p.bpi >> 2) + g.x * 4u; d.write(uint4(s[o], s[o+1u], s[o+2u], s[o+3u]), p.dx + g.x, p.dz + g.y);
}
kernel void t2b_1da_1(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture1d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; d[g.y * p.bpi + g.x] = uchar(s.read(p.sx + g.x, p.sz + g.y).x);
}
kernel void t2b_1da_2(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture1d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint v = s.read(p.sx + g.x, p.sz + g.y).x; uint o = g.y * p.bpi + g.x * 2u; d[o] = uchar(v); d[o+1u] = uchar(v >> 8);
}
kernel void t2b_1da_4(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture1d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; d[g.y * (p.bpi >> 2) + g.x] = s.read(p.sx + g.x, p.sz + g.y).x;
}
kernel void t2b_1da_8(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture1d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint2 v = s.read(p.sx + g.x, p.sz + g.y).xy; uint o = g.y * (p.bpi >> 2) + g.x * 2u; d[o] = v.x; d[o+1u] = v.y;
}
kernel void t2b_1da_16(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture1d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint4 v = s.read(p.sx + g.x, p.sz + g.y); uint o = g.y * (p.bpi >> 2) + g.x * 4u; d[o] = v.x; d[o+1u] = v.y; d[o+2u] = v.z; d[o+3u] = v.w;
}

/* 2DArray b2t / t2b (also handles Cube / CubeArray storage views) */
kernel void b2t_2da_1(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture2d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(uint4(s[g.z * p.bpi + g.y * p.bpr + g.x], 0u, 0u, 0u), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void b2t_2da_2(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture2d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint o = g.z * p.bpi + g.y * p.bpr + g.x * 2u; d.write(uint4(uint(s[o]) | (uint(s[o+1u]) << 8), 0u, 0u, 0u), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void b2t_2da_4(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture2d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(uint4(s[g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x], 0u, 0u, 0u), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void b2t_2da_8(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture2d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 2u; d.write(uint4(s[o], s[o+1u], 0u, 0u), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void b2t_2da_16(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture2d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 4u; d.write(uint4(s[o], s[o+1u], s[o+2u], s[o+3u]), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void t2b_2da_1(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture2d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d[g.z * p.bpi + g.y * p.bpr + g.x] = uchar(s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z).x);
}
kernel void t2b_2da_2(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture2d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint v = s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z).x; uint o = g.z * p.bpi + g.y * p.bpr + g.x * 2u; d[o] = uchar(v); d[o+1u] = uchar(v >> 8);
}
kernel void t2b_2da_4(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture2d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d[g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x] = s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z).x;
}
kernel void t2b_2da_8(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture2d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint2 v = s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z).xy; uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 2u; d[o] = v.x; d[o+1u] = v.y;
}
kernel void t2b_2da_16(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture2d_array<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint4 v = s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z); uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 4u; d[o] = v.x; d[o+1u] = v.y; d[o+2u] = v.z; d[o+3u] = v.w;
}

/* 3D b2t / t2b */
kernel void b2t_3d_1(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture3d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(uint4(s[g.z * p.bpi + g.y * p.bpr + g.x], 0u, 0u, 0u), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}
kernel void b2t_3d_2(constant P &p [[buffer(0)]], device const uchar *s [[buffer(1)]], texture3d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint o = g.z * p.bpi + g.y * p.bpr + g.x * 2u; d.write(uint4(uint(s[o]) | (uint(s[o+1u]) << 8), 0u, 0u, 0u), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}
kernel void b2t_3d_4(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture3d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(uint4(s[g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x], 0u, 0u, 0u), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}
kernel void b2t_3d_8(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture3d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 2u; d.write(uint4(s[o], s[o+1u], 0u, 0u), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}
kernel void b2t_3d_16(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture3d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 4u; d.write(uint4(s[o], s[o+1u], s[o+2u], s[o+3u]), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}
kernel void t2b_3d_1(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture3d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d[g.z * p.bpi + g.y * p.bpr + g.x] = uchar(s.read(uint3(p.sx + g.x, p.sy + g.y, p.sz + g.z)).x);
}
kernel void t2b_3d_2(constant P &p [[buffer(0)]], device uchar *d [[buffer(1)]], texture3d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint v = s.read(uint3(p.sx + g.x, p.sy + g.y, p.sz + g.z)).x; uint o = g.z * p.bpi + g.y * p.bpr + g.x * 2u; d[o] = uchar(v); d[o+1u] = uchar(v >> 8);
}
kernel void t2b_3d_4(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture3d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d[g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x] = s.read(uint3(p.sx + g.x, p.sy + g.y, p.sz + g.z)).x;
}
kernel void t2b_3d_8(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture3d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint2 v = s.read(uint3(p.sx + g.x, p.sy + g.y, p.sz + g.z)).xy; uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 2u; d[o] = v.x; d[o+1u] = v.y;
}
kernel void t2b_3d_16(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture3d<uint, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; uint4 v = s.read(uint3(p.sx + g.x, p.sy + g.y, p.sz + g.z)); uint o = g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x * 4u; d[o] = v.x; d[o+1u] = v.y; d[o+2u] = v.z; d[o+3u] = v.w;
}

/* Extended t2t */
kernel void t2t_1d(constant P &p [[buffer(0)]], texture1d<uint, access::read> s [[texture(0)]], texture1d<uint, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; d.write(s.read(p.sx + g.x), p.dx + g.x);
}
kernel void t2t_1da(constant P &p [[buffer(0)]], texture1d_array<uint, access::read> s [[texture(0)]], texture1d_array<uint, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; d.write(s.read(p.sx + g.x, p.sz + g.y), p.dx + g.x, p.dz + g.y);
}
kernel void t2t_2da(constant P &p [[buffer(0)]], texture2d_array<uint, access::read> s [[texture(0)]], texture2d_array<uint, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void t2t_3d(constant P &p [[buffer(0)]], texture3d<uint, access::read> s [[texture(0)]], texture3d<uint, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(s.read(uint3(p.sx + g.x, p.sy + g.y, p.sz + g.z)), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}

/* Extended clears */
kernel void clear_1d_u(constant P &p [[buffer(0)]], texture1d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; d.write(uint4(p.c0, p.c1, p.c2, p.c3), p.dx + g.x);
}
kernel void clear_1da_u(constant P &p [[buffer(0)]], texture1d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; d.write(uint4(p.c0, p.c1, p.c2, p.c3), p.dx + g.x, p.dz + g.y);
}
kernel void clear_2da_u(constant P &p [[buffer(0)]], texture2d_array<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(uint4(p.c0, p.c1, p.c2, p.c3), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}
kernel void clear_3d_u(constant P &p [[buffer(0)]], texture3d<uint, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return; d.write(uint4(p.c0, p.c1, p.c2, p.c3), uint3(p.dx + g.x, p.dy + g.y, p.dz + g.z));
}

/* Mipmap box filters (integer coords via read(), no sampler needed) */
kernel void genmip_1d(constant P &p [[buffer(0)]], texture1d<float, access::read> s [[texture(0)]], texture1d<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w) return; uint x0 = g.x * 2u; uint x1 = min(x0 + 1u, p.sw - 1u);
    d.write((s.read(x0) + s.read(x1)) * 0.5f, g.x);
}
kernel void genmip_1da(constant P &p [[buffer(0)]], texture1d_array<float, access::read> s [[texture(0)]], texture1d_array<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.d) return; uint x0 = g.x * 2u; uint x1 = min(x0 + 1u, p.sw - 1u);
    d.write((s.read(x0, g.y) + s.read(x1, g.y)) * 0.5f, g.x, g.y);
}
kernel void genmip_2d(constant P &p [[buffer(0)]], texture2d<float, access::read> s [[texture(0)]], texture2d<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint x0 = g.x * 2u; uint y0 = g.y * 2u;
    uint x1 = min(x0 + 1u, p.sw - 1u); uint y1 = min(y0 + 1u, p.sh - 1u);
    float4 c = (s.read(uint2(x0, y0)) + s.read(uint2(x1, y0)) + s.read(uint2(x0, y1)) + s.read(uint2(x1, y1))) * 0.25f;
    d.write(c, uint2(g.x, g.y));
}
kernel void genmip_2da(constant P &p [[buffer(0)]], texture2d_array<float, access::read> s [[texture(0)]], texture2d_array<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return;
    uint x0 = g.x * 2u; uint y0 = g.y * 2u;
    uint x1 = min(x0 + 1u, p.sw - 1u); uint y1 = min(y0 + 1u, p.sh - 1u);
    float4 c = (s.read(uint2(x0, y0), g.z) + s.read(uint2(x1, y0), g.z) + s.read(uint2(x0, y1), g.z) + s.read(uint2(x1, y1), g.z)) * 0.25f;
    d.write(c, uint2(g.x, g.y), g.z);
}
kernel void genmip_3d(constant P &p [[buffer(0)]], texture3d<float, access::read> s [[texture(0)]], texture3d<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return;
    uint x0 = g.x * 2u; uint y0 = g.y * 2u; uint z0 = g.z * 2u;
    uint x1 = min(x0 + 1u, p.sw - 1u); uint y1 = min(y0 + 1u, p.sh - 1u); uint z1 = min(z0 + 1u, p.sd - 1u);
    float4 c = (s.read(uint3(x0, y0, z0)) + s.read(uint3(x1, y0, z0)) + s.read(uint3(x0, y1, z0)) + s.read(uint3(x1, y1, z0)) +
                s.read(uint3(x0, y0, z1)) + s.read(uint3(x1, y0, z1)) + s.read(uint3(x0, y1, z1)) + s.read(uint3(x1, y1, z1))) * 0.125f;
    d.write(c, uint3(g.x, g.y, g.z));
}

/* MSAA resolves (2D & 2DArray destinations) */
kernel void resolve_msaa_f(constant P &p [[buffer(0)]], texture2d_ms<float, access::read> s [[texture(0)]], texture2d<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint n = max(s.get_num_samples(), 1u); float4 acc = float4(0.0f);
    for (uint i = 0u; i < n; ++i) acc += s.read(uint2(p.sx + g.x, p.sy + g.y), i);
    d.write(acc / float(n), uint2(p.dx + g.x, p.dy + g.y));
}
kernel void resolve_msaa_u(constant P &p [[buffer(0)]], texture2d_ms<uint, access::read> s [[texture(0)]], texture2d<uint, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(s.read(uint2(p.sx + g.x, p.sy + g.y), 0u), uint2(p.dx + g.x, p.dy + g.y));
}
kernel void resolve_msaa_s(constant P &p [[buffer(0)]], texture2d_ms<int, access::read> s [[texture(0)]], texture2d<int, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(s.read(uint2(p.sx + g.x, p.sy + g.y), 0u), uint2(p.dx + g.x, p.dy + g.y));
}
kernel void resolve_msaa_f_2da(constant P &p [[buffer(0)]], texture2d_ms<float, access::read> s [[texture(0)]], texture2d_array<float, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    uint n = max(s.get_num_samples(), 1u); float4 acc = float4(0.0f);
    for (uint i = 0u; i < n; ++i) acc += s.read(uint2(p.sx + g.x, p.sy + g.y), i);
    d.write(acc / float(n), uint2(p.dx + g.x, p.dy + g.y), p.dz);
}
kernel void resolve_msaa_u_2da(constant P &p [[buffer(0)]], texture2d_ms<uint, access::read> s [[texture(0)]], texture2d_array<uint, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(s.read(uint2(p.sx + g.x, p.sy + g.y), 0u), uint2(p.dx + g.x, p.dy + g.y), p.dz);
}
kernel void resolve_msaa_s_2da(constant P &p [[buffer(0)]], texture2d_ms<int, access::read> s [[texture(0)]], texture2d_array<int, access::write> d [[texture(1)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h) return;
    d.write(s.read(uint2(p.sx + g.x, p.sy + g.y), 0u), uint2(p.dx + g.x, p.dy + g.y), p.dz);
}

/* Depth24Unorm pack/unpack (D24Unorm_Stencil8 backed by GFX11 D32_FLOAT + S8) */
kernel void t2b_d24_2da(constant P &p [[buffer(0)]], device uint *d [[buffer(1)]], texture2d_array<float, access::read> s [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return;
    float z = clamp(s.read(uint2(p.sx + g.x, p.sy + g.y), p.sz + g.z).x, 0.0f, 1.0f);
    d[g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x] = uint(z * 16777215.0f + 0.5f) & 0xFFFFFFu;
}
kernel void b2t_d24_2da(constant P &p [[buffer(0)]], device const uint *s [[buffer(1)]], texture2d_array<float, access::write> d [[texture(0)]], uint3 g [[thread_position_in_grid]]) {
    if (g.x >= p.w || g.y >= p.h || g.z >= p.d) return;
    uint v = s[g.z * (p.bpi >> 2) + g.y * (p.bpr >> 2) + g.x] & 0xFFFFFFu;
    d.write(float4(float(v) / 16777215.0f, 0.0f, 0.0f, 0.0f), uint2(p.dx + g.x, p.dy + g.y), p.dz + g.z);
}

/* ==========================================================================
 * M9C Compute Tessellators (Quad & Triangle Patches)
 * Precompiled at build time into ninpia_builtin_blit_metallibs.h (zero runtime metalfe).
 * ========================================================================== */
struct NinpiaTessParams {
    uint patch_count;
    uint instance_count;
    uint patch_start;
    uint base_instance;
    uint has_patch_idx_buf;
    uint has_indirect_args;
    uint factor_step_func;
    uint factor_inst_stride;
    uint partition_mode;
    uint output_winding_cw;
    float max_factor;
    float factor_scale;
    uint max_out_verts;
    uint pad0; uint pad1; uint pad2;
};

struct NinpiaTessVertex {
    float u;
    float v;
    float w;
    uint patch_id;
    uint inst_id;
    uint pad0;
    uint pad1;
    uint pad2;
};

struct NinpiaDrawPrimIndirectArgs {
    atomic_uint vertexCount;
    uint instanceCount;
    uint vertexStart;
    uint baseInstance;
};

struct NinpiaDrawPatchIndirectArgs {
    uint patchCount;
    uint instanceCount;
    uint patchStart;
    uint baseInstance;
};

static inline void ninpia_tess_partition(float raw, uint mode, float maxF,
                                      thread float &outF, thread uint &outN) {
    float mf = clamp(maxF, 1.0f, 64.0f);
    if (mode == 0u) { /* Pow2 */
        float f = clamp(raw, 1.0f, mf);
        uint n = 1u;
        while (float(n) < f && (n << 1u) <= uint(mf)) n <<= 1u;
        outF = float(n);
        outN = n;
    } else if (mode == 1u) { /* Integer */
        float f = clamp(raw, 1.0f, mf);
        uint n = max(1u, min(uint(ceil(f)), uint(mf)));
        outF = float(n);
        outN = n;
    } else if (mode == 2u) { /* FractionalOdd */
        uint imf = uint(mf);
        float hi = float((imf & 1u) ? imf : max(1u, imf - 1u));
        float f = clamp(raw, 1.0f, hi);
        if (f <= 1.0f) {
            outF = 1.0f;
            outN = 1u;
        } else {
            uint c = uint(ceil(f));
            if ((c & 1u) == 0u) c += 1u;
            outF = f;
            outN = min(c, uint(hi));
        }
    } else { /* FractionalEven */
        uint imf = max(2u, uint(mf) & ~1u);
        float hi = float(imf);
        float f = clamp(raw, 2.0f, hi);
        uint c = max(2u, uint(ceil(f)));
        if ((c & 1u) != 0u) c += 1u;
        outF = f;
        outN = min(c, imf);
    }
}

static inline float ninpia_tess_pos(uint i, uint n, float f, uint mode) {
    if (i == 0u) return 0.0f;
    if (i >= n) return 1.0f;
    if (mode == 0u || mode == 1u || n <= 1u) {
        return float(i) / float(n);
    }
    float step = 1.0f / max(f, 1.0f);
    float short_step = 0.5f * max(0.0f, 1.0f - float(n - 2u) * step);
    return short_step + float(i - 1u) * step;
}

static inline uint ninpia_tess_alloc_verts(device atomic_uint *counter, uint need, uint maxOut) {
    uint cur = atomic_load_explicit(counter, memory_order_relaxed);
    while (cur < maxOut) {
        uint avail = maxOut - cur;
        uint take = (need < avail) ? need : avail;
        if (atomic_compare_exchange_weak_explicit(counter, &cur, cur + take,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            return cur;
        }
    }
    return maxOut;
}

static inline void ninpia_tess_emit_tri(device NinpiaTessVertex *outVerts,
                                     uint maxOut,
                                     thread uint &widx,
                                     uint cw,
                                     uint patchId,
                                     uint instId,
                                     float3 a, float3 b, float3 c) {
    if (widx >= maxOut || (maxOut - widx) < 3u) {
        widx = maxOut;
        return;
    }
    float3 v1 = cw ? c : b;
    float3 v2 = cw ? b : c;
    outVerts[widx + 0u] = { a.x,  a.y,  a.z,  patchId, instId, 0u, 0u, 0u };
    outVerts[widx + 1u] = { v1.x, v1.y, v1.z, patchId, instId, 0u, 0u, 0u };
    outVerts[widx + 2u] = { v2.x, v2.y, v2.z, patchId, instId, 0u, 0u, 0u };
    widx += 3u;
}

static inline uint ninpia_tess_factor_half_off(uint stepFunc, uint patchId, uint localInst,
                                            uint factorBytes, uint instStrideBytes) {
    uint byteOff = 0u;
    if (stepFunc == 1u) {
        byteOff = patchId * factorBytes;
    } else if (stepFunc == 2u) {
        byteOff = localInst * instStrideBytes;
    } else if (stepFunc == 3u) {
        byteOff = localInst * instStrideBytes + patchId * factorBytes;
    }
    return byteOff >> 1u;
}

static inline float3 ninpia_quad_edge_pt(uint side, uint idx, uint nOut, float fOut, uint mode) {
    float t = ninpia_tess_pos(idx, nOut, fOut, mode);
    if (side == 0u) return float3(t, 0.0f, 0.0f);        /* bottom e1: (0,0)->(1,0) */
    if (side == 1u) return float3(1.0f, t, 0.0f);        /* right  e2: (1,0)->(1,1) */
    if (side == 2u) return float3(1.0f - t, 1.0f, 0.0f); /* top    e3: (1,1)->(0,1) */
    return float3(0.0f, 1.0f - t, 0.0f);                 /* left   e0: (0,1)->(0,0) */
}

static inline float3 ninpia_quad_inn_pt(uint side, uint idx, uint iu, uint iv,
                                     float fIu, float fIv, uint mode) {
    float u1 = ninpia_tess_pos(1u, iu, fIu, mode);
    float uN = ninpia_tess_pos(iu - 1u, iu, fIu, mode);
    float v1 = ninpia_tess_pos(1u, iv, fIv, mode);
    float vN = ninpia_tess_pos(iv - 1u, iv, fIv, mode);
    if (side == 0u) return float3(ninpia_tess_pos(1u + idx, iu, fIu, mode), v1, 0.0f);
    if (side == 1u) return float3(uN, ninpia_tess_pos(1u + idx, iv, fIv, mode), 0.0f);
    if (side == 2u) return float3(ninpia_tess_pos((iu - 1u) - idx, iu, fIu, mode), vN, 0.0f);
    return float3(u1, ninpia_tess_pos((iv - 1u) - idx, iv, fIv, mode), 0.0f);
}

kernel void ninpia_tess_quad_kernel(constant NinpiaTessParams &p [[buffer(0)]],
                                 device const half *factors [[buffer(1)]],
                                 device const uint *patchIdxBuf [[buffer(2)]],
                                 device const NinpiaDrawPatchIndirectArgs *indArgs [[buffer(3)]],
                                 device NinpiaTessVertex *outVerts [[buffer(4)]],
                                 device NinpiaDrawPrimIndirectArgs *outDrawArgs [[buffer(5)]],
                                 uint gid [[thread_position_in_grid]]) {
    uint patchCount = p.has_indirect_args ? indArgs->patchCount : p.patch_count;
    uint instCount  = p.has_indirect_args ? indArgs->instanceCount : p.instance_count;
    uint patchStart = p.has_indirect_args ? indArgs->patchStart : p.patch_start;
    uint baseInst   = p.has_indirect_args ? indArgs->baseInstance : p.base_instance;
    if (patchCount == 0u || instCount == 0u) return;
    uint total = patchCount * instCount;
    if (gid >= total) return;

    uint localPatch = gid % patchCount;
    uint localInst  = gid / patchCount;
    uint patchId    = p.has_patch_idx_buf ? patchIdxBuf[patchStart + localPatch]
                                          : (patchStart + localPatch);
    uint instId     = baseInst + localInst;

    uint foff = ninpia_tess_factor_half_off(p.factor_step_func, patchId, localInst,
                                         12u, p.factor_inst_stride);
    float rawE0 = float(factors[foff + 0u]) * p.factor_scale;
    float rawE1 = float(factors[foff + 1u]) * p.factor_scale;
    float rawE2 = float(factors[foff + 2u]) * p.factor_scale;
    float rawE3 = float(factors[foff + 3u]) * p.factor_scale;
    float rawIu = float(factors[foff + 4u]) * p.factor_scale;
    float rawIv = float(factors[foff + 5u]) * p.factor_scale;

    if (!(rawE0 > 0.0f) || !(rawE1 > 0.0f) || !(rawE2 > 0.0f) || !(rawE3 > 0.0f)) {
        return; /* Culled patch (factor <= 0 or NaN) */
    }

    float fE0, fE1, fE2, fE3, fIu, fIv;
    uint nE0, nE1, nE2, nE3, nIu, nIv;
    ninpia_tess_partition(rawE0, p.partition_mode, p.max_factor, fE0, nE0);
    ninpia_tess_partition(rawE1, p.partition_mode, p.max_factor, fE1, nE1);
    ninpia_tess_partition(rawE2, p.partition_mode, p.max_factor, fE2, nE2);
    ninpia_tess_partition(rawE3, p.partition_mode, p.max_factor, fE3, nE3);
    ninpia_tess_partition(rawIu, p.partition_mode, p.max_factor, fIu, nIu);
    ninpia_tess_partition(rawIv, p.partition_mode, p.max_factor, fIv, nIv);

    if (nE0 == 1u && nE1 == 1u && nE2 == 1u && nE3 == 1u && nIu == 1u && nIv == 1u) {
        uint widx = ninpia_tess_alloc_verts(&outDrawArgs->vertexCount, 6u, p.max_out_verts);
        ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId,
                          float3(0,0,0), float3(1,0,0), float3(1,1,0));
        ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId,
                          float3(0,0,0), float3(1,1,0), float3(0,1,0));
        return;
    }

    uint iu = max(nIu, 2u);
    uint iv = max(nIv, 2u);
    float effFIu = (nIu < 2u) ? 2.0f : fIu;
    float effFIv = (nIv < 2u) ? 2.0f : fIv;
    uint innU = iu - 2u;
    uint innV = iv - 2u;
    uint triCnt = 2u * innU * innV + (nE1 + innU) + (nE2 + innV) + (nE3 + innU) + (nE0 + innV);
    uint widx = ninpia_tess_alloc_verts(&outDrawArgs->vertexCount, triCnt * 3u, p.max_out_verts);

    /* Interior grid */
    for (uint j = 1u; j + 1u < iv; ++j) {
        float v0 = ninpia_tess_pos(j, iv, effFIv, p.partition_mode);
        float v1 = ninpia_tess_pos(j + 1u, iv, effFIv, p.partition_mode);
        for (uint i = 1u; i + 1u < iu; ++i) {
            float u0 = ninpia_tess_pos(i, iu, effFIu, p.partition_mode);
            float u1 = ninpia_tess_pos(i + 1u, iu, effFIu, p.partition_mode);
            ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId,
                              float3(u0, v0, 0.0f), float3(u1, v0, 0.0f), float3(u1, v1, 0.0f));
            ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId,
                              float3(u0, v0, 0.0f), float3(u1, v1, 0.0f), float3(u0, v1, 0.0f));
        }
    }

    /* 4 perimeter stitch strips: 0=bottom(e1), 1=right(e2), 2=top(e3), 3=left(e0) */
    uint sideOutN[4]  = { nE1, nE2, nE3, nE0 };
    float sideOutF[4] = { fE1, fE2, fE3, fE0 };
    uint sideInnN[4]  = { innU, innV, innU, innV };
    for (uint s = 0u; s < 4u; ++s) {
        uint nOut = sideOutN[s];
        float fOut = sideOutF[s];
        uint nInn = sideInnN[s];
        uint a = 0u, b = 0u;
        uint steps = nOut + nInn;
        for (uint st = 0u; st < steps; ++st) {
            if (a < nOut && (b == nInn || (a + 1u) * nInn <= (b + 1u) * nOut)) {
                float3 o0 = ninpia_quad_edge_pt(s, a, nOut, fOut, p.partition_mode);
                float3 o1 = ninpia_quad_edge_pt(s, a + 1u, nOut, fOut, p.partition_mode);
                float3 i0 = ninpia_quad_inn_pt(s, b, iu, iv, effFIu, effFIv, p.partition_mode);
                ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId, o0, o1, i0);
                a++;
            } else {
                float3 o0 = ninpia_quad_edge_pt(s, a, nOut, fOut, p.partition_mode);
                float3 i0 = ninpia_quad_inn_pt(s, b, iu, iv, effFIu, effFIv, p.partition_mode);
                float3 i1 = ninpia_quad_inn_pt(s, b + 1u, iu, iv, effFIu, effFIv, p.partition_mode);
                ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId, o0, i1, i0);
                b++;
            }
        }
    }
}

static inline float3 ninpia_tri_ring_pt(uint side, uint idx, uint segs, float fEdge,
                                     uint mode, float d, bool isOuter) {
    float t = (segs == 0u) ? 0.0f : (isOuter ? ninpia_tess_pos(idx, segs, fEdge, mode)
                                             : (float(idx) / float(segs)));
    float a = 1.0f - 2.0f * d;
    float3 c0 = float3(a, d, d); /* V0 */
    float3 c1 = float3(d, a, d); /* V1 */
    float3 c2 = float3(d, d, a); /* V2 */
    if (side == 0u) return mix(c1, c2, t); /* Edge 0: V1 -> V2 (u=0 on outer) */
    if (side == 1u) return mix(c2, c0, t); /* Edge 1: V2 -> V0 (v=0 on outer) */
    return mix(c0, c1, t);                 /* Edge 2: V0 -> V1 (w=0 on outer) */
}

kernel void ninpia_tess_tri_kernel(constant NinpiaTessParams &p [[buffer(0)]],
                                device const half *factors [[buffer(1)]],
                                device const uint *patchIdxBuf [[buffer(2)]],
                                device const NinpiaDrawPatchIndirectArgs *indArgs [[buffer(3)]],
                                device NinpiaTessVertex *outVerts [[buffer(4)]],
                                device NinpiaDrawPrimIndirectArgs *outDrawArgs [[buffer(5)]],
                                uint gid [[thread_position_in_grid]]) {
    uint patchCount = p.has_indirect_args ? indArgs->patchCount : p.patch_count;
    uint instCount  = p.has_indirect_args ? indArgs->instanceCount : p.instance_count;
    uint patchStart = p.has_indirect_args ? indArgs->patchStart : p.patch_start;
    uint baseInst   = p.has_indirect_args ? indArgs->baseInstance : p.base_instance;
    if (patchCount == 0u || instCount == 0u) return;
    uint total = patchCount * instCount;
    if (gid >= total) return;

    uint localPatch = gid % patchCount;
    uint localInst  = gid / patchCount;
    uint patchId    = p.has_patch_idx_buf ? patchIdxBuf[patchStart + localPatch]
                                          : (patchStart + localPatch);
    uint instId     = baseInst + localInst;

    uint foff = ninpia_tess_factor_half_off(p.factor_step_func, patchId, localInst,
                                         8u, p.factor_inst_stride);
    float rawE0 = float(factors[foff + 0u]) * p.factor_scale;
    float rawE1 = float(factors[foff + 1u]) * p.factor_scale;
    float rawE2 = float(factors[foff + 2u]) * p.factor_scale;
    float rawIn = float(factors[foff + 3u]) * p.factor_scale;

    if (!(rawE0 > 0.0f) || !(rawE1 > 0.0f) || !(rawE2 > 0.0f)) {
        return; /* Culled patch */
    }

    float fE0, fE1, fE2, fIn;
    uint nE0, nE1, nE2, nIn;
    ninpia_tess_partition(rawE0, p.partition_mode, p.max_factor, fE0, nE0);
    ninpia_tess_partition(rawE1, p.partition_mode, p.max_factor, fE1, nE1);
    ninpia_tess_partition(rawE2, p.partition_mode, p.max_factor, fE2, nE2);
    ninpia_tess_partition(rawIn, p.partition_mode, p.max_factor, fIn, nIn);

    if (nE0 == 1u && nE1 == 1u && nE2 == 1u && nIn == 1u) {
        uint widx = ninpia_tess_alloc_verts(&outDrawArgs->vertexCount, 3u, p.max_out_verts);
        ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId,
                          float3(1,0,0), float3(0,1,0), float3(0,0,1));
        return;
    }

    uint n = max(nIn, 2u);
    float effFIn = (nIn < 2u) ? 2.0f : fIn;
    uint numRings = n >> 1u;
    uint triCnt = (nE0 + (n - 2u)) + (nE1 + (n - 2u)) + (nE2 + (n - 2u));
    for (uint r = 1u; r < numRings; ++r) {
        uint kOut = n - 2u * r;
        uint kInn = n - 2u * (r + 1u);
        triCnt += 3u * (kOut + kInn);
    }
    if ((n & 1u) != 0u) triCnt += 1u;

    uint widx = ninpia_tess_alloc_verts(&outDrawArgs->vertexCount, triCnt * 3u, p.max_out_verts);

    uint edgeN[3]  = { nE0, nE1, nE2 };
    float edgeF[3] = { fE0, fE1, fE2 };
    for (uint r = 0u; r < numRings; ++r) {
        float dOut = (r == 0u) ? 0.0f : ((2.0f / 3.0f) * ninpia_tess_pos(r, n, effFIn, p.partition_mode));
        float dInn = ((r + 1u) == numRings && (n & 1u) == 0u)
                         ? (1.0f / 3.0f)
                         : ((2.0f / 3.0f) * ninpia_tess_pos(r + 1u, n, effFIn, p.partition_mode));
        uint kInn = n - 2u * (r + 1u);
        for (uint s = 0u; s < 3u; ++s) {
            uint kOut = (r == 0u) ? edgeN[s] : (n - 2u * r);
            float fOut = (r == 0u) ? edgeF[s] : float(kOut);
            bool isOuter = (r == 0u);
            uint a = 0u, b = 0u;
            uint steps = kOut + kInn;
            for (uint st = 0u; st < steps; ++st) {
                if (a < kOut && (b == kInn || (a + 1u) * kInn <= (b + 1u) * kOut)) {
                    float3 o0 = ninpia_tri_ring_pt(s, a, kOut, fOut, p.partition_mode, dOut, isOuter);
                    float3 o1 = ninpia_tri_ring_pt(s, a + 1u, kOut, fOut, p.partition_mode, dOut, isOuter);
                    float3 i0 = ninpia_tri_ring_pt(s, b, kInn, float(max(kInn, 1u)), p.partition_mode, dInn, false);
                    ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId, o0, o1, i0);
                    a++;
                } else {
                    float3 o0 = ninpia_tri_ring_pt(s, a, kOut, fOut, p.partition_mode, dOut, isOuter);
                    float3 i0 = ninpia_tri_ring_pt(s, b, kInn, float(max(kInn, 1u)), p.partition_mode, dInn, false);
                    float3 i1 = ninpia_tri_ring_pt(s, b + 1u, kInn, float(max(kInn, 1u)), p.partition_mode, dInn, false);
                    ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId, o0, i1, i0);
                    b++;
                }
            }
        }
    }
    if ((n & 1u) != 0u) {
        float d = (2.0f / 3.0f) * ninpia_tess_pos(numRings, n, effFIn, p.partition_mode);
        float a = 1.0f - 2.0f * d;
        ninpia_tess_emit_tri(outVerts, p.max_out_verts, widx, p.output_winding_cw, patchId, instId,
                          float3(a, d, d), float3(d, a, d), float3(d, d, a));
    }
}

/* ==========================================================================
 * M9E: RDNA3 (GFX11) Hardware Ray Tracing BVH4 GPU Compute Builder Kernels
 * ========================================================================== */
struct NinpiaBvhHeaderGpu {
    uint  magic;
    uint  as_kind;
    uint  bvh_offset;
    uint  root_node_id;
    uint  compacted_size_lo;
    uint  compacted_size_hi;
    uint  leaf_count;
    uint  box_count;
    uint  leaf_offset;
    uint  leaf_stride;
    float root_aabb[6];
    uint  pad[16];
};

struct NinpiaBvhTriNodeGpu {
    float v0x, v0y, v0z;
    float v1x, v1y, v1z;
    float v2x, v2y, v2z;
    uint  r0, r1, r2;
    uint  primitive_id;
    uint  geometry_id_and_flags;
    uint  ift_offset;
    uint  id;
};

struct NinpiaBvhBox32NodeGpu {
    uint  children[4];
    float coords[24]; /* 4 * (min.xyz, max.xyz) */
    uint  flags;
    uint  r0, r1, r2;
};

struct NinpiaBvhInstNodeGpu {
    uint  blas_va_shr3_lo;
    uint  blas_va_shr3_hi;
    uint  user_id;
    uint  mask_and_flags;
    float wto[12];
    uint  instance_id;
    uint  blas_bvh_offset;
    uint  blas_root_node;
    uint  full_mask;
    float otw[12];
};

struct NinpiaBvhAabbNodeGpu {
    uint  primitive_id;
    uint  geometry_id_and_flags;
    uint  ift_offset;
    uint  r0;
    float aabb[6];
    uint  r1[6];
};

struct NinpiaBvhBuildPrimGpu {
    float aabb[6];
    uint  morton;
    uint  node_id;
};

struct NinpiaBvhBlasSummaryGpu {
    uint  blas_va_lo;
    uint  blas_va_hi;
    uint  bvh_offset;
    uint  root_node_id;
    float root_aabb[6];
    uint  pad0, pad1;
};

struct NinpiaBvhEmitTriParamsGpu {
    uint tri_count;
    uint base_leaf_idx;
    uint leaf_byte_offset;
    uint vtx_stride;
    uint vtx_fmt;
    uint idx_type;
    uint geom_id_and_flags;
    uint ift_offset;
    uint has_xform;
    uint xform_row_major;
    uint pad0, pad1;
};

struct NinpiaBvhEmitAabbParamsGpu {
    uint aabb_count;
    uint base_leaf_idx;
    uint leaf_byte_offset;
    uint aabb_stride;
    uint geom_id_and_flags;
    uint ift_offset;
    uint pad0, pad1;
};

struct NinpiaBvhEmitInstParamsGpu {
    uint inst_count;
    uint leaf_byte_offset;
    uint desc_stride;
    uint desc_type;
    uint xform_row_major;
    uint blas_table_count;
    uint pad0, pad1;
};

struct NinpiaBvhMortonParamsGpu {
    uint prim_count;
    uint padded_count;
    uint pad0, pad1;
};

struct NinpiaBvhBitonicParamsGpu {
    uint padded_count;
    uint k;
    uint j;
    uint pad;
};

struct NinpiaBvhReduceParamsGpu {
    uint in_count;
    uint out_count;
    uint box_base_idx;
    uint is_root;
    uint as_kind;
    uint total_leaves;
    uint total_boxes;
    uint leaf_stride;
};

static inline float3 ninpia_bvh_load_vtx(device const uchar *vbuf, uint vidx, uint stride, uint fmt) {
    ulong off = ulong(vidx) * ulong(stride);
    if (fmt == 2u || fmt == 3u) {
        device const half *hp = (device const half *)(vbuf + off);
        return float3(float(hp[0]), float(hp[1]), float(hp[2]));
    }
    device const float *fp = (device const float *)(vbuf + off);
    return float3(fp[0], fp[1], fp[2]);
}

static inline float3 ninpia_bvh_apply_xform(float3 p, device const float *m, uint rowMajor) {
    if (rowMajor != 0u) {
        return float3(m[0] * p.x + m[1] * p.y + m[2]  * p.z + m[3],
                      m[4] * p.x + m[5] * p.y + m[6]  * p.z + m[7],
                      m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11]);
    }
    return float3(m[0] * p.x + m[3] * p.y + m[6] * p.z + m[9],
                  m[1] * p.x + m[4] * p.y + m[7] * p.z + m[10],
                  m[2] * p.x + m[5] * p.y + m[8] * p.z + m[11]);
}

kernel void ninpia_bvh_emit_tri_leaves(constant NinpiaBvhEmitTriParamsGpu &p [[buffer(0)]],
                                    device const uchar *vbuf [[buffer(1)]],
                                    device const uchar *ibuf [[buffer(2)]],
                                    device const float *xform [[buffer(3)]],
                                    device uchar *asBuf [[buffer(4)]],
                                    device NinpiaBvhBuildPrimGpu *prims [[buffer(5)]],
                                    uint gid [[thread_position_in_grid]]) {
    if (gid >= p.tri_count) return;
    uint i0 = gid * 3u + 0u;
    uint i1 = gid * 3u + 1u;
    uint i2 = gid * 3u + 2u;
    if (p.idx_type == 1u) {
        device const ushort *ip = (device const ushort *)ibuf;
        i0 = uint(ip[i0]); i1 = uint(ip[i1]); i2 = uint(ip[i2]);
    } else if (p.idx_type == 2u) {
        device const uint *ip = (device const uint *)ibuf;
        i0 = ip[i0]; i1 = ip[i1]; i2 = ip[i2];
    }
    float3 v0 = ninpia_bvh_load_vtx(vbuf, i0, p.vtx_stride, p.vtx_fmt);
    float3 v1 = ninpia_bvh_load_vtx(vbuf, i1, p.vtx_stride, p.vtx_fmt);
    float3 v2 = ninpia_bvh_load_vtx(vbuf, i2, p.vtx_stride, p.vtx_fmt);
    if (p.has_xform != 0u) {
        v0 = ninpia_bvh_apply_xform(v0, xform, p.xform_row_major);
        v1 = ninpia_bvh_apply_xform(v1, xform, p.xform_row_major);
        v2 = ninpia_bvh_apply_xform(v2, xform, p.xform_row_major);
    }
    uint leafIdx = p.base_leaf_idx + gid;
    ulong nodeByteOffFromAs = ulong(p.leaf_byte_offset) + ulong(leafIdx) * 64ul;
    device NinpiaBvhTriNodeGpu *tn = (device NinpiaBvhTriNodeGpu *)(asBuf + nodeByteOffFromAs);
    tn->v0x = v0.x; tn->v0y = v0.y; tn->v0z = v0.z;
    tn->v1x = v1.x; tn->v1y = v1.y; tn->v1z = v1.z;
    tn->v2x = v2.x; tn->v2y = v2.y; tn->v2z = v2.z;
    tn->r0 = 0u; tn->r1 = 0u; tn->r2 = 0u;
    tn->primitive_id = gid;
    tn->geometry_id_and_flags = p.geom_id_and_flags;
    tn->ift_offset = p.ift_offset;
    tn->id = 9u; /* GFX11 barycentrics_control: I=v1 (1), J=v2 (2) -> (2<<2)|1 = 9 */

    float3 bmin = min(v0, min(v1, v2));
    float3 bmax = max(v0, max(v1, v2));
    /* Slightly inflate zero-thickness axis-aligned triangles so slabs never miss */
    float3 eps = float3(1e-6f);
    bmin -= eps;
    bmax += eps;
    NinpiaBvhBuildPrimGpu bp;
    bp.aabb[0] = bmin.x; bp.aabb[1] = bmin.y; bp.aabb[2] = bmin.z;
    bp.aabb[3] = bmax.x; bp.aabb[4] = bmax.y; bp.aabb[5] = bmax.z;
    bp.morton = 0u;
    bp.node_id = uint((nodeByteOffFromAs - 128ul) >> 3ul) | 0u; /* NINPIA_BVH_NODE_TRIANGLE */
    if (any(isnan(v0)) || any(isnan(v1)) || any(isnan(v2)) ||
        any(isinf(v0)) || any(isinf(v1)) || any(isinf(v2))) {
        bp.aabb[0] = as_type<float>(0x7FC00000u);
        bp.morton = 0xFFFFFFFFu;
        bp.node_id = 0xFFFFFFFFu;
    }
    prims[leafIdx] = bp;
}

kernel void ninpia_bvh_emit_aabb_leaves(constant NinpiaBvhEmitAabbParamsGpu &p [[buffer(0)]],
                                     device const uchar *abuf [[buffer(1)]],
                                     device uchar *asBuf [[buffer(2)]],
                                     device NinpiaBvhBuildPrimGpu *prims [[buffer(3)]],
                                     uint gid [[thread_position_in_grid]]) {
    if (gid >= p.aabb_count) return;
    device const float *fp = (device const float *)(abuf + ulong(gid) * ulong(p.aabb_stride));
    float3 bmin = float3(fp[0], fp[1], fp[2]);
    float3 bmax = float3(fp[3], fp[4], fp[5]);
    uint leafIdx = p.base_leaf_idx + gid;
    ulong nodeByteOffFromAs = ulong(p.leaf_byte_offset) + ulong(leafIdx) * 64ul;
    device NinpiaBvhAabbNodeGpu *an = (device NinpiaBvhAabbNodeGpu *)(asBuf + nodeByteOffFromAs);
    an->primitive_id = gid;
    an->geometry_id_and_flags = p.geom_id_and_flags;
    an->ift_offset = p.ift_offset;
    an->r0 = 0u;
    an->aabb[0] = bmin.x; an->aabb[1] = bmin.y; an->aabb[2] = bmin.z;
    an->aabb[3] = bmax.x; an->aabb[4] = bmax.y; an->aabb[5] = bmax.z;
    for (uint k = 0u; k < 6u; ++k) an->r1[k] = 0u;

    NinpiaBvhBuildPrimGpu bp;
    bp.aabb[0] = bmin.x; bp.aabb[1] = bmin.y; bp.aabb[2] = bmin.z;
    bp.aabb[3] = bmax.x; bp.aabb[4] = bmax.y; bp.aabb[5] = bmax.z;
    bp.morton = 0u;
    bp.node_id = uint((nodeByteOffFromAs - 128ul) >> 3ul) | 7u; /* NINPIA_BVH_NODE_AABB */
    if (any(isnan(bmin)) || any(isnan(bmax)) ||
        any(isinf(bmin)) || any(isinf(bmax)) || any(bmin > bmax)) {
        bp.aabb[0] = as_type<float>(0x7FC00000u);
        bp.morton = 0xFFFFFFFFu;
        bp.node_id = 0xFFFFFFFFu;
    }
    prims[leafIdx] = bp;
}

kernel void ninpia_bvh_emit_inst_leaves(constant NinpiaBvhEmitInstParamsGpu &p [[buffer(0)]],
                                     device const uchar *instBuf [[buffer(1)]],
                                     device const NinpiaBvhBlasSummaryGpu *blasTbl [[buffer(2)]],
                                     device uchar *asBuf [[buffer(3)]],
                                     device NinpiaBvhBuildPrimGpu *prims [[buffer(4)]],
                                     uint gid [[thread_position_in_grid]]) {
    if (gid >= p.inst_count) return;
    device const uchar *dp = instBuf + ulong(gid) * ulong(p.desc_stride);
    device const float *mp = (device const float *)dp;
    device const uint  *up = (device const uint *)(dp + 48u);

    uint opts    = up[0];
    uint mask    = up[1];
    uint iftOff  = up[2];
    uint blasIdx = 0u;
    uint userId  = gid;
    uint64_t blasVa = 0ull;
    uint blasBvhOff = 128u;
    uint blasRoot = 0xFFFFFFFFu;
    float3 localMin = float3(0.0f);
    float3 localMax = float3(0.0f);
    bool valid = (mask != 0u);

    if (p.desc_type == 3u) { /* Indirect */
        userId = up[3];
        blasVa = uint64_t(up[4]) | (uint64_t(up[5]) << 32u);
        bool foundInTbl = false;
        for (uint b = 0u; b < p.blas_table_count; ++b) {
            uint64_t tva = uint64_t(blasTbl[b].blas_va_lo) | (uint64_t(blasTbl[b].blas_va_hi) << 32u);
            if (tva == blasVa) {
                blasBvhOff = blasTbl[b].bvh_offset;
                blasRoot = blasTbl[b].root_node_id;
                localMin = float3(blasTbl[b].root_aabb[0], blasTbl[b].root_aabb[1], blasTbl[b].root_aabb[2]);
                localMax = float3(blasTbl[b].root_aabb[3], blasTbl[b].root_aabb[4], blasTbl[b].root_aabb[5]);
                foundInTbl = true;
                break;
            }
        }
        if (!foundInTbl && blasVa != 0ull && (blasVa & 63ull) == 0ull) {
            device const NinpiaBvhHeaderGpu *bh = (device const NinpiaBvhHeaderGpu *)blasVa;
            if (bh->magic == 0x50485842u) {
                blasBvhOff = bh->bvh_offset;
                blasRoot = bh->root_node_id;
                localMin = float3(bh->root_aabb[0], bh->root_aabb[1], bh->root_aabb[2]);
                localMax = float3(bh->root_aabb[3], bh->root_aabb[4], bh->root_aabb[5]);
            }
        }
        if (blasVa == 0ull || (blasVa & 63ull) != 0ull || blasRoot == 0xFFFFFFFFu) valid = false;
    } else {
        blasIdx = up[3];
        if (p.desc_type == 1u) userId = up[4];
        if (blasIdx < p.blas_table_count) {
            blasVa = uint64_t(blasTbl[blasIdx].blas_va_lo) | (uint64_t(blasTbl[blasIdx].blas_va_hi) << 32u);
            blasBvhOff = blasTbl[blasIdx].bvh_offset;
            blasRoot = blasTbl[blasIdx].root_node_id;
            localMin = float3(blasTbl[blasIdx].root_aabb[0], blasTbl[blasIdx].root_aabb[1], blasTbl[blasIdx].root_aabb[2]);
            localMax = float3(blasTbl[blasIdx].root_aabb[3], blasTbl[blasIdx].root_aabb[4], blasTbl[blasIdx].root_aabb[5]);
        }
        if (blasVa == 0ull || blasRoot == 0xFFFFFFFFu) valid = false;
    }

    /* Decode 3x4 object-to-world row-major matrix */
    float otw[12];
    if (p.xform_row_major != 0u) {
        for (uint i = 0u; i < 12u; ++i) otw[i] = mp[i];
    } else {
        otw[0] = mp[0]; otw[1] = mp[3]; otw[2]  = mp[6]; otw[3]  = mp[9];
        otw[4] = mp[1]; otw[5] = mp[4]; otw[6]  = mp[7]; otw[7]  = mp[10];
        otw[8] = mp[2]; otw[9] = mp[5]; otw[10] = mp[8]; otw[11] = mp[11];
    }
    for (uint i = 0u; i < 12u; ++i) {
        if (!isfinite(otw[i])) valid = false;
    }

    /* Invert upper-left 3x3 and translation to compute world-to-object 3x4 */
    float a00 = otw[0], a01 = otw[1], a02 = otw[2],  tx = otw[3];
    float a10 = otw[4], a11 = otw[5], a12 = otw[6],  ty = otw[7];
    float a20 = otw[8], a21 = otw[9], a22 = otw[10], tz = otw[11];
    float c00 = a11 * a22 - a12 * a21;
    float c01 = a02 * a21 - a01 * a22;
    float c02 = a01 * a12 - a02 * a11;
    float c10 = a12 * a20 - a10 * a22;
    float c11 = a00 * a22 - a02 * a20;
    float c12 = a02 * a10 - a00 * a12;
    float c20 = a10 * a21 - a11 * a20;
    float c21 = a01 * a20 - a00 * a21;
    float c22 = a00 * a11 - a01 * a10;
    float det = a00 * c00 + a01 * c10 + a02 * c20;
    float invDet = (isfinite(det) && fabs(det) > 1e-20f) ? (1.0f / det) : 0.0f;
    if (invDet == 0.0f) valid = false;

    float wto[12];
    wto[0] = c00 * invDet; wto[1] = c01 * invDet; wto[2]  = c02 * invDet;
    wto[4] = c10 * invDet; wto[5] = c11 * invDet; wto[6]  = c12 * invDet;
    wto[8] = c20 * invDet; wto[9] = c21 * invDet; wto[10] = c22 * invDet;
    wto[3]  = -(wto[0] * tx + wto[1] * ty + wto[2]  * tz);
    wto[7]  = -(wto[4] * tx + wto[5] * ty + wto[6]  * tz);
    wto[11] = -(wto[8] * tx + wto[9] * ty + wto[10] * tz);

    ulong nodeByteOffFromAs = ulong(p.leaf_byte_offset) + ulong(gid) * 128ul;
    device NinpiaBvhInstNodeGpu *inNode = (device NinpiaBvhInstNodeGpu *)(asBuf + nodeByteOffFromAs);
    uint64_t bvhBaseShr3 = ((blasVa + uint64_t(blasBvhOff)) >> 3u) & 0x1FFFFFFFFFF8ull;
    inNode->blas_va_shr3_lo = uint(bvhBaseShr3 & 0xFFFFFFFFull);
    inNode->blas_va_shr3_hi = uint(bvhBaseShr3 >> 32u);
    inNode->user_id = userId;
    inNode->mask_and_flags = (mask & 0xFFu) | ((opts & 0xFFu) << 8u) | ((iftOff & 0xFFFFu) << 16u);
    for (uint i = 0u; i < 12u; ++i) inNode->wto[i] = wto[i];
    inNode->instance_id = gid;
    inNode->blas_bvh_offset = blasBvhOff;
    inNode->blas_root_node = blasRoot;
    inNode->full_mask = mask;
    for (uint i = 0u; i < 12u; ++i) inNode->otw[i] = otw[i];

    NinpiaBvhBuildPrimGpu bp;
    if (valid && all(isfinite(localMin)) && all(isfinite(localMax))) {
        /* Transform 8 corners of BLAS root_aabb to world space */
        float3 wmin = float3( FLT_MAX);
        float3 wmax = float3(-FLT_MAX);
        for (uint c = 0u; c < 8u; ++c) {
            float3 lc = float3((c & 1u) ? localMax.x : localMin.x,
                               (c & 2u) ? localMax.y : localMin.y,
                               (c & 4u) ? localMax.z : localMin.z);
            float3 wc = float3(otw[0] * lc.x + otw[1] * lc.y + otw[2]  * lc.z + otw[3],
                               otw[4] * lc.x + otw[5] * lc.y + otw[6]  * lc.z + otw[7],
                               otw[8] * lc.x + otw[9] * lc.y + otw[10] * lc.z + otw[11]);
            wmin = min(wmin, wc);
            wmax = max(wmax, wc);
        }
        bp.aabb[0] = wmin.x; bp.aabb[1] = wmin.y; bp.aabb[2] = wmin.z;
        bp.aabb[3] = wmax.x; bp.aabb[4] = wmax.y; bp.aabb[5] = wmax.z;
        bp.morton = 0u;
        bp.node_id = uint((nodeByteOffFromAs - 128ul) >> 3ul) | 6u; /* NINPIA_BVH_NODE_INSTANCE */
    } else {
        bp.aabb[0] = as_type<float>(0x7FC00000u);
        bp.aabb[1] = 0.0f; bp.aabb[2] = 0.0f;
        bp.aabb[3] = 0.0f; bp.aabb[4] = 0.0f; bp.aabb[5] = 0.0f;
        bp.morton = 0xFFFFFFFFu;
        bp.node_id = 0xFFFFFFFFu;
    }
    prims[gid] = bp;
}

kernel void ninpia_bvh_scene_bounds(constant NinpiaBvhMortonParamsGpu &p [[buffer(0)]],
                                 device const NinpiaBvhBuildPrimGpu *prims [[buffer(1)]],
                                 device float *sceneBounds [[buffer(2)]],
                                 uint tid [[thread_index_in_threadgroup]]) {
    threadgroup float3 smin[64];
    threadgroup float3 smax[64];
    float3 lo = float3( FLT_MAX);
    float3 hi = float3(-FLT_MAX);
    for (uint i = tid; i < p.prim_count; i += 64u) {
        NinpiaBvhBuildPrimGpu bp = prims[i];
        if (bp.node_id != 0xFFFFFFFFu) {
            float3 c = 0.5f * (float3(bp.aabb[0], bp.aabb[1], bp.aabb[2]) +
                               float3(bp.aabb[3], bp.aabb[4], bp.aabb[5]));
            lo = min(lo, c);
            hi = max(hi, c);
        }
    }
    smin[tid] = lo;
    smax[tid] = hi;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 32u; s > 0u; s >>= 1u) {
        if (tid < s) {
            smin[tid] = min(smin[tid], smin[tid + s]);
            smax[tid] = max(smax[tid], smax[tid + s]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0u) {
        sceneBounds[0] = smin[0].x; sceneBounds[1] = smin[0].y; sceneBounds[2] = smin[0].z;
        sceneBounds[3] = smax[0].x; sceneBounds[4] = smax[0].y; sceneBounds[5] = smax[0].z;
    }
}

static inline uint ninpia_expand_bits10(uint v) {
    v = (v * 0x00010001u) & 0xFF0000FFu;
    v = (v * 0x00000101u) & 0x0F00F00Fu;
    v = (v * 0x00000011u) & 0xC30C30C3u;
    v = (v * 0x00000005u) & 0x49249249u;
    return v;
}

kernel void ninpia_bvh_morton_keys(constant NinpiaBvhMortonParamsGpu &p [[buffer(0)]],
                                device const float *sceneBounds [[buffer(1)]],
                                device NinpiaBvhBuildPrimGpu *prims [[buffer(2)]],
                                uint gid [[thread_position_in_grid]]) {
    if (gid >= p.padded_count) return;
    if (gid >= p.prim_count) {
        NinpiaBvhBuildPrimGpu pad;
        pad.aabb[0] = as_type<float>(0x7FC00000u);
        pad.aabb[1] = 0.0f; pad.aabb[2] = 0.0f;
        pad.aabb[3] = 0.0f; pad.aabb[4] = 0.0f; pad.aabb[5] = 0.0f;
        pad.morton = 0xFFFFFFFFu;
        pad.node_id = 0xFFFFFFFFu;
        prims[gid] = pad;
        return;
    }
    NinpiaBvhBuildPrimGpu bp = prims[gid];
    if (bp.node_id == 0xFFFFFFFFu) {
        bp.morton = 0xFFFFFFFEu;
        prims[gid] = bp;
        return;
    }
    float3 smin = float3(sceneBounds[0], sceneBounds[1], sceneBounds[2]);
    float3 smax = float3(sceneBounds[3], sceneBounds[4], sceneBounds[5]);
    float3 ext  = max(smax - smin, float3(1e-6f));
    float3 c = 0.5f * (float3(bp.aabb[0], bp.aabb[1], bp.aabb[2]) +
                       float3(bp.aabb[3], bp.aabb[4], bp.aabb[5]));
    float3 n = clamp((c - smin) / ext, float3(0.0f), float3(1.0f));
    uint x = min(uint(n.x * 1023.0f), 1023u);
    uint y = min(uint(n.y * 1023.0f), 1023u);
    uint z = min(uint(n.z * 1023.0f), 1023u);
    bp.morton = (ninpia_expand_bits10(x) << 2u) | (ninpia_expand_bits10(y) << 1u) | ninpia_expand_bits10(z);
    prims[gid] = bp;
}

kernel void ninpia_bvh_bitonic_step(constant NinpiaBvhBitonicParamsGpu &p [[buffer(0)]],
                                 device NinpiaBvhBuildPrimGpu *prims [[buffer(1)]],
                                 uint gid [[thread_position_in_grid]]) {
    if (gid >= p.padded_count) return;
    uint ixj = gid ^ p.j;
    if (ixj > gid && ixj < p.padded_count) {
        NinpiaBvhBuildPrimGpu a = prims[gid];
        NinpiaBvhBuildPrimGpu b = prims[ixj];
        bool asc = ((gid & p.k) == 0u);
        bool swapIt = asc ? (a.morton > b.morton) : (a.morton < b.morton);
        if (swapIt) {
            prims[gid] = b;
            prims[ixj] = a;
        }
    }
}

kernel void ninpia_bvh_reduce_level(constant NinpiaBvhReduceParamsGpu &p [[buffer(0)]],
                                 device const NinpiaBvhBuildPrimGpu *inPrims [[buffer(1)]],
                                 device NinpiaBvhBuildPrimGpu *outPrims [[buffer(2)]],
                                 device uchar *asBuf [[buffer(3)]],
                                 uint gid [[thread_position_in_grid]]) {
    if (gid >= p.out_count) return;
    uint boxIdx = p.box_base_idx + gid;
    ulong boxByteOffFromBvh = ulong(boxIdx) * 128ul;
    device NinpiaBvhBox32NodeGpu *box = (device NinpiaBvhBox32NodeGpu *)(asBuf + 128ul + boxByteOffFromBvh);

    float3 umin = float3( FLT_MAX);
    float3 umax = float3(-FLT_MAX);
    bool anyValid = false;
    float qnan = as_type<float>(0x7FC00000u);

    for (uint c = 0u; c < 4u; ++c) {
        uint ci = gid * 4u + c;
        if (ci < p.in_count && inPrims[ci].node_id != 0xFFFFFFFFu) {
            NinpiaBvhBuildPrimGpu ch = inPrims[ci];
            box->children[c] = ch.node_id;
            box->coords[c * 6u + 0u] = ch.aabb[0];
            box->coords[c * 6u + 1u] = ch.aabb[1];
            box->coords[c * 6u + 2u] = ch.aabb[2];
            box->coords[c * 6u + 3u] = ch.aabb[3];
            box->coords[c * 6u + 4u] = ch.aabb[4];
            box->coords[c * 6u + 5u] = ch.aabb[5];
            umin = min(umin, float3(ch.aabb[0], ch.aabb[1], ch.aabb[2]));
            umax = max(umax, float3(ch.aabb[3], ch.aabb[4], ch.aabb[5]));
            anyValid = true;
        } else {
            box->children[c] = 0xFFFFFFFFu;
            box->coords[c * 6u + 0u] = qnan;
            box->coords[c * 6u + 1u] = qnan;
            box->coords[c * 6u + 2u] = qnan;
            box->coords[c * 6u + 3u] = qnan;
            box->coords[c * 6u + 4u] = qnan;
            box->coords[c * 6u + 5u] = qnan;
        }
    }
    box->flags = 0u; box->r0 = 0u; box->r1 = 0u; box->r2 = 0u;

    NinpiaBvhBuildPrimGpu op;
    if (anyValid) {
        op.aabb[0] = umin.x; op.aabb[1] = umin.y; op.aabb[2] = umin.z;
        op.aabb[3] = umax.x; op.aabb[4] = umax.y; op.aabb[5] = umax.z;
        op.morton = 0u;
        op.node_id = uint(boxByteOffFromBvh >> 3ul) | 5u; /* NINPIA_BVH_NODE_BOX32 */
    } else {
        op.aabb[0] = qnan; op.aabb[1] = 0.0f; op.aabb[2] = 0.0f;
        op.aabb[3] = 0.0f; op.aabb[4] = 0.0f; op.aabb[5] = 0.0f;
        op.morton = 0xFFFFFFFFu;
        op.node_id = 0xFFFFFFFFu;
    }
    outPrims[gid] = op;

    if (p.is_root != 0u && gid == 0u) {
        device NinpiaBvhHeaderGpu *hdr = (device NinpiaBvhHeaderGpu *)asBuf;
        hdr->magic = 0x50485842u;
        hdr->as_kind = p.as_kind;
        hdr->bvh_offset = 128u;
        hdr->root_node_id = anyValid ? 5u : 0xFFFFFFFFu;
        uint64_t compSz = 128ull + uint64_t(p.total_boxes) * 128ull +
                          uint64_t(p.total_leaves) * uint64_t(p.leaf_stride);
        compSz = (compSz + 255ull) & ~255ull;
        hdr->compacted_size_lo = uint(compSz & 0xFFFFFFFFull);
        hdr->compacted_size_hi = uint(compSz >> 32u);
        hdr->leaf_count = p.total_leaves;
        hdr->box_count = p.total_boxes;
        hdr->leaf_offset = p.total_boxes * 128u;
        hdr->leaf_stride = p.leaf_stride;
        if (anyValid) {
            hdr->root_aabb[0] = umin.x; hdr->root_aabb[1] = umin.y; hdr->root_aabb[2] = umin.z;
            hdr->root_aabb[3] = umax.x; hdr->root_aabb[4] = umax.y; hdr->root_aabb[5] = umax.z;
        } else {
            for (uint i = 0u; i < 6u; ++i) hdr->root_aabb[i] = 0.0f;
        }
        for (uint i = 0u; i < 16u; ++i) hdr->pad[i] = 0u;
    }
}
