/*
 * NinpiaMTLInternal.h — Internal contract for NinpiaNativeMTLDriver.bundle
 *                    (clean-room ObjC++ Metal driver for Radeon 780M / GFX11.0.3).
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO legacy_translator. ZERO legacy_llvm.
 * Uses class prefix NinpiaMTL* so loading standalone never collides with NinpiaMTLDriver.
 */

#ifndef NINPIA_MTL_INTERNAL_H
#define NINPIA_MTL_INTERNAL_H

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#import <os/lock.h>

#include <atomic>
#include <deque>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <unordered_map>

#include "ninpia_metal/gfx11_gfx.h"
#include "ninpia_metal/ninpia_color_layout.h"
#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_metal/ninpia_ds_layout.h"
#include "ninpia_metal/ninpia_gfx_compiler.h"
#include "ninpia_metal/ninpia_htile_policy.h"
#include "ninpia_metal/ninpia_icb_abi.h"
#include "ninpia_metal/ninpia_mem_policy.h"
#include "ninpia_metal/ninpia_planner.h"
#include "ninpia_metal/ninpia_rt_abi.h"
#include "ninpia_metal/ninpia_slab.h"
#include "ninpia_metal/ninpia_transport.h"

#include <time.h>

static inline uint64_t ninpia_uptime_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static inline bool ninpia_storage_is_gpu_only(MTLStorageMode m)
{
    return m == MTLStorageModePrivate || m == MTLStorageModeMemoryless;
}

int ninpia_alloc_mtl_bo(ninpia_dev_t *dev,
                     uint64_t size,
                     uint64_t align,
                     MTLStorageMode storageMode,
                     uint32_t extraAllocFlags,
                     ninpia_bo_t **outBo);

#ifdef __cplusplus
extern "C" {
#endif

static inline bool ninpia_mtl_is_depth_stencil_format(MTLPixelFormat fmt,
                                                   ninpia_ds_format_t *out_ds_fmt)
{
    ninpia_ds_format_t ds = NINPIA_DS_FMT_INVALID;
    switch (fmt) {
    case MTLPixelFormatDepth32Float:
        ds = NINPIA_DS_FMT_D32_FLOAT;
        break;
    case MTLPixelFormatDepth16Unorm:
        ds = NINPIA_DS_FMT_D16_UNORM;
        break;
    case MTLPixelFormatStencil8:
        ds = NINPIA_DS_FMT_S8_UINT;
        break;
    case MTLPixelFormatDepth32Float_Stencil8:
        ds = NINPIA_DS_FMT_D32_FLOAT_S8_UINT;
        break;
    case MTLPixelFormatDepth24Unorm_Stencil8:
        ds = NINPIA_DS_FMT_D24_UNORM_S8_UINT;
        break;
    default:
        return false;
    }
    if (out_ds_fmt) *out_ds_fmt = ds;
    return true;
}

static inline bool ninpia_mtl_is_stencil_view_format(MTLPixelFormat fmt)
{
    return (fmt == MTLPixelFormatX32_Stencil8 || fmt == MTLPixelFormatX24_Stencil8);
}

static inline bool ninpia_mtl_is_bc_format(MTLPixelFormat fmt)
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

static inline ninpia_tex_dim_t ninpia_mtl_tex_type_to_dim(MTLTextureType t, bool *outValid)
{
    bool ok = true;
    ninpia_tex_dim_t dim = NINPIA_TEX_DIM_2D;
    switch (t) {
    case MTLTextureType1D:            dim = NINPIA_TEX_DIM_1D; break;
    case MTLTextureType1DArray:       dim = NINPIA_TEX_DIM_1D_ARRAY; break;
    case MTLTextureType2D:            dim = NINPIA_TEX_DIM_2D; break;
    case MTLTextureType2DArray:       dim = NINPIA_TEX_DIM_2D_ARRAY; break;
    case MTLTextureType3D:            dim = NINPIA_TEX_DIM_3D; break;
    case MTLTextureTypeCube:          dim = NINPIA_TEX_DIM_CUBE; break;
    case MTLTextureTypeCubeArray:     dim = NINPIA_TEX_DIM_CUBE_ARRAY; break;
    case MTLTextureType2DMultisample: dim = NINPIA_TEX_DIM_2D_MSAA; break;
    case MTLTextureTypeTextureBuffer: dim = NINPIA_TEX_DIM_1D; break;
    default: ok = false; break;
    }
    if (outValid) *outValid = ok;
    return dim;
}

static inline gfx11_img_dim_t ninpia_mtl_tex_type_to_img_dim(MTLTextureType t, bool *outValid)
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

static inline bool ninpia_mtl_format_info(MTLPixelFormat fmt,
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
    /* Apple CoreDisplay Wide-Color Extended Range (XR) IOSurface formats (macOS Display P3 / EDR) */
    case MTLPixelFormatBGR10_XR:
        bpe = 4u; gfmt = GFX11_FMT_BGR10A2_UNORM; rend = true; break;
    case MTLPixelFormatBGR10_XR_sRGB:
        bpe = 4u; gfmt = GFX11_FMT_BGR10A2_UNORM; rend = true; break;
    case MTLPixelFormatBGRA10_XR:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_UNORM; rend = true; break;
    case MTLPixelFormatBGRA10_XR_sRGB:
        bpe = 8u; gfmt = GFX11_FMT_RGBA16_UNORM; rend = true; break;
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

static inline uint8_t ninpia_mtl_clamp_u8(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    return (uint8_t)(v * 255.0 + 0.5);
}

static inline uint8_t ninpia_mtl_linear_to_srgb_u8(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    const double s = (v <= 0.0031308) ? (12.92 * v) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
    return ninpia_mtl_clamp_u8(s);
}

static inline uint32_t ninpia_mtl_clamp_u10(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 1023u;
    return (uint32_t)(v * 1023.0 + 0.5);
}

static inline uint32_t ninpia_mtl_clamp_u2(double v)
{
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 3u;
    return (uint32_t)(v * 3.0 + 0.5);
}

static inline uint32_t ninpia_mtl_pack_clear_32(MTLPixelFormat fmt, MTLClearColor c)
{
    if (fmt == MTLPixelFormatRGB10A2Unorm) {
        const uint32_t r10 = ninpia_mtl_clamp_u10(c.red);
        const uint32_t g10 = ninpia_mtl_clamp_u10(c.green);
        const uint32_t b10 = ninpia_mtl_clamp_u10(c.blue);
        const uint32_t a2  = ninpia_mtl_clamp_u2(c.alpha);
        return (a2 << 30) | (b10 << 20) | (g10 << 10) | r10;
    }
    if (fmt == MTLPixelFormatBGR10A2Unorm) {
        const uint32_t r10 = ninpia_mtl_clamp_u10(c.red);
        const uint32_t g10 = ninpia_mtl_clamp_u10(c.green);
        const uint32_t b10 = ninpia_mtl_clamp_u10(c.blue);
        const uint32_t a2  = ninpia_mtl_clamp_u2(c.alpha);
        return (a2 << 30) | (r10 << 20) | (g10 << 10) | b10;
    }
    const bool is_srgb = (fmt == MTLPixelFormatBGRA8Unorm_sRGB ||
                          fmt == MTLPixelFormatRGBA8Unorm_sRGB);
    const uint32_t r = is_srgb ? ninpia_mtl_linear_to_srgb_u8(c.red)   : ninpia_mtl_clamp_u8(c.red);
    const uint32_t g = is_srgb ? ninpia_mtl_linear_to_srgb_u8(c.green) : ninpia_mtl_clamp_u8(c.green);
    const uint32_t b = is_srgb ? ninpia_mtl_linear_to_srgb_u8(c.blue)  : ninpia_mtl_clamp_u8(c.blue);
    const uint32_t a = ninpia_mtl_clamp_u8(c.alpha); /* alpha is always linear */
    if (fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatRGBA8Unorm_sRGB) {
        return (a << 24) | (b << 16) | (g << 8) | r;
    }
    /* BGRA8Unorm / BGRA8Unorm_sRGB: memory bytes [B, G, R, A] */
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline void ninpia_mtl_make_attr_ring_srd(uint32_t srd[4], uint64_t va, uint32_t size_bytes)
{
    const uint64_t cva = ninpia_va_canonical(va);
    srd[0] = (uint32_t)cva;
    srd[1] = ((uint32_t)(cva >> 32) & 0xFFFFu) | (3u << 30);
    srd[2] = size_bytes;
    srd[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) |
             (63u << 12) | (2u << 21) | (0u << 28);
}

int ninpia_diag_level(void);
void ninpia_diag_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool ninpia_diag3_budget_take(void);

static inline NSError *ninpia_mtl_make_error(NSString *msg, NSInteger code)
{
    if (ninpia_diag_level() >= 1) {
        ninpia_diag_log("error code=%ld msg=%s",
                     (long)code,
                     msg ? [msg UTF8String] : "unknown error");
    }
    return [NSError errorWithDomain:@"com.ninpia.NinpiaMetal"
                               code:code
                           userInfo:@{ NSLocalizedDescriptionKey: msg ?: @"unknown error" }];
}

/* Safe asynchronous AV1 VCN 4.0.2 decoder auto-registration (skips WindowServer). */
void ninpia_av1_auto_register(void);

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
@class NinpiaMTLDevice;
@class NinpiaIOSurfaceBacking;
@class NinpiaMTLBuffer;
@class NinpiaMTLTexture;
@class NinpiaMTLSamplerState;
@class NinpiaMTLDepthStencilState;
@class NinpiaMTLFence;
@class NinpiaMTLHeap;
@class NinpiaMTLLibrary;
@class NinpiaMTLDynamicLibrary;
@class NinpiaMTLFunction;
@class NinpiaMTLComputePipelineState;
@class NinpiaMTLRenderPipelineState;
@class NinpiaMTLArgumentEncoder;
@class NinpiaMTLEvent;
@class NinpiaMTLSharedEvent;
@class NinpiaMTLCommandQueue;
@class NinpiaMTLCommandBuffer;
@class NinpiaMTLComputeCommandEncoder;
@class NinpiaMTLRenderCommandEncoder;
@class NinpiaMTLBlitCommandEncoder;
@class NinpiaMTLResourceStateCommandEncoder;
@class NinpiaMTLIndirectCommandBuffer;
@class NinpiaMTLIndirectRenderCommand;
@class NinpiaMTLIndirectComputeCommand;
@class NinpiaMTLAccelerationStructure;
@class NinpiaMTLIntersectionFunctionTable;
@class NinpiaMTLVisibleFunctionTable;
@class NinpiaMTLCounter;
@class NinpiaMTLCounterSet;
@class NinpiaMTLCounterSampleBuffer;

static const uint32_t kNinpiaAttrRingSize = 1024u * 1024u; /* 1 MiB, 64 KiB aligned */
static const uint32_t kNinpiaPhoenixScratchWaves = 384u;   /* 1 SE x 1 SA x 12 CUs x 32 waves/CU */
static const uint32_t kNinpiaSubmitRingSlots = 16u;
static const uint32_t kNinpiaBoCacheMaxEntries   = 64u;
static const uint64_t kNinpiaBoCacheMaxBytes     = 192ull * 1024ull * 1024ull;
static const uint64_t kNinpiaBoCacheMinBytes     = 16384ull;
static const uint64_t kNinpiaBoCacheMaxSingle    = 64ull * 1024ull * 1024ull;
static const uint64_t kNinpiaSlabSize            = 4ull * 1024ull * 1024ull;
static const uint64_t kNinpiaSlabMaxAlloc        = 512ull * 1024ull;
static const uint64_t kNinpiaSlabMinAlign        = 256ull;
static const uint32_t kNinpiaSlabMaxSlabs        = 256u;
static const uint32_t kNinpiaSlabIsaMaxSlabs     = 64u;
static const uint32_t kNinpiaSlabMaxIdleSlabs    = 1u;
static const NSUInteger kNinpiaIOSurfKeepMaxCount = 1024u;
static const uint64_t kNinpiaIOSurfKeepMaxBytes   = 256ull * 1024ull * 1024ull;

struct ninpia_cached_bo_t {
    ninpia_bo_t *bo;
    MTLStorageMode mode;
    bool isVram;
    uint64_t cachedNs;
};

struct ninpia_submit_slot_t {
    ninpia_bo_t *ring_bo;
    ninpia_bo_t *ib_bo;
    uint32_t ib_next_slot;
    std::atomic<uint64_t> pending_seq;
    std::atomic<uint64_t> last_used_ns;
};

struct NinpiaIOSurfKey {
    uint32_t surfId = 0u;
    uint32_t plane = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t bpe = 0u;

    bool operator==(const NinpiaIOSurfKey &o) const noexcept {
        return surfId == o.surfId && plane == o.plane &&
               width == o.width && height == o.height &&
               bpe == o.bpe;
    }
};

struct NinpiaIOSurfKeyHash {
    size_t operator()(const NinpiaIOSurfKey &k) const noexcept {
        uint64_t h = (static_cast<uint64_t>(k.surfId) << 32) ^
                     (static_cast<uint64_t>(k.plane) << 24) ^
                     (static_cast<uint64_t>(k.bpe) << 12) ^
                     (static_cast<uint64_t>(k.width) << 16) ^
                     static_cast<uint64_t>(k.height);
        h ^= (h >> 33);
        h *= 0xff51afd7ed558ccdull;
        h ^= (h >> 33);
        h *= 0xc4ceb9fe1a85ec53ull;
        h ^= (h >> 33);
        return static_cast<size_t>(h);
    }
};

struct NinpiaReapItem {
    ninpia_bo_t *hostBo = nullptr;
    ninpia_bo_t *bo = nullptr;
    IOSurfaceRef surf = nullptr;
    void (^deallocator)(void *, NSUInteger) = nil;
    void *hostPtr = nullptr;
    NSUInteger length = 0u;
    uint64_t bytes = 0ull;
};

/* --------------------------------------------------------------------------
 * Device
 * -------------------------------------------------------------------------- */
@interface NinpiaMTLDevice : MTLIOAccelDevice <MTLDevice, MTLDeviceSPI> {
  @public
    ninpia_dev_t *_dev;
    ninpia_compiler_t *_compiler;
    NSString *_cacheDir;
    ninpia_bo_t *_attrRingBo;
    ninpia_submit_slot_t _submitSlots[kNinpiaSubmitRingSlots];
    uint32_t _submitRingNext;
    ninpia_bo_t *_computeScratchBo;
    uint32_t _computeScratchWaveBytes;
    ninpia_bo_t *_asyncComputeScratchBo;
    uint32_t _asyncComputeScratchWaveBytes;
    std::atomic<bool> _compQueueDisabled;
    ninpia_bo_t **_quarantinedBos;
    uint32_t _quarantinedBoCount;
    uint32_t _quarantinedBoCap;
    std::atomic<uint64_t> _gpuTimeoutGen;
    ninpia_cached_bo_t _boCache[kNinpiaBoCacheMaxEntries];
    uint32_t _boCacheCount;
    uint64_t _boCacheBytes;
    ninpia_slab_pool_t _sharedSlabPool;
    ninpia_slab_pool_t _privateSlabPool;
    ninpia_slab_pool_t _isaSlabPool;
    ninpia_slab_pool_t _srdSlabPool;
    bool _slabPoolsInit;
    bool _srdSlabPoolInit;
    pthread_mutex_t _idleLock;
    pthread_cond_t _idleCond;
    bool _idleSyncInit;
    std::atomic<uint32_t> _activeCbCount;
    std::atomic<uint32_t> _idleWaiters;
    pthread_mutex_t _ioSurfLock;
    bool _ioSurfLockInit;
    bool _drainingDealloc;
    bool _isWindowServer;
    dispatch_queue_t _reaperQueue;
    dispatch_group_t _reaperGroup;
    pthread_mutex_t _reaperLock;
    bool _reaperLockInit;
    bool _reaperDrainScheduled;
    std::deque<NinpiaReapItem> _reaperItems;
    uint32_t _reaperInlineDepth;
    std::vector<NinpiaReapItem> _reaperInlineItems;
    std::atomic<uint64_t> _reaperPendingBytes;
    std::atomic<uint32_t> _reaperPendingCount;
    id<MTLCommandQueue> _internalBlitQueue;
    uint64_t _quarantineRetireSeq;
    std::unordered_map<NinpiaIOSurfKey, NinpiaIOSurfaceBacking *, NinpiaIOSurfKeyHash> _ioSurfKeep;
    NSMapTable<NSString *, NinpiaIOSurfaceBacking *> *_ioSurfLive;
    uint64_t _ioSurfTick;
    uint64_t _ioSurfCountedBytes;
    uint64_t _ioSurfMaxBytes;
    NSUInteger _ioSurfMaxCount;
    uint32_t _ioSurfMissCounter;
    id _blitLib;
    id _blitB2TPso[5]; /* idx 0..4 => bpe 1, 2, 4, 8, 16 */
    id _blitT2BPso[5];
    id _blitT2TPso[5];
    std::atomic<bool> _shouldMaximizeConcurrentCompilation;
    id _blitClearPso[5];
    id _blitFillU32Pso;
    const ninpia_compiled_shader_t *_blitFillU32Shader;
    uint64_t _blitFillU32IsaVa;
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
    /* GFX11 HTILE depth decompress lazy embedded library & 1x/2x/4x/8x PSOs */
    id _htileExpandLib;
    id _htileDecompressPso[4];
    pthread_mutex_t _lock;
    bool _lockInit;
    pthread_mutex_t _gpuSubmitLock;
    bool _gpuLockInit;
    std::atomic<uint64_t> _nextResId;
    uint64_t _registryID;
    NSString *_deviceName;
    uint32_t _maxThreadsPerTG;
    uint64_t _physRamBytes;
    uint64_t _recommendedMaxWorkingSetSize;
    NSUInteger _maxBufferLength;
    ninpia_mem_policy_cfg_t _memPolicy;
    dispatch_source_t _memPressureSrc;
    dispatch_source_t _idleTrimTimer;
    std::atomic<bool> _idleTrimArmed;
    std::atomic<uint64_t> _idleTrimRuns;
    std::atomic<uint64_t> _idleTrimFreedBytes;
    pthread_mutex_t _volatileLock;
    bool _volatileLockInit;
    NSHashTable<id> *_volatileResources;
    std::atomic<uint64_t> _purgedBytesTotal;
    std::atomic<uint32_t> _memPressureEvents;
    NSMapTable<NSNumber *, id> *_handleRegistry;
    /* v69: Weak registry of recycled Private DCC textures awaiting 1-us GPU CP_DMA metadata zero-fill. */
    NSHashTable<NinpiaMTLTexture *> *_pendingDccClears;
    std::atomic<uint32_t> _pendingDccClearCount;
    ninpia_bo_t *_sparseZeroBo;
    /* M15A + v78: Custom sampler border color table (4096 x 16B = 64 KiB, TA_BC_BASE_ADDR / TA_CS_BC_BASE_ADDR) */
    pthread_mutex_t _borderColorLock;
    bool _borderColorLockInit;
    ninpia_bo_t *_borderColorBo;
    std::atomic<uint64_t> _borderColorBaseVa;
    uint64_t _borderColorUsed[64]; /* 4096 slots */
    /* M15A: Hardware GPU timestamp counter set & calibration */
    NinpiaMTLCounterSet *_timestampCounterSet;
    ninpia_bo_t *_gpuTsProbeBo;
    std::atomic<bool> _gpuTsCalibrated;
    std::atomic<uint32_t> _liveCounterSampleBuffers;
    uint64_t _gpuTsFreqHz;
    uint64_t _gpuTsCalCpuNs;
    uint64_t _gpuTsCalGpuTick;
}
- (BOOL)ninpiaShouldAllowCurrentProcess;
- (int32_t)ninpiaAllocBorderColorSlotRGBA:(const uint32_t[4])rgba;
- (void)ninpiaFreeBorderColorSlot:(int32_t)slot;
- (uint64_t)ninpiaBorderColorBaseVA;
- (void)ninpiaEnsureGpuTimestampCalibrated;
- (void)ninpiaEnsureGpuTimestampCalibratedLocked;
- (uint64_t)ninpiaGpuTickToNs:(uint64_t)gpuTick;
- (BOOL)ninpiaSampleHardwareGpuTimestamp:(uint64_t *)outGpuTick cpuNs:(uint64_t *)outCpuNs;
- (BOOL)ninpiaSampleHardwareGpuTimestampLocked:(uint64_t *)outGpuTick cpuNs:(uint64_t *)outCpuNs;
- (uint64_t)ninpiaAllocResId;
- (uint64_t)ninpiaRegisterGpuHandleForObject:(id)obj;
- (void)ninpiaUnregisterGpuHandle:(uint64_t)handle;
- (id)ninpiaLookupGpuHandle:(uint64_t)handle expectedClass:(Class)cls;
- (ninpia_bo_t *)ninpiaEnsureSparseZeroBo;
- (id<MTLCommandQueue>)ninpiaInternalBlitQueue;
- (void)ninpiaQuarantineBo:(ninpia_bo_t *)bo;
- (void)ninpiaTryReclaimQuarantine;
- (void)ninpiaRecycleOrFreeBo:(ninpia_bo_t *)bo storageMode:(MTLStorageMode)mode timeoutGen:(uint64_t)gen;
- (void)ninpiaRegisterPendingDccClear:(NinpiaMTLTexture *)tex;
- (NSArray<NinpiaMTLTexture *> *)ninpiaTakePendingDccClears;
- (void)ninpiaDrainBoCache;
- (void)ninpiaDrainIOSurfaceCache;
- (void)ninpiaPruneIOSurfaceCacheLocked:(BOOL)drainAll
                        checkIdleTtl:(BOOL)checkIdleTtl
                               nowNs:(uint64_t)nowNs
                             evicted:(NSMutableArray *)outEvicted;
- (uint32_t)ninpiaReclaimIdleSlabs;
- (void)ninpiaDrainCachesForBoPressure;
- (void)ninpiaRegisterVolatileResource:(id)res;
- (void)ninpiaUnregisterVolatileResource:(id)res;
- (uint64_t)ninpiaPurgeVolatileResourcesTargetBytes:(uint64_t)targetBytes;
- (uint64_t)ninpiaPurgeVolatileResourcesOlderThanNs:(uint64_t)minAgeNs targetBytes:(uint64_t)targetBytes;
- (uint64_t)ninpiaHandleMemoryPressureFlags:(unsigned long)flags;
- (void)ninpiaArmIdleTrimIfNeeded;
- (void)ninpiaRunIdleTrim;
- (uint64_t)ninpiaTrimExpiredBoCacheNowNs:(uint64_t)nowNs;
- (uint32_t)ninpiaTrimIdleSubmitSlotsNowNs:(uint64_t)nowNs outExtraLive:(uint32_t *)outExtraLive;
- (void)ninpiaReapObjectsAsync:(NSArray *)objs;
- (void)ninpiaBeginInlineReapBatch;
- (void)ninpiaEndInlineReapBatch;
- (void)ninpiaAsyncFreeBo:(ninpia_bo_t *)bo holdIOSurface:(IOSurfaceRef)surf;
- (void)ninpiaAsyncFreeBoBatch:(ninpia_bo_t *const *)bos count:(uint32_t)count;
- (void)ninpiaAsyncFreeBo:(ninpia_bo_t *)bo
           deallocator:(void (^)(void *, NSUInteger))deallocator
               hostPtr:(void *)hostPtr
                length:(NSUInteger)length;
- (void)ninpiaAsyncFreeIOSurfaceBosHost:(ninpia_bo_t *)hostBo
                                  bo:(ninpia_bo_t *)bo
                       holdIOSurface:(IOSurfaceRef)surf;
- (void)ninpiaFlushReaperBoundedMs:(uint32_t)timeoutMs;
- (id)ninpiaAppleTwinOfLibrary:(NinpiaMTLLibrary *)lib;
- (void)ninpiaTrackCbStart;
- (void)ninpiaTrackCbFinish;
- (BOOL)ninpiaIsGpuIdle;
- (void)ninpiaWaitGpuIdle;
@end

/* --------------------------------------------------------------------------
 * Resources
 * -------------------------------------------------------------------------- */
@interface NinpiaMTLBuffer : NSObject <MTLBuffer> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    uint64_t _resId;
    NSUInteger _length;
    MTLResourceOptions _resourceOptions;
    MTLStorageMode _storageMode;
    MTLPurgeableState _purgeableState;
    uint64_t _volatileSinceNs;
    void *_hostPtr;
    void (^_deallocator)(void *, NSUInteger);
    NinpiaMTLHeap *_heap;
    NSUInteger _heapOffset;
    NSUInteger _boOffset;
    NSUInteger _heapAllocSize;
    uint32_t _heapBackingIdx;
    BOOL _ownsBo;
    BOOL _aliasable;
    BOOL _isShareable;
    BOOL _isFramebufferOnly;
    BOOL _isDrawable;
    uint64_t _allocTimeoutGen;
    ninpia_slab_alloc_t _slabAlloc;
    NSString *_label;
    BOOL _zeroCopy;
    os_unfair_lock _stateLock;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                            bo:(ninpia_bo_t *)bo
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                      zeroCopy:(BOOL)zeroCopy
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                            bo:(ninpia_bo_t *)bo
                      boOffset:(NSUInteger)boOffset
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                      zeroCopy:(BOOL)zeroCopy
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (uint64_t)ninpiaPurgeIfVolatile;
- (uint64_t)ninpiaPurgeIfVolatileOlderThanNs:(uint64_t)nowNs minAgeNs:(uint64_t)minAgeNs;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                     slabAlloc:(const ninpia_slab_alloc_t *)slabAlloc
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (instancetype)initWithHeap:(NinpiaMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(ninpia_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                      length:(NSUInteger)length
                     options:(MTLResourceOptions)options;
@end

@interface NinpiaIOSurfaceBacking : NSObject {
  @public
    __unsafe_unretained NinpiaMTLDevice *_unownedDevice;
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
    ninpia_bo_t *_bo;
    ninpia_bo_t *_hostBo; /* imported host IOSurface BO for GPU b2t/t2b shadow sync */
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
    uint64_t _lastUseTick;
    uint64_t _lastUseNs;
    uint64_t _countedBytes;
    /* v77: Persistent lock-free Image SRD cache (read & write, default swizzle + native _pixelFormat). */
    uint32_t _cachedReadSrd[8];
    uint32_t _cachedWriteSrd[8];
    std::atomic<uint8_t> _cachedReadSrdState;  /* 0=empty, 1=building, 2=valid */
    std::atomic<uint8_t> _cachedWriteSrdState; /* 0=empty, 1=building, 2=valid */
}
@end

typedef struct NinpiaSparseTileEntry {
    uint32_t mappedHandle;
    uint64_t mappedOffset;
    uint32_t heapTileIdx;
    bool     isMapped;
} NinpiaSparseTileEntry;

@interface NinpiaMTLTexture : NSObject <MTLTexture> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    uint64_t _gpuVA;
    uint64_t _resId;
    IOSurfaceRef _iosurface;
    NSUInteger _plane;
    NinpiaIOSurfaceBacking *_ioBacking;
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
    uint64_t _volatileSinceNs;
    NinpiaMTLTexture *_parentTexture;
    NSUInteger _parentRelativeSlice;
    NinpiaMTLBuffer *_parentBuffer;
    NSUInteger _bufferOffset;
    NSUInteger _bufferBytesPerRow;
    BOOL _bufferShadow;
    MTLTextureSwizzleChannels _swizzle;
    NinpiaMTLHeap *_heap;
    NSUInteger _heapOffset;
    NSUInteger _boOffset;
    NSUInteger _heapAllocSize;
    uint32_t _heapBackingIdx;
    BOOL _ownsBo;
    BOOL _aliasable;
    BOOL _isShareable;
    BOOL _isFramebufferOnly;
    BOOL _isDrawable;
    uint64_t _allocTimeoutGen;
    ninpia_slab_alloc_t _slabAlloc;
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
    ninpia_ds_layout_t _dsLayout;
    uint64_t _zGpuVA;
    uint64_t _sGpuVA;
    BOOL _htileEnabled;
    uint64_t _htileVA;
    uint64_t _htileSize;
    BOOL _htileInitialized;
    float _lastClearDepth;
    ninpia_slab_alloc_t _srdAlloc;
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
    ninpia_color_layout_v2_t _colorLayout;
    BOOL _hasColorLayout;
    BOOL _isSparse;
    ninpia_sparse_layout_t _sparseLayout;
    uint64_t _sparseVaSize;
    uint32_t _sparseTileCount;
    NinpiaSparseTileEntry *_sparseTiles;
    /* M12E: Lock-free immutable Image SRD cache (read & write, validated against _gpuVA + rootVA). */
    uint32_t _cachedReadSrd[8];
    uint32_t _cachedWriteSrd[8];
    uint64_t _cachedReadRootVa;
    uint64_t _cachedWriteRootVa;
    std::atomic<uint64_t> _cachedReadSrdVa;
    std::atomic<uint64_t> _cachedWriteSrdVa;
    std::atomic<uint8_t> _cachedReadSrdState;  /* 0=empty, 1=building, 2=valid */
    std::atomic<uint8_t> _cachedWriteSrdState; /* 0=empty, 1=building, 2=valid */
    std::atomic<uint64_t> _srdCachedVa;
    os_unfair_lock _stateLock;
    NSString *_label;
}
- (instancetype)initSparseWithHeap:(NinpiaMTLHeap *)heap
                        descriptor:(MTLTextureDescriptor *)desc;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     iosurface:(IOSurfaceRef)surf
                         plane:(NSUInteger)plane;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     ioBacking:(NinpiaIOSurfaceBacking *)backing;
- (instancetype)initWithBuffer:(NinpiaMTLBuffer *)buffer
                        offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bytesPerRow
                    descriptor:(MTLTextureDescriptor *)desc;
- (instancetype)initWithHeap:(NinpiaMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(ninpia_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                  descriptor:(MTLTextureDescriptor *)desc;
- (void *)ninpiaCpuPtr;
- (uint32_t)ninpiaPitchPixels;
- (NSUInteger)ninpiaTotalSlices;
- (NSUInteger)ninpiaRootTotalSlices;
- (uint64_t)ninpiaRootGpuVA;
- (NSUInteger)ninpiaMipWidth:(NSUInteger)level;
- (NSUInteger)ninpiaMipHeight:(NSUInteger)level;
- (NSUInteger)ninpiaMipDepth:(NSUInteger)level;
- (NinpiaMTLTexture *)ninpiaSyncRoot;
- (NinpiaIOSurfaceBacking *)ninpiaSyncBacking;
- (BOOL)ninpiaShadowNeedsSyncFromIOSurface;
- (void)ninpiaSyncFromIOSurface;
- (void)ninpiaSyncFromIOSurfaceIfNeeded;
- (void)ninpiaMarkShadowSyncedFromGpu;
- (void)ninpiaBumpIOSurfaceSeedAfterGpuSync;
- (void)ninpiaSyncToIOSurface;
- (void)ninpiaSyncFromParentBuffer;
- (void)ninpiaSyncToParentBuffer;
- (uint64_t)ninpiaPurgeIfVolatile;
- (uint64_t)ninpiaPurgeIfVolatileOlderThanNs:(uint64_t)nowNs minAgeNs:(uint64_t)minAgeNs;
@end

#ifdef __cplusplus
extern "C" {
#endif
NinpiaIOSurfaceBacking *ninpia_create_iosurface_backing(NinpiaMTLDevice *device,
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

@interface NinpiaMTLSamplerState : NSObject <MTLSamplerState> {
  @public
    NinpiaMTLDevice *_device;
    uint32_t _srd[4];
    ninpia_slab_alloc_t _srdAlloc;
    uint64_t _srdTimeoutGen;
    int32_t _borderColorSlot;
    std::atomic<uint64_t> _srdCachedVa;
    os_unfair_lock _stateLock;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLSamplerDescriptor *)desc;
@end

@interface NinpiaMTLEvent : NSObject <MTLEvent> {
  @public
    NinpiaMTLDevice *_device;
    NSString *_label;
    uint64_t _signaledValue;
    pthread_mutex_t _mutex;
    pthread_cond_t _cond;
    bool _syncInit;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device;
@end

@interface NinpiaMTLSharedEvent : NSObject <MTLSharedEvent> {
  @public
    NinpiaMTLDevice *_device;
    NSString *_label;
    id _ioSharedEvent;
    uint64_t _signaledValue;
    NSMutableArray *_waiters;
    pthread_mutex_t _mutex;
    pthread_cond_t _cond;
    bool _syncInit;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
             sharedEventHandle:(MTLSharedEventHandle *)handle;
- (void)ninpiaSignalMonotonic:(uint64_t)value;
- (mach_port_t)eventPort;
- (uint64_t)labelTraceID;
@end

@interface NinpiaMTLDepthStencilState : NSObject <MTLDepthStencilState> {
  @public
    NinpiaMTLDevice *_device;
    gfx11_depth_stencil_state_t _state;
    uint64_t _gpuHandle;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLDepthStencilDescriptor *)desc;
@end

@interface NinpiaMTLIndirectCommandBuffer : NSObject <MTLIndirectCommandBuffer> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_slotBo;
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
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLIndirectCommandBufferDescriptor *)desc
               maxCommandCount:(NSUInteger)maxCount
                       options:(MTLResourceOptions)options;
- (ninpia_icb_slot_t *)ninpiaSlotAtIndex:(NSUInteger)index;
@end

@interface NinpiaMTLIndirectRenderCommand : NSObject <MTLIndirectRenderCommand> {
  @public
    NinpiaMTLIndirectCommandBuffer *_icb;
    NSUInteger _index;
}
- (instancetype)initWithICB:(NinpiaMTLIndirectCommandBuffer *)icb index:(NSUInteger)index;
@end

@interface NinpiaMTLIndirectComputeCommand : NSObject <MTLIndirectComputeCommand> {
  @public
    NinpiaMTLIndirectCommandBuffer *_icb;
    NSUInteger _index;
}
- (instancetype)initWithICB:(NinpiaMTLIndirectCommandBuffer *)icb index:(NSUInteger)index;
@end

@interface NinpiaMTLFence : NSObject <MTLFence> {
  @public
    NinpiaMTLDevice *_device;
    NSString *_label;
    uint64_t _generation;
    uint64_t _encodedGen;
    uint64_t _abortedGen;
    pthread_mutex_t _mutex;
    pthread_cond_t _cond;
    bool _syncInit;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device;
- (void)ninpiaEncodeUpdate;
- (uint64_t)ninpiaReserveWaitTarget;
- (void)ninpiaSignalNext;
- (void)ninpiaAbortSignal;
- (int)ninpiaWaitForGenerationAtLeast:(uint64_t)target timeoutNS:(uint64_t)timeoutNS;
@end

typedef struct NinpiaHeapRange {
    NSUInteger off;
    NSUInteger len;
} NinpiaHeapRange;

typedef struct NinpiaHeapBacking {
    ninpia_bo_t *bo;
    NSUInteger base;
    NSUInteger end;
    uint32_t liveRefs;
} NinpiaHeapBacking;

@interface NinpiaMTLHeap : NSObject <MTLHeap> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    NSUInteger _size;
    NSUInteger _usedSize;
    NSUInteger _allocatedBytes;
    uint32_t _placementLiveRefs;
    NinpiaHeapRange *_freeRanges;
    uint32_t _freeCount;
    uint32_t _freeCap;
    NSUInteger _slotBytes;
    uint32_t _numSlots;
    uint32_t *_slotOwner;
    NinpiaHeapBacking *_backings;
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
    uint64_t _volatileSinceNs;
    pthread_mutex_t _lock;
    bool _lockInit;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLHeapDescriptor *)desc;
- (void)ninpiaFreeRange:(NSUInteger)offset size:(NSUInteger)size;
- (void)ninpiaReleaseBackingRef:(uint32_t)backingIdx;
- (uint64_t)ninpiaReclaimUnusedBackings;
- (uint64_t)ninpiaPurgeIfVolatile;
- (uint64_t)ninpiaPurgeIfVolatileOlderThanNs:(uint64_t)nowNs minAgeNs:(uint64_t)minAgeNs;
- (uint32_t)ninpiaAllocSparseTile;
- (void)ninpiaFreeSparseTile:(uint32_t)tileIdx;
@end

/* --------------------------------------------------------------------------
 * Libraries, Functions, Pipelines
 * -------------------------------------------------------------------------- */
@interface NinpiaMTLLibrary : NSObject <MTLLibrary> {
  @public
    NinpiaMTLDevice *_device;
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
    uint8_t _mtlbSha256[32];
    dispatch_once_t _mtlbShaOnce;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      mtlbData:(NSData *)data
                         error:(NSError **)err;
- (const uint8_t *)ninpiaMtlbSha256;
@end

@interface NinpiaMTLDynamicLibrary : NSObject <MTLDynamicLibrary> {
  @public
    NinpiaMTLDevice *_device;
    NSData *_mtlbData;
    dispatch_data_t _airData;
    NSString *_installName;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                       library:(NinpiaMTLLibrary *)library
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                           url:(NSURL *)url
                         error:(NSError **)err;
- (dispatch_data_t)airData NS_RETURNS_RETAINED;
@end

typedef struct {
    uint8_t key[32];
} NinpiaMTLBitCodeHash;

@interface NinpiaMTLType : NSObject {
  @public
    MTLDataType _dataType;
    NSString *_typeName;
}
@end

@interface NinpiaMTLVertexAttribute : NSObject {
  @public
    NSString *_name;
    NSUInteger _index;
    MTLDataType _dataType;
    BOOL _active;
}
@end

@interface NinpiaMTLTextureReferenceType : NinpiaMTLType {
  @public
    MTLDataType _texDataType;
    MTLTextureType _texType;
    MTLBindingAccess _access;
    BOOL _depth;
}
@end

@interface NinpiaMTLStructType : NinpiaMTLType {
  @public
    NSArray *_members;
}
@end

@interface NinpiaMTLArrayType : NinpiaMTLType {
  @public
    MTLDataType _elem;
    NSUInteger _len;
    NSUInteger _stride;
    NSUInteger _argIndexStride;
    NinpiaMTLStructType *_elemStruct;
    NinpiaMTLArrayType *_elemArray;
    NinpiaMTLTextureReferenceType *_elemTexRef;
    id _elemPtr;
}
@end

@interface NinpiaMTLPointerType : NinpiaMTLType {
  @public
    MTLDataType _elem;
    MTLBindingAccess _access;
    NSUInteger _align;
    NSUInteger _size;
    BOOL _isArgBuf;
    NinpiaMTLStructType *_elemStruct;
    NinpiaMTLArrayType *_elemArray;
}
@end

@interface NinpiaMTLStructMember : NSObject {
  @public
    NSString *_name;
    NSUInteger _offset;
    NSUInteger _byteSize;
    MTLDataType _dataType;
    NSUInteger _argIndex;
    NinpiaMTLStructType *_structType;
    NinpiaMTLArrayType *_arrayType;
    NinpiaMTLTextureReferenceType *_texRefType;
    NinpiaMTLPointerType *_ptrType;
}
@end

@interface NinpiaMTLArgument : NSObject {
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
    NinpiaMTLStructType *_bufStruct;
    NinpiaMTLPointerType *_bufPtr;
    MTLTextureType _texType;
    MTLDataType _texDataType;
    BOOL _depth;
    NSUInteger _tgAlign;
    NSUInteger _tgSize;
    NSUInteger _imageblockDataSize;
    MTLDataType _imageblockDataType;
    NinpiaMTLType *_dataTypeDescription;
}
@end

@interface NinpiaMTLBufferArgument : NinpiaMTLArgument <MTLBufferBinding>
@end

@interface NinpiaMTLTextureArgument : NinpiaMTLArgument <MTLTextureBinding>
@end

@interface NinpiaMTLStageInArgument : NinpiaMTLBufferArgument
@end

@interface NinpiaMTLFunctionConstant : NSObject {
  @public
    NSString *_name;
    MTLDataType _type;
    NSUInteger _index;
    BOOL _required;
}
@end

@interface NinpiaMTLRenderPipelineReflection : NSObject {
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

@interface NinpiaMTLComputePipelineReflection : NSObject {
  @public
    NSArray *_arguments;
    NSData *_pluginReturnData;
}
@end

@interface NinpiaMTLFunction : NSObject <MTLFunction> {
  @public
    NinpiaMTLLibrary *_library;
    NSString *_name;
    MTLFunctionType _functionType;
    NSArray<NSValue *> *_funcConstEntries; /* optional */
    NSData *_funcConstPayload;             /* packed constant bytes */
    MTLFunctionConstantValues *_constantValues; /* retained for Apple twin specialization */
    MTLFunctionDescriptor *_functionDescriptor; /* preserves specializedName/options */
    NSData *_pluginReturnData;             /* OpenGL GLD plugin return metadata */
    BOOL _reflParsed;
    std::atomic<bool> _reflParsedAtomic;
    NinpiaMTLType *_returnType;
    NSArray<NinpiaMTLVertexAttribute *> *_vertexAttributes;
    NSArray<NinpiaMTLArgument *> *_arguments;
    NSDictionary<NSString *, NinpiaMTLFunctionConstant *> *_funcConstantsDict;
    BOOL _bitCodeHashValid;
    std::atomic<bool> _bitCodeHashAtomic;
    NinpiaMTLBitCodeHash _bitCodeHash;
    NSString *_label;
}
- (instancetype)initWithLibrary:(NinpiaMTLLibrary *)lib
                           name:(NSString *)name
                           type:(MTLFunctionType)type;
- (NSArray<NinpiaMTLArgument *> *)ninpiaArguments;
- (id)returnType;
- (NSArray *)arguments;
- (const NinpiaMTLBitCodeHash *)bitCodeHash;
- (NSArray<id<MTLLibrary>> *)importedLibraries;
- (NSArray *)importedSymbols;
@end

NinpiaMTLFunction *ninpia_resolve_gl_function(NinpiaMTLDevice *device,
                                        id<MTLFunction> fn,
                                        NSError *__autoreleasing *err);
id ninpia_build_compute_reflection(NinpiaMTLFunction *fn);
id ninpia_build_render_reflection(MTLRenderPipelineDescriptor *desc);
id ninpia_build_render_reflection_with_fns(MTLRenderPipelineDescriptor *desc,
                                        NinpiaMTLFunction *vsFn,
                                        NinpiaMTLFunction *fsFn);

@class NinpiaMTLBinaryArchive;

@interface NinpiaMTLComputePipelineState : NSObject <MTLComputePipelineState> {
  @public
    NinpiaMTLDevice *_device;
    NinpiaMTLFunction *_function;
    NSArray<NinpiaMTLFunction *> *_linkedFunctions;
    NSArray<NSData *> *_extraMtlbs;
    NSArray<NinpiaMTLBinaryArchive *> *_binaryArchives;
    ninpia_compute_stage_in_desc_t _stageInDesc;
    BOOL _hasStageInDesc;
    ninpia_compiled_shader_t _compiled;
    ninpia_slab_alloc_t _isaAlloc;
    uint64_t _isaTimeoutGen;
    uint32_t _primaryWG[3];
    NSMutableDictionary<NSString *, id> *_wgVariants;
    /* M12E: Lock-free append-only 4-slot WG variant fast-path cache. */
    std::atomic<uint64_t> _wgCacheKey[4];
    const ninpia_compiled_shader_t *_wgCacheSh[4];
    uint64_t _wgCacheVa[4];
    NSUInteger _maxTotalThreadsPerTG;
    BOOL _supportIndirectCommandBuffers;
    uint64_t _gpuHandle;
    BOOL _diagLogged;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                binaryArchives:(NSArray<id<MTLBinaryArchive>> *)binaryArchives
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
          stageInputDescriptor:(MTLStageInputOutputDescriptor *)stageInputDesc
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                binaryArchives:(NSArray<id<MTLBinaryArchive>> *)binaryArchives
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
                         error:(NSError **)err;
- (BOOL)ninpiaVariantForWGX:(uint32_t)wgx
                       y:(uint32_t)wgy
                       z:(uint32_t)wgz
               partialTg:(BOOL)partialTg
               outShader:(const ninpia_compiled_shader_t **)outSh
                outIsaVa:(uint64_t *)outIsaVa
                   error:(NSError **)err;
- (BOOL)ninpiaVariantForWGX:(uint32_t)wgx
                       y:(uint32_t)wgy
                       z:(uint32_t)wgz
               outShader:(const ninpia_compiled_shader_t **)outSh
                outIsaVa:(uint64_t *)outIsaVa
                   error:(NSError **)err;
@end

@interface NinpiaMTLRenderPipelineState : NSObject <MTLRenderPipelineState> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_compiled_vs_t _vs;
    ninpia_compiled_ps_t _ps;
    ninpia_slab_alloc_t _vsAlloc;
    ninpia_slab_alloc_t _psAlloc;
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
    NinpiaMTLFunction *_vsFn;
    NinpiaMTLFunction *_psFn;
    NSString *_fsName;
    ninpia_vertex_input_desc_t _vtxDesc;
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
    NSArray<NinpiaMTLFunction *> *_vsLinkedFns;
    NSMutableDictionary<NSNumber *, id> *_vsVariants;
    /* M12E: Lock-free append-only VS topology variant cache (indexed by numVerts 1..3). */
    std::atomic<uint8_t> _vsTopoCacheReady[4];
    const ninpia_compiled_vs_t *_vsTopoCacheVs[4];
    uint64_t _vsTopoCacheVa[4];
    /* M9D: Mesh & Object shader pipeline state */
    BOOL _isMeshPipeline;
    NinpiaMTLFunction *_objFn;
    NinpiaMTLFunction *_meshFn;
    ninpia_compiled_shader_t _obj;
    ninpia_slab_alloc_t _objAlloc;
    uint64_t _objTimeoutGen;
    uint32_t _objPrimaryWG[3];
    uint32_t _meshPrimaryWG[3];
    NSUInteger _payloadMemoryLength;
    NSUInteger _maxTotalThreadsPerObjTG;
    NSUInteger _maxTotalThreadsPerMeshTG;
    NSUInteger _maxTotalThreadgroupsPerMeshGrid;
    NSArray<NSData *> *_objExtraMtlbs;
    NSArray<NinpiaMTLFunction *> *_objLinkedFns;
    NSArray<NinpiaMTLBinaryArchive *> *_binaryArchives;
    NSMutableDictionary<NSString *, id> *_objWgVariants;
    NSMutableDictionary<NSString *, id> *_meshWgVariants;
    std::atomic<uint64_t> _objWgCacheKey[4];
    const ninpia_compiled_shader_t *_objWgCacheSh[4];
    uint64_t _objWgCacheVa[4];
    std::atomic<uint64_t> _meshWgCacheKey[4];
    const ninpia_compiled_vs_t *_meshWgCacheMs[4];
    uint64_t _meshWgCacheVa[4];
    BOOL _supportIndirectCommandBuffers;
    uint64_t _gpuHandle;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)desc
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)desc
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                meshDescriptor:(MTLMeshRenderPipelineDescriptor *)desc
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                meshDescriptor:(MTLMeshRenderPipelineDescriptor *)desc
                         error:(NSError **)err;
- (BOOL)ninpiaVsVariantForNumVerts:(uint32_t)numVerts
                          outVs:(const ninpia_compiled_vs_t **)outVs
                          outVa:(uint64_t *)outVa
                          error:(NSError **)err;
- (BOOL)ninpiaMeshVariantForWGX:(uint32_t)wgx
                           y:(uint32_t)wgy
                           z:(uint32_t)wgz
                       outMs:(const ninpia_compiled_vs_t **)outMs
                       outVa:(uint64_t *)outVa
                       error:(NSError **)err;
- (BOOL)ninpiaObjVariantForWGX:(uint32_t)wgx
                          y:(uint32_t)wgy
                          z:(uint32_t)wgz
                     outObj:(const ninpia_compiled_shader_t **)outObj
                      outVa:(uint64_t *)outVa
                      error:(NSError **)err;
@end

@interface NinpiaMTLBinaryArchive : NSObject <MTLBinaryArchive> {
  @public
    NinpiaMTLDevice *_device;
    NSString *_label;
    NSMutableDictionary<NSString *, NSData *> *_entries;
    pthread_mutex_t _lock;
    bool _lockInit;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLBinaryArchiveDescriptor *)descriptor
                         error:(NSError **)err;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device label:(NSString *)label;
- (BOOL)ninpiaLookupKey:(const char *)keyHex outBlob:(uint8_t **)outBlob outLen:(size_t *)outLen;
- (void)ninpiaStoreKey:(const char *)keyHex blob:(const uint8_t *)blob len:(size_t)len;
- (NSUInteger)ninpiaEntryCount;
@end

BOOL ninpia_archive_add_compute_pipeline(NinpiaMTLDevice *device,
                                      MTLComputePipelineDescriptor *desc,
                                      NinpiaMTLBinaryArchive *target,
                                      NSError *__autoreleasing *err);
BOOL ninpia_archive_add_render_pipeline(NinpiaMTLDevice *device,
                                     MTLRenderPipelineDescriptor *desc,
                                     NinpiaMTLBinaryArchive *target,
                                     NSError *__autoreleasing *err);
BOOL ninpia_archive_add_mesh_pipeline(NinpiaMTLDevice *device,
                                   MTLMeshRenderPipelineDescriptor *desc,
                                   NinpiaMTLBinaryArchive *target,
                                   NSError *__autoreleasing *err);
BOOL ninpia_archive_add_function(NinpiaMTLDevice *device,
                              MTLFunctionDescriptor *desc,
                              id<MTLLibrary> library,
                              NinpiaMTLBinaryArchive *target,
                              NSError *__autoreleasing *err);

@interface NinpiaMTLResidencySet : NSObject <MTLResidencySet> {
  @public
    NinpiaMTLDevice *_device;
    NSString *_label;
    NSMutableSet<id<MTLAllocation>> *_pendingAllocations;
    NSSet<id<MTLAllocation>> *_committedAllocations;
    uint64_t _committedAllocatedSize;
    BOOL _resident;
    os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device label:(NSString *)label;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                         label:(NSString *)label
               initialCapacity:(NSUInteger)initialCapacity;
- (NSArray<id<MTLAllocation>> *)ninpiaCommittedSnapshot;
@end

/* --------------------------------------------------------------------------
 * Metal 3 MTLIOFileHandle, MTLIOCommandQueue, MTLIOCommandBuffer (NinpiaMTLIO.mm)
 * -------------------------------------------------------------------------- */
@interface NinpiaMTLIOFileHandle : NSObject <MTLIOFileHandle> {
  @public
    int _fd;
    uint64_t _fileSize;
    uint64_t _rawFileSize;
    bool _compressed;
    int _compressionAlgo;
    uint64_t _chunkSize;
    uint64_t _numChunks;
    void *_chunks; /* NinpiaMtlioCompChunk[_numChunks] when _compressed */
    NSURL *_url;
    NSString *_label;
}
- (instancetype)initWithURL:(NSURL *)url
                      error:(NSError *__autoreleasing *)error;
- (instancetype)initWithURL:(NSURL *)url
          compressionMethod:(MTLIOCompressionMethod)compressionMethod
                      error:(NSError *__autoreleasing *)error;
- (BOOL)ninpiaReadBytes:(void *)dst
                size:(size_t)size
              offset:(uint64_t)offset
               error:(NSError *__autoreleasing *)outError;
@end

@class NinpiaMTLCommandQueue;

@interface NinpiaMTLIOCommandQueue : NSObject <MTLIOCommandQueue> {
  @public
    NinpiaMTLDevice *_device;
    dispatch_queue_t _ioQueue;
    dispatch_semaphore_t _inFlightSem;
    MTLIOCommandQueueType _type;
    MTLIOPriority _priority;
    NSUInteger _maxCommandBufferCount;
    NSUInteger _maxCommandsInFlight;
    id<MTLIOScratchBufferAllocator> _scratchAllocator;
    NinpiaMTLCommandQueue *_gpuBlitQueue;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLIOCommandQueueDescriptor *)descriptor
                         error:(NSError *__autoreleasing *)error;
- (NinpiaMTLCommandQueue *)ninpiaEnsureGpuBlitQueue;
@end

@interface NinpiaMTLIOCommandBuffer : NSObject <MTLIOCommandBuffer> {
  @public
    NinpiaMTLIOCommandQueue *_queue;
    NinpiaMTLDevice *_device;
    NSMutableArray *_commands;
    NSMutableArray *_statusBuffers;
    NSMutableArray<MTLIOCommandBufferHandler> *_completedHandlers;
    MTLIOStatus _status;
    NSError *_error;
    NSString *_label;
    BOOL _retainedReferences;
    BOOL _committed;
    bool _cancelRequested;
    bool _done;
    pthread_mutex_t _stateLock;
    pthread_cond_t _doneCond;
    bool _syncInit;
}
- (instancetype)initWithQueue:(NinpiaMTLIOCommandQueue *)queue
           retainedReferences:(BOOL)retained;
@end

/* --------------------------------------------------------------------------
 * Metal 3.2 Shader Logging State (v68)
 * -------------------------------------------------------------------------- */
typedef void (^NinpiaMTLLogHandlerBlock)(NSString *subSystem,
                                      NSString *category,
                                      MTLLogLevel logLevel,
                                      NSString *message);

@interface NinpiaMTLLogState : NSObject <MTLLogState> {
  @public
    MTLLogLevel _level;
    NSInteger _bufferSize;
    pthread_mutex_t _lock;
    bool _lockInit;
    NSMutableArray<NinpiaMTLLogHandlerBlock> *_handlers;
}
- (instancetype)initWithDescriptor:(MTLLogStateDescriptor *)descriptor;
- (void)ninpiaEmitSubsystem:(NSString *)subSystem
                category:(NSString *)category
                   level:(MTLLogLevel)level
                 message:(NSString *)message;
@end

/* --------------------------------------------------------------------------
 * Command Queue, Command Buffer, Encoders (implemented in NinpiaMTLCommand.mm)
 * -------------------------------------------------------------------------- */
struct NinpiaRenderEncoderState;

@interface NinpiaMTLCommandQueue : NSObject <MTLCommandQueue> {
  @public
    NinpiaMTLDevice *_device;
    dispatch_queue_t _execQueue;
    dispatch_queue_t _waitQueue;
    dispatch_queue_t _handlerQueue;
    dispatch_queue_t _completionQueue;
    std::atomic<uint32_t> _pendingWaitCount;
    NSUInteger _maxCommandBufferCount;
    int _backgroundTrackingPID;
    NSString *_label;
    id<MTLLogState> _logState;
    NSMutableSet<NinpiaMTLResidencySet *> *_residencySets;
    os_unfair_lock _metaLock;
    std::atomic<uint32_t> _residencySetCount;
    std::atomic<bool> _hasCompletionQueue;
    pthread_mutex_t _poolLock;
    bool _poolLockInit;
    NSMutableArray *_renderBatchPool;
    NSMutableArray *_computeBatchPool;
    NSMutableArray *_blitBatchPool;
    NinpiaRenderEncoderState *_encStatePool[16];
    uint32_t _encStatePoolCount;
    void *_stageBuilderPool[16];
    uint32_t _stageBuilderPoolCount;
    /* v77+v80: Zero-latency + adaptive in-flight burst CB coalescing queue
     * backed by a C++ std::deque<NinpiaPendingCbItem> (zero ObjC alloc/dealloc per commit). */
    pthread_mutex_t _pendingLock;
    pthread_cond_t _pendingCond;
    bool _pendingLockInit;
    bool _pendingCondInit;
    void *_pendingCbs;
    std::atomic<uint32_t> _pendingCount;
    bool _drainScheduled;
    bool _coalesceWaiting;
    bool _coalesceFlushReq;
    uint64_t _lastEnqNs;
    std::atomic<uint64_t> _lastGpuSubmitNs;
    uint32_t _lastSubmittedIp;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device;
- (void)ninpiaDrainWaitQueue;
- (void)ninpiaWakeCoalesceWait;
- (dispatch_queue_t)ninpiaHandlerQueue;
- (NSArray<NinpiaMTLResidencySet *> *)ninpiaResidencySetsSnapshot;
- (id)ninpiaBorrowRenderBatch;
- (id)ninpiaBorrowComputeBatch;
- (id)ninpiaBorrowBlitBatch;
- (void)ninpiaRecycleRenderBatches:(NSArray *)batches;
- (NinpiaRenderEncoderState *)ninpiaBorrowEncoderState;
- (void)ninpiaRecycleEncoderState:(NinpiaRenderEncoderState *)state;
- (void *)ninpiaBorrowStageBuilder;
- (void)ninpiaRecycleStageBuilder:(void *)sb;
@end

@interface NinpiaMTLCommandBuffer : NSObject <MTLCommandBuffer> {
  @public
    NinpiaMTLCommandQueue *_queue;
    NinpiaMTLDevice *_device;
    NSMutableArray *_batches;
    NSMutableArray *_residencyRetained;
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
    BOOL _wsAllowEarlySchedule;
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
- (instancetype)initWithQueue:(NinpiaMTLCommandQueue *)queue
           retainedReferences:(BOOL)retained;
- (void)ninpiaAppendBatch:(id)batch;
@end

@interface NinpiaMTLParallelRenderCommandEncoder : NSObject <MTLParallelRenderCommandEncoder>
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc;
@end

@interface NinpiaMTLComputeCommandEncoder : NSObject <MTLComputeCommandEncoder>
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb;
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                         dispatchType:(MTLDispatchType)dispatchType;
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLComputePassDescriptor *)desc;
@end

@interface NinpiaMTLRenderCommandEncoder : NSObject <MTLRenderCommandEncoder>
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLRenderPassDescriptor *)desc;
@end

@interface NinpiaMTLBlitCommandEncoder : NSObject <MTLBlitCommandEncoder>
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb;
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb
                           descriptor:(MTLBlitPassDescriptor *)desc;
@end

@interface NinpiaMTLResourceStateCommandEncoder : NSObject <MTLResourceStateCommandEncoder>
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb;
@end

@interface NinpiaMTLFunctionHandle : NSObject <MTLFunctionHandle> {
  @public
    NinpiaMTLDevice *_device;
    NSString *_name;
    MTLFunctionType _functionType;
    uint32_t _index;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                         index:(uint32_t)index;
@end

@interface NinpiaMTLAccelerationStructure : NSObject <MTLAccelerationStructure> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    NSUInteger _boOffset;
    NSUInteger _size;
    NinpiaMTLHeap *_heap;
    NSUInteger _heapOffset;
    NSUInteger _heapAllocSize;
    uint32_t _heapBackingIdx;
    BOOL _ownsBo;
    uint64_t _resId;
    uint64_t _allocTimeoutGen;
    MTLPurgeableState _purgeableState;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device size:(NSUInteger)size;
- (instancetype)initWithHeap:(NinpiaMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(ninpia_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                        size:(NSUInteger)size;
- (uint64_t)ninpiaGpuVA;
@end

@interface NinpiaMTLIntersectionFunctionTable : NSObject <MTLIntersectionFunctionTable> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    uint64_t _resId;
    uint64_t _allocTimeoutGen;
    NSUInteger _functionCount;
    NSMutableDictionary<NSNumber *, id<MTLBuffer>> *_boundBuffers;
    MTLPurgeableState _purgeableState;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLIntersectionFunctionTableDescriptor *)desc;
- (uint64_t)ninpiaGpuVA;
@end

/* M15A: Dynamic runtime MTLVisibleFunctionTable
 * Shared BO layout:
 *   +0: uint32_t function_count
 *   +4: uint32_t reserved
 *   +8: uint32_t entries[function_count] (0=none, else deterministic FNV-1a ninpia_rt_fn_name_id) */
#define NINPIA_VFT_ENTRIES_OFFSET 8u

@interface NinpiaMTLVisibleFunctionTable : NSObject <MTLVisibleFunctionTable> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    uint64_t _resId;
    uint64_t _allocTimeoutGen;
    NSUInteger _functionCount;
    MTLPurgeableState _purgeableState;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLVisibleFunctionTableDescriptor *)desc;
- (uint64_t)ninpiaGpuVA;
@end

@interface NinpiaMTLCounter : NSObject <MTLCounter> {
  @public
    NSString *_name;
}
- (instancetype)initWithName:(NSString *)name;
@end

@interface NinpiaMTLCounterSet : NSObject <MTLCounterSet> {
  @public
    NSString *_name;
    NSArray<id<MTLCounter>> *_counters;
}
- (instancetype)initWithName:(NSString *)name counters:(NSArray<id<MTLCounter>> *)counters;
@end

@interface NinpiaMTLCounterSampleBuffer : NSObject <MTLCounterSampleBuffer> {
  @public
    NinpiaMTLDevice *_device;
    ninpia_bo_t *_bo;
    uint64_t _allocTimeoutGen;
    NSUInteger _sampleCount;
    MTLStorageMode _storageMode;
    NSString *_label;
}
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLCounterSampleBufferDescriptor *)desc
                         error:(NSError *__autoreleasing *)error;
- (uint64_t)ninpiaSampleGpuVA:(NSUInteger)sampleIndex;
- (NSData *)ninpiaResolveCounterRangeLocked:(NSRange)range;
@end

@interface NinpiaMTLAccelerationStructureCommandEncoder : NSObject <MTLAccelerationStructureCommandEncoder>
- (instancetype)initWithCommandBuffer:(NinpiaMTLCommandBuffer *)cb;
@end

MTLAccelerationStructureSizes ninpia_rt_calc_sizes(MTLAccelerationStructureDescriptor *desc);

@interface NinpiaMTLArgumentEncoder : NSObject <MTLArgumentEncoder>
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                     arguments:(NSArray<MTLArgumentDescriptor *> *)arguments;
- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    structType:(NinpiaMTLStructType *)structType
                 encodedLength:(NSUInteger)encodedLength
                     alignment:(NSUInteger)alignment;
@end

int ninpia_make_tex_srd_for_argbuf(NinpiaMTLTexture *tex, uint32_t outSrd[8]);

#define NINPIA_BO_GPU_ZERO_OK (1u << 16)

int ninpia_alloc_mtl_bo_for_device(NinpiaMTLDevice *mtlDev,
                                uint64_t size,
                                uint64_t align,
                                MTLStorageMode storageMode,
                                uint32_t extraAllocFlags,
                                bool needZero,
                                ninpia_bo_t **outBo);

int ninpia_tiled_texture_transfer(NinpiaMTLDevice *dev,
                               NinpiaMTLTexture *tex,
                               bool isUpload,
                               MTLRegion region,
                               NSUInteger slice,
                               void *hostBytes,
                               size_t callerBpr);

int ninpia_tiled_texture_transfer_ex(NinpiaMTLDevice *dev,
                                  NinpiaMTLTexture *tex,
                                  bool isUpload,
                                  MTLRegion region,
                                  NSUInteger level,
                                  NSUInteger slice,
                                  void *hostBytes,
                                  size_t callerBpr,
                                  size_t callerBpi);

#endif /* NINPIA_MTL_INTERNAL_H */
