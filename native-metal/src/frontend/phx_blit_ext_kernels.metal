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
