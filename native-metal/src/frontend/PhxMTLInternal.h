/*
 * PhxMTLInternal.h — Internal contract for PhxNativeMTLDriver.bundle
 *                    (clean-room ObjC++ Metal driver for Radeon 780M / GFX11.0.3).
 *
 * ZERO Vulkan. ZERO RADV. ZERO libnvmtl_translate. ZERO libLLVM.
 * Uses class prefix PhxMTL* so loading standalone never collides with NVMTLDriver.
 */

#ifndef PHX_MTL_INTERNAL_H
#define PHX_MTL_INTERNAL_H

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>

#include <atomic>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "phx_metal/gfx11_gfx.h"
#include "phx_metal/phx_color_layout.h"
#include "phx_metal/phx_compiler.h"
#include "phx_metal/phx_ds_layout.h"
#include "phx_metal/phx_gfx_compiler.h"
#include "phx_metal/phx_icb_abi.h"
#include "phx_metal/phx_planner.h"
#include "phx_metal/phx_rt_abi.h"
#include "phx_metal/phx_slab.h"
#include "phx_metal/phx_transport.h"

int phx_alloc_mtl_bo(phx_dev_t *dev,
                     uint64_t size,
                     uint64_t align,
                     MTLStorageMode storageMode,
                     uint32_t extraAllocFlags,
                     phx_bo_t **outBo);

#ifdef __cplusplus
extern "C" {
#endif

static inline bool phx_mtl_is_depth_stencil_format(MTLPixelFormat fmt,
                                                   phx_ds_format_t *out_ds_fmt)
{
    phx_ds_format_t ds = PHX_DS_FMT_INVALID;
    switch (fmt) {
    case MTLPixelFormatDepth32Float:
        ds = PHX_DS_FMT_D32_FLOAT;
        break;
    case MTLPixelFormatDepth16Unorm:
        ds = PHX_DS_FMT_D16_UNORM;
        break;
    case MTLPixelFormatStencil8:
        ds = PHX_DS_FMT_S8_UINT;
        break;
    case MTLPixelFormatDepth32Float_Stencil8:
        ds = PHX_DS_FMT_D32_FLOAT_S8_UINT;
        break;
    case MTLPixelFormatDepth24Unorm_Stencil8:
        ds = PHX_DS_FMT_D24_UNORM_S8_UINT;
        break;
    default:
        return false;
    }
    if (out_ds_fmt) *out_ds_fmt = ds;
    return true;
}

static inline bool phx_mtl_is_stencil_view_format(MTLPixelFormat fmt)
{
    return (fmt == MTLPixelFormatX32_Stencil8 || fmt == MTLPixelFormatX24_Stencil8);
}

static inline bool phx_mtl_is_bc_format(MTLPixelFormat fmt)
{
    switch (fmt) {
    case MTLPixelFormatBC1_RGBA:
    case MTLPixelFormatBC1_RGBA_sRGB:
    case MTLPixelFormatBC2_RGBA:
    case MTLPixelFormatBC2_RGBA_sRGB:
    case MTLPixelFormatBC3_RGBA:
    case MTLPixelFormatBC3_RGBA_sRGB:
    case MTLPixelFormatBC4_RUnorm:
    case MTLPixelFormatBC4_RSnorm:
    case MTLPixelFormatBC5_RGUnorm:
    case MTLPixelFormatBC5_RGSnorm:
    case MTLPixelFormatBC6H_RGBFloat:
    case MTLPixelFormatBC6H_RGBUfloat:
    case MTLPixelFormatBC7_RGBAUnorm:
    case MTLPixelFormatBC7_RGBAUnorm_sRGB:
        return true;
    default:
        return false;
    }
}

static inline phx_tex_dim_t phx_mtl_tex_type_to_dim(MTLTextureType t, bool *outValid)
{
    bool ok = true;
    phx_tex_dim_t dim = PHX_TEX_DIM_2D;
    switch (t) {
    case MTLTextureType1D:            dim = PHX_TEX_DIM_1D; break;
    case MTLTextureType1DArray:       dim = PHX_TEX_DIM_1D_ARRAY; break;
    case MTLTextureType2D:            dim = PHX_TEX_DIM_2D; break;
    case MTLTextureType2DArray:       dim = PHX_TEX_DIM_2D_ARRAY; break;
    case MTLTextureType3D:            dim = PHX_TEX_DIM_3D; break;
    case MTLTextureTypeCube:          dim = PHX_TEX_DIM_CUBE; break;
    case MTLTextureTypeCubeArray:     dim = PHX_TEX_DIM_CUBE_ARRAY; break;
    case MTLTextureType2DMultisample: dim = PHX_TEX_DIM_2D_MSAA; break;
    case MTLTextureTypeTextureBuffer: dim = PHX_TEX_DIM_1D; break;
    default: ok = false; break;
    }
    if (outValid) *outValid = ok;
    return dim;
}

static inline gfx11_img_dim_t phx_mtl_tex_type_to_img_dim(MTLTextureType t, bool *outValid)
{
    bool ok = true;
    gfx11_img_dim_t dim = GFX11_IMG_DIM_2D;
    switch (t) {
    case MTLTextureType1D:            dim = GFX11_IMG_DIM_1D; break;
    case MTLTextureType1DArray:       dim = GFX11_IMG_DIM_1D_ARRAY; break;
    case MTLTextureType2D:            dim = GFX11_IMG_DIM_2D; break;
    case MTLTextureType2DArray:       dim = GFX11_IMG_DIM_2D_ARRAY; break;
    case MTLTextureType3D:            dim = GFX11_IMG_DIM_3D; break;
    case MTLTextureTypeCube:          dim = GFX11_IMG_DIM_CUBE; break;
    case MTLTextureTypeCubeArray:     dim = GFX11_IMG_DIM_CUBE_ARRAY; break;
    case MTLTextureType2DMultisample: dim = GFX11_IMG_DIM_2D_MSAA; break;
    case MTLTextureTypeTextureBuffer: dim = GFX11_IMG_DIM_1D; break;
    default: ok = false; break;
    }
    if (outValid) *outValid = ok;
    return dim;
}

static inline bool phx_mtl_format_info(MTLPixelFormat fmt,
                                       uint32_t *out_bpe,
                                       gfx11_color_format_t *out_gfx_fmt,
                                       bool *out_sampleable,
                                       bool *out_renderable)
{
    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool samp = true;
    bool rend = false;

    switch (fmt) {
    case MTLPixelFormatBGRA8Unorm:
        bpe = 4u; gfmt = GFX11_FMT_BGRA8_UNORM; rend = true; break;
    case MTLPixelFormatBGRA8Unorm_sRGB:
        bpe = 4u; gfmt = GFX11_FMT_BGRA8_SRGB; rend = true; break;
    case MTLPixelFormatRGBA8Unorm:
        bpe = 4u; gfmt = GFX11_FMT_RGBA8_UNORM; rend = true; break;
    case MTLPixelFormatRGBA8Unorm_sRGB:
        bpe = 4u; gfmt = GFX11_FMT_RGBA8_SRGB; rend = true; break;
    case MTLPixelFormatRGBA16Float:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_FLOAT; rend = true; break;
    case MTLPixelFormatRGBA16Unorm:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_UNORM; rend = true; break;
    case MTLPixelFormatRGBA32Float:
        bpe = 16u; gfmt = GFX11_FMT_RGBA32_FLOAT; rend = true; break;
    case MTLPixelFormatRGB10A2Unorm:
        bpe = 4u; gfmt = GFX11_FMT_RGB10A2_UNORM; rend = true; break;
    case MTLPixelFormatBGR10A2Unorm:
        bpe = 4u; gfmt = GFX11_FMT_BGR10A2_UNORM; rend = true; break;
    case MTLPixelFormatA8Unorm:
        bpe = 1u; gfmt = GFX11_FMT_A8_UNORM; samp = true; rend = true; break;
    case MTLPixelFormatR8Unorm_sRGB:
        bpe = 1u; gfmt = GFX11_FMT_R8_SRGB; samp = true; rend = true; break;
    case MTLPixelFormatRG8Unorm_sRGB:
        bpe = 2u; gfmt = GFX11_FMT_RG8_SRGB; samp = true; rend = true; break;
    case MTLPixelFormatRG11B10Float:
        bpe = 4u; gfmt = GFX11_FMT_RG11B10_FLOAT; samp = true; rend = true; break;
    case MTLPixelFormatRGB9E5Float:
        bpe = 4u; gfmt = GFX11_FMT_RGB9E5_FLOAT; samp = true; rend = false; break;
    case MTLPixelFormatRGB10A2Uint:
        bpe = 4u; gfmt = GFX11_FMT_RGB10A2_UINT; samp = true; rend = true; break;
    case MTLPixelFormatR8Unorm:
        bpe = 1u; gfmt = GFX11_FMT_R8_UNORM; rend = true; break;
    case MTLPixelFormatRG8Unorm:
        bpe = 2u; gfmt = GFX11_FMT_RG8_UNORM; rend = true; break;
    case MTLPixelFormatR16Unorm:
        bpe = 2u; gfmt = GFX11_FMT_R16_UNORM; rend = true; break;
    case MTLPixelFormatRG16Unorm:
        bpe = 4u; gfmt = GFX11_FMT_RG16_UNORM; rend = true; break;
    case MTLPixelFormatR16Float:
        bpe = 2u; gfmt = GFX11_FMT_R16_FLOAT; rend = true; break;
    case MTLPixelFormatRG16Float:
        bpe = 4u; gfmt = GFX11_FMT_RG16_FLOAT; rend = true; break;
    case MTLPixelFormatR32Float:
        bpe = 4u; gfmt = GFX11_FMT_R32_FLOAT; rend = true; break;
    case MTLPixelFormatR32Uint:
        bpe = 4u; gfmt = GFX11_FMT_R32_UINT; rend = true; break;
    case MTLPixelFormatRG32Float:
        bpe = 8u; gfmt = GFX11_FMT_RG32_FLOAT; rend = true; break;
    case MTLPixelFormatR8Snorm:
        bpe = 1u; gfmt = GFX11_FMT_R8_SNORM; rend = true; break;
    case MTLPixelFormatR8Uint:
        bpe = 1u; gfmt = GFX11_FMT_R8_UINT; rend = true; break;
    case MTLPixelFormatR8Sint:
        bpe = 1u; gfmt = GFX11_FMT_R8_SINT; rend = true; break;
    case MTLPixelFormatRG8Snorm:
        bpe = 2u; gfmt = GFX11_FMT_RG8_SNORM; rend = true; break;
    case MTLPixelFormatRG8Uint:
        bpe = 2u; gfmt = GFX11_FMT_RG8_UINT; rend = true; break;
    case MTLPixelFormatRG8Sint:
        bpe = 2u; gfmt = GFX11_FMT_RG8_SINT; rend = true; break;
    case MTLPixelFormatRGBA8Snorm:
        bpe = 4u; gfmt = GFX11_FMT_RGBA8_SNORM; rend = true; break;
    case MTLPixelFormatRGBA8Uint:
        bpe = 4u; gfmt = GFX11_FMT_RGBA8_UINT; rend = true; break;
    case MTLPixelFormatRGBA8Sint:
        bpe = 4u; gfmt = GFX11_FMT_RGBA8_SINT; rend = true; break;
    case MTLPixelFormatR16Snorm:
        bpe = 2u; gfmt = GFX11_FMT_R16_SNORM; rend = true; break;
    case MTLPixelFormatR16Uint:
        bpe = 2u; gfmt = GFX11_FMT_R16_UINT; rend = true; break;
    case MTLPixelFormatR16Sint:
        bpe = 2u; gfmt = GFX11_FMT_R16_SINT; rend = true; break;
    case MTLPixelFormatRG16Snorm:
        bpe = 4u; gfmt = GFX11_FMT_RG16_SNORM; rend = true; break;
    case MTLPixelFormatRG16Uint:
        bpe = 4u; gfmt = GFX11_FMT_RG16_UINT; rend = true; break;
    case MTLPixelFormatRG16Sint:
        bpe = 4u; gfmt = GFX11_FMT_RG16_SINT; rend = true; break;
    case MTLPixelFormatRGBA16Snorm:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_SNORM; rend = true; break;
    case MTLPixelFormatRGBA16Uint:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_UINT; rend = true; break;
    case MTLPixelFormatRGBA16Sint:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_SINT; rend = true; break;
    case MTLPixelFormatR32Sint:
        bpe = 4u; gfmt = GFX11_FMT_R32_SINT; rend = true; break;
    case MTLPixelFormatRG32Uint:
        bpe = 8u; gfmt = GFX11_FMT_RG32_UINT; rend = true; break;
    case MTLPixelFormatRG32Sint:
        bpe = 8u; gfmt = GFX11_FMT_RG32_SINT; rend = true; break;
    case MTLPixelFormatRGBA32Uint:
        bpe = 16u; gfmt = GFX11_FMT_RGBA32_UINT; rend = true; break;
    case MTLPixelFormatRGBA32Sint:
        bpe = 16u; gfmt = GFX11_FMT_RGBA32_SINT; rend = true; break;
    /* Block-compressed formats (BC1-BC7, 4x4 texel blocks; bpe = bytes per 4x4 block) */
    case MTLPixelFormatBC1_RGBA:
        bpe = 8u;  gfmt = GFX11_FMT_BC1_RGBA;       samp = true; rend = false; break;
    case MTLPixelFormatBC1_RGBA_sRGB:
        bpe = 8u;  gfmt = GFX11_FMT_BC1_RGBA_SRGB;  samp = true; rend = false; break;
    case MTLPixelFormatBC2_RGBA:
        bpe = 16u; gfmt = GFX11_FMT_BC2_RGBA;       samp = true; rend = false; break;
    case MTLPixelFormatBC2_RGBA_sRGB:
        bpe = 16u; gfmt = GFX11_FMT_BC2_RGBA_SRGB;  samp = true; rend = false; break;
    case MTLPixelFormatBC3_RGBA:
        bpe = 16u; gfmt = GFX11_FMT_BC3_RGBA;       samp = true; rend = false; break;
    case MTLPixelFormatBC3_RGBA_sRGB:
        bpe = 16u; gfmt = GFX11_FMT_BC3_RGBA_SRGB;  samp = true; rend = false; break;
    case MTLPixelFormatBC4_RUnorm:
        bpe = 8u;  gfmt = GFX11_FMT_BC4_R_UNORM;    samp = true; rend = false; break;
    case MTLPixelFormatBC4_RSnorm:
        bpe = 8u;  gfmt = GFX11_FMT_BC4_R_SNORM;    samp = true; rend = false; break;
    case MTLPixelFormatBC5_RGUnorm:
        bpe = 16u; gfmt = GFX11_FMT_BC5_RG_UNORM;   samp = true; rend = false; break;
    case MTLPixelFormatBC5_RGSnorm:
        bpe = 16u; gfmt = GFX11_FMT_BC5_RG_SNORM;   samp = true; rend = false; break;
    case MTLPixelFormatBC6H_RGBFloat:
        bpe = 16u; gfmt = GFX11_FMT_BC6H_RGB_FLOAT; samp = true; rend = false; break;
    case MTLPixelFormatBC6H_RGBUfloat:
        bpe = 16u; gfmt = GFX11_FMT_BC6H_RGB_UFLOAT; samp = true; rend = false; break;
    case MTLPixelFormatBC7_RGBAUnorm:
        bpe = 16u; gfmt = GFX11_FMT_BC7_RGBA_UNORM; samp = true; rend = false; break;
    case MTLPixelFormatBC7_RGBAUnorm_sRGB:
        bpe = 16u; gfmt = GFX11_FMT_BC7_RGBA_SRGB;  samp = true; rend = false; break;
    default:
        return false;
    }

    if (out_bpe) *out_bpe = bpe;
    if (out_gfx_fmt) *out_gfx_fmt = gfmt;
    if (out_sampleable) *out_sampleable = samp;
    if (out_renderable) *out_renderable = rend;
    return true;
}

static inline uint8_t phx_mtl_clamp_u8(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    return (uint8_t)(v * 255.0 + 0.5);
}

static inline uint8_t phx_mtl_linear_to_srgb_u8(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    const double s = (v <= 0.0031308) ? (12.92 * v) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
    return phx_mtl_clamp_u8(s);
}

static inline uint32_t phx_mtl_clamp_u10(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 1023u;
    return (uint32_t)(v * 1023.0 + 0.5);
}

static inline uint32_t phx_mtl_clamp_u2(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 3u;
    return (uint32_t)(v * 3.0 + 0.5);
}

static inline uint32_t phx_mtl_pack_clear_32(MTLPixelFormat fmt, MTLClearColor c)
{
    if (fmt == MTLPixelFormatRGB10A2Unorm) {
        const uint32_t r10 = phx_mtl_clamp_u10(c.red);
        const uint32_t g10 = phx_mtl_clamp_u10(c.green);
        const uint32_t b10 = phx_mtl_clamp_u10(c.blue);
        const uint32_t a2  = phx_mtl_clamp_u2(c.alpha);
        return (a2 << 30) | (b10 << 20) | (g10 << 10) | r10;
    }
    if (fmt == MTLPixelFormatBGR10A2Unorm) {
        const uint32_t r10 = phx_mtl_clamp_u10(c.red);
        const uint32_t g10 = phx_mtl_clamp_u10(c.green);
        const uint32_t b10 = phx_mtl_clamp_u10(c.blue);
        const uint32_t a2  = phx_mtl_clamp_u2(c.alpha);
        return (a2 << 30) | (r10 << 20) | (g10 << 10) | b10;
    }
    const bool is_srgb = (fmt == MTLPixelFormatBGRA8Unorm_sRGB ||
                          fmt == MTLPixelFormatRGBA8Unorm_sRGB);
    const uint32_t r = is_srgb ? phx_mtl_linear_to_srgb_u8(c.red)   : phx_mtl_clamp_u8(c.red);
    const uint32_t g = is_srgb ? phx_mtl_linear_to_srgb_u8(c.green) : phx_mtl_clamp_u8(c.green);
    const uint32_t b = is_srgb ? phx_mtl_linear_to_srgb_u8(c.blue)  : phx_mtl_clamp_u8(c.blue);
    const uint32_t a = phx_mtl_clamp_u8(c.alpha); /* alpha is always linear */
    if (fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatRGBA8Unorm_sRGB) {
        return (a << 24) | (b << 16) | (g << 8) | r;
    }
    /* BGRA8Unorm / BGRA8Unorm_sRGB: memory bytes [B, G, R, A] */
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline void phx_mtl_make_attr_ring_srd(uint32_t srd[4], uint64_t va, uint32_t size_bytes)
{
    const uint64_t cva = phx_va_canonical(va);
    srd[0] = (uint32_t)cva;
    srd[1] = ((uint32_t)(cva >> 32) & 0xFFFFu) | (3u << 30);
    srd[2] = size_bytes;
    srd[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) |
             (63u << 12) | (2u << 21) | (0u << 28);
}

int phx_diag_level(void);
void phx_diag_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool phx_diag3_budget_take(void);

static inline NSError *phx_mtl_make_error(NSString *msg, NSInteger code)
{
    if (phx_diag_level() >= 1) {
        phx_diag_log("error code=%ld msg=%s",
                     (long)code,
                     msg ? [msg UTF8String] : "unknown error");
    }
    return [NSError errorWithDomain:@"com.wujie14.PhxNativeMetal"
                               code:code
                           userInfo:@{ NSLocalizedDescriptionKey: msg ?: @"unknown error" }];
}

/* Safe asynchronous AV1 VCN 4.0.2 decoder auto-registration (skips WindowServer). */
void phx_av1_auto_register(void);

#ifdef __cplusplus
}
#endif

/* --------------------------------------------------------------------------
 * Private Apple Metal base class / SPI declarations
 * -------------------------------------------------------------------------- */
@interface MTLIOAccelDevice : NSObject
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

@protocol MTLDeviceSPI <NSObject>
@end

/* --------------------------------------------------------------------------
 * Forward declarations
 * -------------------------------------------------------------------------- */
@class PhxMTLDevice;
@class PhxIOSurfaceBacking;
@class PhxMTLBuffer;
@class PhxMTLTexture;
@class PhxMTLSamplerState;
@class PhxMTLDepthStencilState;
@class PhxMTLFence;
@class PhxMTLHeap;
@class PhxMTLLibrary;
@class PhxMTLDynamicLibrary;
@class PhxMTLFunction;
@class PhxMTLComputePipelineState;
@class PhxMTLRenderPipelineState;
@class PhxMTLArgumentEncoder;
@class PhxMTLEvent;
@class PhxMTLSharedEvent;
@class PhxMTLCommandQueue;
@class PhxMTLCommandBuffer;
@class PhxMTLComputeCommandEncoder;
@class PhxMTLRenderCommandEncoder;
@class PhxMTLBlitCommandEncoder;
@class PhxMTLResourceStateCommandEncoder;
@class PhxMTLIndirectCommandBuffer;
@class PhxMTLIndirectRenderCommand;
@class PhxMTLIndirectComputeCommand;

static const uint32_t kPhxAttrRingSize = 1024u * 1024u; /* 1 MiB, 64 KiB aligned */
static const uint32_t kPhxPhoenixScratchWaves = 384u;   /* 1 SE x 1 SA x 12 CUs x 32 waves/CU */
static const uint32_t kPhxSubmitRingSlots = 8u;
static const uint32_t kPhxBoCacheMaxEntries   = 64u;
static const uint64_t kPhxBoCacheMaxBytes     = 192ull * 1024ull * 1024ull;
static const uint64_t kPhxBoCacheMinBytes     = 16384ull;
static const uint64_t kPhxBoCacheMaxSingle    = 64ull * 1024ull * 1024ull;
static const uint64_t kPhxSlabSize            = 4ull * 1024ull * 1024ull;
static const uint64_t kPhxSlabMaxAlloc        = 256ull * 1024ull;
static const uint64_t kPhxSlabMinAlign        = 256ull;
static const uint32_t kPhxSlabMaxSlabs        = 256u;
static const uint32_t kPhxSlabIsaMaxSlabs     = 64u;
static const uint32_t kPhxSlabMaxIdleSlabs    = 2u;
static const NSUInteger kPhxIOSurfKeepMaxCount = 1024u;
static const uint64_t kPhxIOSurfKeepMaxBytes   = 256ull * 1024ull * 1024ull;
static const uint64_t kPhxIOSurfLargeThresh    = 256ull * 1024ull;

struct phx_cached_bo_t {
    phx_bo_t *bo;
    MTLStorageMode mode;
    bool isVram;
};

struct phx_submit_slot_t {
    phx_bo_t *ring_bo;
    phx_bo_t *ib_bo;
    uint32_t ib_next_slot;
    std::atomic<uint64_t> pending_seq;
};

/* --------------------------------------------------------------------------
 * Device
 * -------------------------------------------------------------------------- */
@interface PhxMTLDevice : MTLIOAccelDevice <MTLDevice, MTLDeviceSPI> {
  @public
    phx_dev_t *_dev;
    phx_compiler_t *_compiler;
    NSString *_cacheDir;
    phx_bo_t *_attrRingBo;
    phx_submit_slot_t _submitSlots[kPhxSubmitRingSlots];
    uint32_t _submitRingNext;
    phx_bo_t *_computeScratchBo;
    uint32_t _computeScratchWaveBytes;
    phx_bo_t **_quarantinedBos;
    uint32_t _quarantinedBoCount;
    uint32_t _quarantinedBoCap;
    std::atomic<uint64_t> _gpuTimeoutGen;
    phx_cached_bo_t _boCache[kPhxBoCacheMaxEntries];
    uint32_t _boCacheCount;
    uint64_t _boCacheBytes;
    phx_slab_pool_t _sharedSlabPool;
    phx_slab_pool_t _privateSlabPool;
    phx_slab_pool_t _isaSlabPool;
    phx_slab_pool_t _srdSlabPool;
    bool _slabPoolsInit;
    bool _srdSlabPoolInit;
    pthread_mutex_t _idleLock;
    pthread_cond_t _idleCond;
    bool _idleSyncInit;
    std::atomic<uint32_t> _activeCbCount;
    pthread_mutex_t _ioSurfLock;
    bool _ioSurfLockInit;
    bool _drainingDealloc;
    bool _isWindowServer;
    dispatch_queue_t _reaperQueue;
    dispatch_group_t _reaperGroup;
    std::atomic<uint64_t> _reaperPendingBytes;
    NSMutableDictionary<NSString *, PhxIOSurfaceBacking *> *_ioSurfKeep;
    NSMutableArray<NSString *> *_ioSurfOrder;
    NSMapTable<NSString *, PhxIOSurfaceBacking *> *_ioSurfLive;
    id _blitLib;
    id _blitB2TPso[5]; /* idx 0..4 => bpe 1, 2, 4, 8, 16 */
    id _blitT2BPso[5];
    id _blitT2TPso[5];
    id _blitClearPso[5];
    bool _blitInitDone;
    id _blitExtLib;
    id _blitB2T1DPso[5], _blitT2B1DPso[5];
    id _blitB2T1DAPso[5], _blitT2B1DAPso[5];
    id _blitB2T2DAPso[5], _blitT2B2DAPso[5];
    id _blitB2T3DPso[5], _blitT2B3DPso[5];
    id _blitClear2DAPso, _blitClear3DPso, _blitClear1DPso;
    id _genMip2DPso, _genMip2DAPso, _genMip3DPso;
    id _resolveMsaaFloatPso, _resolveMsaaUintPso, _resolveMsaaSintPso;
    NSMutableDictionary<NSString *, id> *_extAuxPsos;
    bool _blitExtInitDone;
    pthread_mutex_t _lock;
    bool _lockInit;
    pthread_mutex_t _gpuSubmitLock;
    bool _gpuLockInit;
    uint64_t _nextResId;
    uint64_t _registryID;
    uint32_t _maxThreadsPerTG;
    NSMapTable<NSNumber *, id> *_handleRegistry;
    phx_bo_t *_sparseZeroBo;
}
- (BOOL)phxShouldAllowCurrentProcess;
- (uint64_t)phxAllocResId;
- (uint64_t)phxRegisterGpuHandleForObject:(id)obj;
- (void)phxUnregisterGpuHandle:(uint64_t)handle;
- (id)phxLookupGpuHandle:(uint64_t)handle expectedClass:(Class)cls;
- (phx_bo_t *)phxEnsureSparseZeroBo;
- (void)phxQuarantineBo:(phx_bo_t *)bo;
- (void)phxRecycleOrFreeBo:(phx_bo_t *)bo storageMode:(MTLStorageMode)mode timeoutGen:(uint64_t)gen;
- (void)phxDrainBoCache;
- (void)phxDrainIOSurfaceCache;
- (uint32_t)phxReclaimIdleSlabs;
- (void)phxDrainCachesForBoPressure;
- (void)phxReapObjectsAsync:(NSArray *)objs;
- (void)phxAsyncFreeBo:(phx_bo_t *)bo holdIOSurface:(IOSurfaceRef)surf;
- (void)phxAsyncFreeIOSurfaceBosHost:(phx_bo_t *)hostBo
                                  bo:(phx_bo_t *)bo
                       holdIOSurface:(IOSurfaceRef)surf;
- (void)phxFlushReaperBoundedMs:(uint32_t)timeoutMs;
- (id)phxAppleTwinOfLibrary:(PhxMTLLibrary *)lib;
- (void)phxTrackCbStart;
- (void)phxTrackCbFinish;
- (BOOL)phxIsGpuIdle;
- (void)phxWaitGpuIdle;
@end

/* --------------------------------------------------------------------------
 * Resources
 * -------------------------------------------------------------------------- */
@interface PhxMTLBuffer : NSObject <MTLBuffer> {
  @public
    PhxMTLDevice *_device;
    phx_bo_t *_bo;
    uint64_t _resId;
    NSUInteger _length;
    MTLResourceOptions _resourceOptions;
    MTLStorageMode _storageMode;
    MTLPurgeableState _purgeableState;
    void *_hostPtr;
    void (^_deallocator)(void *, NSUInteger);
    PhxMTLHeap *_heap;
    NSUInteger _heapOffset;
    NSUInteger _boOffset;
    NSUInteger _heapAllocSize;
    BOOL _ownsBo;
    BOOL _aliasable;
    BOOL _isShareable;
    BOOL _isFramebufferOnly;
    BOOL _isDrawable;
    uint64_t _allocTimeoutGen;
    phx_slab_alloc_t _slabAlloc;
    NSString *_label;
    BOOL _zeroCopy;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                            bo:(phx_bo_t *)bo
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                      zeroCopy:(BOOL)zeroCopy
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                     slabAlloc:(const phx_slab_alloc_t *)slabAlloc
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (instancetype)initWithHeap:(PhxMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(phx_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                      length:(NSUInteger)length
                     options:(MTLResourceOptions)options;
@end

@interface PhxIOSurfaceBacking : NSObject {
  @public
    __unsafe_unretained PhxMTLDevice *_unownedDevice;
    IOSurfaceRef _iosurface;
    uint32_t _surfId;
    NSUInteger _plane;
    NSUInteger _width;
    NSUInteger _height;
    MTLPixelFormat _pixelFormat;
    uint32_t _bpe;
    void *_surfBasePtr;
    size_t _surfAllocSize;
    size_t _hostBpr;
    uint64_t _hostOff;
    uint64_t _hostSpan;
    phx_bo_t *_bo;
    phx_bo_t *_hostBo; /* imported host IOSurface BO for GPU b2t/t2b shadow sync */
    uint64_t _gpuVA;
    NSUInteger _bytesPerRow;
    NSUInteger _sliceBytes;
    uint32_t _swizzleMode;
    uint32_t _epitch;
    uint32_t _tileSwizzle;
    uint64_t _allocTimeoutGen;
    BOOL _isShadow;
    BOOL _shadowSynced;
    uint32_t _shadowSeed;
    std::atomic<uint64_t> _dirtyGen;
    uint64_t _shadowSyncedGen;
    uint64_t _pendingGpuSyncGen;
    BOOL _hasPendingGpuSyncGen;
}
@end

typedef struct PhxSparseTileEntry {
    uint32_t mappedHandle;
    uint64_t mappedOffset;
    uint32_t heapTileIdx;
    bool     isMapped;
} PhxSparseTileEntry;

@interface PhxMTLTexture : NSObject <MTLTexture> {
  @public
    PhxMTLDevice *_device;
    phx_bo_t *_bo;
    uint64_t _gpuVA;
    uint64_t _resId;
    IOSurfaceRef _iosurface;
    NSUInteger _plane;
    PhxIOSurfaceBacking *_ioBacking;
    MTLPixelFormat _pixelFormat;
    MTLTextureType _textureType;
    NSUInteger _width;
    NSUInteger _height;
    NSUInteger _depth;
    NSUInteger _mipmapLevelCount;
    NSUInteger _arrayLength;
    NSUInteger _bytesPerRow;
    NSUInteger _sliceBytes;
    NSUInteger _viewByteOffset;
    NSUInteger _bpe;
    MTLTextureUsage _usage;
    MTLStorageMode _storageMode;
    MTLResourceOptions _resourceOptions;
    MTLPurgeableState _purgeableState;
    PhxMTLTexture *_parentTexture;
    NSUInteger _parentRelativeSlice;
    PhxMTLBuffer *_parentBuffer;
    NSUInteger _bufferOffset;
    NSUInteger _bufferBytesPerRow;
    BOOL _bufferShadow;
    MTLTextureSwizzleChannels _swizzle;
    PhxMTLHeap *_heap;
    NSUInteger _heapOffset;
    NSUInteger _boOffset;
    NSUInteger _heapAllocSize;
    BOOL _ownsBo;
    BOOL _aliasable;
    BOOL _isShareable;
    BOOL _isFramebufferOnly;
    BOOL _isDrawable;
    uint64_t _allocTimeoutGen;
    phx_slab_alloc_t _slabAlloc;
    BOOL _iosurfaceShadow;
    BOOL _iosurfaceShadowSynced;
    uint32_t _iosurfaceShadowSeed;
    std::atomic<uint64_t> _dirtyGen;
    uint64_t _iosurfaceShadowSyncedGen;
    uint64_t _iosurfacePendingGpuSyncGen;
    BOOL _iosurfaceHasPendingGpuSyncGen;
    NSUInteger _iosurfaceHostBpr;
    BOOL _renderable;
    BOOL _sampleable;
    BOOL _isDepthStencil;
    BOOL _isStencilView;
    BOOL _isBC;
    phx_ds_layout_t _dsLayout;
    uint64_t _zGpuVA;
    uint64_t _sGpuVA;
    phx_slab_alloc_t _srdAlloc;
    uint64_t _srdTimeoutGen;
    uint32_t _swizzleMode; /* 0 = SW_LINEAR, else GFX11 SW_MODE (e.g. 27 = SW_64KB_R_X) */
    uint32_t _epitch;
    uint32_t _tileSwizzle;
    BOOL _dccEnabled;
    uint64_t _dccMetaVA;
    uint64_t _dccMetaSize;
    uint64_t _dccMetaAlign;
    uint8_t _dccPipeAligned;
    uint8_t _dccIndep64B;
    uint8_t _dccIndep128B;
    uint8_t _dccMaxCompBlock;
    NSUInteger _sampleCount;
    NSUInteger _parentRelativeLevel;
    NSUInteger _baseMipLevel;
    NSUInteger _baseArraySlice;
    NSUInteger _rootWidth;
    NSUInteger _rootHeight;
    NSUInteger _rootDepth;
    NSUInteger _rootMipmapLevelCount;
    NSUInteger _rootArrayLength;
    phx_color_layout_v2_t _colorLayout;
    BOOL _hasColorLayout;
    BOOL _isSparse;
    phx_sparse_layout_t _sparseLayout;
    uint64_t _sparseVaSize;
    uint32_t _sparseTileCount;
    PhxSparseTileEntry *_sparseTiles;
    NSString *_label;
}
- (instancetype)initSparseWithHeap:(PhxMTLHeap *)heap
                        descriptor:(MTLTextureDescriptor *)desc;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     iosurface:(IOSurfaceRef)surf
                         plane:(NSUInteger)plane;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     ioBacking:(PhxIOSurfaceBacking *)backing;
- (instancetype)initWithBuffer:(PhxMTLBuffer *)buffer
                        offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bytesPerRow
                    descriptor:(MTLTextureDescriptor *)desc;
- (instancetype)initWithHeap:(PhxMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(phx_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                  descriptor:(MTLTextureDescriptor *)desc;
- (void *)phxCpuPtr;
- (uint32_t)phxPitchPixels;
- (NSUInteger)phxTotalSlices;
- (NSUInteger)phxRootTotalSlices;
- (uint64_t)phxRootGpuVA;
- (NSUInteger)phxMipWidth:(NSUInteger)level;
- (NSUInteger)phxMipHeight:(NSUInteger)level;
- (NSUInteger)phxMipDepth:(NSUInteger)level;
- (PhxMTLTexture *)phxSyncRoot;
- (PhxIOSurfaceBacking *)phxSyncBacking;
- (BOOL)phxShadowNeedsSyncFromIOSurface;
- (void)phxSyncFromIOSurface;
- (void)phxSyncFromIOSurfaceIfNeeded;
- (void)phxMarkShadowSyncedFromGpu;
- (void)phxBumpIOSurfaceSeedAfterGpuSync;
- (void)phxSyncToIOSurface;
- (void)phxSyncFromParentBuffer;
- (void)phxSyncToParentBuffer;
@end

#ifdef __cplusplus
extern "C" {
#endif
PhxIOSurfaceBacking *phx_create_iosurface_backing(PhxMTLDevice *device,
                                                  MTLTextureDescriptor *desc,
                                                  IOSurfaceRef surf,
                                                  NSUInteger plane,
                                                  uint32_t surfId,
                                                  void *base,
                                                  size_t allocSz,
                                                  size_t bpr,
                                                  uint64_t planeOff,
                                                  uint32_t bpe,
                                                  bool is2D,
                                                  NSUInteger w,
                                                  NSUInteger h,
                                                  NSUInteger arrLen);
#ifdef __cplusplus
}
#endif

@interface PhxMTLSamplerState : NSObject <MTLSamplerState> {
  @public
    PhxMTLDevice *_device;
    uint32_t _srd[4];
    phx_slab_alloc_t _srdAlloc;
    uint64_t _srdTimeoutGen;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLSamplerDescriptor *)desc;
@end

@interface PhxMTLEvent : NSObject <MTLEvent> {
  @public
    PhxMTLDevice *_device;
    NSString *_label;
    uint64_t _signaledValue;
    pthread_mutex_t _mutex;
    pthread_cond_t _cond;
    bool _syncInit;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device;
@end

@interface PhxMTLSharedEvent : NSObject <MTLSharedEvent> {
  @public
    PhxMTLDevice *_device;
    NSString *_label;
    uint64_t _signaledValue;
    NSMutableArray *_waiters;
    pthread_mutex_t _mutex;
    pthread_cond_t _cond;
    bool _syncInit;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device;
- (void)phxSignalMonotonic:(uint64_t)value;
@end

@interface PhxMTLDepthStencilState : NSObject <MTLDepthStencilState> {
  @public
    PhxMTLDevice *_device;
    gfx11_depth_stencil_state_t _state;
    uint64_t _gpuHandle;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLDepthStencilDescriptor *)desc;
@end

@interface PhxMTLIndirectCommandBuffer : NSObject <MTLIndirectCommandBuffer> {
  @public
    PhxMTLDevice *_device;
    phx_bo_t *_slotBo;
    uint64_t _resId;
    uint64_t _allocTimeoutGen;
    NSUInteger _size;
    MTLIndirectCommandType _commandTypes;
    BOOL _inheritPipelineState;
    BOOL _inheritBuffers;
    BOOL _inheritDepthStencilState;
    BOOL _inheritDepthBias;
    BOOL _inheritDepthClipMode;
    BOOL _inheritCullMode;
    BOOL _inheritFrontFacingWinding;
    BOOL _inheritTriangleFillMode;
    NSUInteger _maxVertexBufferBindCount;
    NSUInteger _maxFragmentBufferBindCount;
    NSUInteger _maxKernelBufferBindCount;
    NSUInteger _maxKernelThreadgroupMemoryBindCount;
    NSUInteger _maxObjectBufferBindCount;
    NSUInteger _maxMeshBufferBindCount;
    NSUInteger _maxObjectThreadgroupMemoryBindCount;
    BOOL _supportRayTracing;
    BOOL _supportDynamicAttributeStride;
    MTLResourceOptions _resourceOptions;
    MTLStorageMode _storageMode;
    MTLPurgeableState _purgeableState;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLIndirectCommandBufferDescriptor *)desc
               maxCommandCount:(NSUInteger)maxCount
                       options:(MTLResourceOptions)options;
- (phx_icb_slot_t *)phxSlotAtIndex:(NSUInteger)index;
@end

@interface PhxMTLIndirectRenderCommand : NSObject <MTLIndirectRenderCommand> {
  @public
    PhxMTLIndirectCommandBuffer *_icb;
    NSUInteger _index;
}
- (instancetype)initWithICB:(PhxMTLIndirectCommandBuffer *)icb index:(NSUInteger)index;
@end

@interface PhxMTLIndirectComputeCommand : NSObject <MTLIndirectComputeCommand> {
  @public
    PhxMTLIndirectCommandBuffer *_icb;
    NSUInteger _index;
}
- (instancetype)initWithICB:(PhxMTLIndirectCommandBuffer *)icb index:(NSUInteger)index;
@end

@interface PhxMTLFence : NSObject <MTLFence> {
  @public
    PhxMTLDevice *_device;
    NSString *_label;
    uint64_t _generation;
    uint64_t _encodedGen;
    uint64_t _abortedGen;
    pthread_mutex_t _mutex;
    pthread_cond_t _cond;
    bool _syncInit;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device;
- (void)phxEncodeUpdate;
- (uint64_t)phxReserveWaitTarget;
- (void)phxSignalNext;
- (void)phxAbortSignal;
- (int)phxWaitForGenerationAtLeast:(uint64_t)target timeoutNS:(uint64_t)timeoutNS;
@end

typedef struct PhxHeapRange {
    NSUInteger off;
    NSUInteger len;
} PhxHeapRange;

typedef struct PhxHeapBacking {
    phx_bo_t *bo;
    NSUInteger base;
} PhxHeapBacking;

@interface PhxMTLHeap : NSObject <MTLHeap> {
  @public
    PhxMTLDevice *_device;
    phx_bo_t *_bo;
    NSUInteger _size;
    NSUInteger _usedSize;
    NSUInteger _allocatedBytes;
    PhxHeapRange *_freeRanges;
    uint32_t _freeCount;
    uint32_t _freeCap;
    NSUInteger _slotBytes;
    uint32_t _numSlots;
    uint32_t *_slotOwner;
    PhxHeapBacking *_backings;
    uint32_t _backingCount;
    uint32_t _backingCap;
    uint32_t _sparseTotalTiles;
    uint8_t *_sparseTileBitmap;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLResourceOptions _resourceOptions;
    MTLHeapType _heapType;
    MTLPurgeableState _purgeableState;
    pthread_mutex_t _lock;
    bool _lockInit;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLHeapDescriptor *)desc;
- (void)phxFreeRange:(NSUInteger)offset size:(NSUInteger)size;
- (uint32_t)phxAllocSparseTile;
- (void)phxFreeSparseTile:(uint32_t)tileIdx;
@end

/* --------------------------------------------------------------------------
 * Libraries, Functions, Pipelines
 * -------------------------------------------------------------------------- */
@interface PhxMTLLibrary : NSObject <MTLLibrary> {
  @public
    PhxMTLDevice *_device;
    NSData *_mtlbData;
    NSArray<NSString *> *_functionNames;
    NSArray<NSString *> *_externFunctionNames;
    NSSet<NSString *> *_externFunctionSet;
    NSDictionary<NSString *, NSNumber *> *_stageByName; /* NSNumber of MTLFunctionType */
    id _appleTwin;
    BOOL _appleTwinTried;
    MTLLibraryType _libraryType;
    NSString *_installName;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      mtlbData:(NSData *)data
                         error:(NSError **)err;
@end

@interface PhxMTLDynamicLibrary : NSObject <MTLDynamicLibrary> {
  @public
    PhxMTLDevice *_device;
    NSData *_mtlbData;
    dispatch_data_t _airData;
    NSString *_installName;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                       library:(PhxMTLLibrary *)library
                         error:(NSError **)err;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                           url:(NSURL *)url
                         error:(NSError **)err;
- (dispatch_data_t)airData NS_RETURNS_RETAINED;
@end

typedef struct {
    uint8_t key[32];
} PhxMTLBitCodeHash;

@interface PhxMTLType : NSObject {
  @public
    MTLDataType _dataType;
    NSString *_typeName;
}
@end

@interface PhxMTLVertexAttribute : NSObject {
  @public
    NSString *_name;
    NSUInteger _index;
    MTLDataType _dataType;
    BOOL _active;
}
@end

@interface PhxMTLTextureReferenceType : PhxMTLType {
  @public
    MTLDataType _texDataType;
    MTLTextureType _texType;
    MTLBindingAccess _access;
    BOOL _depth;
}
@end

@interface PhxMTLStructType : PhxMTLType {
  @public
    NSArray *_members;
}
@end

@interface PhxMTLArrayType : PhxMTLType {
  @public
    MTLDataType _elem;
    NSUInteger _len;
    NSUInteger _stride;
    NSUInteger _argIndexStride;
    PhxMTLStructType *_elemStruct;
    PhxMTLArrayType *_elemArray;
    PhxMTLTextureReferenceType *_elemTexRef;
    id _elemPtr;
}
@end

@interface PhxMTLPointerType : PhxMTLType {
  @public
    MTLDataType _elem;
    MTLBindingAccess _access;
    NSUInteger _align;
    NSUInteger _size;
    BOOL _isArgBuf;
    PhxMTLStructType *_elemStruct;
    PhxMTLArrayType *_elemArray;
}
@end

@interface PhxMTLStructMember : NSObject {
  @public
    NSString *_name;
    NSUInteger _offset;
    MTLDataType _dataType;
    NSUInteger _argIndex;
    PhxMTLStructType *_structType;
    PhxMTLArrayType *_arrayType;
    PhxMTLTextureReferenceType *_texRefType;
    PhxMTLPointerType *_ptrType;
}
@end

@interface PhxMTLArgument : NSObject {
  @public
    NSString *_name;
    NSUInteger _type;
    MTLBindingAccess _access;
    NSUInteger _index;
    BOOL _active;
    NSUInteger _arrayLength;
    NSUInteger _bufAlign;
    NSUInteger _bufSize;
    MTLDataType _bufDataType;
    PhxMTLStructType *_bufStruct;
    PhxMTLPointerType *_bufPtr;
    MTLTextureType _texType;
    MTLDataType _texDataType;
    BOOL _depth;
    NSUInteger _tgAlign;
    NSUInteger _tgSize;
    NSUInteger _imageblockDataSize;
    MTLDataType _imageblockDataType;
    PhxMTLType *_dataTypeDescription;
}
@end

@interface PhxMTLBufferArgument : PhxMTLArgument <MTLBufferBinding>
@end

@interface PhxMTLTextureArgument : PhxMTLArgument <MTLTextureBinding>
@end

@interface PhxMTLStageInArgument : PhxMTLBufferArgument
@end

@interface PhxMTLFunctionConstant : NSObject {
  @public
    NSString *_name;
    MTLDataType _type;
    NSUInteger _index;
    BOOL _required;
}
@end

@interface PhxMTLRenderPipelineReflection : NSObject {
  @public
    NSArray *_vertexArguments;
    NSArray *_fragmentArguments;
    NSArray *_tileArguments;
    NSArray *_objectBindings;
    NSArray *_meshBindings;
    NSData *_vertexPluginReturnData;
    NSData *_fragmentPluginReturnData;
}
@end

@interface PhxMTLComputePipelineReflection : NSObject {
  @public
    NSArray *_arguments;
    NSData *_pluginReturnData;
}
@end

@interface PhxMTLFunction : NSObject <MTLFunction> {
  @public
    PhxMTLLibrary *_library;
    NSString *_name;
    MTLFunctionType _functionType;
    NSArray<NSValue *> *_funcConstEntries; /* optional */
    NSData *_funcConstPayload;             /* packed constant bytes */
    MTLFunctionConstantValues *_constantValues; /* retained for Apple twin specialization */
    MTLFunctionDescriptor *_functionDescriptor; /* preserves specializedName/options */
    NSData *_pluginReturnData;             /* OpenGL GLD plugin return metadata */
    BOOL _reflParsed;
    PhxMTLType *_returnType;
    NSArray<PhxMTLVertexAttribute *> *_vertexAttributes;
    NSArray<PhxMTLArgument *> *_arguments;
    NSDictionary<NSString *, PhxMTLFunctionConstant *> *_funcConstantsDict;
    BOOL _bitCodeHashValid;
    PhxMTLBitCodeHash _bitCodeHash;
    NSString *_label;
}
- (instancetype)initWithLibrary:(PhxMTLLibrary *)lib
                           name:(NSString *)name
                           type:(MTLFunctionType)type;
- (NSArray<PhxMTLArgument *> *)phxArguments;
- (id)returnType;
- (NSArray *)arguments;
- (const PhxMTLBitCodeHash *)bitCodeHash;
- (NSArray<id<MTLLibrary>> *)importedLibraries;
- (NSArray *)importedSymbols;
@end

PhxMTLFunction *phx_resolve_gl_function(PhxMTLDevice *device,
                                        id<MTLFunction> fn,
                                        NSError *__autoreleasing *err);
id phx_build_compute_reflection(PhxMTLFunction *fn);
id phx_build_render_reflection(MTLRenderPipelineDescriptor *desc);
id phx_build_render_reflection_with_fns(MTLRenderPipelineDescriptor *desc,
                                        PhxMTLFunction *vsFn,
                                        PhxMTLFunction *fsFn);

@interface PhxMTLComputePipelineState : NSObject <MTLComputePipelineState> {
  @public
    PhxMTLDevice *_device;
    PhxMTLFunction *_function;
    NSArray<PhxMTLFunction *> *_linkedFunctions;
    NSArray<NSData *> *_extraMtlbs;
    phx_compiled_shader_t _compiled;
    phx_slab_alloc_t _isaAlloc;
    uint64_t _isaTimeoutGen;
    uint32_t _primaryWG[3];
    NSMutableDictionary<NSString *, id> *_wgVariants;
    NSUInteger _maxTotalThreadsPerTG;
    uint64_t _gpuHandle;
    BOOL _diagLogged;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      function:(PhxMTLFunction *)fn
               linkedFunctions:(NSArray<PhxMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                         error:(NSError **)err;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      function:(PhxMTLFunction *)fn
               linkedFunctions:(NSArray<PhxMTLFunction *> *)linkedFns
                         error:(NSError **)err;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      function:(PhxMTLFunction *)fn
                         error:(NSError **)err;
- (BOOL)phxVariantForWGX:(uint32_t)wgx
                       y:(uint32_t)wgy
                       z:(uint32_t)wgz
               outShader:(const phx_compiled_shader_t **)outSh
                outIsaVa:(uint64_t *)outIsaVa
                   error:(NSError **)err;
@end

@interface PhxMTLRenderPipelineState : NSObject <MTLRenderPipelineState> {
  @public
    PhxMTLDevice *_device;
    phx_compiled_vs_t _vs;
    phx_compiled_ps_t _ps;
    phx_slab_alloc_t _vsAlloc;
    phx_slab_alloc_t _psAlloc;
    uint64_t _vsTimeoutGen;
    uint64_t _psTimeoutGen;
    MTLPixelFormat _colorFormat0;
    MTLPixelFormat _colorFormats[8];
    uint32_t _numColorAttachments;
    uint32_t _rasterSampleCount;
    MTLPrimitiveTopologyClass _inputTopology;
    MTLPixelFormat _depthFormat;
    MTLPixelFormat _stencilFormat;
    gfx11_blend_state_t _blend0;
    gfx11_blend_state_t _blends[8];
    PhxMTLFunction *_vsFn;
    PhxMTLFunction *_psFn;
    NSString *_fsName;
    phx_vertex_input_desc_t _vtxDesc;
    BOOL _hasVtxDesc;
    BOOL _rasterizationEnabled;
    BOOL _alphaToCoverageEnabled;
    BOOL _dualSrcBlend;
    MTLTessellationPartitionMode _tessPartitionMode;
    NSUInteger _maxTessellationFactor;
    BOOL _tessFactorScaleEnabled;
    MTLTessellationFactorFormat _tessFactorFormat;
    MTLTessellationControlPointIndexType _tessControlPointIndexType;
    MTLTessellationFactorStepFunction _tessFactorStepFunction;
    MTLWinding _tessOutputWindingOrder;
    NSArray<NSData *> *_vsExtraMtlbs;
    NSArray<PhxMTLFunction *> *_vsLinkedFns;
    NSMutableDictionary<NSNumber *, id> *_vsVariants;
    /* M9D: Mesh & Object shader pipeline state */
    BOOL _isMeshPipeline;
    PhxMTLFunction *_objFn;
    PhxMTLFunction *_meshFn;
    phx_compiled_shader_t _obj;
    phx_slab_alloc_t _objAlloc;
    uint64_t _objTimeoutGen;
    uint32_t _objPrimaryWG[3];
    uint32_t _meshPrimaryWG[3];
    NSUInteger _payloadMemoryLength;
    NSUInteger _maxTotalThreadsPerObjTG;
    NSUInteger _maxTotalThreadsPerMeshTG;
    NSUInteger _maxTotalThreadgroupsPerMeshGrid;
    NSArray<NSData *> *_objExtraMtlbs;
    NSArray<PhxMTLFunction *> *_objLinkedFns;
    NSMutableDictionary<NSString *, id> *_objWgVariants;
    NSMutableDictionary<NSString *, id> *_meshWgVariants;
    uint64_t _gpuHandle;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)desc
                         error:(NSError **)err;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                meshDescriptor:(MTLMeshRenderPipelineDescriptor *)desc
                         error:(NSError **)err;
- (BOOL)phxVsVariantForNumVerts:(uint32_t)numVerts
                          outVs:(const phx_compiled_vs_t **)outVs
                          outVa:(uint64_t *)outVa
                          error:(NSError **)err;
- (BOOL)phxMeshVariantForWGX:(uint32_t)wgx
                           y:(uint32_t)wgy
                           z:(uint32_t)wgz
                       outMs:(const phx_compiled_vs_t **)outMs
                       outVa:(uint64_t *)outVa
                       error:(NSError **)err;
- (BOOL)phxObjVariantForWGX:(uint32_t)wgx
                          y:(uint32_t)wgy
                          z:(uint32_t)wgz
                     outObj:(const phx_compiled_shader_t **)outObj
                      outVa:(uint64_t *)outVa
                      error:(NSError **)err;
@end

@interface PhxMTLBinaryArchive : NSObject <MTLBinaryArchive> {
  @public
    PhxMTLDevice *_device;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device label:(NSString *)label;
@end

@interface PhxMTLResidencySet : NSObject {
  @public
    PhxMTLDevice *_device;
    NSString *_label;
    NSMutableSet *_allocations;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device label:(NSString *)label;
@end

/* --------------------------------------------------------------------------
 * Command Queue, Command Buffer, Encoders (implemented in PhxMTLCommand.mm)
 * -------------------------------------------------------------------------- */
@interface PhxMTLCommandQueue : NSObject <MTLCommandQueue> {
  @public
    PhxMTLDevice *_device;
    dispatch_queue_t _execQueue;
    dispatch_queue_t _completionQueue;
    NSUInteger _maxCommandBufferCount;
    int _backgroundTrackingPID;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device;
@end

@interface PhxMTLCommandBuffer : NSObject <MTLCommandBuffer> {
  @public
    PhxMTLCommandQueue *_queue;
    PhxMTLDevice *_device;
    NSMutableArray *_batches;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler> *_completedHandlers;
    NSMutableArray<dispatch_block_t> *_presentations;
    NSMutableDictionary *_userDictionary;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSString *_label;
    BOOL _retainedReferences;
    BOOL _committed;
    BOOL _writesIOSurfaces;
    double _kernelStartTime;
    double _kernelEndTime;
    double _gpuStartTime;
    double _gpuEndTime;
    pthread_mutex_t _stateLock;
    pthread_cond_t _doneCond;
    bool _syncInit;
    bool _schedHandlersDone;
    bool _compHandlersDone;
    bool _hasSchedHandlerThread;
    bool _hasCompHandlerThread;
    pthread_t _schedHandlerThread;
    pthread_t _compHandlerThread;
}
- (instancetype)initWithQueue:(PhxMTLCommandQueue *)queue
           retainedReferences:(BOOL)retained;
- (void)phxAppendBatch:(id)batch;
@end

@interface PhxMTLParallelRenderCommandEncoder : NSObject <MTLParallelRenderCommandEncoder>
- (instancetype)initWithCommandBuffer:(PhxMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc;
@end

@interface PhxMTLComputeCommandEncoder : NSObject <MTLComputeCommandEncoder>
- (instancetype)initWithCommandBuffer:(PhxMTLCommandBuffer *)cb;
@end

@interface PhxMTLRenderCommandEncoder : NSObject <MTLRenderCommandEncoder>
- (instancetype)initWithCommandBuffer:(PhxMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc;
@end

@interface PhxMTLBlitCommandEncoder : NSObject <MTLBlitCommandEncoder>
- (instancetype)initWithCommandBuffer:(PhxMTLCommandBuffer *)cb;
@end

@interface PhxMTLResourceStateCommandEncoder : NSObject <MTLResourceStateCommandEncoder>
- (instancetype)initWithCommandBuffer:(PhxMTLCommandBuffer *)cb;
@end

@interface PhxMTLFunctionHandle : NSObject <MTLFunctionHandle> {
  @public
    PhxMTLDevice *_device;
    NSString *_name;
    MTLFunctionType _functionType;
    uint32_t _index;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                         index:(uint32_t)index;
@end

@interface PhxMTLAccelerationStructure : NSObject <MTLAccelerationStructure> {
  @public
    PhxMTLDevice *_device;
    phx_bo_t *_bo;
    NSUInteger _boOffset;
    NSUInteger _size;
    PhxMTLHeap *_heap;
    NSUInteger _heapOffset;
    NSUInteger _heapAllocSize;
    BOOL _ownsBo;
    uint64_t _resId;
    uint64_t _allocTimeoutGen;
    MTLPurgeableState _purgeableState;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device size:(NSUInteger)size;
- (instancetype)initWithHeap:(PhxMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(phx_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                        size:(NSUInteger)size;
- (uint64_t)phxGpuVA;
@end

@interface PhxMTLIntersectionFunctionTable : NSObject <MTLIntersectionFunctionTable> {
  @public
    PhxMTLDevice *_device;
    phx_bo_t *_bo;
    uint64_t _resId;
    uint64_t _allocTimeoutGen;
    NSUInteger _functionCount;
    MTLPurgeableState _purgeableState;
    NSString *_label;
}
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLIntersectionFunctionTableDescriptor *)desc;
- (uint64_t)phxGpuVA;
@end

@interface PhxMTLAccelerationStructureCommandEncoder : NSObject <MTLAccelerationStructureCommandEncoder>
- (instancetype)initWithCommandBuffer:(PhxMTLCommandBuffer *)cb;
@end

MTLAccelerationStructureSizes phx_rt_calc_sizes(MTLAccelerationStructureDescriptor *desc);

@interface PhxMTLArgumentEncoder : NSObject <MTLArgumentEncoder>
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                     arguments:(NSArray<MTLArgumentDescriptor *> *)arguments;
- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    structType:(PhxMTLStructType *)structType
                 encodedLength:(NSUInteger)encodedLength
                     alignment:(NSUInteger)alignment;
@end

int phx_make_tex_srd_for_argbuf(PhxMTLTexture *tex, uint32_t outSrd[8]);

int phx_alloc_mtl_bo_for_device(PhxMTLDevice *mtlDev,
                                uint64_t size,
                                uint64_t align,
                                MTLStorageMode storageMode,
                                uint32_t extraAllocFlags,
                                bool needZero,
                                phx_bo_t **outBo);

int phx_tiled_texture_transfer(PhxMTLDevice *dev,
                               PhxMTLTexture *tex,
                               bool isUpload,
                               MTLRegion region,
                               NSUInteger slice,
                               void *hostBytes,
                               size_t callerBpr);

int phx_tiled_texture_transfer_ex(PhxMTLDevice *dev,
                                  PhxMTLTexture *tex,
                                  bool isUpload,
                                  MTLRegion region,
                                  NSUInteger level,
                                  NSUInteger slice,
                                  void *hostBytes,
                                  size_t callerBpr,
                                  size_t callerBpi);

#endif /* PHX_MTL_INTERNAL_H */
