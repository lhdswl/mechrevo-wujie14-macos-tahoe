/*
 * NinpiaMTLResources.mm — NinpiaMTLBuffer, NinpiaMTLTexture, NinpiaMTLSamplerState,
 *                      NinpiaMTLEvent, and NinpiaMTLSharedEvent implementations.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO legacy_translator. ZERO legacy_llvm.
 */

#import "NinpiaMTLInternal.h"
#include "../compiler/ninpia_shader_cache.h"

#import <dispatch/dispatch.h>
#import <objc/message.h>

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <vector>

namespace {

static inline void ninpia_copy_desc_fbo_drawable(MTLTextureDescriptor *desc,
                                              BOOL *outFbo,
                                              BOOL *outDrawable)
{
    if (!desc) {
        if (outFbo) *outFbo = NO;
        if (outDrawable) *outDrawable = NO;
        return;
    }
    SEL fboSel = sel_registerName("framebufferOnly");
    SEL drwSel = sel_registerName("isDrawable");
    if (outFbo) {
        *outFbo = ([desc respondsToSelector:fboSel] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, fboSel)) ? YES : NO;
    }
    if (outDrawable) {
        *outDrawable = ([desc respondsToSelector:drwSel] &&
                        ((BOOL (*)(id, SEL))objc_msgSend)(desc, drwSel)) ? YES : NO;
    }
}

static inline MTLTextureSwizzleChannels ninpia_swizzle_from_desc(MTLTextureDescriptor *desc)
{
    if (!desc) {
        return MTLTextureSwizzleChannelsDefault;
    }
    MTLTextureSwizzleChannels s = desc.swizzle;
    if (s.red > MTLTextureSwizzleAlpha || s.green > MTLTextureSwizzleAlpha ||
        s.blue > MTLTextureSwizzleAlpha || s.alpha > MTLTextureSwizzleAlpha) {
        return MTLTextureSwizzleChannelsDefault;
    }
    return s;
}

static inline MTLTextureSwizzle ninpia_swizzle_apply_chan(MTLTextureSwizzleChannels parent,
                                                       MTLTextureSwizzle ch)
{
    switch (ch) {
    case MTLTextureSwizzleZero:  return MTLTextureSwizzleZero;
    case MTLTextureSwizzleOne:   return MTLTextureSwizzleOne;
    case MTLTextureSwizzleRed:   return parent.red;
    case MTLTextureSwizzleGreen: return parent.green;
    case MTLTextureSwizzleBlue:  return parent.blue;
    case MTLTextureSwizzleAlpha: return parent.alpha;
    default:                     return MTLTextureSwizzleZero;
    }
}

static inline MTLTextureSwizzleChannels ninpia_swizzle_compose(MTLTextureSwizzleChannels parent,
                                                            MTLTextureSwizzleChannels view)
{
    MTLTextureSwizzleChannels out{};
    out.red   = ninpia_swizzle_apply_chan(parent, view.red);
    out.green = ninpia_swizzle_apply_chan(parent, view.green);
    out.blue  = ninpia_swizzle_apply_chan(parent, view.blue);
    out.alpha = ninpia_swizzle_apply_chan(parent, view.alpha);
    return out;
}

static inline uint32_t ninpia_swizzle_to_key(MTLTextureSwizzleChannels s)
{
    return (static_cast<uint32_t>(s.red)   & 0xFFu) |
           ((static_cast<uint32_t>(s.green) & 0xFFu) << 8) |
           ((static_cast<uint32_t>(s.blue)  & 0xFFu) << 16) |
           ((static_cast<uint32_t>(s.alpha) & 0xFFu) << 24);
}

static inline bool ninpia_dcc_format_supported(MTLPixelFormat fmt)
{
    switch (fmt) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA32Float:
        return true;
    default:
        return false;
    }
}

static inline bool ninpia_dcc_views_compatible(MTLPixelFormat a, MTLPixelFormat b)
{
    if (a == b) return true;
    if ((a == MTLPixelFormatBGRA8Unorm && b == MTLPixelFormatBGRA8Unorm_sRGB) ||
        (a == MTLPixelFormatBGRA8Unorm_sRGB && b == MTLPixelFormatBGRA8Unorm)) {
        return true;
    }
    if ((a == MTLPixelFormatRGBA8Unorm && b == MTLPixelFormatRGBA8Unorm_sRGB) ||
        (a == MTLPixelFormatRGBA8Unorm_sRGB && b == MTLPixelFormatRGBA8Unorm)) {
        return true;
    }
    return false;
}

constexpr NSUInteger kNinpiaMaxTextureDim = 16384u;
constexpr NSUInteger kNinpiaMaxArrayLength = 2048u;
constexpr NSUInteger kNinpiaMaxCubeArrayLength = 341u; /* 6 * 341 = 2046 <= 2048 */

NSUInteger ninpia_max_mips_for_dims(NSUInteger w, NSUInteger h, NSUInteger d)
{
    NSUInteger m = w;
    if (h > m) m = h;
    if (d > m) m = d;
    if (m == 0u) return 1u;
    NSUInteger levels = 1u;
    while (m > 1u && levels < NINPIA_COLOR_MAX_MIP_LEVELS) {
        m >>= 1u;
        ++levels;
    }
    return levels;
}

bool ninpia_validate_tex_descriptor(MTLTextureDescriptor *desc,
                                 ninpia_tex_dim_t *outDim,
                                 NSUInteger *outW,
                                 NSUInteger *outH,
                                 NSUInteger *outD,
                                 NSUInteger *outMips,
                                 NSUInteger *outArrLen,
                                 NSUInteger *outTotalSlices,
                                 NSUInteger *outSamples)
{
    if (!desc) {
        return false;
    }
    const NSUInteger w = desc.width;
    const NSUInteger h = desc.height;
    if (w < 1u || w > kNinpiaMaxTextureDim || h < 1u || h > kNinpiaMaxTextureDim) {
        return false;
    }
    const NSUInteger depth = desc.depth ? desc.depth : 1u;
    const NSUInteger mipCount = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1u;
    const NSUInteger arrLen = desc.arrayLength ? desc.arrayLength : 1u;
    const NSUInteger sampleCnt = desc.sampleCount ? desc.sampleCount : 1u;

    bool dimOk = false;
    const ninpia_tex_dim_t dim = ninpia_mtl_tex_type_to_dim(desc.textureType, &dimOk);
    if (!dimOk) {
        return false;
    }

    NSUInteger totalSlices = 1u;
    switch (desc.textureType) {
    case MTLTextureType1D:
        if (h != 1u || depth != 1u || arrLen != 1u || sampleCnt != 1u) {
            return false;
        }
        totalSlices = 1u;
        break;
    case MTLTextureType1DArray:
        if (h != 1u || depth != 1u || arrLen < 1u || arrLen > kNinpiaMaxArrayLength ||
            sampleCnt != 1u) {
            return false;
        }
        totalSlices = arrLen;
        break;
    case MTLTextureType2D:
        if (depth != 1u || arrLen != 1u || sampleCnt != 1u) {
            return false;
        }
        totalSlices = 1u;
        break;
    case MTLTextureType2DArray:
        if (depth != 1u || arrLen < 1u || arrLen > kNinpiaMaxArrayLength ||
            sampleCnt != 1u) {
            return false;
        }
        totalSlices = arrLen;
        break;
    case MTLTextureType3D:
        if (depth < 1u || depth > kNinpiaMaxArrayLength || arrLen != 1u || sampleCnt != 1u) {
            return false;
        }
        totalSlices = 1u;
        break;
    case MTLTextureTypeCube:
        if (w != h || depth != 1u || arrLen != 1u || sampleCnt != 1u) {
            return false;
        }
        totalSlices = 6u;
        break;
    case MTLTextureTypeCubeArray:
        if (w != h || depth != 1u || arrLen < 1u || arrLen > kNinpiaMaxCubeArrayLength ||
            (6u * arrLen) > 2046u || sampleCnt != 1u) {
            return false;
        }
        totalSlices = 6u * arrLen;
        break;
    case MTLTextureType2DMultisample:
        if (depth != 1u || mipCount != 1u || arrLen != 1u ||
            (sampleCnt != 1u && sampleCnt != 2u && sampleCnt != 4u && sampleCnt != 8u)) {
            return false;
        }
        totalSlices = 1u;
        break;
    case MTLTextureTypeTextureBuffer:
        if (h != 1u || depth != 1u || mipCount != 1u || arrLen != 1u || sampleCnt != 1u) {
            return false;
        }
        totalSlices = 1u;
        break;
    default:
        return false;
    }

    const NSUInteger maxMips = ninpia_max_mips_for_dims(w, h, depth);
    if (mipCount < 1u || mipCount > maxMips || mipCount > NINPIA_COLOR_MAX_MIP_LEVELS) {
        return false;
    }

    *outDim = dim;
    *outW = w;
    *outH = h;
    *outD = depth;
    *outMips = mipCount;
    *outArrLen = arrLen;
    *outTotalSlices = totalSlices;
    *outSamples = sampleCnt;
    return true;
}

bool ninpia_dim_requires_tiled(ninpia_tex_dim_t dim)
{
    return (dim == NINPIA_TEX_DIM_2D_MSAA ||
            dim == NINPIA_TEX_DIM_3D ||
            dim == NINPIA_TEX_DIM_CUBE ||
            dim == NINPIA_TEX_DIM_CUBE_ARRAY);
}

gfx11_sampler_filter_t ninpia_map_sampler_filter(MTLSamplerMinMagFilter f)
{
    return (f == MTLSamplerMinMagFilterLinear) ? GFX11_FILTER_LINEAR : GFX11_FILTER_NEAREST;
}

gfx11_sampler_wrap_t ninpia_map_sampler_wrap(MTLSamplerAddressMode m)
{
    switch (m) {
    case MTLSamplerAddressModeRepeat:
        return GFX11_WRAP_REPEAT;
    case MTLSamplerAddressModeMirrorRepeat:
        return GFX11_WRAP_MIRROR_REPEAT;
    case MTLSamplerAddressModeClampToEdge:
        return GFX11_WRAP_CLAMP_TO_EDGE;
    case MTLSamplerAddressModeMirrorClampToEdge:
        return GFX11_WRAP_MIRROR_CLAMP_TO_EDGE;
    case MTLSamplerAddressModeClampToZero:
    case MTLSamplerAddressModeClampToBorderColor:
        return GFX11_WRAP_CLAMP_TO_BORDER;
    default:
        return GFX11_WRAP_CLAMP_TO_EDGE;
    }
}

gfx11_sampler_border_t ninpia_map_sampler_border(MTLSamplerBorderColor c)
{
    switch (c) {
    case MTLSamplerBorderColorTransparentBlack:
        return GFX11_BORDER_TRANS_BLACK;
    case MTLSamplerBorderColorOpaqueBlack:
        return GFX11_BORDER_OPAQUE_BLACK;
    case MTLSamplerBorderColorOpaqueWhite:
        return GFX11_BORDER_OPAQUE_WHITE;
    default:
        return GFX11_BORDER_TRANS_BLACK;
    }
}

} /* namespace */

/* ==========================================================================
 * NinpiaMTLBuffer
 * ========================================================================== */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

@implementation NinpiaMTLBuffer

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                            bo:(ninpia_bo_t *)bo
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                      zeroCopy:(BOOL)zeroCopy
                   deallocator:(void (^)(void *, NSUInteger))deallocator
{
    return [self initWithDevice:device
                             bo:bo
                       boOffset:0u
                         length:length
                        options:options
                        hostPtr:hostPtr
                       zeroCopy:zeroCopy
                    deallocator:deallocator];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                            bo:(ninpia_bo_t *)bo
                      boOffset:(NSUInteger)boOffset
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                      zeroCopy:(BOOL)zeroCopy
                   deallocator:(void (^)(void *, NSUInteger))deallocator
{
    self = [super init];
    if (!self) {
        return nil;
    }

    _device = device;
    _bo = bo;
    _resId = device ? [device ninpiaAllocResId] : 0u;
    _length = length;
    _resourceOptions = options;
    _storageMode = (MTLStorageMode)((options & MTLResourceStorageModeMask) >>
                                    MTLResourceStorageModeShift);
    _purgeableState = MTLPurgeableStateNonVolatile;
    _hostPtr = hostPtr;
    _boOffset = boOffset;
    _heapAllocSize = 0u;
    _heapBackingIdx = 0u;
    _ownsBo = YES;
    _aliasable = NO;
    _allocTimeoutGen = device ? device->_gpuTimeoutGen.load(std::memory_order_acquire) : 0u;
    _zeroCopy = zeroCopy;
    _deallocator = [deallocator copy];
    return self;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                     slabAlloc:(const ninpia_slab_alloc_t *)slabAlloc
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                       hostPtr:(void *)hostPtr
                   deallocator:(void (^)(void *, NSUInteger))deallocator
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !slabAlloc || !slabAlloc->pool || !slabAlloc->bo ||
        length == 0u || length > slabAlloc->size ||
        slabAlloc->offset > slabAlloc->bo->size ||
        slabAlloc->size > slabAlloc->bo->size - slabAlloc->offset) {
        return nil;
    }
    _device = device;
    _bo = slabAlloc->bo;
    _boOffset = static_cast<NSUInteger>(slabAlloc->offset);
    _slabAlloc = *slabAlloc;
    _ownsBo = NO;
    _heapAllocSize = 0u;
    _aliasable = NO;
    _zeroCopy = NO;
    _resId = [device ninpiaAllocResId];
    _length = length;
    _resourceOptions = options;
    _storageMode = (MTLStorageMode)((options & MTLResourceStorageModeMask) >>
                                    MTLResourceStorageModeShift);
    _purgeableState = MTLPurgeableStateNonVolatile;
    _hostPtr = hostPtr;
    _deallocator = [deallocator copy];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
    return self;
}

- (instancetype)initWithHeap:(NinpiaMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(ninpia_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                      length:(NSUInteger)length
                     options:(MTLResourceOptions)options
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!heap || !bo || !heap->_device || length == 0u ||
        boOffset > bo->size || length > bo->size - boOffset ||
        heapOffset > heap->_size || length > heap->_size - heapOffset) {
        return nil;
    }
    _device = heap->_device;
    _heap = heap;
    _heapOffset = heapOffset;
    _bo = bo;
    _boOffset = boOffset;
    _heapAllocSize = allocSize;
    _ownsBo = ownsBo;
    _aliasable = NO;
    _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
    _resId = [_device ninpiaAllocResId];
    _length = length;
    _resourceOptions = options;
    _storageMode = (MTLStorageMode)((options & MTLResourceStorageModeMask) >>
                                    MTLResourceStorageModeShift);
    _purgeableState = MTLPurgeableStateNonVolatile;
    _zeroCopy = NO;
    return self;
}

- (void)dealloc
{
    if (_purgeableState == MTLPurgeableStateVolatile && _device) {
        [_device ninpiaUnregisterVolatileResource:self];
    }
    if (_heap) {
        if (_heapAllocSize > 0u) {
            [_heap ninpiaFreeRange:_heapOffset size:_heapAllocSize];
            _heapAllocSize = 0u;
        }
        if (_heapBackingIdx != 0u) {
            [_heap ninpiaReleaseBackingRef:_heapBackingIdx];
            _heapBackingIdx = 0u;
        }
    }
    if (_slabAlloc.pool) {
        const bool timedOut =
            (_device && _allocTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        ninpia_slab_free(&_slabAlloc, timedOut);
        _bo = nullptr;
        if (_device) {
            [_device ninpiaArmIdleTrimIfNeeded];
        }
    }
    if (_bo && _ownsBo) {
        if (_device && !_zeroCopy) {
            [_device ninpiaRecycleOrFreeBo:_bo storageMode:_storageMode timeoutGen:_allocTimeoutGen];
            _bo = nullptr;
        } else if (_device && !_device->_drainingDealloc &&
                   _deallocator && _device->_isWindowServer) {
            /* Only offload zero-copy host-import BO unmap/TLB-flush to _reaperQueue when
             * a deallocator block owns freeing _hostPtr AFTER ninpia_bo_free() completes!
             * For deallocator:nil buffers, the caller may munmap(_hostPtr) the instant
             * [buffer release] returns, so ninpia_bo_free() MUST complete synchronously
             * before dealloc returns (paired with KMD synchronous hostImported complete()). */
            ninpia_bo_t *bo = _bo;
            _bo = nullptr;
            void (^deallocBlock)(void *, NSUInteger) = _deallocator;
            _deallocator = nil;
            [_device ninpiaAsyncFreeBo:bo deallocator:deallocBlock hostPtr:_hostPtr length:_length];
        } else {
            ninpia_bo_free(_device ? _device->_dev : nullptr, _bo);
            _bo = nullptr;
        }
    }
    _bo = nullptr;
    if (_deallocator) {
        void (^deallocBlock)(void *, NSUInteger) = _deallocator;
        _deallocator = nil;
        deallocBlock(_hostPtr, _length);
    }
}

- (void *)contents
{
    if (_storageMode == MTLStorageModePrivate || !_bo) {
        return nullptr;
    }
    if (_zeroCopy) {
        return _hostPtr;
    }
    if (_hostPtr && _storageMode == MTLStorageModeManaged) {
        return _hostPtr;
    }
    if (!_bo->cpu_ptr) {
        return nullptr;
    }
    return static_cast<uint8_t *>(_bo->cpu_ptr) + _boOffset;
}

- (NSUInteger)length
{
    return _length;
}

- (MTLGPUAddress)gpuAddress
{
    return _bo ? ninpia_va_canonical(_bo->gpu_va + _boOffset) : 0ull;
}

- (id<MTLDevice>)device
{
    return _device;
}

- (MTLStorageMode)storageMode
{
    return _storageMode;
}

- (MTLResourceOptions)resourceOptions
{
    return _resourceOptions;
}

- (MTLCPUCacheMode)cpuCacheMode
{
    return (MTLCPUCacheMode)((_resourceOptions & MTLResourceCPUCacheModeMask) >>
                             MTLResourceCPUCacheModeShift);
}

- (MTLHazardTrackingMode)hazardTrackingMode
{
    return (MTLHazardTrackingMode)((_resourceOptions & MTLResourceHazardTrackingModeMask) >>
                                   MTLResourceHazardTrackingModeShift);
}

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    @synchronized(self) {
        _label = [label copy];
    }
}

- (void)didModifyRange:(NSRange)range
{
    if (!_zeroCopy && _hostPtr && _bo && _bo->cpu_ptr &&
        range.location < _length && range.length > 0u) {
        const NSUInteger maxLen = _length - range.location;
        const NSUInteger copyLen = (range.length < maxLen) ? range.length : maxLen;
        memcpy(static_cast<uint8_t *>(_bo->cpu_ptr) + _boOffset + range.location,
               static_cast<const uint8_t *>(_hostPtr) + range.location,
               copyLen);
        __asm__ __volatile__("sfence" ::: "memory");
    } else {
        __sync_synchronize();
    }
}

- (uint64_t)ninpiaPurgeIfVolatileOlderThanNs:(uint64_t)nowNs minAgeNs:(uint64_t)minAgeNs
{
    /* Guard against freeing a BO while a command buffer on _execQueue may still reference it. */
    if (_device && _device->_activeCbCount.load(std::memory_order_acquire) > 0u) {
        return 0ull;
    }
    ninpia_bo_t *dropBo = nullptr;
    uint64_t freed = 0ull;
    os_unfair_lock_lock(&_stateLock);
    if (_purgeableState == MTLPurgeableStateVolatile &&
        !(minAgeNs > 0ull && !ninpia_mem_age_expired(nowNs, _volatileSinceNs, minAgeNs)) &&
        _bo && _ownsBo && !_heap && !_zeroCopy && !_slabAlloc.pool) {
        dropBo = _bo;
        freed = dropBo->size;
        _bo = nullptr;
        _purgeableState = MTLPurgeableStateEmpty;
        _volatileSinceNs = 0ull;
    }
    os_unfair_lock_unlock(&_stateLock);
    if (dropBo) {
        if (_device) {
            [_device ninpiaUnregisterVolatileResource:self];
            [_device ninpiaAsyncFreeBo:dropBo holdIOSurface:nullptr];
        } else {
            ninpia_bo_free(nullptr, dropBo);
        }
    }
    return freed;
}

- (uint64_t)ninpiaPurgeIfVolatile
{
    return [self ninpiaPurgeIfVolatileOlderThanNs:0ull minAgeNs:0ull];
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    MTLPurgeableState prev = MTLPurgeableStateNonVolatile;
    ninpia_bo_t *dropBo = nullptr;
    bool regVol = false;
    bool unregVol = false;
    os_unfair_lock_lock(&_stateLock);
    prev = _purgeableState;
    if (state == MTLPurgeableStateKeepCurrent || prev == MTLPurgeableStateEmpty) {
        os_unfair_lock_unlock(&_stateLock);
        return (prev == MTLPurgeableStateEmpty) ? MTLPurgeableStateEmpty : prev;
    }
    if (state == MTLPurgeableStateEmpty) {
        if (_bo && _ownsBo && !_heap && !_zeroCopy && !_slabAlloc.pool) {
            dropBo = _bo;
            _bo = nullptr;
        }
        _purgeableState = MTLPurgeableStateEmpty;
        _volatileSinceNs = 0ull;
        if (prev == MTLPurgeableStateVolatile) {
            unregVol = true;
        }
    } else if (state == MTLPurgeableStateVolatile) {
        _purgeableState = MTLPurgeableStateVolatile;
        _volatileSinceNs = ninpia_uptime_ns();
        if (prev != MTLPurgeableStateVolatile && _ownsBo && !_heap && !_zeroCopy && !_slabAlloc.pool) {
            regVol = true;
        }
    } else if (state == MTLPurgeableStateNonVolatile) {
        _purgeableState = MTLPurgeableStateNonVolatile;
        _volatileSinceNs = 0ull;
        if (prev == MTLPurgeableStateVolatile) {
            unregVol = true;
        }
    }
    os_unfair_lock_unlock(&_stateLock);
    if (regVol && _device) {
        [_device ninpiaRegisterVolatileResource:self];
        [_device ninpiaArmIdleTrimIfNeeded];
    } else if (unregVol && _device) {
        [_device ninpiaUnregisterVolatileResource:self];
    }
    if (dropBo) {
        if (_device) {
            [_device ninpiaAsyncFreeBo:dropBo holdIOSurface:nullptr];
        } else {
            ninpia_bo_free(nullptr, dropBo);
        }
    }
    return prev;
}

- (NSUInteger)allocatedSize
{
    if (_purgeableState == MTLPurgeableStateEmpty && !_bo) {
        return 0u;
    }
    if (_heap) {
        return _length;
    }
    if (_slabAlloc.pool) {
        return static_cast<NSUInteger>(_slabAlloc.size);
    }
    return _bo ? static_cast<NSUInteger>(_bo->size) : 0u;
}

- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (BOOL)isAliasable {
    os_unfair_lock_lock(&_stateLock);
    const BOOL v = _aliasable;
    os_unfair_lock_unlock(&_stateLock);
    return v;
}
- (void)makeAliasable {
    NinpiaMTLHeap *h = nil;
    NSUInteger off = 0u;
    NSUInteger sz = 0u;
    os_unfair_lock_lock(&_stateLock);
    if (_aliasable) {
        os_unfair_lock_unlock(&_stateLock);
        return;
    }
    _aliasable = YES;
    h = _heap;
    off = _heapOffset;
    sz = _heapAllocSize;
    _heapAllocSize = 0u;
    os_unfair_lock_unlock(&_stateLock);
    if (h && sz > 0u) {
        [h ninpiaFreeRange:off size:sz];
    }
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }
- (MTLBufferSparseTier)sparseBufferTier API_AVAILABLE(macos(26.0)) { return MTLBufferSparseTierNone; }
- (BOOL)isComplete { return _device ? [_device ninpiaIsGpuIdle] : YES; }
- (BOOL)isWriteComplete { return [self isComplete]; }
- (void)waitUntilComplete { if (_device) { [_device ninpiaWaitGpuIdle]; } }

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow
{
    id<MTLTexture> tex = [[NinpiaMTLTexture alloc] initWithBuffer:self
                                                        offset:offset
                                                   bytesPerRow:bytesPerRow
                                                    descriptor:descriptor];
    if (!tex && ninpia_diag_level() >= 1) {
        ninpia_diag_log("buffer.newTexture: nil (fmt=%lu type=%lu %lux%lu mip=%lu arr=%lu off=%lu bpr=%lu bufLen=%lu)",
                     (unsigned long)(descriptor ? descriptor.pixelFormat : 0u),
                     (unsigned long)(descriptor ? descriptor.textureType : 0u),
                     (unsigned long)(descriptor ? descriptor.width : 0u),
                     (unsigned long)(descriptor ? descriptor.height : 0u),
                     (unsigned long)(descriptor ? descriptor.mipmapLevelCount : 0u),
                     (unsigned long)(descriptor ? descriptor.arrayLength : 0u),
                     (unsigned long)offset,
                     (unsigned long)bytesPerRow,
                     (unsigned long)_length);
    }
    return tex;
}

- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage
{
    if (!descriptor) {
        return nil;
    }
    const NSUInteger depth = descriptor.depth ? descriptor.depth : 1u;
    const NSUInteger arrLen = descriptor.arrayLength ? descriptor.arrayLength : 1u;
    if (depth != 1u || arrLen != 1u) {
        return nil;
    }
    if (bytesPerImage != 0u) {
        const NSUInteger w = descriptor.width;
        const NSUInteger h = descriptor.height;
        uint32_t bpe = 0u;
        if (w < 1u || h < 1u || !ninpia_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) ||
            bpe == 0u || static_cast<uint64_t>(w) > UINT64_MAX / bpe) {
            return nil;
        }
        const uint64_t minRow = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
        if (static_cast<uint64_t>(bytesPerRow) < minRow ||
            (h > 1u && static_cast<uint64_t>(h - 1u) > (UINT64_MAX - minRow) / bytesPerRow)) {
            return nil;
        }
        const uint64_t needBytes = static_cast<uint64_t>(h - 1u) * static_cast<uint64_t>(bytesPerRow) + minRow;
        if (offset > _length ||
            static_cast<uint64_t>(bytesPerImage) < needBytes ||
            static_cast<uint64_t>(bytesPerImage) > static_cast<uint64_t>(_length - offset)) {
            return nil;
        }
    }
    return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                         offset:(NSUInteger)offset
                                    bytesPerRow:(NSUInteger)bytesPerRow
{
    if (!descriptor) {
        return nil;
    }
    const NSUInteger mipCount = descriptor.mipmapLevelCount ? descriptor.mipmapLevelCount : 1u;
    if (mipCount == 1u &&
        (descriptor.storageMode == MTLStorageModePrivate) == (_storageMode == MTLStorageModePrivate)) {
        id<MTLTexture> t = [self newTextureWithDescriptor:descriptor
                                                   offset:offset
                                              bytesPerRow:bytesPerRow];
        if (t) return t;
    }
    /* CoreAnimation newTiledTextureWithDescriptor: fallback for Private-desc or mipmapped
     * textures uploaded from a Shared/Managed buffer (e.g. 54x54 6 levels, 256x256 9 levels). */
    void *bufBase = [self contents];
    if (!bufBase || !_device || descriptor.textureType != MTLTextureType2D) {
        return nil;
    }
    const NSUInteger w = descriptor.width;
    const NSUInteger h = descriptor.height;
    if (w < 1u || w > kNinpiaMaxTextureDim || h < 1u || h > kNinpiaMaxTextureDim ||
        (descriptor.depth ? descriptor.depth : 1u) != 1u ||
        (descriptor.arrayLength ? descriptor.arrayLength : 1u) != 1u ||
        (descriptor.sampleCount ? descriptor.sampleCount : 1u) != 1u ||
        mipCount < 1u || mipCount > ninpia_max_mips_for_dims(w, h, 1u)) {
        return nil;
    }
    uint32_t bpe = 0u;
    if (!ninpia_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return nil;
    }
    if (bytesPerRow == 0u || (bytesPerRow % bpe) != 0u ||
        (static_cast<uint64_t>(bytesPerRow) / bpe) > kNinpiaMaxTextureDim ||
        static_cast<uint64_t>(w) > UINT64_MAX / bpe) {
        return nil;
    }
    const uint64_t minRow = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
    if (static_cast<uint64_t>(bytesPerRow) < minRow ||
        (h > 1u && static_cast<uint64_t>(h - 1u) > (UINT64_MAX - minRow) / static_cast<uint64_t>(bytesPerRow))) {
        return nil;
    }
    const uint64_t needBytes = static_cast<uint64_t>(h - 1u) * static_cast<uint64_t>(bytesPerRow) + minRow;
    if (offset > _length || needBytes > static_cast<uint64_t>(_length - offset)) {
        return nil;
    }
    MTLTextureDescriptor *cd = [descriptor copy];
    cd.storageMode = MTLStorageModeShared;
    NinpiaMTLTexture *tex = [[NinpiaMTLTexture alloc] initWithDevice:_device
                                                    descriptor:cd
                                                     iosurface:nullptr
                                                         plane:0u];
    if (!tex) {
        return nil;
    }
    [tex replaceRegion:MTLRegionMake2D(0u, 0u, w, h)
           mipmapLevel:0u
             withBytes:(static_cast<const uint8_t *>(bufBase) + offset)
           bytesPerRow:bytesPerRow];
    tex->_parentBuffer = self;
    tex->_bufferOffset = offset;
    tex->_bufferBytesPerRow = bytesPerRow;
    tex->_bufferShadow = (tex->_swizzleMode == 0u && mipCount == 1u) ? YES : NO;
    if (mipCount > 1u) {
        id<MTLCommandQueue> q = [_device ninpiaInternalBlitQueue];
        if (q) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl generateMipmapsForTexture:tex];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }
    return tex;
}

- (IOSurfaceRef)_aneIOSurface { return nullptr; }
- (IOSurfaceRef)iosurface { return nullptr; }
- (unsigned long long)protectionOptions { return 0ull; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

/* ==========================================================================
 * NinpiaIOSurfaceBacking
 * ========================================================================== */
@implementation NinpiaIOSurfaceBacking

- (void)dealloc
{
    NinpiaMTLDevice *dev = _unownedDevice;
    ninpia_bo_t *hostBo = _hostBo;
    ninpia_bo_t *bo = _bo;
    IOSurfaceRef surf = _iosurface;
    _hostBo = nullptr;
    _bo = nullptr;
    _iosurface = nullptr;

    if (dev && !dev->_drainingDealloc) {
        if (bo && _isShadow) {
            const MTLStorageMode mode = _swizzleMode ? MTLStorageModePrivate : MTLStorageModeShared;
            [dev ninpiaRecycleOrFreeBo:bo storageMode:mode timeoutGen:_allocTimeoutGen];
            bo = nullptr;
        }
        if (hostBo || bo) {
            /* Free pinned IOSurface BOs on _reaperQueue BEFORE CFRelease(surf),
             * never blocking WindowServer's main thread inside NinpiaKMD::doBoFree. */
            [dev ninpiaAsyncFreeIOSurfaceBosHost:hostBo bo:bo holdIOSurface:surf];
            return;
        }
        if (surf) {
            CFRelease(surf);
        }
        return;
    }

    ninpia_dev_t *rawDev = dev ? dev->_dev : nullptr;
    if (hostBo) {
        ninpia_bo_free(rawDev, hostBo);
    }
    if (bo) {
        ninpia_bo_free(rawDev, bo);
    }
    if (surf) {
        CFRelease(surf);
    }
}

@end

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
                                                  NSUInteger arrLen)
{
    if (!device || !device->_dev || !desc || !surf || !base ||
        allocSz == 0u || bpe == 0u || !is2D || w == 0u || h == 0u) {
        return nil;
    }
    if (static_cast<uint64_t>(w) > UINT64_MAX / bpe) {
        return nil;
    }
    const uint64_t minRowBytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
    if (bpr < minRowBytes || (bpr % bpe) != 0u || planeOff >= static_cast<uint64_t>(allocSz)) {
        return nil;
    }
    const uint64_t availBytes = static_cast<uint64_t>(allocSz) - planeOff;
    if (minRowBytes > availBytes ||
        (h > 1u && static_cast<uint64_t>(h - 1u) > (availBytes - minRowBytes) / static_cast<uint64_t>(bpr))) {
        return nil;
    }

    const uint64_t needHostBytes =
        (h > 1u) ? (static_cast<uint64_t>(h - 1u) * static_cast<uint64_t>(bpr) + minRowBytes)
                 : minRowBytes;
    const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
    const bool basePageAligned = ((reinterpret_cast<uintptr_t>(base) & 0xFFFu) == 0u);
    const bool pitch256Aligned = ((bpr & 0xFFu) == 0u) && ((planeOff & 0xFFu) == 0u);

    /* Case A: Direct zero-copy import when base is page-aligned and pitch/planeOff are 256B-aligned.
     * Issue #7 fix: drain & synchronously flush _reaperQueue on BOTH ENOMEM and ENOSPC
     * (kIOReturnNoResources when NINPIAN_MAX_BOS=4096 is pressured under rapid IOSurface churn). */
    if (basePageAligned && pitch256Aligned && allocSz <= SIZE_MAX - 4095u) {
        const uint64_t impSpan = (static_cast<uint64_t>(allocSz) + 4095ull) & ~4095ull;
        ninpia_bo_t *bo = nullptr;
        int rc = ninpia_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &bo);
        if (rc == ENOMEM || rc == ENOSPC) {
            [device ninpiaDrainCachesForBoPressure];
            rc = ninpia_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &bo);
        }
        if (rc == 0 && bo) {
            if (static_cast<uint64_t>(h) > static_cast<uint64_t>(NSUIntegerMax) / bpr) {
                ninpia_bo_free(device->_dev, bo);
                return nil;
            }
            NinpiaIOSurfaceBacking *bk = [[NinpiaIOSurfaceBacking alloc] init];
            if (!bk) {
                ninpia_bo_free(device->_dev, bo);
                return nil;
            }
            CFRetain(surf);
            bk->_unownedDevice = device;
            bk->_iosurface = surf;
            bk->_surfId = surfId;
            bk->_plane = plane;
            bk->_width = w;
            bk->_height = h;
            bk->_pixelFormat = desc.pixelFormat;
            bk->_bpe = bpe;
            bk->_surfBasePtr = base;
            bk->_surfAllocSize = allocSz;
            bk->_hostBpr = bpr;
            bk->_hostOff = planeOff;
            bk->_hostSpan = needHostBytes;
            bk->_bo = bo;
            bk->_hostBo = nullptr;
            bk->_gpuVA = ninpia_va_canonical(bo->gpu_va + planeOff);
            bk->_bytesPerRow = bpr;
            bk->_sliceBytes = static_cast<NSUInteger>(static_cast<uint64_t>(bpr) * static_cast<uint64_t>(h));
            bk->_swizzleMode = 0u;
            bk->_epitch = 0u;
            bk->_tileSwizzle = 0u;
            bk->_allocTimeoutGen = tgen;
            bk->_isShadow = NO;
            bk->_shadowSynced = YES;
            bk->_shadowSeed = 0u;
            return bk;
        }
    }

    /* Case B: Odd-pitch or non-256B planeOff shadow backing.
     * Prefer importing host IOSurface pages for GPU b2t/t2b sync over a tiled SW_64KB_R_X shadow BO. */
    ninpia_bo_t *hostBo = nullptr;
    const bool bpeBlitOk = (bpe == 1u || bpe == 2u || bpe == 4u || bpe == 8u || bpe == 16u);
    const bool canHostImport =
        basePageAligned &&
        allocSz <= SIZE_MAX - 4095u &&
        bpr <= UINT32_MAX &&
        (bpr % bpe) == 0u &&
        (planeOff % bpe) == 0u &&
        (planeOff & 3u) == 0u &&
        bpeBlitOk &&
        needHostBytes > 0ull &&
        needHostBytes <= UINT32_MAX &&
        needHostBytes <= availBytes;
    if (canHostImport) {
        const uint64_t impSpan = (static_cast<uint64_t>(allocSz) + 4095ull) & ~4095ull;
        int hrc = ninpia_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &hostBo);
        if (hrc == ENOMEM || hrc == ENOSPC) {
            [device ninpiaDrainCachesForBoPressure];
            hrc = ninpia_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &hostBo);
        }
        if (hrc != 0 || !hostBo) {
            if (hostBo) {
                ninpia_bo_free(device->_dev, hostBo);
                hostBo = nullptr;
            }
        }
    }

    /* Try tiled SW_64KB_R_X VRAM shadow BO when GPU host import succeeded (DCC strictly OFF). */
    ninpia_bo_t *shadowBo = nullptr;
    uint32_t swizzleMode = 0u;
    uint32_t epitch = 0u;
    uint32_t tileSwizzle = 0u;
    NSUInteger shadowBytesPerRow = 0u;
    NSUInteger shadowSliceBytes = 0u;
    uint64_t shadowGpuVA = 0u;

    if (hostBo && is2D && arrLen == 1u && w >= 32u && h >= 32u &&
        w <= UINT32_MAX && h <= UINT32_MAX) {
        const struct phxn_info *info = ninpia_dev_info(device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_color_layout_t clay{};
        if (ninpia_compute_gfx11_color_layout_ex(bpe,
                                              static_cast<uint32_t>(w),
                                              static_cast<uint32_t>(h),
                                              1u,
                                              /*is_rt=*/true,
                                              /*allow_dcc=*/false,
                                              gbAddr,
                                              &clay) == 0 &&
            clay.swizzle_mode != 0u &&
            clay.surf_size > 0ull &&
            clay.surf_size <= UINT64_MAX - 4095ull &&
            clay.surf_alignment >= 256ull) {
            const uint64_t align = (clay.surf_alignment >= 4096ull) ? clay.surf_alignment : 4096ull;
            const uint64_t boSize = (clay.surf_size + 4095ull) & ~4095ull;
            ninpia_bo_t *tiledBo = nullptr;
            const int trc = ninpia_alloc_mtl_bo_for_device(device,
                                                        boSize,
                                                        align,
                                                        MTLStorageModePrivate,
                                                        0u,
                                                        /*needZero=*/false,
                                                        &tiledBo);
            if (trc == 0 && tiledBo) {
                const uint64_t cva = ninpia_va_canonical(tiledBo->gpu_va);
                if ((cva & (clay.surf_alignment - 1ull)) == 0ull &&
                    ((cva >> 8) & clay.tile_swizzle) == 0ull) {
                    shadowBo = tiledBo;
                    swizzleMode = clay.swizzle_mode;
                    epitch = clay.epitch;
                    tileSwizzle = clay.tile_swizzle;
                    shadowBytesPerRow = static_cast<NSUInteger>(
                        static_cast<uint64_t>(clay.pitch_pixels) * static_cast<uint64_t>(bpe));
                    shadowSliceBytes = static_cast<NSUInteger>(clay.slice_size);
                    shadowGpuVA = cva;
                } else {
                    ninpia_bo_free(device->_dev, tiledBo);
                }
            }
        }
    }

    /* Linear shadow fallback (keeps hostBo if available for GPU b2t/t2b sync). */
    if (!shadowBo) {
        if (minRowBytes > UINT64_MAX - 255ull) {
            if (hostBo) ninpia_bo_free(device->_dev, hostBo);
            return nil;
        }
        const uint64_t linShadowBpr = (minRowBytes + 255ull) & ~255ull;
        if (linShadowBpr == 0ull || linShadowBpr > static_cast<uint64_t>(NSUIntegerMax) ||
            static_cast<uint64_t>(h) > (UINT64_MAX - 4095ull) / linShadowBpr) {
            if (hostBo) ninpia_bo_free(device->_dev, hostBo);
            return nil;
        }
        const uint64_t boSize = ((linShadowBpr * static_cast<uint64_t>(h)) + 4095ull) & ~4095ull;
        const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                                   boSize,
                                                   4096ull,
                                                   MTLStorageModeShared,
                                                   NINPIA_BO_CPU_MAP,
                                                   /*needZero=*/false,
                                                   &shadowBo);
        if (rc != 0 || !shadowBo || !shadowBo->cpu_ptr) {
            if (shadowBo) {
                [device ninpiaRecycleOrFreeBo:shadowBo storageMode:MTLStorageModeShared timeoutGen:tgen];
                shadowBo = nullptr;
            }
            if (hostBo) {
                ninpia_bo_free(device->_dev, hostBo);
            }
            return nil;
        }
        shadowBytesPerRow = static_cast<NSUInteger>(linShadowBpr);
        shadowSliceBytes = static_cast<NSUInteger>(linShadowBpr * static_cast<uint64_t>(h));
        shadowGpuVA = ninpia_va_canonical(shadowBo->gpu_va);
    }

    NinpiaIOSurfaceBacking *bk = [[NinpiaIOSurfaceBacking alloc] init];
    if (!bk) {
        if (shadowBo) {
            const MTLStorageMode mode = swizzleMode ? MTLStorageModePrivate : MTLStorageModeShared;
            [device ninpiaRecycleOrFreeBo:shadowBo storageMode:mode timeoutGen:tgen];
        }
        if (hostBo) {
            ninpia_bo_free(device->_dev, hostBo);
        }
        return nil;
    }
    CFRetain(surf);
    bk->_unownedDevice = device;
    bk->_iosurface = surf;
    bk->_surfId = surfId;
    bk->_plane = plane;
    bk->_width = w;
    bk->_height = h;
    bk->_pixelFormat = desc.pixelFormat;
    bk->_bpe = bpe;
    bk->_surfBasePtr = base;
    bk->_surfAllocSize = allocSz;
    bk->_hostBpr = bpr;
    bk->_hostOff = planeOff;
    bk->_hostSpan = needHostBytes;
    bk->_bo = shadowBo;
    bk->_hostBo = hostBo;
    bk->_gpuVA = shadowGpuVA;
    bk->_bytesPerRow = shadowBytesPerRow;
    bk->_sliceBytes = shadowSliceBytes;
    bk->_swizzleMode = swizzleMode;
    bk->_epitch = epitch;
    bk->_tileSwizzle = tileSwizzle;
    bk->_allocTimeoutGen = tgen;
    bk->_isShadow = YES;
    bk->_shadowSynced = NO;
    bk->_shadowSeed = 0u;
    return bk;
}

/* ==========================================================================
 * NinpiaMTLTexture
 * ========================================================================== */
@implementation NinpiaMTLTexture

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     iosurface:(IOSurfaceRef)surf
                         plane:(NSUInteger)plane
{
    self = [super init];
    if (!self) {
        return nil;
    }

    if (!device || !device->_dev || !desc) {
        return nil;
    }

    ninpia_tex_dim_t dim = NINPIA_TEX_DIM_2D;
    NSUInteger w = 0u;
    NSUInteger h = 0u;
    NSUInteger depth = 1u;
    NSUInteger mipCount = 1u;
    NSUInteger arrLen = 1u;
    NSUInteger totalSlices = 1u;
    NSUInteger sampleCnt = 1u;
    if (!ninpia_validate_tex_descriptor(desc, &dim, &w, &h, &depth,
                                     &mipCount, &arrLen, &totalSlices, &sampleCnt)) {
        return nil;
    }

    const bool is2D = (desc.textureType == MTLTextureType2D && arrLen == 1u);
    const bool is2DArray = (desc.textureType == MTLTextureType2DArray &&
                            arrLen >= 1u && arrLen <= kNinpiaMaxArrayLength);
    if (surf != nullptr && (!is2D || depth != 1u || mipCount != 1u || sampleCnt != 1u)) {
        return nil;
    }

    ninpia_ds_format_t dsFmt = NINPIA_DS_FMT_INVALID;
    if (ninpia_mtl_is_depth_stencil_format(desc.pixelFormat, &dsFmt)) {
        const bool isCubeDs = (desc.textureType == MTLTextureTypeCube ||
                               desc.textureType == MTLTextureTypeCubeArray);
        const bool dsTypeOk =
            ((desc.textureType == MTLTextureType2D ||
              desc.textureType == MTLTextureType2DArray ||
              isCubeDs) && sampleCnt == 1u) ||
            (desc.textureType == MTLTextureType2DMultisample &&
             (sampleCnt == 1u || sampleCnt == 2u || sampleCnt == 4u || sampleCnt == 8u) &&
             mipCount == 1u);
        if (surf != nullptr || !dsTypeOk || depth != 1u) {
            return nil;
        }
        const struct phxn_info *info = ninpia_dev_info(device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        static int s_htileDisabled = -1;
        if (s_htileDisabled < 0) {
            const char *ev = getenv("NINPIA_NO_HTILE");
            s_htileDisabled = (ev && ev[0] == '1') ? 1 : 0;
        }
        ninpia_htile_elig_t helig{};
        helig.disabled = (s_htileDisabled != 0);
        helig.is_memoryless = (desc.storageMode == MTLStorageModeMemoryless);
        helig.is_private = (desc.storageMode == MTLStorageModePrivate);
        helig.has_render_target = ((desc.usage & MTLTextureUsageRenderTarget) != 0u);
        helig.has_shader_read = ((desc.usage & MTLTextureUsageShaderRead) != 0u);
        helig.has_shader_write = ((desc.usage & MTLTextureUsageShaderWrite) != 0u);
        helig.has_pixel_fmt_view = ((desc.usage & MTLTextureUsagePixelFormatView) != 0u);
        helig.usage_is_unknown = (desc.usage == MTLTextureUsageUnknown);
        helig.is_heap_backed = false;
        helig.is_2d_or_msaa = (desc.textureType == MTLTextureType2D ||
                               desc.textureType == MTLTextureType2DMultisample);
        helig.fmt_supported = (dsFmt == NINPIA_DS_FMT_D32_FLOAT ||
                               dsFmt == NINPIA_DS_FMT_D16_UNORM ||
                               dsFmt == NINPIA_DS_FMT_D32_FLOAT_S8_UINT);
        helig.width = static_cast<uint32_t>(w);
        helig.height = static_cast<uint32_t>(h);
        helig.mip_levels = static_cast<uint32_t>(mipCount);
        helig.array_layers = static_cast<uint32_t>(totalSlices);
        helig.samples = static_cast<uint32_t>(sampleCnt);
        const bool wantHtile = ninpia_htile_is_eligible(&helig);

        ninpia_ds_layout_t lay{};
        if (ninpia_compute_gfx11_ds_layout_v3(dsFmt,
                                           static_cast<uint32_t>(w),
                                           static_cast<uint32_t>(h),
                                           static_cast<uint32_t>(totalSlices),
                                           static_cast<uint32_t>(mipCount),
                                           static_cast<uint32_t>(sampleCnt),
                                           isCubeDs,
                                           wantHtile,
                                           gbAddr,
                                           &lay) != 0 ||
            lay.total_size == 0ull) {
            return nil;
        }
        const uint64_t align = lay.alignment > 4096ull ? lay.alignment : 4096ull;
        const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
        const bool isGpuOnlyDs = ninpia_storage_is_gpu_only(desc.storageMode);
        bool dsFromSlab = false;
        uint64_t dsBaseGpuVa = 0ull;
        /* v75: Sub-allocate <=512 KiB Private/Memoryless Depth/Stencil tiles from
         * _privateSlabPool (zero kernel bo_alloc / GPUVM map / TLB flush on Chrome tiles). */
        if (isGpuOnlyDs && device->_slabPoolsInit &&
            lay.total_size <= kNinpiaSlabMaxAlloc && align <= kNinpiaSlabMaxAlloc) {
            ninpia_slab_alloc_t sa{};
            if (ninpia_slab_alloc(&device->_privateSlabPool, lay.total_size, align, &sa) == 0) {
                const uint64_t sva = ninpia_va_canonical(sa.gpu_va);
                if ((sva & (align - 1ull)) == 0ull) {
                    _bo = sa.bo;
                    _boOffset = static_cast<NSUInteger>(sa.offset);
                    _slabAlloc = sa;
                    _ownsBo = NO;
                    dsBaseGpuVa = sva;
                    dsFromSlab = true;
                } else {
                    ninpia_slab_free(&sa, false);
                }
            }
        }
        if (!dsFromSlab) {
            const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                                       lay.total_size,
                                                       align,
                                                       desc.storageMode,
                                                       0u,
                                                       /*needZero=*/false,
                                                       &_bo);
            if (rc != 0 || !_bo || (!isGpuOnlyDs && !_bo->cpu_ptr)) {
                if (_bo) {
                    [device ninpiaRecycleOrFreeBo:_bo storageMode:desc.storageMode timeoutGen:tgen];
                    _bo = nullptr;
                }
                return nil;
            }
            _boOffset = 0u;
            _ownsBo = YES;
            dsBaseGpuVa = ninpia_va_canonical(_bo->gpu_va);
        }

        _device = device;
        _resId = [device ninpiaAllocResId];
        _pixelFormat = desc.pixelFormat;
        _textureType = desc.textureType;
        _width = w;
        _height = h;
        _depth = 1u;
        _mipmapLevelCount = mipCount;
        _arrayLength = arrLen;
        _sampleCount = sampleCnt;
        _parentRelativeLevel = 0u;
        _baseMipLevel = 0u;
        _baseArraySlice = 0u;
        _rootWidth = w;
        _rootHeight = h;
        _rootDepth = 1u;
        _rootMipmapLevelCount = mipCount;
        _rootArrayLength = arrLen;
        _bpe = (dsFmt == NINPIA_DS_FMT_S8_UINT) ? 1u :
               (dsFmt == NINPIA_DS_FMT_D16_UNORM) ? 2u : 4u;
        _bytesPerRow = 0u;
        _sliceBytes = static_cast<NSUInteger>(lay.z_slice_size ? lay.z_slice_size : lay.s_slice_size);
        _usage = desc.usage;
        _resourceOptions = desc.resourceOptions;
        _storageMode = desc.storageMode;
        _swizzle = ninpia_swizzle_from_desc(desc);
        ninpia_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
        _purgeableState = MTLPurgeableStateNonVolatile;
        _heapAllocSize = 0u;
        _aliasable = NO;
        _allocTimeoutGen = tgen;
        _renderable = YES;
        _sampleable = YES;
        _isDepthStencil = YES;
        _isStencilView = (dsFmt == NINPIA_DS_FMT_S8_UINT) ? YES : NO;
        _dsLayout = lay;
        _swizzleMode = lay.z_format ? lay.z_swizzle_mode : lay.s_swizzle_mode;
        _epitch = lay.z_format ? lay.z_epitch : lay.s_epitch;
        _gpuVA = dsBaseGpuVa;
        _zGpuVA = lay.z_format ? ninpia_va_canonical(dsBaseGpuVa + lay.z_offset) : 0ull;
        _sGpuVA = lay.s_format ? ninpia_va_canonical(dsBaseGpuVa + lay.s_offset) : 0ull;
        _htileEnabled = (lay.htile_enabled && lay.htile_size > 0ull) ? YES : NO;
        _htileVA = _htileEnabled ? ninpia_va_canonical(dsBaseGpuVa + lay.htile_offset) : 0ull;
        _htileSize = _htileEnabled ? lay.htile_size : 0ull;
        _htileInitialized = NO;
        _lastClearDepth = 1.0f;
        return self;
    }

    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!ninpia_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) || bpe == 0u) {
        return nil;
    }

    _device = device;
    _resId = [device ninpiaAllocResId];
    _pixelFormat = desc.pixelFormat;
    _textureType = desc.textureType;
    _width = w;
    _height = h;
    _depth = depth;
    _mipmapLevelCount = mipCount;
    _arrayLength = arrLen;
    _sampleCount = sampleCnt;
    _parentRelativeLevel = 0u;
    _baseMipLevel = 0u;
    _baseArraySlice = 0u;
    _rootWidth = w;
    _rootHeight = h;
    _rootDepth = depth;
    _rootMipmapLevelCount = mipCount;
    _rootArrayLength = arrLen;
    _viewByteOffset = 0u;
    _bpe = bpe;
    _usage = desc.usage;
    _resourceOptions = desc.resourceOptions;
    _storageMode = desc.storageMode;
    _swizzle = ninpia_swizzle_from_desc(desc);
    _isFramebufferOnly = ([desc respondsToSelector:sel_registerName("framebufferOnly")] &&
                          ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("framebufferOnly")))
                             ? YES : NO;
    _isDrawable = ([desc respondsToSelector:sel_registerName("isDrawable")] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("isDrawable")))
                      ? YES : NO;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    const bool isBC = ninpia_mtl_is_bc_format(desc.pixelFormat);
    _isBC = isBC ? YES : NO;

    if (surf != nullptr) {
        if (!is2D || isBC) {
            return nil;
        }
        const size_t planeCount = IOSurfaceGetPlaneCount(surf);
        if (planeCount == 0u) {
            if (plane != 0u) {
                return nil;
            }
        } else if (plane >= planeCount) {
            return nil;
        }

        if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            return nil;
        }
        const uint32_t surfId = IOSurfaceGetID(surf);
        void *base = IOSurfaceGetBaseAddress(surf);
        const size_t allocSz = IOSurfaceGetAllocSize(surf);
        void *planeBase = (planeCount > 0u) ? IOSurfaceGetBaseAddressOfPlane(surf, plane) : base;
        const size_t bpr = (planeCount > 0u) ? IOSurfaceGetBytesPerRowOfPlane(surf, plane)
                                             : IOSurfaceGetBytesPerRow(surf);
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);

        if (!base || !planeBase ||
            reinterpret_cast<uintptr_t>(planeBase) < reinterpret_cast<uintptr_t>(base) ||
            allocSz == 0u) {
            return nil;
        }
        const uint64_t planeOff =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(planeBase) -
                                  reinterpret_cast<uintptr_t>(base));
        NinpiaIOSurfaceBacking *bk = ninpia_create_iosurface_backing(
            device, desc, surf, plane, surfId, base, allocSz, bpr, planeOff,
            bpe, is2D, w, h, arrLen);
        if (!bk) {
            return nil;
        }
        return [self initWithDevice:device descriptor:desc ioBacking:bk];
    } else {
        const struct phxn_info *info = ninpia_dev_info(device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
        const bool isRt = (desc.usage & MTLTextureUsageRenderTarget) != 0u;
        const bool isLegacyColor = !isBC &&
            ((is2D && arrLen == 1u && mipCount == 1u && sampleCnt == 1u) ||
             (is2DArray && mipCount == 1u && sampleCnt == 1u));

        const bool isGpuOnlyColor = ninpia_storage_is_gpu_only(desc.storageMode);
        if (!isLegacyColor) {
            /* v75: Support MTLStorageModeMemoryless on 4x MSAA / render-target textures
             * backed by zero-CPU-map Private GPU pools (Apple Metal 3 / Chromium Graphite). */
            if (desc.storageMode == MTLStorageModeMemoryless && isBC) {
                return nil;
            }
            ninpia_color_layout_v2_t v2{};
            const int layRc = isBC
                ? ninpia_compute_gfx11_bc_layout_v2(bpe,
                                                 dim,
                                                 static_cast<uint32_t>(w),
                                                 static_cast<uint32_t>(h),
                                                 static_cast<uint32_t>(depth),
                                                 static_cast<uint32_t>(totalSlices),
                                                 static_cast<uint32_t>(mipCount),
                                                 gbAddr,
                                                 &v2)
                : ninpia_compute_gfx11_color_layout_v2(bpe,
                                                    dim,
                                                    static_cast<uint32_t>(w),
                                                    static_cast<uint32_t>(h),
                                                    static_cast<uint32_t>(depth),
                                                    static_cast<uint32_t>(totalSlices),
                                                    static_cast<uint32_t>(mipCount),
                                                    static_cast<uint32_t>(sampleCnt),
                                                    isRt,
                                                    /*allow_dcc=*/false,
                                                    gbAddr,
                                                    &v2);
            if (layRc != 0 ||
                v2.surf_size == 0ull ||
                v2.surf_size > UINT64_MAX - 4095ull ||
                v2.surf_alignment < 256ull ||
                (v2.surf_alignment & (v2.surf_alignment - 1ull)) != 0ull) {
                return nil;
            }
            if (ninpia_dim_requires_tiled(dim) && v2.swizzle_mode == 0u) {
                return nil;
            }
            if (device->_slabPoolsInit && v2.surf_size <= kNinpiaSlabMaxAlloc) {
                const uint64_t slabAlign = v2.swizzle_mode
                    ? ((v2.surf_alignment >= 65536ull) ? v2.surf_alignment : 65536ull)
                    : ((v2.surf_alignment >= kNinpiaSlabMinAlign) ? v2.surf_alignment : kNinpiaSlabMinAlign);
                if (slabAlign <= kNinpiaSlabMaxAlloc) {
                    ninpia_slab_pool_t *pool = isGpuOnlyColor
                        ? &device->_privateSlabPool : &device->_sharedSlabPool;
                    ninpia_slab_alloc_t sa{};
                    if (ninpia_slab_alloc(pool, v2.surf_size, slabAlign, &sa) == 0) {
                        const uint64_t cva = ninpia_va_canonical(sa.gpu_va);
                        const bool cpuOk = isGpuOnlyColor || (sa.cpu_ptr != nullptr);
                        if (cpuOk &&
                            (cva & (slabAlign - 1ull)) == 0ull &&
                            ((cva >> 8) & v2.tile_swizzle) == 0ull) {
                            _bo = sa.bo;
                            _boOffset = static_cast<NSUInteger>(sa.offset);
                            _slabAlloc = sa;
                            _heapAllocSize = 0u;
                            _ownsBo = NO;
                            _aliasable = NO;
                            _allocTimeoutGen = tgen;
                            _colorLayout = v2;
                            _hasColorLayout = YES;
                            _swizzleMode = v2.swizzle_mode;
                            _epitch = v2.epitch;
                            _tileSwizzle = v2.tile_swizzle;
                            _sliceBytes = static_cast<NSUInteger>(v2.slice_size);
                            _bytesPerRow = static_cast<NSUInteger>(
                                static_cast<uint64_t>(v2.pitch_pixels) * static_cast<uint64_t>(bpe));
                            _gpuVA = cva;
                            return self;
                        }
                        ninpia_slab_free(&sa, false);
                    }
                }
            }
            const uint64_t align = (v2.surf_alignment >= 4096ull) ? v2.surf_alignment : 4096ull;
            const uint64_t boSize = (v2.surf_size + 4095ull) & ~4095ull;
            ninpia_bo_t *v2Bo = nullptr;
            const int vrc = ninpia_alloc_mtl_bo_for_device(device,
                                                        boSize,
                                                        align,
                                                        desc.storageMode,
                                                        0u,
                                                        /*needZero=*/false,
                                                        &v2Bo);
            if (vrc != 0 || !v2Bo) {
                return nil;
            }
            const uint64_t cva = ninpia_va_canonical(v2Bo->gpu_va);
            const bool cpuOk = isGpuOnlyColor || (v2Bo->cpu_ptr != nullptr);
            if (!cpuOk ||
                (cva & (align - 1ull)) != 0ull ||
                ((cva >> 8) & v2.tile_swizzle) != 0ull) {
                ninpia_bo_free(device->_dev, v2Bo);
                return nil;
            }
            _bo = v2Bo;
            _boOffset = 0u;
            _heapAllocSize = 0u;
            _ownsBo = YES;
            _aliasable = NO;
            _allocTimeoutGen = tgen;
            _colorLayout = v2;
            _hasColorLayout = YES;
            _swizzleMode = v2.swizzle_mode;
            _epitch = v2.epitch;
            _tileSwizzle = v2.tile_swizzle;
            _sliceBytes = static_cast<NSUInteger>(v2.slice_size);
            _bytesPerRow = static_cast<NSUInteger>(
                static_cast<uint64_t>(v2.pitch_pixels) * static_cast<uint64_t>(bpe));
            _gpuVA = cva;
            return self;
        }

        const bool tryTiled = is2D && (arrLen == 1u) &&
                              (w >= 32u) && (h >= 32u);
        const bool allowDcc =
            tryTiled && isRt &&
            (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(bpe) >= kNinpiaSlabMaxAlloc) &&
            ((desc.usage & MTLTextureUsageShaderWrite) == 0u) &&
            ((desc.usage & MTLTextureUsagePixelFormatView) == 0u) &&
            ninpia_dcc_format_supported(desc.pixelFormat);
        bool useTiled = false;
        if (tryTiled) {
            for (int dccPass = allowDcc ? 1 : 0; dccPass >= 0 && !useTiled; --dccPass) {
                ninpia_color_layout_t clay{};
                if (ninpia_compute_gfx11_color_layout_ex(bpe,
                                                      static_cast<uint32_t>(w),
                                                      static_cast<uint32_t>(h),
                                                      1u,
                                                      isRt,
                                                      dccPass != 0,
                                                      gbAddr,
                                                      &clay) != 0 ||
                    clay.swizzle_mode == 0u ||
                    clay.surf_size == 0ull ||
                    clay.surf_alignment < 256ull) {
                    continue;
                }
                if (clay.surf_size > UINT64_MAX - 4095ull) {
                    continue;
                }
                if (!clay.dcc_enabled && device->_slabPoolsInit && clay.surf_size <= kNinpiaSlabMaxAlloc) {
                    const uint64_t slabAlign = (clay.surf_alignment >= 65536ull)
                        ? clay.surf_alignment : 65536ull;
                    if (slabAlign <= kNinpiaSlabMaxAlloc) {
                        ninpia_slab_pool_t *pool = isGpuOnlyColor
                            ? &device->_privateSlabPool : &device->_sharedSlabPool;
                        ninpia_slab_alloc_t sa{};
                        if (ninpia_slab_alloc(pool, clay.surf_size, slabAlign, &sa) == 0) {
                            const uint64_t cva = ninpia_va_canonical(sa.gpu_va);
                            const bool cpuOk = isGpuOnlyColor || (sa.cpu_ptr != nullptr);
                            if (cpuOk &&
                                (cva & (clay.surf_alignment - 1ull)) == 0ull &&
                                ((cva >> 8) & clay.tile_swizzle) == 0ull) {
                                _bo = sa.bo;
                                _boOffset = static_cast<NSUInteger>(sa.offset);
                                _slabAlloc = sa;
                                _heapAllocSize = 0u;
                                _ownsBo = NO;
                                _aliasable = NO;
                                _allocTimeoutGen = tgen;
                                _swizzleMode = clay.swizzle_mode;
                                _epitch = clay.epitch;
                                _tileSwizzle = clay.tile_swizzle;
                                _bytesPerRow = static_cast<NSUInteger>(
                                    static_cast<uint64_t>(clay.pitch_pixels) * static_cast<uint64_t>(bpe));
                                _sliceBytes = static_cast<NSUInteger>(clay.slice_size);
                                _gpuVA = cva;
                                useTiled = true;
                                break;
                            }
                            ninpia_slab_free(&sa, false);
                        }
                    }
                }
                uint64_t align = (clay.surf_alignment >= 4096ull) ? clay.surf_alignment : 4096ull;
                if (clay.dcc_enabled && clay.dcc_alignment > align) {
                    align = clay.dcc_alignment;
                }
                const uint64_t boSize = (clay.surf_size + 4095ull) & ~4095ull;
                ninpia_bo_t *tiledBo = nullptr;
                const bool isPrivateMode = isGpuOnlyColor;
                const bool dccNeedsCpuMap = ninpia_mem_dcc_needs_cpu_map(isPrivateMode, clay.dcc_enabled);
                const bool privateDccZero = isPrivateMode && clay.dcc_enabled && !dccNeedsCpuMap;
                static const bool sAllowPrivateDccCache = []() {
                    const char *e = getenv("NINPIA_NO_PRIVATE_DCC_CACHE");
                    return !(e && e[0] == '1' && e[1] == '\0');
                }();
                const bool allowGpuDccClear = privateDccZero && sAllowPrivateDccCache;
                const uint32_t allocFlags =
                    (dccNeedsCpuMap ? NINPIA_BO_CPU_MAP : 0u) |
                    (allowGpuDccClear ? NINPIA_BO_GPU_ZERO_OK : 0u);
                const int trc = ninpia_alloc_mtl_bo_for_device(device,
                                                            boSize,
                                                            align,
                                                            desc.storageMode,
                                                            allocFlags,
                                                            /*needZero=*/privateDccZero,
                                                            &tiledBo);
                if (trc != 0 || !tiledBo) {
                    continue;
                }
                const uint64_t cva = ninpia_va_canonical(tiledBo->gpu_va);
                const bool cpuOk = isPrivateMode || (tiledBo->cpu_ptr != nullptr);
                const bool dccAlreadyZero = ((tiledBo->placed_bits & NINPIAN_PLACED_ZEROED) != 0u);
                bool dccOk = true;
                if (clay.dcc_enabled) {
                    dccOk = (dccAlreadyZero || tiledBo->cpu_ptr != nullptr || allowGpuDccClear) &&
                            (clay.dcc_size > 0ull) &&
                            ((clay.dcc_size & 3ull) == 0ull) &&
                            ((clay.dcc_offset & 3ull) == 0ull) &&
                            (clay.dcc_offset <= tiledBo->size) &&
                            (clay.dcc_size <= tiledBo->size - clay.dcc_offset) &&
                            (clay.dcc_alignment >= 256ull) &&
                            ((clay.dcc_alignment & (clay.dcc_alignment - 1ull)) == 0ull) &&
                            (cva <= UINT64_MAX - clay.dcc_offset) &&
                            (((cva + clay.dcc_offset) & (clay.dcc_alignment - 1ull)) == 0ull);
                }
                if (cpuOk && dccOk &&
                    (cva & (clay.surf_alignment - 1ull)) == 0ull &&
                    ((cva >> 8) & clay.tile_swizzle) == 0ull) {
                    bool needGpuDccClear = false;
                    if (clay.dcc_enabled) {
                        if (!dccAlreadyZero) {
                            if (tiledBo->cpu_ptr != nullptr) {
                                memset(static_cast<uint8_t *>(tiledBo->cpu_ptr) + clay.dcc_offset,
                                       0,
                                       static_cast<size_t>(clay.dcc_size));
                                __asm__ __volatile__("sfence" ::: "memory");
                            } else {
                                needGpuDccClear = true;
                            }
                        }
                        _dccEnabled = YES;
                        _dccMetaVA = ninpia_va_canonical(cva + clay.dcc_offset);
                        _dccMetaSize = clay.dcc_size;
                        _dccMetaAlign = clay.dcc_alignment;
                        _dccPipeAligned = clay.dcc_pipe_aligned;
                        _dccIndep64B = clay.dcc_independent_64b;
                        _dccIndep128B = clay.dcc_independent_128b;
                        _dccMaxCompBlock = clay.dcc_max_comp_block;
                    }
                    _bo = tiledBo;
                    _boOffset = 0u;
                    _heapAllocSize = 0u;
                    _ownsBo = YES;
                    _aliasable = NO;
                    _allocTimeoutGen = tgen;
                    _swizzleMode = clay.swizzle_mode;
                    _epitch = clay.epitch;
                    _tileSwizzle = clay.tile_swizzle;
                    _bytesPerRow = static_cast<NSUInteger>(
                        static_cast<uint64_t>(clay.pitch_pixels) * static_cast<uint64_t>(bpe));
                    _sliceBytes = static_cast<NSUInteger>(clay.slice_size);
                    _gpuVA = cva;
                    if (needGpuDccClear) {
                        [device ninpiaRegisterPendingDccClear:self];
                    }
                    useTiled = true;
                } else {
                    ninpia_bo_free(device->_dev, tiledBo);
                }
            }
        }
        if (!useTiled) {
            const uint64_t rowRaw = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
            if (rowRaw > UINT64_MAX - 255ull) {
                return nil;
            }
            const uint64_t bpr = (rowRaw + 255ull) & ~255ull;
            if (bpr == 0ull || bpr > static_cast<uint64_t>(NSUIntegerMax)) {
                return nil;
            }
            if (static_cast<uint64_t>(h) > UINT64_MAX / bpr) {
                return nil;
            }
            const uint64_t sliceBytes = bpr * static_cast<uint64_t>(h);
            if (sliceBytes == 0ull || sliceBytes > static_cast<uint64_t>(NSUIntegerMax) ||
                static_cast<uint64_t>(arrLen) > (UINT64_MAX - 4095ull) / sliceBytes) {
                return nil;
            }
            const uint64_t totalBytes = sliceBytes * static_cast<uint64_t>(arrLen);
            if (device->_slabPoolsInit && totalBytes <= kNinpiaSlabMaxAlloc) {
                ninpia_slab_pool_t *pool = isGpuOnlyColor
                    ? &device->_privateSlabPool : &device->_sharedSlabPool;
                ninpia_slab_alloc_t sa{};
                if (ninpia_slab_alloc(pool, totalBytes, kNinpiaSlabMinAlign, &sa) == 0) {
                    const bool cpuOk = isGpuOnlyColor || (sa.cpu_ptr != nullptr);
                    if (cpuOk) {
                        _bo = sa.bo;
                        _boOffset = static_cast<NSUInteger>(sa.offset);
                        _slabAlloc = sa;
                        _heapAllocSize = 0u;
                        _ownsBo = NO;
                        _aliasable = NO;
                        _allocTimeoutGen = tgen;
                        _bytesPerRow = static_cast<NSUInteger>(bpr);
                        _sliceBytes = static_cast<NSUInteger>(sliceBytes);
                        _gpuVA = ninpia_va_canonical(sa.gpu_va);
                        return self;
                    }
                    ninpia_slab_free(&sa, false);
                }
            }
            const uint64_t boSize = (totalBytes + 4095ull) & ~4095ull;

            const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                                       boSize,
                                                       4096ull,
                                                       desc.storageMode,
                                                       0u,
                                                       /*needZero=*/false,
                                                       &_bo);
            if (rc != 0 || !_bo || (!isGpuOnlyColor && !_bo->cpu_ptr)) {
                if (_bo) {
                    [device ninpiaRecycleOrFreeBo:_bo storageMode:desc.storageMode timeoutGen:tgen];
                    _bo = nullptr;
                }
                return nil;
            }

            _boOffset = 0u;
            _heapAllocSize = 0u;
            _ownsBo = YES;
            _aliasable = NO;
            _allocTimeoutGen = tgen;
            _bytesPerRow = static_cast<NSUInteger>(bpr);
            _sliceBytes = static_cast<NSUInteger>(sliceBytes);
            _gpuVA = ninpia_va_canonical(_bo->gpu_va);
        }
    }

    return self;
}

- (instancetype)initWithHeap:(NinpiaMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(ninpia_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                  descriptor:(MTLTextureDescriptor *)desc
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!heap || !bo || !heap->_device || !desc) {
        return nil;
    }
    ninpia_tex_dim_t dim = NINPIA_TEX_DIM_2D;
    NSUInteger w = 0u;
    NSUInteger h = 0u;
    NSUInteger depth = 1u;
    NSUInteger mipCount = 1u;
    NSUInteger arrLen = 1u;
    NSUInteger totalSlices = 1u;
    NSUInteger sampleCnt = 1u;
    if (!ninpia_validate_tex_descriptor(desc, &dim, &w, &h, &depth,
                                     &mipCount, &arrLen, &totalSlices, &sampleCnt)) {
        return nil;
    }
    const bool is2D = (desc.textureType == MTLTextureType2D && arrLen == 1u);
    const bool is2DArray = (desc.textureType == MTLTextureType2DArray &&
                            arrLen >= 1u && arrLen <= kNinpiaMaxArrayLength);

    ninpia_ds_format_t dsFmt = NINPIA_DS_FMT_INVALID;
    if (ninpia_mtl_is_depth_stencil_format(desc.pixelFormat, &dsFmt)) {
        const bool isCubeDs = (desc.textureType == MTLTextureTypeCube ||
                               desc.textureType == MTLTextureTypeCubeArray);
        const bool dsTypeOk =
            ((desc.textureType == MTLTextureType2D ||
              desc.textureType == MTLTextureType2DArray ||
              isCubeDs) && sampleCnt == 1u) ||
            (desc.textureType == MTLTextureType2DMultisample &&
             (sampleCnt == 1u || sampleCnt == 2u || sampleCnt == 4u || sampleCnt == 8u) &&
             mipCount == 1u);
        if (!dsTypeOk || depth != 1u) {
            return nil;
        }
        const struct phxn_info *info = ninpia_dev_info(heap->_device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_ds_layout_t lay{};
        if (ninpia_compute_gfx11_ds_layout_v2(dsFmt,
                                           static_cast<uint32_t>(w),
                                           static_cast<uint32_t>(h),
                                           static_cast<uint32_t>(totalSlices),
                                           static_cast<uint32_t>(mipCount),
                                           static_cast<uint32_t>(sampleCnt),
                                           isCubeDs,
                                           gbAddr,
                                           &lay) != 0 ||
            lay.total_size == 0ull ||
            boOffset > bo->size ||
            lay.total_size > bo->size - boOffset ||
            heapOffset > heap->_size ||
            lay.total_size > heap->_size - heapOffset) {
            return nil;
        }
        const uint64_t baseVa = ninpia_va_canonical(bo->gpu_va + boOffset);
        if ((baseVa & (lay.alignment - 1ull)) != 0ull) {
            return nil;
        }
        _device = heap->_device;
        _heap = heap;
        _heapOffset = heapOffset;
        _bo = bo;
        _boOffset = boOffset;
        _heapAllocSize = allocSize;
        _ownsBo = ownsBo;
        _aliasable = NO;
        _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
        _resId = [_device ninpiaAllocResId];
        _pixelFormat = desc.pixelFormat;
        _textureType = desc.textureType;
        _width = w;
        _height = h;
        _depth = 1u;
        _mipmapLevelCount = mipCount;
        _arrayLength = arrLen;
        _sampleCount = sampleCnt;
        _parentRelativeLevel = 0u;
        _baseMipLevel = 0u;
        _baseArraySlice = 0u;
        _rootWidth = w;
        _rootHeight = h;
        _rootDepth = 1u;
        _rootMipmapLevelCount = mipCount;
        _rootArrayLength = arrLen;
        _bpe = (dsFmt == NINPIA_DS_FMT_S8_UINT) ? 1u :
               (dsFmt == NINPIA_DS_FMT_D16_UNORM) ? 2u : 4u;
        _bytesPerRow = 0u;
        _sliceBytes = static_cast<NSUInteger>(lay.z_slice_size ? lay.z_slice_size : lay.s_slice_size);
        _usage = desc.usage;
        _resourceOptions = desc.resourceOptions;
        _storageMode = desc.storageMode;
        _swizzle = ninpia_swizzle_from_desc(desc);
        ninpia_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
        _purgeableState = MTLPurgeableStateNonVolatile;
        _renderable = YES;
        _sampleable = YES;
        _isDepthStencil = YES;
        _isStencilView = (dsFmt == NINPIA_DS_FMT_S8_UINT) ? YES : NO;
        _dsLayout = lay;
        _swizzleMode = lay.z_format ? lay.z_swizzle_mode : lay.s_swizzle_mode;
        _epitch = lay.z_format ? lay.z_epitch : lay.s_epitch;
        _gpuVA = baseVa;
        _zGpuVA = lay.z_format ? ninpia_va_canonical(_gpuVA + lay.z_offset) : 0ull;
        _sGpuVA = lay.s_format ? ninpia_va_canonical(_gpuVA + lay.s_offset) : 0ull;
        return self;
    }

    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!ninpia_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) || bpe == 0u) {
        return nil;
    }
    const bool isBC = ninpia_mtl_is_bc_format(desc.pixelFormat);
    const bool isLegacyColor = !isBC &&
        ((is2D && arrLen == 1u && mipCount == 1u && sampleCnt == 1u) ||
         (is2DArray && mipCount == 1u && sampleCnt == 1u));
    if (!isLegacyColor) {
        if (desc.storageMode == MTLStorageModeMemoryless ||
            (desc.storageMode != MTLStorageModePrivate && !bo->cpu_ptr)) {
            return nil;
        }
        const struct phxn_info *info = ninpia_dev_info(heap->_device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        const bool isRt = (desc.usage & MTLTextureUsageRenderTarget) != 0u;
        ninpia_color_layout_v2_t v2{};
        const int layRc = isBC
            ? ninpia_compute_gfx11_bc_layout_v2(bpe,
                                             dim,
                                             static_cast<uint32_t>(w),
                                             static_cast<uint32_t>(h),
                                             static_cast<uint32_t>(depth),
                                             static_cast<uint32_t>(totalSlices),
                                             static_cast<uint32_t>(mipCount),
                                             gbAddr,
                                             &v2)
            : ninpia_compute_gfx11_color_layout_v2(bpe,
                                                dim,
                                                static_cast<uint32_t>(w),
                                                static_cast<uint32_t>(h),
                                                static_cast<uint32_t>(depth),
                                                static_cast<uint32_t>(totalSlices),
                                                static_cast<uint32_t>(mipCount),
                                                static_cast<uint32_t>(sampleCnt),
                                                isRt,
                                                /*allow_dcc=*/false,
                                                gbAddr,
                                                &v2);
        if (layRc != 0 ||
            v2.surf_size == 0ull ||
            v2.surf_alignment < 256ull ||
            (v2.surf_alignment & (v2.surf_alignment - 1ull)) != 0ull) {
            return nil;
        }
        if (ninpia_dim_requires_tiled(dim) && v2.swizzle_mode == 0u) {
            return nil;
        }
        const uint64_t align = (v2.surf_alignment >= 4096ull) ? v2.surf_alignment : 4096ull;
        if (boOffset > bo->size ||
            v2.surf_size > bo->size - boOffset ||
            heapOffset > heap->_size ||
            v2.surf_size > heap->_size - heapOffset) {
            return nil;
        }
        const uint64_t cva = ninpia_va_canonical(bo->gpu_va + boOffset);
        if ((cva & (align - 1ull)) != 0ull ||
            ((cva >> 8) & v2.tile_swizzle) != 0ull) {
            return nil;
        }
        _device = heap->_device;
        _heap = heap;
        _heapOffset = heapOffset;
        _bo = bo;
        _boOffset = boOffset;
        _heapAllocSize = allocSize;
        _ownsBo = ownsBo;
        _aliasable = NO;
        _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
        _resId = [_device ninpiaAllocResId];
        _pixelFormat = desc.pixelFormat;
        _textureType = desc.textureType;
        _width = w;
        _height = h;
        _depth = depth;
        _mipmapLevelCount = mipCount;
        _arrayLength = arrLen;
        _sampleCount = sampleCnt;
        _parentRelativeLevel = 0u;
        _baseMipLevel = 0u;
        _baseArraySlice = 0u;
        _rootWidth = w;
        _rootHeight = h;
        _rootDepth = depth;
        _rootMipmapLevelCount = mipCount;
        _rootArrayLength = arrLen;
        _bpe = bpe;
        _bytesPerRow = static_cast<NSUInteger>(
            static_cast<uint64_t>(v2.pitch_pixels) * static_cast<uint64_t>(bpe));
        _sliceBytes = static_cast<NSUInteger>(v2.slice_size);
        _viewByteOffset = 0u;
        _usage = desc.usage;
        _resourceOptions = desc.resourceOptions;
        _storageMode = desc.storageMode;
        _swizzle = ninpia_swizzle_from_desc(desc);
        ninpia_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
        _purgeableState = MTLPurgeableStateNonVolatile;
        _sampleable = sampleable ? YES : NO;
        _renderable = renderable ? YES : NO;
        _isBC = isBC ? YES : NO;
        _colorLayout = v2;
        _hasColorLayout = YES;
        _swizzleMode = v2.swizzle_mode;
        _epitch = v2.epitch;
        _tileSwizzle = v2.tile_swizzle;
        _gpuVA = cva;
        return self;
    }
    const bool tryHeapTiled = (desc.storageMode == MTLStorageModePrivate) &&
                              is2D &&
                              (w >= 32u) && (h >= 32u);
    if (tryHeapTiled) {
        const struct phxn_info *info = ninpia_dev_info(heap->_device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_color_layout_t clay{};
        if (ninpia_compute_gfx11_color_layout_ex(bpe,
                                              static_cast<uint32_t>(w),
                                              static_cast<uint32_t>(h),
                                              1u,
                                              (desc.usage & MTLTextureUsageRenderTarget) != 0u,
                                              /*allow_dcc=*/false,
                                              gbAddr,
                                              &clay) == 0 &&
            clay.swizzle_mode != 0u &&
            clay.surf_size > 0ull &&
            clay.surf_alignment >= 256ull &&
            boOffset <= bo->size &&
            clay.surf_size <= bo->size - boOffset &&
            heapOffset <= heap->_size &&
            clay.surf_size <= heap->_size - heapOffset) {
            const uint64_t cva = ninpia_va_canonical(bo->gpu_va + boOffset);
            if ((cva & (clay.surf_alignment - 1ull)) == 0ull &&
                ((cva >> 8) & clay.tile_swizzle) == 0ull) {
                _device = heap->_device;
                _heap = heap;
                _heapOffset = heapOffset;
                _bo = bo;
                _boOffset = boOffset;
                _heapAllocSize = allocSize;
                _ownsBo = ownsBo;
                _aliasable = NO;
                _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
                _resId = [_device ninpiaAllocResId];
                _pixelFormat = desc.pixelFormat;
                _textureType = desc.textureType;
                _width = w;
                _height = h;
                _depth = 1u;
                _mipmapLevelCount = 1u;
                _arrayLength = 1u;
                _sampleCount = 1u;
                _parentRelativeLevel = 0u;
                _baseMipLevel = 0u;
                _baseArraySlice = 0u;
                _rootWidth = w;
                _rootHeight = h;
                _rootDepth = 1u;
                _rootMipmapLevelCount = 1u;
                _rootArrayLength = 1u;
                _bpe = bpe;
                _bytesPerRow = static_cast<NSUInteger>(
                    static_cast<uint64_t>(clay.pitch_pixels) * static_cast<uint64_t>(bpe));
                _sliceBytes = static_cast<NSUInteger>(clay.slice_size);
                _viewByteOffset = 0u;
                _usage = desc.usage;
                _resourceOptions = desc.resourceOptions;
                _storageMode = desc.storageMode;
                _swizzle = ninpia_swizzle_from_desc(desc);
                ninpia_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
                _purgeableState = MTLPurgeableStateNonVolatile;
                _sampleable = sampleable ? YES : NO;
                _renderable = renderable ? YES : NO;
                _swizzleMode = clay.swizzle_mode;
                _epitch = clay.epitch;
                _tileSwizzle = clay.tile_swizzle;
                _gpuVA = cva;
                return self;
            }
        }
    }
    const uint64_t rowRaw = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
    if (rowRaw > UINT64_MAX - 255ull) {
        return nil;
    }
    const uint64_t bpr = (rowRaw + 255ull) & ~255ull;
    if (static_cast<uint64_t>(h) > UINT64_MAX / bpr) {
        return nil;
    }
    const uint64_t sliceBytes = bpr * static_cast<uint64_t>(h);
    if (sliceBytes == 0ull || sliceBytes > static_cast<uint64_t>(NSUIntegerMax) ||
        static_cast<uint64_t>(arrLen) > (UINT64_MAX - 4095ull) / sliceBytes) {
        return nil;
    }
    if ((boOffset & 0xFFu) != 0u || (heapOffset & 0xFFu) != 0u) {
        return nil;
    }
    const uint64_t total = ((sliceBytes * static_cast<uint64_t>(arrLen)) + 4095ull) & ~4095ull;
    if (boOffset > bo->size || total > bo->size - boOffset ||
        heapOffset > heap->_size || total > heap->_size - heapOffset) {
        return nil;
    }

    _device = heap->_device;
    _heap = heap;
    _heapOffset = heapOffset;
    _bo = bo;
    _boOffset = boOffset;
    _heapAllocSize = allocSize;
    _ownsBo = ownsBo;
    _aliasable = NO;
    _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
    _resId = [_device ninpiaAllocResId];
    _pixelFormat = desc.pixelFormat;
    _textureType = desc.textureType;
    _width = w;
    _height = h;
    _depth = 1u;
    _mipmapLevelCount = 1u;
    _arrayLength = arrLen;
    _sampleCount = 1u;
    _parentRelativeLevel = 0u;
    _baseMipLevel = 0u;
    _baseArraySlice = 0u;
    _rootWidth = w;
    _rootHeight = h;
    _rootDepth = 1u;
    _rootMipmapLevelCount = 1u;
    _rootArrayLength = arrLen;
    _bpe = bpe;
    _bytesPerRow = static_cast<NSUInteger>(bpr);
    _sliceBytes = static_cast<NSUInteger>(sliceBytes);
    _viewByteOffset = 0u;
    _usage = desc.usage;
    _resourceOptions = desc.resourceOptions;
    _storageMode = desc.storageMode;
    _swizzle = ninpia_swizzle_from_desc(desc);
    _isFramebufferOnly = ([desc respondsToSelector:sel_registerName("framebufferOnly")] &&
                          ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("framebufferOnly")))
                             ? YES : NO;
    _isDrawable = ([desc respondsToSelector:sel_registerName("isDrawable")] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("isDrawable")))
                      ? YES : NO;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    _gpuVA = ninpia_va_canonical(bo->gpu_va + boOffset);
    return self;
}

- (instancetype)initWithBuffer:(NinpiaMTLBuffer *)buffer
                        offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bytesPerRow
                    descriptor:(MTLTextureDescriptor *)desc
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!buffer || !buffer->_bo || !buffer->_device || !desc) {
        return nil;
    }
    const NSUInteger w = desc.width;
    const NSUInteger h = desc.height;
    const NSUInteger mipCount = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1u;
    if (w < 1u || w > kNinpiaMaxTextureDim || h < 1u || h > kNinpiaMaxTextureDim) {
        return nil;
    }
    const bool isTexBuf = (desc.textureType == MTLTextureTypeTextureBuffer);
    if ((desc.textureType != MTLTextureType2D && !isTexBuf) ||
        (isTexBuf && h != 1u) ||
        (desc.depth ? desc.depth : 1u) != 1u ||
        mipCount != 1u ||
        (desc.arrayLength ? desc.arrayLength : 1u) != 1u ||
        (desc.sampleCount ? desc.sampleCount : 1u) != 1u) {
        return nil;
    }
    if (ninpia_mtl_is_depth_stencil_format(desc.pixelFormat, nullptr) ||
        ninpia_mtl_is_bc_format(desc.pixelFormat)) {
        return nil;
    }
    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!ninpia_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) || bpe == 0u) {
        return nil;
    }
    if (desc.storageMode == MTLStorageModeMemoryless ||
        (desc.storageMode == MTLStorageModePrivate) != (buffer->_storageMode == MTLStorageModePrivate)) {
        return nil;
    }
    if (isTexBuf && bytesPerRow == 0u) {
        if (static_cast<uint64_t>(w) > UINT64_MAX / bpe) {
            return nil;
        }
        bytesPerRow = w * bpe;
    }
    if (bytesPerRow == 0u || (bytesPerRow % bpe) != 0u ||
        (static_cast<uint64_t>(bytesPerRow) / bpe) > kNinpiaMaxTextureDim) {
        return nil;
    }
    if (static_cast<uint64_t>(w) > UINT64_MAX / bpe) {
        return nil;
    }
    const uint64_t minRow = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
    if (static_cast<uint64_t>(bytesPerRow) < minRow) {
        return nil;
    }
    if (h > 1u && static_cast<uint64_t>(h - 1u) > (UINT64_MAX - minRow) / static_cast<uint64_t>(bytesPerRow)) {
        return nil;
    }
    const uint64_t needBytes = static_cast<uint64_t>(h - 1u) * static_cast<uint64_t>(bytesPerRow) + minRow;
    if (offset > buffer->_length || needBytes > static_cast<uint64_t>(buffer->_length - offset)) {
        return nil;
    }

    const uint64_t baseOff = static_cast<uint64_t>(buffer->_boOffset) + static_cast<uint64_t>(offset);
    const uint64_t gpuVa = ninpia_va_canonical(buffer->_bo->gpu_va + baseOff);
    const bool directAliasOk =
        ((offset & 0xFFu) == 0u) &&
        ((bytesPerRow & 0xFFu) == 0u) &&
        (static_cast<uint64_t>(bytesPerRow) <= UINT64_MAX / static_cast<uint64_t>(h)) &&
        ((gpuVa & 0xFFu) == 0u);

    if (directAliasOk) {
        _device = buffer->_device;
        _parentBuffer = buffer;
        _bufferOffset = offset;
        _bufferBytesPerRow = bytesPerRow;
        _bufferShadow = NO;
        _bo = buffer->_bo;
        _resId = [_device ninpiaAllocResId];
        _pixelFormat = desc.pixelFormat;
        _textureType = desc.textureType;
        _width = w;
        _height = h;
        _depth = 1u;
        _mipmapLevelCount = 1u;
        _arrayLength = 1u;
        _sampleCount = 1u;
        _parentRelativeLevel = 0u;
        _baseMipLevel = 0u;
        _baseArraySlice = 0u;
        _rootWidth = w;
        _rootHeight = h;
        _rootDepth = 1u;
        _rootMipmapLevelCount = 1u;
        _rootArrayLength = 1u;
        _bpe = bpe;
        _bytesPerRow = bytesPerRow;
        _sliceBytes = static_cast<NSUInteger>(static_cast<uint64_t>(bytesPerRow) * static_cast<uint64_t>(h));
        _viewByteOffset = 0u;
        _usage = desc.usage;
        _resourceOptions = desc.resourceOptions;
        _storageMode = desc.storageMode;
        _swizzle = ninpia_swizzle_from_desc(desc);
        ninpia_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
        _purgeableState = MTLPurgeableStateNonVolatile;
        _sampleable = sampleable ? YES : NO;
        _renderable = renderable ? YES : NO;
        _boOffset = 0u;
        _heapAllocSize = 0u;
        _ownsBo = NO;
        _aliasable = NO;
        _gpuVA = gpuVa;
        return self;
    }

    /* CoreAnimation odd-pitch / odd-offset buffer texture shadow fallback.
     * Prevents Spotlight/Messages glyph masks (A8 29x29 bpr=64, BGRA 234x18 bpr=960)
     * from failing with nil. */
    void *bufBase = [buffer contents];
    if (!bufBase) {
        return nil;
    }

    if (minRow > UINT64_MAX - 255ull) {
        return nil;
    }
    const uint64_t linBpr = (minRow + 255ull) & ~255ull;
    if (linBpr == 0ull || linBpr > static_cast<uint64_t>(NSUIntegerMax) ||
        (linBpr / bpe) > kNinpiaMaxTextureDim ||
        static_cast<uint64_t>(h) > (UINT64_MAX - 4095ull) / linBpr) {
        return nil;
    }
    const uint64_t sliceBytes = linBpr * static_cast<uint64_t>(h);
    const uint64_t tgen = buffer->_device->_gpuTimeoutGen.load(std::memory_order_acquire);
    ninpia_bo_t *shadowBo = nullptr;
    bool usedSlab = false;
    ninpia_slab_alloc_t sa{};
    if (buffer->_device->_slabPoolsInit && sliceBytes <= kNinpiaSlabMaxAlloc) {
        if (ninpia_slab_alloc(&buffer->_device->_sharedSlabPool, sliceBytes, kNinpiaSlabMinAlign, &sa) == 0 &&
            sa.cpu_ptr != nullptr) {
            usedSlab = true;
            shadowBo = sa.bo;
        } else if (sa.pool) {
            ninpia_slab_free(&sa, false);
            sa = {};
        }
    }
    if (!usedSlab) {
        const uint64_t boSize = (sliceBytes + 4095ull) & ~4095ull;
        const int rc = ninpia_alloc_mtl_bo_for_device(buffer->_device,
                                                   boSize,
                                                   4096ull,
                                                   MTLStorageModeShared,
                                                   NINPIA_BO_CPU_MAP,
                                                   /*needZero=*/false,
                                                   &shadowBo);
        if (rc != 0 || !shadowBo || !shadowBo->cpu_ptr) {
            if (shadowBo) {
                [buffer->_device ninpiaRecycleOrFreeBo:shadowBo storageMode:MTLStorageModeShared timeoutGen:tgen];
            }
            return nil;
        }
    }

    _device = buffer->_device;
    _parentBuffer = buffer;
    _bufferOffset = offset;
    _bufferBytesPerRow = bytesPerRow;
    _bufferShadow = YES;
    _bo = shadowBo;
    _boOffset = usedSlab ? static_cast<NSUInteger>(sa.offset) : 0u;
    _slabAlloc = usedSlab ? sa : ninpia_slab_alloc_t{};
    _ownsBo = usedSlab ? NO : YES;
    _allocTimeoutGen = tgen;
    _resId = [_device ninpiaAllocResId];
    _pixelFormat = desc.pixelFormat;
    _textureType = desc.textureType;
    _width = w;
    _height = h;
    _depth = 1u;
    _mipmapLevelCount = 1u;
    _arrayLength = 1u;
    _sampleCount = 1u;
    _parentRelativeLevel = 0u;
    _baseMipLevel = 0u;
    _baseArraySlice = 0u;
    _rootWidth = w;
    _rootHeight = h;
    _rootDepth = 1u;
    _rootMipmapLevelCount = 1u;
    _rootArrayLength = 1u;
    _bpe = bpe;
    _bytesPerRow = static_cast<NSUInteger>(linBpr);
    _sliceBytes = static_cast<NSUInteger>(sliceBytes);
    _viewByteOffset = 0u;
    _usage = desc.usage;
    _resourceOptions = desc.resourceOptions;
    _storageMode = MTLStorageModeShared;
    _swizzle = ninpia_swizzle_from_desc(desc);
    ninpia_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    _heapAllocSize = 0u;
    _aliasable = NO;
    _gpuVA = usedSlab ? ninpia_va_canonical(sa.gpu_va) : ninpia_va_canonical(shadowBo->gpu_va);
    [self ninpiaSyncFromParentBuffer];
    return self;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     ioBacking:(NinpiaIOSurfaceBacking *)backing
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !device->_dev || !desc || !backing || !backing->_iosurface || !backing->_bo) {
        return nil;
    }
    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!ninpia_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) ||
        bpe == 0u || bpe != backing->_bpe) {
        return nil;
    }
    _device = device;
    _resId = [device ninpiaAllocResId];
    _ioBacking = backing;
    CFRetain(backing->_iosurface);
    _iosurface = backing->_iosurface;
    _plane = backing->_plane;
    _bo = backing->_bo;
    _ownsBo = NO;
    _boOffset = 0u;
    _heapAllocSize = 0u;
    _aliasable = NO;
    _allocTimeoutGen = backing->_allocTimeoutGen;
    _gpuVA = backing->_gpuVA;
    _bytesPerRow = backing->_bytesPerRow;
    _sliceBytes = backing->_sliceBytes;
    _viewByteOffset = 0u;
    _swizzleMode = backing->_swizzleMode;
    _epitch = backing->_epitch;
    _tileSwizzle = backing->_tileSwizzle;
    _iosurfaceShadow = backing->_isShadow;
    _iosurfaceHostBpr = backing->_hostBpr;
    _pixelFormat = desc.pixelFormat;
    _textureType = desc.textureType;
    _width = backing->_width;
    _height = backing->_height;
    _depth = 1u;
    _mipmapLevelCount = 1u;
    _arrayLength = 1u;
    _sampleCount = 1u;
    _parentRelativeLevel = 0u;
    _baseMipLevel = 0u;
    _baseArraySlice = 0u;
    _rootWidth = backing->_width;
    _rootHeight = backing->_height;
    _rootDepth = 1u;
    _rootMipmapLevelCount = 1u;
    _rootArrayLength = 1u;
    _bpe = bpe;
    _usage = desc.usage;
    _resourceOptions = desc.resourceOptions;
    _storageMode = desc.storageMode;
    _swizzle = ninpia_swizzle_from_desc(desc);
    _isFramebufferOnly = ([desc respondsToSelector:sel_registerName("framebufferOnly")] &&
                          ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("framebufferOnly")))
                             ? YES : NO;
    _isDrawable = ([desc respondsToSelector:sel_registerName("isDrawable")] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("isDrawable")))
                      ? YES : NO;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    /* v77: Pre-seed lock-free Image SRD cache from persistent NinpiaIOSurfaceBacking
     * when texture type, pixel format, and swizzle match the backing natively. */
    if (_gpuVA != 0u &&
        _textureType == MTLTextureType2D &&
        _pixelFormat == backing->_pixelFormat &&
        _swizzle.red == MTLTextureSwizzleRed &&
        _swizzle.green == MTLTextureSwizzleGreen &&
        _swizzle.blue == MTLTextureSwizzleBlue &&
        _swizzle.alpha == MTLTextureSwizzleAlpha) {
        if (backing->_cachedReadSrdState.load(std::memory_order_acquire) == 2u) {
            memcpy(_cachedReadSrd, backing->_cachedReadSrd, 32u);
            _cachedReadRootVa = _gpuVA;
            _cachedReadSrdVa.store(_gpuVA, std::memory_order_relaxed);
            _cachedReadSrdState.store(2u, std::memory_order_release);
        }
        if (backing->_cachedWriteSrdState.load(std::memory_order_acquire) == 2u) {
            memcpy(_cachedWriteSrd, backing->_cachedWriteSrd, 32u);
            _cachedWriteRootVa = _gpuVA;
            _cachedWriteSrdVa.store(_gpuVA, std::memory_order_relaxed);
            _cachedWriteSrdState.store(2u, std::memory_order_release);
        }
    }
    return self;
}

- (instancetype)initSparseWithHeap:(NinpiaMTLHeap *)heap
                        descriptor:(MTLTextureDescriptor *)desc
{
    self = [super init];
    if (!self) return nil;
    if (!heap || !heap->_device || !heap->_device->_dev || !heap->_bo || !desc) {
        return nil;
    }
    NinpiaMTLDevice *device = heap->_device;
    bool dimOk = false;
    ninpia_tex_dim_t dim = ninpia_mtl_tex_type_to_dim(desc.textureType, &dimOk);
    uint32_t bpe = 0u;
    bool samp = false, rend = false;
    if (!dimOk || !ninpia_mtl_format_info(desc.pixelFormat, &bpe, nullptr, &samp, &rend) || bpe == 0u) {
        return nil;
    }
    const bool isBC = ninpia_mtl_is_bc_format(desc.pixelFormat);
    const uint32_t w = static_cast<uint32_t>(desc.width ? desc.width : 1u);
    const uint32_t h = static_cast<uint32_t>(desc.height ? desc.height : 1u);
    const uint32_t d = static_cast<uint32_t>(desc.depth ? desc.depth : 1u);
    const uint32_t arr = static_cast<uint32_t>(desc.arrayLength ? desc.arrayLength : 1u);
    const uint32_t lvls = static_cast<uint32_t>(desc.mipmapLevelCount ? desc.mipmapLevelCount : 1u);
    const uint32_t sc = static_cast<uint32_t>(desc.sampleCount ? desc.sampleCount : 1u);
    const uint32_t effLayers = (desc.textureType == MTLTextureTypeCube)
                                   ? 6u
                                   : ((desc.textureType == MTLTextureTypeCubeArray) ? (arr * 6u) : arr);
    const bool isRT = ((desc.usage & MTLTextureUsageRenderTarget) != 0u) && rend && !isBC;
    const struct phxn_info *info = ninpia_dev_info(device->_dev);
    const uint32_t cfg = info ? info->gb_addr_config : 0u;

    ninpia_sparse_layout_t sl{};
    if (ninpia_compute_gfx11_sparse_layout(bpe, isBC ? 4u : 1u, isBC ? 4u : 1u,
                                        dim, w, h, d, effLayers, lvls, sc,
                                        isRT, cfg, &sl) != 0) {
        return nil;
    }
    const uint64_t numTiles64 = sl.total_va_bytes / NINPIA_SPARSE_TILE_BYTES;
    if (numTiles64 == 0ull || numTiles64 > 4096ull) {
        return nil;
    }
    ninpia_bo_t *zeroBo = [device ninpiaEnsureSparseZeroBo];
    if (!zeroBo) return nil;

    uint64_t reservedVa = 0ull;
    if (ninpia_va_reserve(device->_dev, sl.total_va_bytes, NINPIA_SPARSE_TILE_BYTES, &reservedVa) != 0) {
        return nil;
    }
    const uint32_t numTiles = static_cast<uint32_t>(numTiles64);
    NinpiaSparseTileEntry *tiles =
        static_cast<NinpiaSparseTileEntry *>(calloc(numTiles, sizeof(NinpiaSparseTileEntry)));
    if (!tiles) {
        ninpia_va_release(device->_dev, reservedVa, sl.total_va_bytes);
        return nil;
    }
    for (uint32_t ti = 0u; ti < numTiles; ++ti) {
        const uint64_t tva = reservedVa + static_cast<uint64_t>(ti) * NINPIA_SPARSE_TILE_BYTES;
        if (ninpia_va_map_bo_range(device->_dev, zeroBo->handle, tva, 0ull, NINPIA_SPARSE_TILE_BYTES, 0u) != 0) {
            for (uint32_t u = 0u; u < ti; ++u) {
                const uint64_t uva = reservedVa + static_cast<uint64_t>(u) * NINPIA_SPARSE_TILE_BYTES;
                (void)ninpia_va_unmap_bo_range(device->_dev, zeroBo->handle, uva, 0ull, NINPIA_SPARSE_TILE_BYTES);
            }
            free(tiles);
            ninpia_va_release(device->_dev, reservedVa, sl.total_va_bytes);
            return nil;
        }
        tiles[ti].mappedHandle = zeroBo->handle;
        tiles[ti].mappedOffset = 0ull;
        tiles[ti].heapTileIdx = UINT32_MAX;
        tiles[ti].isMapped = false;
    }

    _device = device;
    _heap = heap;
    _bo = nullptr;
    _ownsBo = NO;
    _gpuVA = reservedVa;
    _resId = [device ninpiaAllocResId];
    _pixelFormat = desc.pixelFormat;
    _textureType = desc.textureType;
    _width = w;
    _height = h;
    _depth = d;
    _mipmapLevelCount = lvls;
    _arrayLength = arr;
    _sampleCount = sc;
    _bpe = bpe;
    _bytesPerRow = static_cast<NSUInteger>(sl.color.pitch_pixels) * bpe;
    _sliceBytes = static_cast<NSUInteger>(sl.color.slice_size);
    _usage = desc.usage;
    _storageMode = MTLStorageModePrivate;
    _resourceOptions = desc.resourceOptions;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _swizzle = ninpia_swizzle_from_desc(desc);
    _renderable = rend;
    _sampleable = samp;
    _isBC = isBC;
    _swizzleMode = sl.color.swizzle_mode;
    _epitch = sl.color.epitch;
    _tileSwizzle = 0u;
    _dccEnabled = NO;
    _rootWidth = w;
    _rootHeight = h;
    _rootDepth = d;
    _rootMipmapLevelCount = lvls;
    _rootArrayLength = arr;
    _colorLayout = sl.color;
    _hasColorLayout = YES;
    _isSparse = YES;
    _sparseLayout = sl;
    _sparseVaSize = sl.total_va_bytes;
    _sparseTileCount = numTiles;
    _sparseTiles = tiles;
    return self;
}

- (void)dealloc
{
    if (_isSparse && _sparseTiles && _device && _device->_dev) {
        if (![_device ninpiaIsGpuIdle]) {
            [_device ninpiaWaitGpuIdle];
        }
        for (uint32_t ti = 0u; ti < _sparseTileCount; ++ti) {
            const uint64_t tva = _gpuVA + static_cast<uint64_t>(ti) * NINPIA_SPARSE_TILE_BYTES;
            if (_sparseTiles[ti].mappedHandle != 0u) {
                (void)ninpia_va_unmap_bo_range(_device->_dev,
                                            _sparseTiles[ti].mappedHandle,
                                            tva,
                                            _sparseTiles[ti].mappedOffset,
                                            NINPIA_SPARSE_TILE_BYTES);
            }
            if (_sparseTiles[ti].isMapped && _heap && _sparseTiles[ti].heapTileIdx != UINT32_MAX) {
                [_heap ninpiaFreeSparseTile:_sparseTiles[ti].heapTileIdx];
            }
        }
        free(_sparseTiles);
        _sparseTiles = nullptr;
        _sparseTileCount = 0u;
        ninpia_va_release(_device->_dev, _gpuVA, _sparseVaSize);
        _gpuVA = 0ull;
        _sparseVaSize = 0ull;
    }
    if (_srdAlloc.pool) {
        const bool timedOut =
            (_device && _srdTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        ninpia_slab_free(&_srdAlloc, timedOut);
    }
    if (_purgeableState == MTLPurgeableStateVolatile && _device) {
        [_device ninpiaUnregisterVolatileResource:self];
    }
    if (_heap) {
        if (_heapAllocSize > 0u) {
            [_heap ninpiaFreeRange:_heapOffset size:_heapAllocSize];
            _heapAllocSize = 0u;
        }
        if (_heapBackingIdx != 0u) {
            [_heap ninpiaReleaseBackingRef:_heapBackingIdx];
            _heapBackingIdx = 0u;
        }
    }
    /* Release _ioBacking while _device is still alive and BEFORE releasing _iosurface. */
    _ioBacking = nil;
    if (_slabAlloc.pool) {
        const bool timedOut =
            (_device && _allocTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        ninpia_slab_free(&_slabAlloc, timedOut);
        _bo = nullptr;
        if (_device) {
            [_device ninpiaArmIdleTrimIfNeeded];
        }
    }
    if (_bo && _ownsBo) {
        if (_device && (!_iosurface || _iosurfaceShadow)) {
            [_device ninpiaRecycleOrFreeBo:_bo storageMode:_storageMode timeoutGen:_allocTimeoutGen];
        } else if (_device && !_device->_drainingDealloc) {
            IOSurfaceRef surf = _iosurface;
            _iosurface = nullptr;
            [_device ninpiaAsyncFreeBo:_bo holdIOSurface:surf];
        } else {
            ninpia_bo_free(_device ? _device->_dev : nullptr, _bo);
        }
    }
    _bo = nullptr;
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}

- (void *)ninpiaCpuPtr
{
    if (_iosurface && !_iosurfaceShadow) {
        return (IOSurfaceGetPlaneCount(_iosurface) > 0u)
                   ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _plane)
                   : IOSurfaceGetBaseAddress(_iosurface);
    }
    if (_parentBuffer && !_bufferShadow) {
        void *pbase = [_parentBuffer contents];
        if (!pbase) {
            return nullptr;
        }
        return static_cast<uint8_t *>(pbase) + _bufferOffset + _viewByteOffset;
    }
    if (!_bo || !_bo->cpu_ptr) {
        return nullptr;
    }
    return static_cast<uint8_t *>(_bo->cpu_ptr) + _boOffset + _viewByteOffset;
}

- (void)ninpiaSyncFromParentBuffer
{
    NinpiaMTLTexture *root = [self ninpiaSyncRoot];
    if (!root || !root->_bufferShadow || !root->_parentBuffer ||
        root->_mipmapLevelCount != 1u || root->_swizzleMode != 0u ||
        !root->_bo || !root->_bo->cpu_ptr || root->_bpe == 0u) {
        return;
    }
    void *srcBaseVoid = [root->_parentBuffer contents];
    if (!srcBaseVoid) {
        return;
    }
    const size_t rowBytes = static_cast<size_t>(root->_width) * static_cast<size_t>(root->_bpe);
    const size_t srcBpr = static_cast<size_t>(root->_bufferBytesPerRow);
    const size_t dstBpr = static_cast<size_t>(root->_bytesPerRow);
    const uint64_t need = (root->_height > 1u)
                              ? (static_cast<uint64_t>(root->_height - 1u) * static_cast<uint64_t>(srcBpr) + rowBytes)
                              : rowBytes;
    if (srcBpr < rowBytes || dstBpr < rowBytes ||
        root->_bufferOffset > root->_parentBuffer->_length ||
        need > static_cast<uint64_t>(root->_parentBuffer->_length - root->_bufferOffset)) {
        return;
    }
    const uint8_t *src = static_cast<const uint8_t *>(srcBaseVoid) + root->_bufferOffset;
    uint8_t *dst = static_cast<uint8_t *>(root->_bo->cpu_ptr) + root->_boOffset;
    for (NSUInteger y = 0u; y < root->_height; ++y) {
        memcpy(dst + static_cast<size_t>(y) * dstBpr,
               src + static_cast<size_t>(y) * srcBpr,
               rowBytes);
    }
    __asm__ __volatile__("sfence" ::: "memory");
}

- (void)ninpiaSyncToParentBuffer
{
    NinpiaMTLTexture *root = [self ninpiaSyncRoot];
    if (!root || !root->_bufferShadow || !root->_parentBuffer ||
        root->_mipmapLevelCount != 1u || root->_swizzleMode != 0u ||
        !root->_bo || !root->_bo->cpu_ptr || root->_bpe == 0u) {
        return;
    }
    void *dstBaseVoid = [root->_parentBuffer contents];
    if (!dstBaseVoid) {
        return;
    }
    const size_t rowBytes = static_cast<size_t>(root->_width) * static_cast<size_t>(root->_bpe);
    const size_t dstBpr = static_cast<size_t>(root->_bufferBytesPerRow);
    const size_t srcBpr = static_cast<size_t>(root->_bytesPerRow);
    const uint64_t need = (root->_height > 1u)
                              ? (static_cast<uint64_t>(root->_height - 1u) * static_cast<uint64_t>(dstBpr) + rowBytes)
                              : rowBytes;
    if (dstBpr < rowBytes || srcBpr < rowBytes ||
        root->_bufferOffset > root->_parentBuffer->_length ||
        need > static_cast<uint64_t>(root->_parentBuffer->_length - root->_bufferOffset)) {
        return;
    }
    const uint8_t *src = static_cast<const uint8_t *>(root->_bo->cpu_ptr) + root->_boOffset;
    uint8_t *dst = static_cast<uint8_t *>(dstBaseVoid) + root->_bufferOffset;
    for (NSUInteger y = 0u; y < root->_height; ++y) {
        memcpy(dst + static_cast<size_t>(y) * dstBpr,
               src + static_cast<size_t>(y) * srcBpr,
               rowBytes);
    }
    __asm__ __volatile__("sfence" ::: "memory");
}

- (NinpiaMTLTexture *)ninpiaSyncRoot
{
    NinpiaMTLTexture *root = self;
    while (root->_parentTexture) {
        root = root->_parentTexture;
    }
    return root;
}

- (NinpiaIOSurfaceBacking *)ninpiaSyncBacking
{
    if (_ioBacking) {
        return _ioBacking;
    }
    return [self ninpiaSyncRoot]->_ioBacking;
}

- (BOOL)ninpiaShadowNeedsSyncFromIOSurface
{
    if (!_iosurface || !_iosurfaceShadow) {
        return NO;
    }
    NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
    NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
    id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
    @synchronized(syncLock) {
        const BOOL synced = bk ? bk->_shadowSynced : syncRoot->_iosurfaceShadowSynced;
        const uint32_t seed = bk ? bk->_shadowSeed : syncRoot->_iosurfaceShadowSeed;
        const uint64_t curGen = (bk ? bk->_dirtyGen : syncRoot->_dirtyGen).load(std::memory_order_acquire);
        const uint64_t syncedGen = bk ? bk->_shadowSyncedGen : syncRoot->_iosurfaceShadowSyncedGen;
        const BOOL needs = !(synced && seed == IOSurfaceGetSeed(_iosurface) && syncedGen == curGen);
        if (needs) {
            if (bk) {
                bk->_pendingGpuSyncGen = curGen;
                bk->_hasPendingGpuSyncGen = YES;
            } else {
                syncRoot->_iosurfacePendingGpuSyncGen = curGen;
                syncRoot->_iosurfaceHasPendingGpuSyncGen = YES;
            }
        }
        return needs;
    }
}

- (void)ninpiaSyncFromIOSurfaceImpl:(BOOL)onlyIfNeeded
{
    if (!_iosurface || !_iosurfaceShadow || !_bo || !_bo->cpu_ptr || _bpe == 0u) {
        return;
    }
    NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
    NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
    id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
    @synchronized(syncLock) {
        const BOOL synced = bk ? bk->_shadowSynced : syncRoot->_iosurfaceShadowSynced;
        const uint32_t seed = bk ? bk->_shadowSeed : syncRoot->_iosurfaceShadowSeed;
        const uint64_t genBefore = (bk ? bk->_dirtyGen : syncRoot->_dirtyGen).load(std::memory_order_acquire);
        const uint64_t syncedGen = bk ? bk->_shadowSyncedGen : syncRoot->_iosurfaceShadowSyncedGen;
        if (onlyIfNeeded && synced && seed == IOSurfaceGetSeed(_iosurface) && syncedGen == genBefore) {
            return;
        }
        if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            return;
        }
        const uint32_t lockedSeed = IOSurfaceGetSeed(_iosurface);
        const size_t pc = IOSurfaceGetPlaneCount(_iosurface);
        const bool planeValid = (pc == 0u) ? (_plane == 0u) : (_plane < pc);
        void *base = IOSurfaceGetBaseAddress(_iosurface);
        const size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
        const uint8_t *srcBase = planeValid
            ? static_cast<const uint8_t *>(
                  (pc > 0u) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _plane) : base)
            : nullptr;
        const size_t srcBpr = planeValid
            ? ((pc > 0u) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _plane)
                         : IOSurfaceGetBytesPerRow(_iosurface))
            : 0u;
        uint8_t *dstBase = static_cast<uint8_t *>(_bo->cpu_ptr);
        const size_t rowBytes = static_cast<size_t>(_width) * static_cast<size_t>(_bpe);
        bool inBounds = false;
        if (base && srcBase && dstBase && allocSz > 0u &&
            reinterpret_cast<uintptr_t>(srcBase) >= reinterpret_cast<uintptr_t>(base) &&
            srcBpr >= rowBytes && _bytesPerRow >= rowBytes) {
            const uint64_t off = static_cast<uint64_t>(
                reinterpret_cast<uintptr_t>(srcBase) - reinterpret_cast<uintptr_t>(base));
            if (off < allocSz) {
                const uint64_t avail = static_cast<uint64_t>(allocSz) - off;
                inBounds = (rowBytes <= avail) &&
                           (_height <= 1u ||
                            static_cast<uint64_t>(_height - 1u) <= (avail - rowBytes) / srcBpr);
            }
        }
        if (inBounds) {
            for (NSUInteger y = 0u; y < _height; ++y) {
                memcpy(dstBase + y * _bytesPerRow, srcBase + y * srcBpr, rowBytes);
            }
        }
        IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
        if (inBounds) {
            if (bk) {
                bk->_shadowSynced = YES;
                bk->_shadowSeed = lockedSeed;
                bk->_shadowSyncedGen = genBefore;
                bk->_hasPendingGpuSyncGen = NO;
            } else {
                syncRoot->_iosurfaceShadowSynced = YES;
                syncRoot->_iosurfaceShadowSeed = lockedSeed;
                syncRoot->_iosurfaceShadowSyncedGen = genBefore;
                syncRoot->_iosurfaceHasPendingGpuSyncGen = NO;
            }
        }
    }
}

- (void)ninpiaSyncFromIOSurface
{
    [self ninpiaSyncFromIOSurfaceImpl:NO];
}

- (void)ninpiaSyncFromIOSurfaceIfNeeded
{
    [self ninpiaSyncFromIOSurfaceImpl:YES];
}

- (void)ninpiaMarkShadowSyncedFromGpu
{
    if (!_iosurface || !_iosurfaceShadow) {
        return;
    }
    NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
    NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
    id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
    @synchronized(syncLock) {
        const uint32_t seed = IOSurfaceGetSeed(_iosurface);
        if (bk) {
            bk->_shadowSynced = YES;
            bk->_shadowSeed = seed;
            bk->_shadowSyncedGen = bk->_hasPendingGpuSyncGen
                                       ? bk->_pendingGpuSyncGen
                                       : bk->_dirtyGen.load(std::memory_order_acquire);
            bk->_hasPendingGpuSyncGen = NO;
        } else {
            syncRoot->_iosurfaceShadowSynced = YES;
            syncRoot->_iosurfaceShadowSeed = seed;
            syncRoot->_iosurfaceShadowSyncedGen = syncRoot->_iosurfaceHasPendingGpuSyncGen
                                                      ? syncRoot->_iosurfacePendingGpuSyncGen
                                                      : syncRoot->_dirtyGen.load(std::memory_order_acquire);
            syncRoot->_iosurfaceHasPendingGpuSyncGen = NO;
        }
    }
}

- (void)ninpiaBumpIOSurfaceSeedAfterGpuSync
{
    if (!_iosurface || !_iosurfaceShadow) {
        return;
    }
    NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
    NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
    id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
    @synchronized(syncLock) {
        if (IOSurfaceLock(_iosurface, 0, nullptr) == kIOReturnSuccess) {
            uint32_t seed = 0u;
            IOSurfaceUnlock(_iosurface, 0, &seed);
            if (bk) {
                bk->_shadowSynced = YES;
                bk->_shadowSeed = seed;
            } else {
                syncRoot->_iosurfaceShadowSynced = YES;
                syncRoot->_iosurfaceShadowSeed = seed;
            }
        }
    }
}

- (void)ninpiaSyncLinearToIOSurfaceLocked
{
    if (!_iosurface || !_iosurfaceShadow || !_bo || !_bo->cpu_ptr || _bpe == 0u) {
        return;
    }
    NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
    NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
    if (IOSurfaceLock(_iosurface, 0, nullptr) != kIOReturnSuccess) {
        return;
    }
    const size_t pc = IOSurfaceGetPlaneCount(_iosurface);
    const bool planeValid = (pc == 0u) ? (_plane == 0u) : (_plane < pc);
    void *base = IOSurfaceGetBaseAddress(_iosurface);
    const size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
    uint8_t *dstBase = planeValid
        ? static_cast<uint8_t *>(
              (pc > 0u) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _plane) : base)
        : nullptr;
    const size_t dstBpr = planeValid
        ? ((pc > 0u) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _plane)
                     : IOSurfaceGetBytesPerRow(_iosurface))
        : 0u;
    const uint8_t *srcBase = static_cast<const uint8_t *>(_bo->cpu_ptr);
    const size_t rowBytes = static_cast<size_t>(_width) * static_cast<size_t>(_bpe);
    bool inBounds = false;
    if (base && dstBase && srcBase && allocSz > 0u &&
        reinterpret_cast<uintptr_t>(dstBase) >= reinterpret_cast<uintptr_t>(base) &&
        dstBpr >= rowBytes && _bytesPerRow >= rowBytes) {
        const uint64_t off = static_cast<uint64_t>(
            reinterpret_cast<uintptr_t>(dstBase) - reinterpret_cast<uintptr_t>(base));
        if (off < allocSz) {
            const uint64_t avail = static_cast<uint64_t>(allocSz) - off;
            inBounds = (rowBytes <= avail) &&
                       (_height <= 1u ||
                        static_cast<uint64_t>(_height - 1u) <= (avail - rowBytes) / dstBpr);
        }
    }
    if (inBounds) {
        for (NSUInteger y = 0u; y < _height; ++y) {
            memcpy(dstBase + y * dstBpr, srcBase + y * _bytesPerRow, rowBytes);
        }
    }
    uint32_t seed = 0u;
    IOSurfaceUnlock(_iosurface, 0, &seed);
    if (inBounds) {
        if (bk) {
            bk->_shadowSynced = YES;
            bk->_shadowSeed = seed;
        } else {
            syncRoot->_iosurfaceShadowSynced = YES;
            syncRoot->_iosurfaceShadowSeed = seed;
        }
    }
}

- (void)ninpiaSyncToIOSurface
{
    if (!_iosurface || !_iosurfaceShadow || !_bo || _bpe == 0u) {
        return;
    }
    NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
    NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
    id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);

    /* Ultra-rare fallback for tiled shadow BO when GPU t2b failed:
     * Transfer to a temporary host buffer with NO locks held, then take
     * @synchronized(syncLock) -> IOSurfaceLock to preserve global lock order
     * (_gpuSubmitLock -> @synchronized(syncLock) -> IOSurfaceLock). */
    if (_swizzleMode != 0u) {
        const size_t rowBytes = static_cast<size_t>(_width) * static_cast<size_t>(_bpe);
        if (rowBytes == 0u || _height == 0u ||
            static_cast<size_t>(_height) > SIZE_MAX / rowBytes) {
            return;
        }
        std::vector<uint8_t> tmp(static_cast<size_t>(_height) * rowBytes);
        const int trc = ninpia_tiled_texture_transfer(_device,
                                                   self,
                                                   /*isUpload=*/false,
                                                   MTLRegionMake2D(0u, 0u, _width, _height),
                                                   0u,
                                                   tmp.data(),
                                                   rowBytes);
        if (trc != 0) {
            return;
        }
        @synchronized(syncLock) {
            if (IOSurfaceLock(_iosurface, 0, nullptr) != kIOReturnSuccess) {
                return;
            }
            const size_t pc = IOSurfaceGetPlaneCount(_iosurface);
            const bool planeValid = (pc == 0u) ? (_plane == 0u) : (_plane < pc);
            void *base = IOSurfaceGetBaseAddress(_iosurface);
            const size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
            uint8_t *dstBase = planeValid
                ? static_cast<uint8_t *>(
                      (pc > 0u) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _plane) : base)
                : nullptr;
            const size_t dstBpr = planeValid
                ? ((pc > 0u) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _plane)
                             : IOSurfaceGetBytesPerRow(_iosurface))
                : 0u;
            bool inBounds = false;
            if (base && dstBase && allocSz > 0u &&
                reinterpret_cast<uintptr_t>(dstBase) >= reinterpret_cast<uintptr_t>(base) &&
                dstBpr >= rowBytes) {
                const uint64_t off = static_cast<uint64_t>(
                    reinterpret_cast<uintptr_t>(dstBase) - reinterpret_cast<uintptr_t>(base));
                if (off < allocSz) {
                    const uint64_t avail = static_cast<uint64_t>(allocSz) - off;
                    inBounds = (rowBytes <= avail) &&
                               (_height <= 1u ||
                                static_cast<uint64_t>(_height - 1u) <= (avail - rowBytes) / dstBpr);
                }
            }
            if (inBounds) {
                for (NSUInteger y = 0u; y < _height; ++y) {
                    memcpy(dstBase + y * dstBpr, tmp.data() + y * rowBytes, rowBytes);
                }
            }
            uint32_t seed = 0u;
            IOSurfaceUnlock(_iosurface, 0, &seed);
            if (inBounds) {
                if (bk) {
                    bk->_shadowSynced = YES;
                    bk->_shadowSeed = seed;
                } else {
                    syncRoot->_iosurfaceShadowSynced = YES;
                    syncRoot->_iosurfaceShadowSeed = seed;
                }
            }
        }
        return;
    }

    if (!_bo->cpu_ptr) {
        return;
    }
    @synchronized(syncLock) {
        [self ninpiaSyncLinearToIOSurfaceLocked];
    }
}

- (uint32_t)ninpiaPitchPixels
{
    if (_bpe == 0u) {
        return 0u;
    }
    return static_cast<uint32_t>(_bytesPerRow / _bpe);
}

- (NSUInteger)ninpiaTotalSlices
{
    if (_textureType == MTLTextureTypeCube) {
        return 6u;
    }
    if (_textureType == MTLTextureTypeCubeArray) {
        return 6u * _arrayLength;
    }
    return _arrayLength;
}

- (NSUInteger)ninpiaRootTotalSlices
{
    NinpiaMTLTexture *r = [self ninpiaSyncRoot];
    return [r ninpiaTotalSlices];
}

- (uint64_t)ninpiaRootGpuVA
{
    return [self ninpiaSyncRoot]->_gpuVA;
}

- (NSUInteger)ninpiaMipWidth:(NSUInteger)level
{
    if (level >= 64u) {
        return 1u;
    }
    const NSUInteger v = _width >> level;
    return v ? v : 1u;
}

- (NSUInteger)ninpiaMipHeight:(NSUInteger)level
{
    if (level >= 64u) {
        return 1u;
    }
    const NSUInteger v = _height >> level;
    return v ? v : 1u;
}

- (NSUInteger)ninpiaMipDepth:(NSUInteger)level
{
    if (level >= 64u) {
        return 1u;
    }
    const NSUInteger v = _depth >> level;
    return v ? v : 1u;
}

/* --------------------------------------------------------------------------
 * CPU <-> Texture region transfer
 * -------------------------------------------------------------------------- */
- (BOOL)ninpiaValidateRegion:(MTLRegion)region
                    level:(NSUInteger)level
                    slice:(NSUInteger)slice
              bytesPerRow:(NSUInteger)bytesPerRow
            bytesPerImage:(NSUInteger)bytesPerImage
              outRowBytes:(size_t *)outRowBytes
             outCallerBpr:(size_t *)outCallerBpr
             outCallerBpi:(size_t *)outCallerBpi
{
    if (_isDepthStencil || _storageMode == MTLStorageModeMemoryless || _sampleCount > 1u) {
        return NO;
    }
    const NSUInteger totalSlices = [self ninpiaTotalSlices];
    if (level >= _mipmapLevelCount || slice >= totalSlices) {
        return NO;
    }
    const NSUInteger mipW = [self ninpiaMipWidth:level];
    const NSUInteger mipH = [self ninpiaMipHeight:level];
    const NSUInteger mipD = [self ninpiaMipDepth:level];
    if (region.size.width == 0u || region.size.height == 0u || region.size.depth == 0u) {
        return NO;
    }
    if (_textureType != MTLTextureType3D && (region.origin.z != 0u || region.size.depth != 1u)) {
        return NO;
    }
    if (region.origin.x > mipW || region.size.width > mipW - region.origin.x ||
        region.origin.y > mipH || region.size.height > mipH - region.origin.y ||
        region.origin.z > mipD || region.size.depth > mipD - region.origin.z) {
        return NO;
    }
    if (_bpe == 0u) {
        return NO;
    }
    if (_isBC) {
        if ((region.origin.x & 3u) != 0u || (region.origin.y & 3u) != 0u) {
            return NO;
        }
    }
    const NSUInteger effW = _isBC ? ((region.size.width + 3u) / 4u) : region.size.width;
    const NSUInteger effH = _isBC ? ((region.size.height + 3u) / 4u) : region.size.height;
    if (effW == 0u || effH == 0u || effW > SIZE_MAX / _bpe) {
        return NO;
    }

    const size_t rowBytes = static_cast<size_t>(effW) * static_cast<size_t>(_bpe);
    const size_t callerBpr =
        (bytesPerRow == 0u && effH == 1u) ? rowBytes : static_cast<size_t>(bytesPerRow);
    if (callerBpr < rowBytes) {
        return NO;
    }
    if (effH > 1u && callerBpr > SIZE_MAX / (effH - 1u)) {
        return NO;
    }

    size_t imgBytes = 0u;
    if (effH <= SIZE_MAX / callerBpr) {
        imgBytes = callerBpr * static_cast<size_t>(effH);
    } else if (region.size.depth > 1u) {
        return NO;
    }

    size_t callerBpi = 0u;
    if (bytesPerImage == 0u && region.size.depth == 1u) {
        callerBpi = 0u;
    } else if (bytesPerImage == 0u) {
        if (imgBytes == 0u) {
            return NO;
        }
        callerBpi = imgBytes;
    } else {
        callerBpi = static_cast<size_t>(bytesPerImage);
        if (region.size.depth > 1u && (imgBytes == 0u || callerBpi < imgBytes)) {
            return NO;
        }
    }
    if (region.size.depth > 1u && callerBpi > SIZE_MAX / (region.size.depth - 1u)) {
        return NO;
    }

    if (_swizzleMode == 0u && !_hasColorLayout) {
        const NSUInteger effOrigX = _isBC ? (region.origin.x / 4u) : region.origin.x;
        const size_t xOff = static_cast<size_t>(effOrigX) * static_cast<size_t>(_bpe);
        if (xOff > _bytesPerRow || rowBytes > _bytesPerRow - xOff) {
            return NO;
        }
    }

    *outRowBytes = rowBytes;
    *outCallerBpr = callerBpr;
    *outCallerBpi = callerBpi;
    return YES;
}

- (void)ninpiaLinearColorLayoutV2TransferIsUpload:(BOOL)isUpload
                                        region:(MTLRegion)region
                                         level:(NSUInteger)level
                                         slice:(NSUInteger)slice
                                    pixelBytes:(void *)pixelBytes
                                      rowBytes:(size_t)rowBytes
                                     callerBpr:(size_t)callerBpr
                                     callerBpi:(size_t)callerBpi
{
    if (!_bo || _bpe == 0u) {
        return;
    }
    if (!_bo->cpu_ptr) {
        if (!_iosurface && _storageMode == MTLStorageModePrivate) {
            [self ninpiaBlitTransferLinearPrivateIsUpload:isUpload
                                                region:region
                                                 level:level
                                                 slice:slice
                                            pixelBytes:pixelBytes
                                              rowBytes:rowBytes
                                             callerBpr:callerBpr
                                             callerBpi:callerBpi];
        }
        return;
    }
    const NSUInteger absLevel = _baseMipLevel + level;
    const NSUInteger absSlice = _baseArraySlice + slice;
    if (absLevel >= NINPIA_COLOR_MAX_MIP_LEVELS || absLevel >= _colorLayout.num_levels) {
        return;
    }
    if (_textureType != MTLTextureType3D && absSlice >= _colorLayout.array_layers) {
        return;
    }
    const ninpia_color_mip_t &mip = _colorLayout.mips[absLevel];
    if (mip.pitch_pixels == 0u || static_cast<uint64_t>(mip.pitch_pixels) > UINT64_MAX / _bpe) {
        return;
    }
    const uint64_t mipBpr = static_cast<uint64_t>(mip.pitch_pixels) * static_cast<uint64_t>(_bpe);
    const uint64_t mipOff = mip.offset;
    const NSUInteger effOrigX = _isBC ? (region.origin.x / 4u) : region.origin.x;
    const NSUInteger effOrigY = _isBC ? (region.origin.y / 4u) : region.origin.y;
    const NSUInteger effH = _isBC ? ((region.size.height + 3u) / 4u) : region.size.height;
    const uint64_t xOff = static_cast<uint64_t>(effOrigX) * static_cast<uint64_t>(_bpe);
    if (xOff > mipBpr || rowBytes > mipBpr - xOff || _boOffset > _bo->size) {
        return;
    }
    NinpiaMTLTexture *syncRoot = [self ninpiaSyncRoot];
    const uint64_t avail = syncRoot->_slabAlloc.pool ? syncRoot->_slabAlloc.size : (_bo->size - _boOffset);
    if (absSlice > 0u && _sliceBytes > 0u &&
        static_cast<uint64_t>(absSlice) > UINT64_MAX / static_cast<uint64_t>(_sliceBytes)) {
        return;
    }
    const uint64_t sliceOff = static_cast<uint64_t>(absSlice) * static_cast<uint64_t>(_sliceBytes);
    if (sliceOff > avail || mipOff > avail - sliceOff) {
        return;
    }
    const uint64_t baseOff = sliceOff + mipOff;
    const uint64_t endRowBytes = xOff + rowBytes;
    const uint64_t lastY = static_cast<uint64_t>(effOrigY + effH - 1u);
    uint8_t *boBase = static_cast<uint8_t *>(_bo->cpu_ptr) + _boOffset;
    uint8_t *hostBase = static_cast<uint8_t *>(pixelBytes);

    for (NSUInteger z = 0u; z < region.size.depth; ++z) {
        uint64_t zSliceOff = 0ull;
        if (_textureType == MTLTextureType3D) {
            const NSUInteger absZ = region.origin.z + z;
            if (_sliceBytes > 0u &&
                static_cast<uint64_t>(absZ) > UINT64_MAX / static_cast<uint64_t>(_sliceBytes)) {
                return;
            }
            zSliceOff = static_cast<uint64_t>(absZ) * static_cast<uint64_t>(_sliceBytes);
        }
        if (zSliceOff > avail - baseOff) {
            return;
        }
        const uint64_t planeOff = baseOff + zSliceOff;
        if (endRowBytes > avail - planeOff ||
            (lastY > 0ull && lastY > (avail - planeOff - endRowBytes) / mipBpr)) {
            return;
        }
        const uint64_t hostZOff = static_cast<uint64_t>(z) * static_cast<uint64_t>(callerBpi);
        for (NSUInteger y = 0u; y < effH; ++y) {
            const uint64_t texOff =
                planeOff + static_cast<uint64_t>(effOrigY + y) * mipBpr + xOff;
            const size_t hostOff =
                static_cast<size_t>(hostZOff) + static_cast<size_t>(y) * callerBpr;
            if (isUpload) {
                memcpy(boBase + texOff, hostBase + hostOff, rowBytes);
            } else {
                memcpy(hostBase + hostOff, boBase + texOff, rowBytes);
            }
        }
    }
    if (isUpload) {
        __asm__ __volatile__("sfence" ::: "memory");
    }
}

- (void)ninpiaBlitTransferLinearPrivateIsUpload:(BOOL)isUpload
                                      region:(MTLRegion)region
                                       level:(NSUInteger)level
                                       slice:(NSUInteger)slice
                                  pixelBytes:(void *)pixelBytes
                                    rowBytes:(size_t)rowBytes
                                   callerBpr:(size_t)callerBpr
                                   callerBpi:(size_t)callerBpi
{
    if (!_device || !pixelBytes || rowBytes == 0u ||
        region.size.width == 0u || region.size.height == 0u || region.size.depth == 0u ||
        rowBytes > SIZE_MAX - 255u) {
        return;
    }
    const NSUInteger effH = _isBC ? ((region.size.height + 3u) / 4u) : region.size.height;
    const size_t stageBpr = (rowBytes + 255u) & ~static_cast<size_t>(255u);
    if (effH == 0u || effH > SIZE_MAX / stageBpr) {
        return;
    }
    const size_t stageBpi = stageBpr * static_cast<size_t>(effH);
    if (region.size.depth > SIZE_MAX / stageBpi) {
        return;
    }
    const size_t stageSize = stageBpi * static_cast<size_t>(region.size.depth);
    if (stageSize == 0u) {
        return;
    }
    id<MTLBuffer> stageBuf = [_device newBufferWithLength:stageSize options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = stageBuf ? [_device ninpiaInternalBlitQueue] : nil;
    uint8_t *stagePtr = stageBuf ? static_cast<uint8_t *>([stageBuf contents]) : nullptr;
    if (!stageBuf || !q || !stagePtr) {
        return;
    }
    uint8_t *hostBase = static_cast<uint8_t *>(pixelBytes);
    if (isUpload) {
        for (NSUInteger z = 0u; z < region.size.depth; ++z) {
            const uint8_t *srcZ = hostBase + static_cast<size_t>(z) * callerBpi;
            uint8_t *dstZ = stagePtr + static_cast<size_t>(z) * stageBpi;
            for (NSUInteger y = 0u; y < effH; ++y) {
                memcpy(dstZ + static_cast<size_t>(y) * stageBpr,
                       srcZ + static_cast<size_t>(y) * callerBpr,
                       rowBytes);
            }
        }
        __asm__ __volatile__("sfence" ::: "memory");
    }
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> bl = cb ? [cb blitCommandEncoder] : nil;
        if (!cb || !bl) {
            return;
        }
        if (isUpload) {
            [bl copyFromBuffer:stageBuf
                  sourceOffset:0u
             sourceBytesPerRow:stageBpr
           sourceBytesPerImage:stageBpi
                    sourceSize:region.size
                     toTexture:self
              destinationSlice:slice
              destinationLevel:level
             destinationOrigin:region.origin];
        } else {
            [bl copyFromTexture:self
                    sourceSlice:slice
                    sourceLevel:level
                   sourceOrigin:region.origin
                     sourceSize:region.size
                       toBuffer:stageBuf
              destinationOffset:0u
         destinationBytesPerRow:stageBpr
       destinationBytesPerImage:stageBpi];
        }
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }
    if (!isUpload) {
        for (NSUInteger z = 0u; z < region.size.depth; ++z) {
            const uint8_t *srcZ = stagePtr + static_cast<size_t>(z) * stageBpi;
            uint8_t *dstZ = hostBase + static_cast<size_t>(z) * callerBpi;
            for (NSUInteger y = 0u; y < effH; ++y) {
                memcpy(dstZ + static_cast<size_t>(y) * callerBpr,
                       srcZ + static_cast<size_t>(y) * stageBpr,
                       rowBytes);
            }
        }
    }
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage
{
    if (!pixelBytes) {
        return;
    }

    size_t rowBytes = 0u;
    size_t srcBpr = 0u;
    size_t srcBpi = 0u;
    if (![self ninpiaValidateRegion:region
                           level:level
                           slice:slice
                     bytesPerRow:bytesPerRow
                   bytesPerImage:bytesPerImage
                     outRowBytes:&rowBytes
                    outCallerBpr:&srcBpr
                    outCallerBpi:&srcBpi]) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("tex.replaceRegion: rejected (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
                         (unsigned long)_pixelFormat,
                         (unsigned long)_width,
                         (unsigned long)_height,
                         (unsigned long)_depth,
                         (unsigned long)_storageMode,
                         (unsigned long)level,
                         (unsigned long)slice,
                         (unsigned long)region.origin.x,
                         (unsigned long)region.origin.y,
                         (unsigned long)region.origin.z,
                         (unsigned long)region.size.width,
                         (unsigned long)region.size.height,
                         (unsigned long)region.size.depth,
                         (unsigned long)bytesPerRow,
                         (unsigned long)bytesPerImage);
        }
        return;
    }

    if (_iosurfaceShadow && _swizzleMode != 0u) {
        if (!_iosurface) {
            return;
        }
        NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
        NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
        id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
        @synchronized(syncLock) {
            if (IOSurfaceLock(_iosurface, 0, nullptr) != kIOReturnSuccess) {
                return;
            }
            const size_t pc = IOSurfaceGetPlaneCount(_iosurface);
            const bool planeValid = (pc == 0u) ? (_plane == 0u) : (_plane < pc);
            void *base = IOSurfaceGetBaseAddress(_iosurface);
            const size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
            uint8_t *dstBase = planeValid
                ? static_cast<uint8_t *>(
                      (pc > 0u) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _plane) : base)
                : nullptr;
            const size_t dstBpr = planeValid
                ? ((pc > 0u) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _plane)
                             : IOSurfaceGetBytesPerRow(_iosurface))
                : 0u;
            const size_t endRowBytes =
                static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe) + rowBytes;
            bool inBounds = false;
            if (base && dstBase && allocSz > 0u &&
                reinterpret_cast<uintptr_t>(dstBase) >= reinterpret_cast<uintptr_t>(base) &&
                dstBpr >= endRowBytes) {
                const uint64_t off = static_cast<uint64_t>(
                    reinterpret_cast<uintptr_t>(dstBase) - reinterpret_cast<uintptr_t>(base));
                if (off < allocSz) {
                    const uint64_t avail = static_cast<uint64_t>(allocSz) - off;
                    const uint64_t lastY = static_cast<uint64_t>(region.origin.y + region.size.height - 1u);
                    inBounds = (endRowBytes <= avail) &&
                               (lastY <= (avail - endRowBytes) / dstBpr);
                }
            }
            if (inBounds) {
                const uint8_t *src = static_cast<const uint8_t *>(pixelBytes);
                const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
                for (NSUInteger y = 0u; y < region.size.height; ++y) {
                    memcpy(dstBase + (static_cast<size_t>(region.origin.y + y) * dstBpr) + xOff,
                           src + static_cast<size_t>(y) * srcBpr,
                           rowBytes);
                }
            }
            IOSurfaceUnlock(_iosurface, 0, nullptr);
            if (inBounds) {
                if (bk) {
                    bk->_shadowSynced = NO;
                } else {
                    syncRoot->_iosurfaceShadowSynced = NO;
                }
            }
        }
        return;
    }

    if (_swizzleMode != 0u) {
        const int trc = ninpia_tiled_texture_transfer_ex(_device,
                                                      self,
                                                      /*isUpload=*/true,
                                                      region,
                                                      level,
                                                      slice,
                                                      const_cast<void *>(pixelBytes),
                                                      srcBpr,
                                                      srcBpi);
        if (trc != 0 && ninpia_diag_level() >= 1) {
            ninpia_diag_log("tex.replaceRegion: tiled transfer failed rc=%d (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
                         trc,
                         (unsigned long)_pixelFormat,
                         (unsigned long)_width,
                         (unsigned long)_height,
                         (unsigned long)_depth,
                         (unsigned long)_storageMode,
                         (unsigned long)level,
                         (unsigned long)slice,
                         (unsigned long)region.origin.x,
                         (unsigned long)region.origin.y,
                         (unsigned long)region.origin.z,
                         (unsigned long)region.size.width,
                         (unsigned long)region.size.height,
                         (unsigned long)region.size.depth,
                         (unsigned long)bytesPerRow,
                         (unsigned long)bytesPerImage);
        }
        return;
    }

    if (_hasColorLayout) {
        [self ninpiaLinearColorLayoutV2TransferIsUpload:YES
                                              region:region
                                               level:level
                                               slice:slice
                                          pixelBytes:const_cast<void *>(pixelBytes)
                                            rowBytes:rowBytes
                                           callerBpr:srcBpr
                                           callerBpi:srcBpi];
        return;
    }

    bool locked = false;
    const bool isFullReplace =
        (region.origin.x == 0u && region.origin.y == 0u &&
         region.size.width == _width && region.size.height == _height);
    if (_iosurface && !_iosurfaceShadow) {
        if (IOSurfaceLock(_iosurface, 0, nullptr) != kIOReturnSuccess) {
            return;
        }
        locked = true;
    }

    if (_iosurfaceShadow) {
        NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
        NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
        id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
        @synchronized(syncLock) {
            if (!isFullReplace) {
                /* Preserve unmodified host IOSurface pixels before partial shadow write. */
                [self ninpiaSyncFromIOSurfaceIfNeeded];
            }
            uint8_t *dstBase = static_cast<uint8_t *>([self ninpiaCpuPtr]);
            if (dstBase) {
                const uint8_t *src = static_cast<const uint8_t *>(pixelBytes);
                const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
                for (NSUInteger y = 0u; y < region.size.height; ++y) {
                    uint8_t *dstRow =
                        dstBase + (static_cast<size_t>(region.origin.y + y) * _bytesPerRow) + xOff;
                    const uint8_t *srcRow = src + static_cast<size_t>(y) * srcBpr;
                    memcpy(dstRow, srcRow, rowBytes);
                }
            } else if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("tex.replaceRegion: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
                             (unsigned long)_pixelFormat,
                             (unsigned long)_width,
                             (unsigned long)_height,
                             (unsigned long)_storageMode,
                             (unsigned long)_bytesPerRow);
            }
            [self ninpiaSyncLinearToIOSurfaceLocked];
        }
    } else {
        if (_bufferShadow && !isFullReplace) {
            [self ninpiaSyncFromParentBuffer];
        }
        uint8_t *dstBase = static_cast<uint8_t *>([self ninpiaCpuPtr]);
        if (dstBase) {
            const uint8_t *src = static_cast<const uint8_t *>(pixelBytes);
            const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
            const size_t sliceOff = static_cast<size_t>(slice) * static_cast<size_t>(_sliceBytes);
            for (NSUInteger y = 0u; y < region.size.height; ++y) {
                uint8_t *dstRow =
                    dstBase + sliceOff + (static_cast<size_t>(region.origin.y + y) * _bytesPerRow) + xOff;
                const uint8_t *srcRow = src + static_cast<size_t>(y) * srcBpr;
                memcpy(dstRow, srcRow, rowBytes);
            }
            if (!_iosurface && !_bufferShadow) {
                __asm__ __volatile__("sfence" ::: "memory");
            }
        } else if (!_iosurface && _storageMode == MTLStorageModePrivate && _bo) {
            [self ninpiaBlitTransferLinearPrivateIsUpload:YES
                                                region:region
                                                 level:level
                                                 slice:slice
                                            pixelBytes:const_cast<void *>(pixelBytes)
                                              rowBytes:rowBytes
                                             callerBpr:srcBpr
                                             callerBpi:srcBpi];
        } else if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("tex.replaceRegion: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
                         (unsigned long)_pixelFormat,
                         (unsigned long)_width,
                         (unsigned long)_height,
                         (unsigned long)_storageMode,
                         (unsigned long)_bytesPerRow);
        }
        if (locked) {
            IOSurfaceUnlock(_iosurface, 0, nullptr);
        }
        if (_bufferShadow) {
            [self ninpiaSyncToParentBuffer];
        }
    }
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
{
    [self replaceRegion:region
            mipmapLevel:level
                  slice:0u
              withBytes:pixelBytes
            bytesPerRow:bytesPerRow
          bytesPerImage:0u];
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice
{
    if (!pixelBytes) {
        return;
    }

    size_t rowBytes = 0u;
    size_t dstBpr = 0u;
    size_t dstBpi = 0u;
    if (![self ninpiaValidateRegion:region
                           level:level
                           slice:slice
                     bytesPerRow:bytesPerRow
                   bytesPerImage:bytesPerImage
                     outRowBytes:&rowBytes
                    outCallerBpr:&dstBpr
                    outCallerBpi:&dstBpi]) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("tex.getBytes: rejected (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
                         (unsigned long)_pixelFormat,
                         (unsigned long)_width,
                         (unsigned long)_height,
                         (unsigned long)_depth,
                         (unsigned long)_storageMode,
                         (unsigned long)level,
                         (unsigned long)slice,
                         (unsigned long)region.origin.x,
                         (unsigned long)region.origin.y,
                         (unsigned long)region.origin.z,
                         (unsigned long)region.size.width,
                         (unsigned long)region.size.height,
                         (unsigned long)region.size.depth,
                         (unsigned long)bytesPerRow,
                         (unsigned long)bytesPerImage);
        }
        return;
    }

    if (_iosurfaceShadow && _swizzleMode != 0u) {
        if (!_iosurface) {
            return;
        }
        NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
        NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
        id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
        @synchronized(syncLock) {
            if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
                return;
            }
            const size_t pc = IOSurfaceGetPlaneCount(_iosurface);
            const bool planeValid = (pc == 0u) ? (_plane == 0u) : (_plane < pc);
            void *base = IOSurfaceGetBaseAddress(_iosurface);
            const size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
            const uint8_t *srcBase = planeValid
                ? static_cast<const uint8_t *>(
                      (pc > 0u) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _plane) : base)
                : nullptr;
            const size_t srcBpr = planeValid
                ? ((pc > 0u) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _plane)
                             : IOSurfaceGetBytesPerRow(_iosurface))
                : 0u;
            const size_t endRowBytes =
                static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe) + rowBytes;
            bool inBounds = false;
            if (base && srcBase && allocSz > 0u &&
                reinterpret_cast<uintptr_t>(srcBase) >= reinterpret_cast<uintptr_t>(base) &&
                srcBpr >= endRowBytes) {
                const uint64_t off = static_cast<uint64_t>(
                    reinterpret_cast<uintptr_t>(srcBase) - reinterpret_cast<uintptr_t>(base));
                if (off < allocSz) {
                    const uint64_t avail = static_cast<uint64_t>(allocSz) - off;
                    const uint64_t lastY = static_cast<uint64_t>(region.origin.y + region.size.height - 1u);
                    inBounds = (endRowBytes <= avail) &&
                               (lastY <= (avail - endRowBytes) / srcBpr);
                }
            }
            if (inBounds) {
                uint8_t *dst = static_cast<uint8_t *>(pixelBytes);
                const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
                for (NSUInteger y = 0u; y < region.size.height; ++y) {
                    memcpy(dst + static_cast<size_t>(y) * dstBpr,
                           srcBase + (static_cast<size_t>(region.origin.y + y) * srcBpr) + xOff,
                           rowBytes);
                }
            }
            IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
        }
        return;
    }

    if (_swizzleMode != 0u) {
        const int trc = ninpia_tiled_texture_transfer_ex(_device,
                                                      self,
                                                      /*isUpload=*/false,
                                                      region,
                                                      level,
                                                      slice,
                                                      pixelBytes,
                                                      dstBpr,
                                                      dstBpi);
        if (trc != 0 && ninpia_diag_level() >= 1) {
            ninpia_diag_log("tex.getBytes: tiled transfer failed rc=%d (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
                         trc,
                         (unsigned long)_pixelFormat,
                         (unsigned long)_width,
                         (unsigned long)_height,
                         (unsigned long)_depth,
                         (unsigned long)_storageMode,
                         (unsigned long)level,
                         (unsigned long)slice,
                         (unsigned long)region.origin.x,
                         (unsigned long)region.origin.y,
                         (unsigned long)region.origin.z,
                         (unsigned long)region.size.width,
                         (unsigned long)region.size.height,
                         (unsigned long)region.size.depth,
                         (unsigned long)bytesPerRow,
                         (unsigned long)bytesPerImage);
        }
        return;
    }

    if (_hasColorLayout) {
        [self ninpiaLinearColorLayoutV2TransferIsUpload:NO
                                              region:region
                                               level:level
                                               slice:slice
                                          pixelBytes:pixelBytes
                                            rowBytes:rowBytes
                                           callerBpr:dstBpr
                                           callerBpi:dstBpi];
        return;
    }

    bool locked = false;
    if (_iosurface && !_iosurfaceShadow) {
        if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            return;
        }
        locked = true;
    }
    if (_iosurfaceShadow) {
        NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
        NinpiaMTLTexture *syncRoot = bk ? nil : [self ninpiaSyncRoot];
        id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
        @synchronized(syncLock) {
            [self ninpiaSyncFromIOSurfaceIfNeeded];
            const uint8_t *srcBase = static_cast<const uint8_t *>([self ninpiaCpuPtr]);
            if (srcBase) {
                uint8_t *dst = static_cast<uint8_t *>(pixelBytes);
                const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
                for (NSUInteger y = 0u; y < region.size.height; ++y) {
                    const uint8_t *srcRow =
                        srcBase + (static_cast<size_t>(region.origin.y + y) * _bytesPerRow) + xOff;
                    uint8_t *dstRow = dst + static_cast<size_t>(y) * dstBpr;
                    memcpy(dstRow, srcRow, rowBytes);
                }
            } else if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("tex.getBytes: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
                             (unsigned long)_pixelFormat,
                             (unsigned long)_width,
                             (unsigned long)_height,
                             (unsigned long)_storageMode,
                             (unsigned long)_bytesPerRow);
            }
        }
    } else {
        if (_bufferShadow) {
            [self ninpiaSyncFromParentBuffer];
        }
        const uint8_t *srcBase = static_cast<const uint8_t *>([self ninpiaCpuPtr]);
        if (srcBase) {
            uint8_t *dst = static_cast<uint8_t *>(pixelBytes);
            const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
            const size_t sliceOff = static_cast<size_t>(slice) * static_cast<size_t>(_sliceBytes);
            for (NSUInteger y = 0u; y < region.size.height; ++y) {
                const uint8_t *srcRow =
                    srcBase + sliceOff + (static_cast<size_t>(region.origin.y + y) * _bytesPerRow) + xOff;
                uint8_t *dstRow = dst + static_cast<size_t>(y) * dstBpr;
                memcpy(dstRow, srcRow, rowBytes);
            }
        } else if (!_iosurface && _storageMode == MTLStorageModePrivate && _bo) {
            [self ninpiaBlitTransferLinearPrivateIsUpload:NO
                                                region:region
                                                 level:level
                                                 slice:slice
                                            pixelBytes:pixelBytes
                                              rowBytes:rowBytes
                                             callerBpr:dstBpr
                                             callerBpi:dstBpi];
        } else if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("tex.getBytes: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
                         (unsigned long)_pixelFormat,
                         (unsigned long)_width,
                         (unsigned long)_height,
                         (unsigned long)_storageMode,
                         (unsigned long)_bytesPerRow);
        }
        if (locked) {
            IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
        }
    }
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
{
    [self getBytes:pixelBytes
       bytesPerRow:bytesPerRow
     bytesPerImage:0u
        fromRegion:region
       mipmapLevel:level
             slice:0u];
}

/* --------------------------------------------------------------------------
 * Texture views (retain parent, never double-free shared BO)
 * -------------------------------------------------------------------------- */
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
{
    if (_isDepthStencil) {
        const bool sameDs = (pixelFormat == _pixelFormat);
        const bool stencilView =
            ((_pixelFormat == MTLPixelFormatDepth32Float_Stencil8 &&
              pixelFormat == MTLPixelFormatX32_Stencil8) ||
             (_pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8 &&
              pixelFormat == MTLPixelFormatX24_Stencil8));
        if (!sameDs && !stencilView) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("newTextureView: nil (depth-stencil src fmt=%lu -> %lu)",
                             (unsigned long)_pixelFormat, (unsigned long)pixelFormat);
            }
            return nil;
        }
        const NSUInteger selfTotalSlices = [self ninpiaTotalSlices];
        if (levelRange.length == 0u ||
            levelRange.location >= _mipmapLevelCount ||
            levelRange.length > _mipmapLevelCount - levelRange.location ||
            sliceRange.length == 0u ||
            sliceRange.length > kNinpiaMaxArrayLength ||
            sliceRange.location >= selfTotalSlices ||
            sliceRange.length > selfTotalSlices - sliceRange.location) {
            return nil;
        }
        const NSUInteger viewW = [self ninpiaMipWidth:levelRange.location];
        const NSUInteger viewH = [self ninpiaMipHeight:levelRange.location];
        const NSUInteger srcSamples = _sampleCount ? _sampleCount : 1u;
        bool dsViewTypeOk = false;
        switch (textureType) {
        case MTLTextureType2D:
            dsViewTypeOk = (sliceRange.length == 1u && srcSamples == 1u);
            break;
        case MTLTextureType2DArray:
            dsViewTypeOk = (sliceRange.length <= kNinpiaMaxArrayLength && srcSamples == 1u);
            break;
        case MTLTextureTypeCube:
            dsViewTypeOk = (sliceRange.length == 6u && viewW == viewH && srcSamples == 1u);
            break;
        case MTLTextureTypeCubeArray:
            dsViewTypeOk = ((sliceRange.length % 6u) == 0u && sliceRange.length <= 2046u &&
                            viewW == viewH && srcSamples == 1u);
            break;
        case MTLTextureType2DMultisample:
            dsViewTypeOk = (sliceRange.length == 1u && levelRange.length == 1u &&
                            _textureType == MTLTextureType2DMultisample);
            break;
        default:
            dsViewTypeOk = false;
            break;
        }
        if (!dsViewTypeOk) {
            return nil;
        }
        NinpiaMTLTexture *view = [[NinpiaMTLTexture alloc] init];
        if (!view) {
            return nil;
        }
        view->_device = _device;
        view->_bo = _bo;
        view->_gpuVA = [self ninpiaRootGpuVA];
        view->_resId = _device ? [_device ninpiaAllocResId] : 0u;
        view->_pixelFormat = pixelFormat;
        view->_textureType = textureType;
        view->_width = viewW;
        view->_height = viewH;
        view->_depth = 1u;
        view->_mipmapLevelCount = levelRange.length;
        view->_arrayLength = (textureType == MTLTextureTypeCubeArray)
                                 ? (sliceRange.length / 6u)
                                 : (textureType == MTLTextureTypeCube ? 1u : sliceRange.length);
        view->_sampleCount = srcSamples;
        view->_parentRelativeLevel = levelRange.location;
        view->_parentRelativeSlice = sliceRange.location;
        view->_baseMipLevel = _baseMipLevel + levelRange.location;
        view->_baseArraySlice = _baseArraySlice + sliceRange.location;
        view->_rootWidth = _rootWidth ? _rootWidth : _width;
        view->_rootHeight = _rootHeight ? _rootHeight : _height;
        view->_rootDepth = 1u;
        view->_rootMipmapLevelCount = _rootMipmapLevelCount ? _rootMipmapLevelCount : _mipmapLevelCount;
        view->_rootArrayLength = _rootArrayLength ? _rootArrayLength : _arrayLength;
        view->_bpe = stencilView ? 1u : _bpe;
        view->_sliceBytes = _sliceBytes;
        view->_usage = _usage;
        view->_storageMode = _storageMode;
        view->_resourceOptions = _resourceOptions;
        view->_purgeableState = MTLPurgeableStateNonVolatile;
        view->_parentTexture = self;
        view->_swizzle = _swizzle;
        view->_heap = _heap;
        view->_heapOffset = _heapOffset;
        view->_boOffset = _boOffset;
        view->_ownsBo = NO;
        view->_allocTimeoutGen = _allocTimeoutGen;
        view->_isDepthStencil = YES;
        view->_isStencilView = (stencilView || _isStencilView) ? YES : NO;
        view->_dsLayout = _dsLayout;
        view->_zGpuVA = _zGpuVA;
        view->_sGpuVA = _sGpuVA;
        if (_htileEnabled && !view->_isStencilView &&
            view->_baseMipLevel == 0u && view->_baseArraySlice == 0u) {
            view->_htileEnabled = YES;
            view->_htileVA = _htileVA;
            view->_htileSize = _htileSize;
        }
        view->_lastClearDepth = 1.0f;
        view->_swizzleMode = view->_isStencilView ? _dsLayout.s_swizzle_mode : _dsLayout.z_swizzle_mode;
        view->_epitch = view->_isStencilView ? _dsLayout.s_epitch : _dsLayout.z_epitch;
        view->_sampleable = YES;
        view->_renderable = stencilView ? NO : YES;
        return view;
    }
    uint32_t newBpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool newSampleable = false;
    bool newRenderable = false;
    if (!ninpia_mtl_format_info(pixelFormat, &newBpe, &gfmt, &newSampleable, &newRenderable) ||
        newBpe != _bpe) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newTextureView: nil (fmt mismatch src=%lu/bpe=%lu -> dst=%lu/bpe=%u)",
                         (unsigned long)_pixelFormat, (unsigned long)_bpe,
                         (unsigned long)pixelFormat, newBpe);
        }
        return nil;
    }
    bool dimOk = false;
    (void)ninpia_mtl_tex_type_to_dim(textureType, &dimOk);
    if (!dimOk) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newTextureView: nil (unsupported type=%lu srcType=%lu)",
                         (unsigned long)textureType, (unsigned long)_textureType);
        }
        return nil;
    }
    const NSUInteger selfTotalSlices = [self ninpiaTotalSlices];
    if (levelRange.length == 0u ||
        levelRange.location >= _mipmapLevelCount ||
        levelRange.length > _mipmapLevelCount - levelRange.location ||
        sliceRange.length == 0u ||
        sliceRange.length > kNinpiaMaxArrayLength ||
        sliceRange.location >= selfTotalSlices ||
        sliceRange.length > selfTotalSlices - sliceRange.location) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newTextureView: nil (range levels=%lu+%lu/%lu slices=%lu+%lu/%lu)",
                         (unsigned long)levelRange.location, (unsigned long)levelRange.length,
                         (unsigned long)_mipmapLevelCount,
                         (unsigned long)sliceRange.location, (unsigned long)sliceRange.length,
                         (unsigned long)selfTotalSlices);
        }
        return nil;
    }

    const NSUInteger viewW = [self ninpiaMipWidth:levelRange.location];
    const NSUInteger viewH = [self ninpiaMipHeight:levelRange.location];
    const NSUInteger viewD = [self ninpiaMipDepth:levelRange.location];
    const NSUInteger srcSamples = _sampleCount ? _sampleCount : 1u;

    bool viewTypeOk = false;
    switch (textureType) {
    case MTLTextureType1D:
        viewTypeOk = (sliceRange.length == 1u && viewH == 1u && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureType1DArray:
        viewTypeOk = (sliceRange.length <= kNinpiaMaxArrayLength && viewH == 1u && viewD == 1u &&
                      srcSamples == 1u);
        break;
    case MTLTextureType2D:
        viewTypeOk = (sliceRange.length == 1u && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureType2DArray:
        viewTypeOk = (sliceRange.length <= kNinpiaMaxArrayLength && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureType3D:
        viewTypeOk = (sliceRange.length == 1u && _textureType == MTLTextureType3D &&
                      srcSamples == 1u);
        break;
    case MTLTextureTypeCube:
        viewTypeOk = (sliceRange.length == 6u && viewW == viewH && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureTypeCubeArray:
        viewTypeOk = ((sliceRange.length % 6u) == 0u && sliceRange.length <= 2046u &&
                      viewW == viewH && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureType2DMultisample:
        viewTypeOk = (sliceRange.length == 1u && levelRange.length == 1u &&
                      _textureType == MTLTextureType2DMultisample);
        break;
    default:
        viewTypeOk = false;
        break;
    }
    if (!viewTypeOk || (_textureType == MTLTextureType2DMultisample &&
                        textureType != MTLTextureType2DMultisample)) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newTextureView: nil (incompatible type=%lu srcType=%lu %lux%lux%lu samp=%lu slices=%lu)",
                         (unsigned long)textureType, (unsigned long)_textureType,
                         (unsigned long)viewW, (unsigned long)viewH, (unsigned long)viewD,
                         (unsigned long)srcSamples, (unsigned long)sliceRange.length);
        }
        return nil;
    }

    if ((textureType == MTLTextureType2DArray || textureType == MTLTextureType1DArray) &&
        _swizzleMode == 0u && !_hasColorLayout) {
        const uint64_t rawRow = static_cast<uint64_t>(_width) * static_cast<uint64_t>(newBpe);
        if (rawRow > UINT64_MAX - 255ull) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("newTextureView: nil (2DArray row overflow w=%lu bpe=%u)",
                             (unsigned long)_width, newBpe);
            }
            return nil;
        }
        const uint64_t natBpr = (rawRow + 255ull) & ~255ull;
        if (static_cast<uint64_t>(_bytesPerRow) != natBpr) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("newTextureView: nil (2DArray bpr=%lu != natBpr=%llu)",
                             (unsigned long)_bytesPerRow, (unsigned long long)natBpr);
            }
            return nil;
        }
    }

    uint64_t viewGpuVA = 0ull;
    NSUInteger viewByteOffset = 0u;
    NSUInteger viewBaseMip = 0u;
    NSUInteger viewBaseSlice = 0u;
    if (_swizzleMode != 0u || _hasColorLayout) {
        /* GFX11 rule: NEVER bake mip/slice byte offset into base GPU VA for tiled or v2 layouts. */
        viewGpuVA = [self ninpiaRootGpuVA];
        viewByteOffset = 0u;
        viewBaseMip = _baseMipLevel + levelRange.location;
        viewBaseSlice = _baseArraySlice + sliceRange.location;
    } else {
        /* Preserve exact M7A legacy linear single-mip view behavior (Test 8a). */
        if (levelRange.location != 0u || levelRange.length != 1u) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("newTextureView: nil (legacy linear levels=%lu+%lu)",
                             (unsigned long)levelRange.location, (unsigned long)levelRange.length);
            }
            return nil;
        }
        if (sliceRange.location > 0u && _sliceBytes > 0u &&
            static_cast<uint64_t>(sliceRange.location) > UINT64_MAX / static_cast<uint64_t>(_sliceBytes)) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("newTextureView: nil (slice offset overflow)");
            }
            return nil;
        }
        const uint64_t sliceOffBytes =
            static_cast<uint64_t>(sliceRange.location) * static_cast<uint64_t>(_sliceBytes);
        if (sliceOffBytes > static_cast<uint64_t>(NSUIntegerMax) ||
            _viewByteOffset > NSUIntegerMax - static_cast<NSUInteger>(sliceOffBytes)) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("newTextureView: nil (viewByteOffset overflow)");
            }
            return nil;
        }
        viewGpuVA = ninpia_va_canonical(_gpuVA + sliceOffBytes);
        viewByteOffset = _viewByteOffset + static_cast<NSUInteger>(sliceOffBytes);
        viewBaseMip = 0u;
        viewBaseSlice = 0u;
    }

    NinpiaMTLTexture *view = [[NinpiaMTLTexture alloc] init];
    if (!view) {
        return nil;
    }

    view->_device = _device;
    view->_bo = _bo;
    view->_ioBacking = _ioBacking;
    view->_gpuVA = viewGpuVA;
    view->_resId = _device ? [_device ninpiaAllocResId] : 0u;
    view->_iosurface = _iosurface;
    if (view->_iosurface) {
        CFRetain(view->_iosurface);
    }
    view->_plane = _plane;
    view->_pixelFormat = pixelFormat;
    view->_textureType = textureType;
    view->_width = viewW;
    view->_height = viewH;
    view->_depth = viewD;
    view->_mipmapLevelCount = levelRange.length;
    view->_arrayLength = (textureType == MTLTextureTypeCubeArray)
                             ? (sliceRange.length / 6u)
                             : (textureType == MTLTextureTypeCube ? 1u : sliceRange.length);
    view->_sampleCount = srcSamples;
    view->_parentRelativeLevel = levelRange.location;
    view->_parentRelativeSlice = sliceRange.location;
    view->_baseMipLevel = viewBaseMip;
    view->_baseArraySlice = viewBaseSlice;
    view->_rootWidth = _rootWidth ? _rootWidth : _width;
    view->_rootHeight = _rootHeight ? _rootHeight : _height;
    view->_rootDepth = _rootDepth ? _rootDepth : _depth;
    view->_rootMipmapLevelCount = _rootMipmapLevelCount ? _rootMipmapLevelCount : _mipmapLevelCount;
    view->_rootArrayLength = _rootArrayLength ? _rootArrayLength : _arrayLength;
    view->_bytesPerRow = _bytesPerRow;
    view->_sliceBytes = _sliceBytes;
    view->_viewByteOffset = viewByteOffset;
    view->_bpe = newBpe;
    view->_usage = _usage;
    view->_storageMode = _storageMode;
    view->_resourceOptions = _resourceOptions;
    view->_isShareable = _isShareable;
    view->_isFramebufferOnly = _isFramebufferOnly;
    view->_isDrawable = _isDrawable;
    view->_purgeableState = MTLPurgeableStateNonVolatile;
    view->_parentTexture = self;
    view->_parentBuffer = _parentBuffer;
    view->_bufferOffset = _bufferOffset;
    view->_bufferBytesPerRow = _bufferBytesPerRow;
    view->_bufferShadow = _bufferShadow;
    view->_swizzle = _swizzle;
    view->_heap = _heap;
    view->_heapOffset = _heapOffset;
    view->_boOffset = _boOffset;
    view->_heapAllocSize = 0u;
    view->_ownsBo = NO;
    view->_aliasable = NO;
    view->_allocTimeoutGen = _allocTimeoutGen;
    view->_iosurfaceShadow = _iosurfaceShadow;
    view->_iosurfaceHostBpr = _iosurfaceHostBpr;
    view->_swizzleMode = _swizzleMode;
    view->_epitch = _epitch;
    view->_tileSwizzle = _tileSwizzle;
    if (_hasColorLayout) {
        view->_colorLayout = _colorLayout;
        view->_hasColorLayout = YES;
    }
    if (_dccEnabled &&
        (textureType == MTLTextureType2D || textureType == MTLTextureType2DArray) &&
        ninpia_dcc_views_compatible(_pixelFormat, pixelFormat) &&
        levelRange.location == 0u && levelRange.length == 1u &&
        sliceRange.location == 0u && sliceRange.length == 1u &&
        newBpe == _bpe) {
        view->_dccEnabled = _dccEnabled;
        view->_dccMetaVA = _dccMetaVA;
        view->_dccMetaSize = _dccMetaSize;
        view->_dccMetaAlign = _dccMetaAlign;
        view->_dccPipeAligned = _dccPipeAligned;
        view->_dccIndep64B = _dccIndep64B;
        view->_dccIndep128B = _dccIndep128B;
        view->_dccMaxCompBlock = _dccMaxCompBlock;
    }
    view->_sampleable = newSampleable ? YES : NO;
    view->_renderable = newRenderable ? YES : NO;
    view->_isBC = ninpia_mtl_is_bc_format(pixelFormat) ? YES : NO;
    return view;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:_textureType
                                        levels:NSMakeRange(0u, _mipmapLevelCount)
                                        slices:NSMakeRange(0u, [self ninpiaTotalSlices])];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle
{
    id<MTLTexture> raw = [self newTextureViewWithPixelFormat:pixelFormat
                                                 textureType:textureType
                                                      levels:levelRange
                                                      slices:sliceRange];
    if ([raw isKindOfClass:[NinpiaMTLTexture class]]) {
        NinpiaMTLTexture *v = static_cast<NinpiaMTLTexture *>(raw);
        if (swizzle.red <= MTLTextureSwizzleAlpha &&
            swizzle.green <= MTLTextureSwizzleAlpha &&
            swizzle.blue <= MTLTextureSwizzleAlpha &&
            swizzle.alpha <= MTLTextureSwizzleAlpha) {
            v->_swizzle = ninpia_swizzle_compose(_swizzle, swizzle);
        }
    }
    return raw;
}

- (id<MTLTexture>)newTextureViewWithDescriptor:(id)viewDesc
{
    if (!viewDesc) {
        return nil;
    }
    MTLPixelFormat fmt = _pixelFormat;
    MTLTextureType tt = _textureType;
    NSRange levels = NSMakeRange(0u, _mipmapLevelCount);
    NSRange slices = NSMakeRange(0u, [self ninpiaTotalSlices]);
    MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsDefault;
    if ([viewDesc respondsToSelector:@selector(pixelFormat)]) {
        fmt = ((MTLPixelFormat (*)(id, SEL))objc_msgSend)(viewDesc, @selector(pixelFormat));
    }
    if ([viewDesc respondsToSelector:@selector(textureType)]) {
        tt = ((MTLTextureType (*)(id, SEL))objc_msgSend)(viewDesc, @selector(textureType));
    }
    if ([viewDesc respondsToSelector:@selector(levelRange)]) {
        levels = ((NSRange (*)(id, SEL))objc_msgSend)(viewDesc, @selector(levelRange));
    }
    if ([viewDesc respondsToSelector:@selector(sliceRange)]) {
        slices = ((NSRange (*)(id, SEL))objc_msgSend)(viewDesc, @selector(sliceRange));
    }
    if ([viewDesc respondsToSelector:@selector(swizzle)]) {
        swz = ((MTLTextureSwizzleChannels (*)(id, SEL))objc_msgSend)(viewDesc, @selector(swizzle));
    }
    return [self newTextureViewWithPixelFormat:fmt
                                   textureType:tt
                                        levels:levels
                                        slices:slices
                                       swizzle:swz];
}

/* --------------------------------------------------------------------------
 * MTLTexture / MTLResource properties
 * -------------------------------------------------------------------------- */
- (id<MTLDevice>)device { return _device; }
- (MTLPixelFormat)pixelFormat { return _pixelFormat; }
- (MTLTextureType)textureType { return _textureType; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _mipmapLevelCount; }
- (NSUInteger)sampleCount { return _sampleCount ? _sampleCount : 1u; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage
{
    if (_usage == MTLTextureUsageUnknown) {
        /* MTLTextureUsageUnknown (0) leaves usage unspecified (e.g. QuartzCore CAMetalLayer
         * drawables via newTextureWithDescriptor:iosurface:plane:). Report conservative
         * hardware-valid capabilities so CoreImage CIRenderDestination (which requires
         * MTLTextureUsageShaderWrite) accepts color drawables while keeping compressed,
         * depth/stencil, and MSAA textures free of unsupported ShaderWrite flags. */
        MTLTextureUsage u = MTLTextureUsageShaderRead;
        if (_isDepthStencil) {
            u |= MTLTextureUsageRenderTarget;
        } else if (!_isBC) {
            u |= MTLTextureUsageRenderTarget;
            if (_sampleCount <= 1u &&
                _textureType != MTLTextureType2DMultisample &&
                _textureType != MTLTextureType2DMultisampleArray) {
                u |= MTLTextureUsageShaderWrite;
            }
        }
        return u;
    }
    return _usage;
}
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLResourceOptions)resourceOptions { return _resourceOptions; }

- (MTLCPUCacheMode)cpuCacheMode
{
    return (MTLCPUCacheMode)((_resourceOptions & MTLResourceCPUCacheModeMask) >>
                             MTLResourceCPUCacheModeShift);
}

- (MTLHazardTrackingMode)hazardTrackingMode
{
    return (MTLHazardTrackingMode)((_resourceOptions & MTLResourceHazardTrackingModeMask) >>
                                   MTLResourceHazardTrackingModeShift);
}

- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (id<MTLTexture>)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return _parentRelativeLevel; }
- (NSUInteger)parentRelativeSlice { return _parentRelativeSlice; }
- (id<MTLBuffer>)buffer { return _parentBuffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }

- (id<MTLResource>)rootResource
{
    if (_parentBuffer) {
        return _parentBuffer;
    }
    NinpiaMTLTexture *cur = _parentTexture;
    while (cur && cur->_parentTexture) {
        cur = cur->_parentTexture;
    }
    return cur;
}

- (BOOL)isShareable { return _parentTexture ? NO : (_isShareable || _iosurface != nullptr); }
- (BOOL)isFramebufferOnly {
    NinpiaMTLTexture *r = _parentTexture ? [self ninpiaSyncRoot] : self;
    return r ? r->_isFramebufferOnly : _isFramebufferOnly;
}
- (BOOL)allowGPUOptimizedContents { return NO; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLResourceID)gpuResourceID
{
    const uint64_t cached = _srdCachedVa.load(std::memory_order_acquire);
    if (cached != 0ull) {
        return MTLResourceID{ cached };
    }
    os_unfair_lock_lock(&_stateLock);
    if (_srdAlloc.pool && _srdAlloc.gpu_va != 0ull) {
        const uint64_t cva = ninpia_va_canonical(_srdAlloc.gpu_va);
        _srdCachedVa.store(cva, std::memory_order_release);
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ cva };
    }
    if (!_device || !_device->_srdSlabPoolInit || _gpuVA == 0ull) {
        const uint64_t rid = _resId;
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ rid };
    }
    uint32_t srd[8] = {};
    if (ninpia_make_tex_srd_for_argbuf(self, srd) != 0) {
        const uint64_t rid = _resId;
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ rid };
    }
    ninpia_slab_alloc_t alloc{};
    if (ninpia_slab_alloc(&_device->_srdSlabPool, 32u, 32u, &alloc) != 0) {
        const uint64_t rid = _resId;
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ rid };
    }
    memcpy(alloc.cpu_ptr, srd, sizeof(srd));
    __asm__ volatile("sfence" ::: "memory");
    _srdAlloc = alloc;
    _srdTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
    const uint64_t cva = ninpia_va_canonical(_srdAlloc.gpu_va);
    _srdCachedVa.store(cva, std::memory_order_release);
    os_unfair_lock_unlock(&_stateLock);
    return MTLResourceID{ cva };
}

- (NSString *)label
{
    os_unfair_lock_lock(&_stateLock);
    NSString *lbl = _label;
    os_unfair_lock_unlock(&_stateLock);
    return lbl;
}

- (void)setLabel:(NSString *)label
{
    NSString *cp = [label copy];
    os_unfair_lock_lock(&_stateLock);
    _label = cp;
    os_unfair_lock_unlock(&_stateLock);
}

- (uint64_t)ninpiaPurgeIfVolatileOlderThanNs:(uint64_t)nowNs minAgeNs:(uint64_t)minAgeNs
{
    /* Guard against freeing a BO while a command buffer on _execQueue may still reference it. */
    if (_device && _device->_activeCbCount.load(std::memory_order_acquire) > 0u) {
        return 0ull;
    }
    ninpia_bo_t *dropBo = nullptr;
    uint64_t freed = 0ull;
    os_unfair_lock_lock(&_stateLock);
    if (_purgeableState == MTLPurgeableStateVolatile &&
        !(minAgeNs > 0ull && !ninpia_mem_age_expired(nowNs, _volatileSinceNs, minAgeNs))) {
        const bool standalone =
            (_bo && _ownsBo && !_heap && !_iosurface && !_ioBacking &&
             !_parentTexture && !_parentBuffer && !_isSparse && !_slabAlloc.pool);
        if (standalone) {
            dropBo = _bo;
            freed = dropBo->size;
            _bo = nullptr;
            _gpuVA = 0ull;
            _zGpuVA = 0ull;
            _sGpuVA = 0ull;
            _htileVA = 0ull;
            _htileInitialized = NO;
            _dccMetaVA = 0ull;
            _cachedReadSrdVa.store(0ull, std::memory_order_release);
            _cachedWriteSrdVa.store(0ull, std::memory_order_release);
            _cachedReadSrdState.store(0u, std::memory_order_release);
            _cachedWriteSrdState.store(0u, std::memory_order_release);
            _purgeableState = MTLPurgeableStateEmpty;
            _volatileSinceNs = 0ull;
        }
    }
    os_unfair_lock_unlock(&_stateLock);
    if (dropBo) {
        if (_device) {
            [_device ninpiaUnregisterVolatileResource:self];
            [_device ninpiaAsyncFreeBo:dropBo holdIOSurface:nullptr];
        } else {
            ninpia_bo_free(nullptr, dropBo);
        }
    }
    return freed;
}

- (uint64_t)ninpiaPurgeIfVolatile
{
    return [self ninpiaPurgeIfVolatileOlderThanNs:0ull minAgeNs:0ull];
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    MTLPurgeableState prev = MTLPurgeableStateNonVolatile;
    ninpia_bo_t *dropBo = nullptr;
    bool regVol = false;
    bool unregVol = false;
    os_unfair_lock_lock(&_stateLock);
    prev = _purgeableState;
    if (state == MTLPurgeableStateKeepCurrent || prev == MTLPurgeableStateEmpty) {
        os_unfair_lock_unlock(&_stateLock);
        return (prev == MTLPurgeableStateEmpty) ? MTLPurgeableStateEmpty : prev;
    }
    const bool standalone =
        (_ownsBo && !_heap && !_iosurface && !_ioBacking &&
         !_parentTexture && !_parentBuffer && !_isSparse && !_slabAlloc.pool);
    if (state == MTLPurgeableStateEmpty) {
        if (standalone && _bo) {
            dropBo = _bo;
            _bo = nullptr;
            _gpuVA = 0ull;
            _zGpuVA = 0ull;
            _sGpuVA = 0ull;
            _htileVA = 0ull;
            _htileInitialized = NO;
            _dccMetaVA = 0ull;
            _cachedReadSrdVa.store(0ull, std::memory_order_release);
            _cachedWriteSrdVa.store(0ull, std::memory_order_release);
            _cachedReadSrdState.store(0u, std::memory_order_release);
            _cachedWriteSrdState.store(0u, std::memory_order_release);
        }
        _purgeableState = MTLPurgeableStateEmpty;
        _volatileSinceNs = 0ull;
        if (prev == MTLPurgeableStateVolatile) {
            unregVol = true;
        }
    } else if (state == MTLPurgeableStateVolatile) {
        _purgeableState = MTLPurgeableStateVolatile;
        _volatileSinceNs = ninpia_uptime_ns();
        if (prev != MTLPurgeableStateVolatile && standalone) {
            regVol = true;
        }
    } else if (state == MTLPurgeableStateNonVolatile) {
        _purgeableState = MTLPurgeableStateNonVolatile;
        _volatileSinceNs = 0ull;
        if (prev == MTLPurgeableStateVolatile) {
            unregVol = true;
        }
    }
    os_unfair_lock_unlock(&_stateLock);
    if (regVol && _device) {
        [_device ninpiaRegisterVolatileResource:self];
        [_device ninpiaArmIdleTrimIfNeeded];
    } else if (unregVol && _device) {
        [_device ninpiaUnregisterVolatileResource:self];
    }
    if (dropBo) {
        if (_device) {
            [_device ninpiaAsyncFreeBo:dropBo holdIOSurface:nullptr];
        } else {
            ninpia_bo_free(nullptr, dropBo);
        }
    }
    return prev;
}

- (NSUInteger)allocatedSize
{
    if (_purgeableState == MTLPurgeableStateEmpty && !_bo) {
        return 0u;
    }
    if (_isDepthStencil) {
        return static_cast<NSUInteger>(_dsLayout.total_size);
    }
    if (_heap) {
        if (_hasColorLayout && _colorLayout.surf_size > 0ull) {
            return static_cast<NSUInteger>(_colorLayout.surf_size);
        }
        const NSUInteger slices = [self ninpiaTotalSlices];
        return static_cast<NSUInteger>(_sliceBytes ? (_sliceBytes * slices) : (_bytesPerRow * _height));
    }
    if (_slabAlloc.pool) {
        return static_cast<NSUInteger>(_slabAlloc.size);
    }
    if (_parentBuffer && !_bufferShadow) {
        return 0u;
    }
    if (_parentTexture) {
        return [_parentTexture allocatedSize];
    }
    return _bo ? static_cast<NSUInteger>(_bo->size) : 0u;
}

- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (BOOL)isAliasable {
    os_unfair_lock_lock(&_stateLock);
    const BOOL v = _aliasable;
    os_unfair_lock_unlock(&_stateLock);
    return v;
}
- (void)makeAliasable {
    NinpiaMTLHeap *h = nil;
    NSUInteger off = 0u;
    NSUInteger sz = 0u;
    os_unfair_lock_lock(&_stateLock);
    if (_aliasable) {
        os_unfair_lock_unlock(&_stateLock);
        return;
    }
    _aliasable = YES;
    h = _heap;
    off = _heapOffset;
    sz = _heapAllocSize;
    _heapAllocSize = 0u;
    os_unfair_lock_unlock(&_stateLock);
    if (h && sz > 0u) {
        [h ninpiaFreeRange:off size:sz];
    }
}
- (MTLSharedTextureHandle *)newSharedTextureHandle {
    if (_parentTexture || !_iosurface || !(_isShareable || _iosurface != nullptr)) {
        return nil;
    }
    SEL initSel = sel_registerName("initWithIOSurface:label:");
    if (![MTLSharedTextureHandle instancesRespondToSelector:initSel]) {
        return nil;
    }
    typedef id (*InitSurfFn)(id, SEL, IOSurfaceRef, NSString *);
    id allocObj = [MTLSharedTextureHandle alloc];
    return reinterpret_cast<InitSurfFn>(objc_msgSend)(allocObj, initSel, _iosurface, self.label);
}
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (MTLTextureSparseTier)sparseTextureTier API_AVAILABLE(macos(26.0)) { return _isSparse ? MTLTextureSparseTier1 : MTLTextureSparseTierNone; }
- (BOOL)isDrawable { return _isDrawable || (_iosurface != nullptr); }
- (BOOL)isSparse { return _isSparse; }
- (NSUInteger)firstMipmapInTail {
    return _isSparse ? static_cast<NSUInteger>(_sparseLayout.first_mip_in_tail) : 0u;
}
- (NSUInteger)tailSizeInBytes {
    return _isSparse ? static_cast<NSUInteger>(_sparseLayout.tail_size_bytes) : 0u;
}
- (BOOL)isCompressed { return _isBC; }
- (BOOL)isComplete { return _device ? [_device ninpiaIsGpuIdle] : YES; }
- (BOOL)isWriteComplete { return [self isComplete]; }
- (void)waitUntilComplete { if (_device) { [_device ninpiaWaitGpuIdle]; } }
- (NSUInteger)numFaces {
    return (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? 6u : 1u;
}
- (NSUInteger)rotation { return 0u; }
- (NSUInteger)colorSpaceConversionMatrix { return 0u; }
- (NSInteger)compressionFeedback { return 0; }
- (NSUInteger)compressionFootprint { return 0u; }
- (NSUInteger)sparseSurfaceDefaultValue { return 0u; }
- (uint64_t)gpuHandle { return [self gpuResourceID]._impl; }
- (void)didModifyData {
    __sync_synchronize();
    if (_iosurfaceShadow) {
        NinpiaIOSurfaceBacking *bk = [self ninpiaSyncBacking];
        if (bk) {
            bk->_dirtyGen.fetch_add(1ull, std::memory_order_release);
        } else {
            NinpiaMTLTexture *syncRoot = [self ninpiaSyncRoot];
            if (syncRoot) {
                syncRoot->_dirtyGen.fetch_add(1ull, std::memory_order_release);
            }
        }
    }
}
- (unsigned long long)protectionOptions { return 0ull; }
- (uint32_t)swizzleKey { return ninpia_swizzle_to_key(_swizzle); }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

/* ==========================================================================
 * NinpiaMTLSamplerState
 * ========================================================================== */
@implementation NinpiaMTLSamplerState

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLSamplerDescriptor *)desc
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !desc) {
        return nil;
    }

    gfx11_sampler_desc_t sdesc{};
    sdesc.min_filter = ninpia_map_sampler_filter(desc.minFilter);
    sdesc.mag_filter = ninpia_map_sampler_filter(desc.magFilter);
    sdesc.wrap_u = ninpia_map_sampler_wrap(desc.sAddressMode);
    sdesc.wrap_v = ninpia_map_sampler_wrap(desc.tAddressMode);
    sdesc.wrap_w = ninpia_map_sampler_wrap(desc.rAddressMode);
    sdesc.has_wrap_w = true;
    switch (desc.mipFilter) {
    case MTLSamplerMipFilterNearest:
        sdesc.mip_filter = 1u;
        break;
    case MTLSamplerMipFilterLinear:
        sdesc.mip_filter = 2u;
        break;
    case MTLSamplerMipFilterNotMipmapped:
    default:
        sdesc.mip_filter = 0u;
        break;
    }
    sdesc.min_lod = desc.lodMinClamp;
    sdesc.max_lod = desc.lodMaxClamp;
    sdesc.has_lod_clamp = true;
    sdesc.enable_cube_wrap = desc.normalizedCoordinates ? true : false;
    sdesc.unnormalized_coords = !desc.normalizedCoordinates;
    if (desc.compareFunction != MTLCompareFunctionNever &&
        desc.compareFunction <= MTLCompareFunctionAlways) {
        sdesc.compare_enable = true;
        sdesc.compare_func = static_cast<uint8_t>(desc.compareFunction);
    }
    if (desc.maxAnisotropy > 1u) {
        sdesc.max_anisotropy = static_cast<uint8_t>(desc.maxAnisotropy > 16u ? 16u : desc.maxAnisotropy);
    }
    _borderColorSlot = -1;
    if (desc.sAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        desc.tAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        desc.rAddressMode == MTLSamplerAddressModeClampToBorderColor) {
        NSUInteger bcol = static_cast<NSUInteger>(desc.borderColor);
        if (bcol != 3u && [desc respondsToSelector:@selector(borderColorSPI)]) {
            typedef NSUInteger (*BorderSpiFn)(id, SEL);
            bcol = reinterpret_cast<BorderSpiFn>(objc_msgSend)(desc, @selector(borderColorSPI));
        }
        if (bcol == 3u) {
            /* M15A: Apple SPI custom border color (4 x uint32_t words in TA_BC_BASE_ADDR table). */
            uint32_t rgba[4] = { 0u, 0u, 0u, 0u };
            typedef uint32_t (*CustomValFn)(id, SEL);
            if ([desc respondsToSelector:@selector(customBorderColorValue_0)])
                rgba[0] = reinterpret_cast<CustomValFn>(objc_msgSend)(desc, @selector(customBorderColorValue_0));
            if ([desc respondsToSelector:@selector(customBorderColorValue_1)])
                rgba[1] = reinterpret_cast<CustomValFn>(objc_msgSend)(desc, @selector(customBorderColorValue_1));
            if ([desc respondsToSelector:@selector(customBorderColorValue_2)])
                rgba[2] = reinterpret_cast<CustomValFn>(objc_msgSend)(desc, @selector(customBorderColorValue_2));
            if ([desc respondsToSelector:@selector(customBorderColorValue_3)])
                rgba[3] = reinterpret_cast<CustomValFn>(objc_msgSend)(desc, @selector(customBorderColorValue_3));
            const int32_t slot = [device ninpiaAllocBorderColorSlotRGBA:rgba];
            if (slot >= 0) {
                _borderColorSlot = slot;
                sdesc.border_color = GFX11_BORDER_CUSTOM;
                sdesc.border_color_ptr = static_cast<uint16_t>(slot);
            } else {
                sdesc.border_color = GFX11_BORDER_TRANS_BLACK;
            }
        } else {
            sdesc.border_color = ninpia_map_sampler_border(desc.borderColor);
        }
    } else {
        sdesc.border_color = GFX11_BORDER_TRANS_BLACK;
    }

    if (gfx11_make_sampler_srd(_srd, &sdesc) != 0) {
        if (_borderColorSlot >= 0) {
            [device ninpiaFreeBorderColorSlot:_borderColorSlot];
            _borderColorSlot = -1;
        }
        return nil;
    }

    _device = device;
    _label = [desc.label copy];
    return self;
}

- (void)dealloc
{
    if (_borderColorSlot >= 0 && _device) {
        [_device ninpiaFreeBorderColorSlot:_borderColorSlot];
        _borderColorSlot = -1;
    }
    if (_srdAlloc.pool) {
        const bool timedOut =
            (_device && _srdTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        ninpia_slab_free(&_srdAlloc, timedOut);
    }
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    os_unfair_lock_lock(&_stateLock);
    NSString *lbl = _label;
    os_unfair_lock_unlock(&_stateLock);
    return lbl;
}

- (MTLResourceID)gpuResourceID
{
    const uint64_t cached = _srdCachedVa.load(std::memory_order_acquire);
    if (cached != 0ull) {
        return MTLResourceID{ cached };
    }
    os_unfair_lock_lock(&_stateLock);
    if (_srdAlloc.pool && _srdAlloc.gpu_va != 0ull) {
        const uint64_t cva = ninpia_va_canonical(_srdAlloc.gpu_va);
        _srdCachedVa.store(cva, std::memory_order_release);
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ cva };
    }
    if (!_device || !_device->_srdSlabPoolInit) {
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) };
    }
    ninpia_slab_alloc_t alloc{};
    if (ninpia_slab_alloc(&_device->_srdSlabPool, 32u, 32u, &alloc) != 0) {
        os_unfair_lock_unlock(&_stateLock);
        return MTLResourceID{ static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) };
    }
    memcpy(alloc.cpu_ptr, _srd, sizeof(_srd));
    memset(static_cast<uint8_t *>(alloc.cpu_ptr) + sizeof(_srd), 0, 32u - sizeof(_srd));
    __asm__ volatile("sfence" ::: "memory");
    _srdAlloc = alloc;
    _srdTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
    const uint64_t cva = ninpia_va_canonical(_srdAlloc.gpu_va);
    _srdCachedVa.store(cva, std::memory_order_release);
    os_unfair_lock_unlock(&_stateLock);
    return MTLResourceID{ cva };
}

@end

/* ==========================================================================
 * NinpiaMTLEvent
 * ========================================================================== */
@implementation NinpiaMTLEvent

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (pthread_mutex_init(&_mutex, nullptr) != 0) {
        return nil;
    }
    if (pthread_cond_init(&_cond, nullptr) != 0) {
        pthread_mutex_destroy(&_mutex);
        return nil;
    }
    _syncInit = true;
    _device = device;
    _signaledValue = 0ull;
    return self;
}

- (void)dealloc
{
    if (_syncInit) {
        pthread_cond_destroy(&_cond);
        pthread_mutex_destroy(&_mutex);
        _syncInit = false;
    }
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    @synchronized(self) {
        _label = [label copy];
    }
}

- (uint64_t)signaledValue
{
    if (!_syncInit) return 0ull;
    pthread_mutex_lock(&_mutex);
    const uint64_t v = _signaledValue;
    pthread_mutex_unlock(&_mutex);
    return v;
}

- (void)setSignaledValue:(uint64_t)value
{
    if (!_syncInit) return;
    pthread_mutex_lock(&_mutex);
    _signaledValue = value;
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mutex);
}

@end

@implementation NinpiaMTLBinaryArchive

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLBinaryArchiveDescriptor *)descriptor
                         error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    self = [super init];
    if (!self) return nil;
    if (pthread_mutex_init(&_lock, nullptr) != 0) {
        if (err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"Failed to initialize binary archive lock"}];
        }
        return nil;
    }
    _lockInit = true;
    _device = device;
    _entries = [NSMutableDictionary dictionary];
    _label = (descriptor && descriptor.url) ? [descriptor.url.lastPathComponent copy] : nil;

    if (descriptor && descriptor.url) {
        NSURL *url = descriptor.url;
        const char *fsPath = url.isFileURL ? url.fileSystemRepresentation : nullptr;
        if (!fsPath || fsPath[0] == '\0') {
            if (err) {
                *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                           code:MTLBinaryArchiveErrorInvalidFile
                                       userInfo:@{NSLocalizedDescriptionKey: @"Binary archive URL is not a valid file URL"}];
            }
            return nil;
        }
        ninpia_archive_entry_t *ents = nullptr;
        size_t numEnts = 0u;
        const int rc = ninpia_binary_archive_load_file(fsPath, NINPIA_COMPILER_CHIP_GFX1103, &ents, &numEnts);
        if (rc != 0) {
            if (err) {
                *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                           code:MTLBinaryArchiveErrorInvalidFile
                                       userInfo:@{NSLocalizedDescriptionKey:
                                           [NSString stringWithFormat:@"Failed to load binary archive '%s' (rc=%d)",
                                                                      fsPath, rc]}];
            }
            return nil;
        }
        for (size_t i = 0u; i < numEnts; ++i) {
            NSString *k = [NSString stringWithUTF8String:ents[i].key_hex];
            if (k && ents[i].blob && ents[i].blob_len > 0u) {
                _entries[k] = [NSData dataWithBytes:ents[i].blob length:ents[i].blob_len];
            }
        }
        ninpia_binary_archive_free_entries(ents, numEnts);
    }
    return self;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device label:(NSString *)label
{
    self = [self initWithDevice:device descriptor:nil error:nil];
    if (self) {
        _label = [label copy];
    }
    return self;
}

- (void)dealloc
{
    if (_lockInit) {
        pthread_mutex_destroy(&_lock);
        _lockInit = false;
    }
}

- (BOOL)ninpiaLookupKey:(const char *)keyHex outBlob:(uint8_t **)outBlob outLen:(size_t *)outLen
{
    if (!keyHex || !outBlob || !outLen || !_lockInit) return NO;
    *outBlob = nullptr;
    *outLen = 0u;
    NSString *k = [NSString stringWithUTF8String:keyHex];
    if (!k) return NO;
    NSData *d = nil;
    pthread_mutex_lock(&_lock);
    d = _entries[k];
    pthread_mutex_unlock(&_lock);
    if (!d || d.length == 0u) return NO;
    uint8_t *copy = static_cast<uint8_t *>(malloc(d.length));
    if (!copy) return NO;
    memcpy(copy, d.bytes, d.length);
    *outBlob = copy;
    *outLen = d.length;
    return YES;
}

- (void)ninpiaStoreKey:(const char *)keyHex blob:(const uint8_t *)blob len:(size_t)len
{
    if (!keyHex || !blob || len == 0u || !_lockInit) return;
    NSString *k = [NSString stringWithUTF8String:keyHex];
    if (!k) return;
    NSData *d = [NSData dataWithBytes:blob length:len];
    if (!d) return;
    pthread_mutex_lock(&_lock);
    _entries[k] = d;
    pthread_mutex_unlock(&_lock);
}

- (NSUInteger)ninpiaEntryCount
{
    if (!_lockInit) return 0u;
    pthread_mutex_lock(&_lock);
    const NSUInteger n = _entries.count;
    pthread_mutex_unlock(&_lock);
    return n;
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }

- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)d
                                            error:(NSError *__autoreleasing *)e
{
    return ninpia_archive_add_compute_pipeline(_device, d, self, e);
}

- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                           error:(NSError *__autoreleasing *)e
{
    return ninpia_archive_add_render_pipeline(_device, d, self, e);
}

- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)d
                                               error:(NSError *__autoreleasing *)e
{
    (void)d;
    if (e) *e = nil;
    return YES;
}

- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)d
                                               error:(NSError *__autoreleasing *)e
{
    return ninpia_archive_add_mesh_pipeline(_device, d, self, e);
}

- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)d
                          library:(id<MTLLibrary>)l
                            error:(NSError *__autoreleasing *)e
{
    return ninpia_archive_add_function(_device, d, l, self, e);
}

- (BOOL)addLibraryWithDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                           error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    if (!descriptor || !_device) {
        if (error) {
            *error = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                         code:MTLBinaryArchiveErrorCompilationFailure
                                     userInfo:@{NSLocalizedDescriptionKey: @"addLibraryWithDescriptor: missing descriptor or device"}];
        }
        return NO;
    }
    NSError *stitchErr = nil;
    id<MTLLibrary> lib = [_device newLibraryWithStitchedDescriptor:descriptor error:&stitchErr];
    if (!lib) {
        if (error) {
            *error = stitchErr ?: [NSError errorWithDomain:MTLBinaryArchiveDomain
                                                      code:MTLBinaryArchiveErrorCompilationFailure
                                                  userInfo:@{NSLocalizedDescriptionKey: @"addLibraryWithDescriptor: stitched library build failed"}];
        }
        return NO;
    }
    return YES;
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError *__autoreleasing *)e
{
    if (e) *e = nil;
    const char *fsPath = (url && url.isFileURL) ? url.fileSystemRepresentation : nullptr;
    if (!fsPath || fsPath[0] == '\0') {
        if (e) {
            *e = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                     code:MTLBinaryArchiveErrorInvalidFile
                                 userInfo:@{NSLocalizedDescriptionKey: @"serializeToURL: invalid file URL"}];
        }
        return NO;
    }

    NSDictionary<NSString *, NSData *> *snap = nil;
    if (_lockInit) {
        pthread_mutex_lock(&_lock);
        snap = [_entries copy];
        pthread_mutex_unlock(&_lock);
    }
    std::vector<ninpia_archive_entry_t> ents;
    ents.reserve(snap.count);
    for (NSString *k in snap) {
        NSData *d = snap[k];
        const char *kutf8 = k.UTF8String;
        if (!kutf8 || strlen(kutf8) != NINPIA_SHADER_CACHE_HEX_LEN || !d || d.length == 0u) {
            continue;
        }
        ninpia_archive_entry_t ent{};
        memcpy(ent.key_hex, kutf8, NINPIA_SHADER_CACHE_HEX_LEN + 1u);
        ent.blob = const_cast<uint8_t *>(static_cast<const uint8_t *>(d.bytes));
        ent.blob_len = d.length;
        ents.push_back(ent);
    }

    const int rc = ninpia_binary_archive_save_file(fsPath, NINPIA_COMPILER_CHIP_GFX1103,
                                                ents.empty() ? nullptr : ents.data(),
                                                ents.size());
    if (rc != 0) {
        if (e) {
            *e = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                     code:MTLBinaryArchiveErrorInvalidFile
                                 userInfo:@{NSLocalizedDescriptionKey:
                                     [NSString stringWithFormat:@"serializeToURL failed for '%s' (rc=%d)",
                                                                fsPath, rc]}];
        }
        return NO;
    }
    return YES;
}

@end

@implementation NinpiaMTLResidencySet

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device label:(NSString *)label
{
    return [self initWithDevice:device label:label initialCapacity:0u];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                         label:(NSString *)label
               initialCapacity:(NSUInteger)initialCapacity
{
    self = [super init];
    if (self) {
        _device = device;
        _label = [label copy];
        _pendingAllocations = initialCapacity
                                  ? [NSMutableSet setWithCapacity:initialCapacity]
                                  : [NSMutableSet set];
        _committedAllocations = [NSSet set];
        _committedAllocatedSize = 0ull;
        _resident = NO;
    }
    return self;
}

- (void)dealloc
{
    _resident = NO;
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label {
    os_unfair_lock_lock(&_lock);
    NSString *lbl = _label;
    os_unfair_lock_unlock(&_lock);
    return lbl;
}
- (void)setLabel:(NSString *)label {
    NSString *cp = [label copy];
    os_unfair_lock_lock(&_lock);
    _label = cp;
    os_unfair_lock_unlock(&_lock);
}

- (uint64_t)allocatedSize
{
    os_unfair_lock_lock(&_lock);
    const uint64_t sz = _committedAllocatedSize;
    os_unfair_lock_unlock(&_lock);
    return sz;
}

- (NSUInteger)allocationCount
{
    os_unfair_lock_lock(&_lock);
    const NSUInteger cnt = _pendingAllocations.count;
    os_unfair_lock_unlock(&_lock);
    return cnt;
}

- (NSArray<id<MTLAllocation>> *)allAllocations
{
    os_unfair_lock_lock(&_lock);
    NSArray<id<MTLAllocation>> *objs = [_pendingAllocations allObjects];
    os_unfair_lock_unlock(&_lock);
    return objs;
}

- (BOOL)containsAllocation:(id<MTLAllocation>)anAllocation
{
    if (!anAllocation) return NO;
    os_unfair_lock_lock(&_lock);
    const BOOL has = [_pendingAllocations containsObject:anAllocation];
    os_unfair_lock_unlock(&_lock);
    return has;
}

- (void)addAllocation:(id<MTLAllocation>)allocation
{
    if (!allocation) return;
    os_unfair_lock_lock(&_lock);
    [_pendingAllocations addObject:allocation];
    os_unfair_lock_unlock(&_lock);
}

- (void)addAllocations:(const id<MTLAllocation> __unsafe_unretained *)allocations
                 count:(NSUInteger)count
{
    if (!allocations || count == 0u) return;
    os_unfair_lock_lock(&_lock);
    for (NSUInteger i = 0u; i < count; ++i) {
        if (allocations[i]) [_pendingAllocations addObject:allocations[i]];
    }
    os_unfair_lock_unlock(&_lock);
}

- (void)removeAllocation:(id<MTLAllocation>)allocation
{
    if (!allocation) return;
    os_unfair_lock_lock(&_lock);
    [_pendingAllocations removeObject:allocation];
    os_unfair_lock_unlock(&_lock);
}

- (void)removeAllocations:(const id<MTLAllocation> __unsafe_unretained *)allocations
                    count:(NSUInteger)count
{
    if (!allocations || count == 0u) return;
    os_unfair_lock_lock(&_lock);
    for (NSUInteger i = 0u; i < count; ++i) {
        if (allocations[i]) [_pendingAllocations removeObject:allocations[i]];
    }
    os_unfair_lock_unlock(&_lock);
}

- (void)removeAllAllocations
{
    os_unfair_lock_lock(&_lock);
    [_pendingAllocations removeAllObjects];
    os_unfair_lock_unlock(&_lock);
}

- (void)commit
{
    os_unfair_lock_lock(&_lock);
    NSSet<id<MTLAllocation>> *snap = [_pendingAllocations copy];
    os_unfair_lock_unlock(&_lock);
    uint64_t total = 0ull;
    for (id<MTLAllocation> alloc in snap) {
        if ([alloc respondsToSelector:@selector(allocatedSize)]) {
            total += static_cast<uint64_t>([alloc allocatedSize]);
        }
    }
    os_unfair_lock_lock(&_lock);
    _committedAllocations = snap;
    _committedAllocatedSize = total;
    os_unfair_lock_unlock(&_lock);
}

- (void)requestResidency
{
    os_unfair_lock_lock(&_lock);
    _resident = YES;
    os_unfair_lock_unlock(&_lock);
}

- (void)endResidency
{
    os_unfair_lock_lock(&_lock);
    _resident = NO;
    os_unfair_lock_unlock(&_lock);
}

- (NSArray<id<MTLAllocation>> *)ninpiaCommittedSnapshot
{
    os_unfair_lock_lock(&_lock);
    NSSet<id<MTLAllocation>> *snap = _committedAllocations;
    os_unfair_lock_unlock(&_lock);
    return snap ? [snap allObjects] : @[];
}

@end

/* ==========================================================================
 * NinpiaMTLSharedEvent (event-driven waiter list — zero parked GCD threads)
 * ========================================================================== */
@interface NinpiaSharedEventWaiter : NSObject {
  @public
    uint64_t _value;
    dispatch_queue_t _queue;
    MTLSharedEventNotificationBlock _block;
}
@end

@implementation NinpiaSharedEventWaiter
@end

static inline uint64_t ninpia_mono_ns_res(void)
{
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ull;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

@protocol NinpiaIOSurfaceSharedEventSPI <NSObject>
- (instancetype)init;
- (instancetype)initWithMachPort:(mach_port_t)port;
@property (readonly) mach_port_t eventPort;
@property uint64_t signaledValue;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)ms;
- (void)notifyListener:(id)listener atValue:(uint64_t)value block:(void (^)(id, uint64_t))block;
@end

@protocol NinpiaIOSurfaceSharedEventListenerSPI <NSObject>
- (instancetype)initWithDispatchQueue:(dispatch_queue_t)queue;
@end

@interface MTLSharedEventHandle (NinpiaSPI)
- (instancetype)initWithSharedEvent:(id)event;
- (mach_port_t)eventPort;
@end

@implementation NinpiaMTLSharedEvent

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (pthread_mutex_init(&_mutex, nullptr) != 0) {
        return nil;
    }
    if (pthread_cond_init(&_cond, nullptr) != 0) {
        pthread_mutex_destroy(&_mutex);
        return nil;
    }
    _syncInit = true;
    _device = device;
    _signaledValue = 0ull;
    _waiters = [NSMutableArray array];
    Class iseCls = NSClassFromString(@"IOSurfaceSharedEvent");
    if (iseCls) {
        _ioSharedEvent = [[iseCls alloc] init];
    }
    return self;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
             sharedEventHandle:(MTLSharedEventHandle *)handle
{
    if (!device || !handle || ![handle respondsToSelector:@selector(eventPort)]) {
        return nil;
    }
    const mach_port_t port = [handle eventPort];
    if (port == MACH_PORT_NULL) {
        return nil;
    }
    Class iseCls = NSClassFromString(@"IOSurfaceSharedEvent");
    if (!iseCls) {
        return nil;
    }
    id ioEv = [[iseCls alloc] initWithMachPort:port];
    if (!ioEv) {
        return nil;
    }
    self = [super init];
    if (!self) {
        return nil;
    }
    if (pthread_mutex_init(&_mutex, nullptr) != 0) {
        return nil;
    }
    if (pthread_cond_init(&_cond, nullptr) != 0) {
        pthread_mutex_destroy(&_mutex);
        return nil;
    }
    _syncInit = true;
    _device = device;
    _ioSharedEvent = ioEv;
    _signaledValue = [static_cast<id<NinpiaIOSurfaceSharedEventSPI>>(ioEv) signaledValue];
    _label = [handle.label copy];
    _waiters = [NSMutableArray array];
    return self;
}

- (void)dealloc
{
    if (_syncInit) {
        pthread_mutex_lock(&_mutex);
        [_waiters removeAllObjects];
        pthread_mutex_unlock(&_mutex);
        pthread_cond_destroy(&_cond);
        pthread_mutex_destroy(&_mutex);
        _syncInit = false;
    }
    _ioSharedEvent = nil;
}

- (id<MTLDevice>)device { return _device; }

- (mach_port_t)eventPort
{
    return _ioSharedEvent
               ? [static_cast<id<NinpiaIOSurfaceSharedEventSPI>>(_ioSharedEvent) eventPort]
               : MACH_PORT_NULL;
}

- (uint64_t)labelTraceID { return 0ull; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    @synchronized(self) {
        _label = [label copy];
    }
}

- (uint64_t)signaledValue
{
    if (_ioSharedEvent) {
        return [static_cast<id<NinpiaIOSurfaceSharedEventSPI>>(_ioSharedEvent) signaledValue];
    }
    pthread_mutex_lock(&_mutex);
    const uint64_t v = _signaledValue;
    pthread_mutex_unlock(&_mutex);
    return v;
}

- (void)ninpiaDispatchReadyWaiters:(NSArray<NinpiaSharedEventWaiter *> *)ready
                          value:(uint64_t)reached
{
    if (ready.count == 0u) {
        return;
    }
    NinpiaMTLSharedEvent *strongSelf = self;
    for (NinpiaSharedEventWaiter *w in ready) {
        MTLSharedEventNotificationBlock cb = w->_block;
        dispatch_queue_t q = w->_queue;
        if (cb && q) {
            dispatch_async(q, ^{
                cb(strongSelf, reached);
            });
        }
    }
}

- (void)ninpiaUpdateSignaledValue:(uint64_t)newValue monotonicOnly:(BOOL)monotonicOnly
{
    NSMutableArray<NinpiaSharedEventWaiter *> *ready = nil;
    uint64_t reached = 0ull;

    pthread_mutex_lock(&_mutex);
    if (_ioSharedEvent) {
        id<NinpiaIOSurfaceSharedEventSPI> ioEv = static_cast<id<NinpiaIOSurfaceSharedEventSPI>>(_ioSharedEvent);
        const uint64_t cur = [ioEv signaledValue];
        if (!monotonicOnly || newValue > cur) {
            [ioEv setSignaledValue:newValue];
            reached = newValue;
        } else {
            reached = cur;
        }
        _signaledValue = reached;
    } else {
        if (!monotonicOnly || newValue > _signaledValue) {
            _signaledValue = newValue;
        }
        reached = _signaledValue;
    }
    pthread_cond_broadcast(&_cond);

    if (_waiters.count > 0u) {
        NSMutableIndexSet *toRemove = nil;
        const NSUInteger n = _waiters.count;
        for (NSUInteger i = 0u; i < n; ++i) {
            NinpiaSharedEventWaiter *w = _waiters[i];
            if (w->_value <= reached) {
                if (!ready) ready = [NSMutableArray array];
                if (!toRemove) toRemove = [NSMutableIndexSet indexSet];
                [ready addObject:w];
                [toRemove addIndex:i];
            }
        }
        if (toRemove) {
            [_waiters removeObjectsAtIndexes:toRemove];
        }
    }
    pthread_mutex_unlock(&_mutex);

    [self ninpiaDispatchReadyWaiters:ready value:reached];
}

- (void)setSignaledValue:(uint64_t)signaledValue
{
    [self ninpiaUpdateSignaledValue:signaledValue monotonicOnly:NO];
}

- (void)ninpiaSignalMonotonic:(uint64_t)value
{
    [self ninpiaUpdateSignaledValue:value monotonicOnly:YES];
}

- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block
{
    if (!block) {
        return;
    }
    dispatch_queue_t targetQueue =
        (listener && listener.dispatchQueue)
            ? listener.dispatchQueue
            : dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    MTLSharedEventNotificationBlock cb = [block copy];

    if (_ioSharedEvent) {
        id<NinpiaIOSurfaceSharedEventSPI> ioEv = static_cast<id<NinpiaIOSurfaceSharedEventSPI>>(_ioSharedEvent);
        const uint64_t cur = [ioEv signaledValue];
        if (cur >= value) {
            NinpiaMTLSharedEvent *strongSelf = self;
            dispatch_async(targetQueue, ^{
                cb(strongSelf, cur);
            });
            return;
        }
        Class lstCls = NSClassFromString(@"IOSurfaceSharedEventListener");
        if (lstCls) {
            /* Cache one IOSurfaceSharedEventListener per dispatch_queue_t (avoids per-call kernel port churn). */
            static pthread_mutex_t s_ioLstLock = PTHREAD_MUTEX_INITIALIZER;
            static NSMapTable *s_ioLstCache = nil;
            id ioLst = nil;
            pthread_mutex_lock(&s_ioLstLock);
            if (!s_ioLstCache) {
                s_ioLstCache = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                                                     valueOptions:NSPointerFunctionsStrongMemory];
            }
            ioLst = [s_ioLstCache objectForKey:targetQueue];
            if (!ioLst) {
                ioLst = [[lstCls alloc] initWithDispatchQueue:targetQueue];
                if (ioLst) {
                    if (s_ioLstCache.count >= 64u) {
                        [s_ioLstCache removeAllObjects];
                    }
                    [s_ioLstCache setObject:ioLst forKey:targetQueue];
                }
            }
            pthread_mutex_unlock(&s_ioLstLock);
            if (ioLst) {
                NinpiaMTLSharedEvent *strongSelf = self;
                [ioEv notifyListener:ioLst atValue:value block:^(id ev, uint64_t reached) {
                    (void)ev;
                    (void)ioLst;
                    cb(strongSelf, reached);
                }];
                return;
            }
        }
    }

    pthread_mutex_lock(&_mutex);
    if (_signaledValue >= value) {
        const uint64_t cur = _signaledValue;
        pthread_mutex_unlock(&_mutex);
        NinpiaMTLSharedEvent *strongSelf = self;
        dispatch_async(targetQueue, ^{
            cb(strongSelf, cur);
        });
        return;
    }

    NinpiaSharedEventWaiter *w = [[NinpiaSharedEventWaiter alloc] init];
    w->_value = value;
    w->_queue = targetQueue;
    w->_block = cb;
    [_waiters addObject:w];
    pthread_mutex_unlock(&_mutex);
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
    if (_ioSharedEvent) {
        id<NinpiaIOSurfaceSharedEventSPI> ioEv = static_cast<id<NinpiaIOSurfaceSharedEventSPI>>(_ioSharedEvent);
        if ([ioEv signaledValue] >= value) {
            return YES;
        }
        if (milliseconds == 0ull) {
            return NO;
        }
        return [ioEv waitUntilSignaledValue:value timeoutMS:milliseconds];
    }

    pthread_mutex_lock(&_mutex);
    if (_signaledValue >= value) {
        pthread_mutex_unlock(&_mutex);
        return YES;
    }
    if (milliseconds == 0ull) {
        pthread_mutex_unlock(&_mutex);
        return NO;
    }

    /* Monotonic relative wait: immune to NTP jumps and UINT64_MAX Darwin EINVAL. */
    const bool infinite = (milliseconds > (UINT64_MAX / 1000000ull));
    const uint64_t startNs = infinite ? 0ull : ninpia_mono_ns_res();
    const uint64_t totalWaitNs = infinite ? 0ull : (milliseconds * 1000000ull);
    constexpr uint64_t kMaxStepSec = 86400ull; /* 1 day per relative wait call */

    while (_signaledValue < value) {
        struct timespec rel{};
        if (infinite) {
            rel.tv_sec = static_cast<time_t>(kMaxStepSec);
            rel.tv_nsec = 0;
        } else {
            const uint64_t elapsedNs = ninpia_mono_ns_res() - startNs;
            if (elapsedNs >= totalWaitNs) {
                break;
            }
            const uint64_t remNs = totalWaitNs - elapsedNs;
            const uint64_t stepNs = (remNs > kMaxStepSec * 1000000000ull)
                                        ? (kMaxStepSec * 1000000000ull)
                                        : remNs;
            rel.tv_sec = static_cast<time_t>(stepNs / 1000000000ull);
            rel.tv_nsec = static_cast<long>(stepNs % 1000000000ull);
        }
        const int rc = pthread_cond_timedwait_relative_np(&_cond, &_mutex, &rel);
        if (rc == ETIMEDOUT) {
            if (!infinite) {
                if ((ninpia_mono_ns_res() - startNs) >= totalWaitNs) {
                    break;
                }
            }
            continue;
        }
        if (rc != 0 && rc != EINTR) {
            break;
        }
    }
    const BOOL ok = (_signaledValue >= value) ? YES : NO;
    pthread_mutex_unlock(&_mutex);
    return ok;
}

- (MTLSharedEventHandle *)newSharedEventHandle
{
    if (!_ioSharedEvent || self.eventPort == MACH_PORT_NULL) {
        return nil;
    }
    return [[MTLSharedEventHandle alloc] initWithSharedEvent:self];
}

@end

/* ==========================================================================
 * NinpiaMTLDepthStencilState
 * ========================================================================== */
static uint8_t ninpia_map_stencil_op(MTLStencilOperation op)
{
    switch (op) {
    case MTLStencilOperationKeep:           return 0u; /* V_02842C_STENCIL_KEEP */
    case MTLStencilOperationZero:           return 1u; /* V_02842C_STENCIL_ZERO */
    case MTLStencilOperationReplace:        return 3u; /* V_02842C_STENCIL_REPLACE_TEST */
    case MTLStencilOperationIncrementClamp: return 5u; /* V_02842C_STENCIL_ADD_CLAMP */
    case MTLStencilOperationDecrementClamp: return 6u; /* V_02842C_STENCIL_SUB_CLAMP */
    case MTLStencilOperationInvert:         return 7u; /* V_02842C_STENCIL_INVERT */
    case MTLStencilOperationIncrementWrap:  return 8u; /* V_02842C_STENCIL_ADD_WRAP */
    case MTLStencilOperationDecrementWrap:  return 9u; /* V_02842C_STENCIL_SUB_WRAP */
    default:                                return 0u;
    }
}

static uint8_t ninpia_map_compare_func(MTLCompareFunction f)
{
    return (f <= MTLCompareFunctionAlways) ? static_cast<uint8_t>(f) : 7u;
}

@implementation NinpiaMTLDepthStencilState

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLDepthStencilDescriptor *)desc
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !desc) {
        return nil;
    }
    _device = device;
    _label = [desc.label copy];

    _state.z_test_enable = (desc.depthCompareFunction != MTLCompareFunctionAlways ||
                            desc.isDepthWriteEnabled);
    _state.z_write_enable = desc.isDepthWriteEnabled ? true : false;
    _state.z_func = ninpia_map_compare_func(desc.depthCompareFunction);

    MTLStencilDescriptor *f = desc.frontFaceStencil;
    MTLStencilDescriptor *b = desc.backFaceStencil;
    const bool hasF = (f != nil && (f.stencilCompareFunction != MTLCompareFunctionAlways ||
                                    f.stencilFailureOperation != MTLStencilOperationKeep ||
                                    f.depthFailureOperation != MTLStencilOperationKeep ||
                                    f.depthStencilPassOperation != MTLStencilOperationKeep));
    const bool hasB = (b != nil && (b.stencilCompareFunction != MTLCompareFunctionAlways ||
                                    b.stencilFailureOperation != MTLStencilOperationKeep ||
                                    b.depthFailureOperation != MTLStencilOperationKeep ||
                                    b.depthStencilPassOperation != MTLStencilOperationKeep));
    _state.stencil_enable = (hasF || hasB);
    _state.backface_enable = (b != nil) || (f != nil && hasF);

    if (f) {
        _state.s_func_f = ninpia_map_compare_func(f.stencilCompareFunction);
        _state.s_fail_f = ninpia_map_stencil_op(f.stencilFailureOperation);
        _state.s_zfail_f = ninpia_map_stencil_op(f.depthFailureOperation);
        _state.s_zpass_f = ninpia_map_stencil_op(f.depthStencilPassOperation);
        _state.s_read_mask = static_cast<uint8_t>(f.readMask & 0xFFu);
        _state.s_write_mask = static_cast<uint8_t>(f.writeMask & 0xFFu);
    } else {
        _state.s_func_f = 7u;
        _state.s_read_mask = 0xFFu;
        _state.s_write_mask = 0xFFu;
    }

    if (b) {
        _state.s_func_b = ninpia_map_compare_func(b.stencilCompareFunction);
        _state.s_fail_b = ninpia_map_stencil_op(b.stencilFailureOperation);
        _state.s_zfail_b = ninpia_map_stencil_op(b.depthFailureOperation);
        _state.s_zpass_b = ninpia_map_stencil_op(b.depthStencilPassOperation);
        _state.s_read_mask_b = static_cast<uint8_t>(b.readMask & 0xFFu);
        _state.s_write_mask_b = static_cast<uint8_t>(b.writeMask & 0xFFu);
        _state.has_back_masks = true;
    } else {
        /* Metal spec: backFaceStencil == nil means default no-op stencil (Always/Keep)
         * for back-facing primitives, NOT mirroring frontFaceStencil. */
        _state.s_func_b = 7u;
        _state.s_fail_b = 0u;
        _state.s_zfail_b = 0u;
        _state.s_zpass_b = 0u;
        _state.s_read_mask_b = 0xFFu;
        _state.s_write_mask_b = 0xFFu;
        _state.has_back_masks = (f != nil && hasF);
    }
    _gpuHandle = [_device ninpiaRegisterGpuHandleForObject:self];
    return self;
}

- (void)dealloc
{
    if (_device && _gpuHandle != 0ull) {
        [_device ninpiaUnregisterGpuHandle:_gpuHandle];
        _gpuHandle = 0ull;
    }
}

- (MTLResourceID)gpuResourceID
{
    return MTLResourceID{ _gpuHandle };
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (BOOL)readsDepth { return _state.z_test_enable ? YES : NO; }
- (BOOL)writesDepth { return _state.z_write_enable ? YES : NO; }
- (BOOL)readsStencil { return _state.stencil_enable ? YES : NO; }
- (BOOL)writesStencil { return _state.stencil_enable ? YES : NO; }

@end

/* ==========================================================================
 * NinpiaMTLFence
 * ========================================================================== */
@implementation NinpiaMTLFence

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (pthread_mutex_init(&_mutex, nullptr) != 0) {
        return nil;
    }
    if (pthread_cond_init(&_cond, nullptr) != 0) {
        pthread_mutex_destroy(&_mutex);
        return nil;
    }
    _syncInit = true;
    _device = device;
    _generation = 0ull;
    return self;
}

- (void)dealloc
{
    if (_syncInit) {
        pthread_cond_destroy(&_cond);
        pthread_mutex_destroy(&_mutex);
        _syncInit = false;
    }
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    @synchronized(self) {
        _label = [label copy];
    }
}

- (void)ninpiaEncodeUpdate
{
    pthread_mutex_lock(&_mutex);
    _encodedGen++;
    pthread_mutex_unlock(&_mutex);
}

- (uint64_t)ninpiaReserveWaitTarget
{
    pthread_mutex_lock(&_mutex);
    /* Wait for latest encoded update if one is still pending; otherwise wait for next signal. */
    const uint64_t target = (_encodedGen > _generation) ? _encodedGen : (_generation + 1ull);
    pthread_mutex_unlock(&_mutex);
    return target;
}

- (void)ninpiaSignalNext
{
    pthread_mutex_lock(&_mutex);
    _generation++;
    if (_encodedGen < _generation) {
        _encodedGen = _generation;
    }
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mutex);
}

- (void)ninpiaAbortSignal
{
    pthread_mutex_lock(&_mutex);
    _generation++;
    if (_encodedGen < _generation) {
        _encodedGen = _generation;
    }
    _abortedGen = _generation;
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mutex);
}

- (int)ninpiaWaitForGenerationAtLeast:(uint64_t)target timeoutNS:(uint64_t)timeoutNS
{
    pthread_mutex_lock(&_mutex);
    const uint64_t startNs = ninpia_mono_ns_res();
    while (_generation < target) {
        const uint64_t elapsed = ninpia_mono_ns_res() - startNs;
        if (elapsed >= timeoutNS) {
            pthread_mutex_unlock(&_mutex);
            return ETIMEDOUT;
        }
        const uint64_t rem = timeoutNS - elapsed;
        const uint64_t step = rem > 5000000ull ? 5000000ull : rem;
        struct timespec rel{};
        rel.tv_sec = static_cast<time_t>(step / 1000000000ull);
        rel.tv_nsec = static_cast<long>(step % 1000000000ull);
        (void)pthread_cond_timedwait_relative_np(&_cond, &_mutex, &rel);
    }
    const int rc = (_abortedGen >= target) ? ECANCELED : 0;
    pthread_mutex_unlock(&_mutex);
    return rc;
}

@end

/* ==========================================================================
 * NinpiaMTLHeap (coalescing free-list + lazy 16 MiB slot backing + reclamation)
 * ========================================================================== */
namespace {

constexpr NSUInteger kNinpiaHeapMaxPlacement = 1024ULL << 20; /* 1 GiB */
constexpr NSUInteger kNinpiaHeapMaxAutomatic = 2048ULL << 20; /* 2 GiB */
constexpr NSUInteger kNinpiaHeapLazySlotSize = 16ULL << 20;   /* 16 MiB */

bool ninpia_heap_grow_free(NinpiaMTLHeap *h)
{
    if (h->_freeCount < h->_freeCap) {
        return true;
    }
    const uint32_t newCap = h->_freeCap ? (h->_freeCap * 2u) : 16u;
    if (newCap < h->_freeCap) {
        return false;
    }
    auto *nb = static_cast<NinpiaHeapRange *>(
        realloc(h->_freeRanges, static_cast<size_t>(newCap) * sizeof(NinpiaHeapRange)));
    if (!nb) {
        return false;
    }
    h->_freeRanges = nb;
    h->_freeCap = newCap;
    return true;
}

bool ninpia_heap_grow_backings(NinpiaMTLHeap *h)
{
    if (h->_backingCount < h->_backingCap) {
        return true;
    }
    const uint32_t newCap = h->_backingCap ? (h->_backingCap * 2u) : 8u;
    if (newCap < h->_backingCap) {
        return false;
    }
    auto *nb = static_cast<NinpiaHeapBacking *>(
        realloc(h->_backings, static_cast<size_t>(newCap) * sizeof(NinpiaHeapBacking)));
    if (!nb) {
        return false;
    }
    h->_backings = nb;
    h->_backingCap = newCap;
    return true;
}

void ninpia_heap_free_locked(NinpiaMTLHeap *h, NSUInteger off, NSUInteger sz)
{
    if (!h || sz == 0u || off > h->_size || sz > h->_size - off) {
        return;
    }
    uint32_t i = 0u;
    while (i < h->_freeCount && h->_freeRanges[i].off < off) {
        ++i;
    }
    const bool hasPrev = (i > 0u);
    const bool hasNext = (i < h->_freeCount);
    if (hasPrev && h->_freeRanges[i - 1u].len > off - h->_freeRanges[i - 1u].off) {
        return; /* Overlap guard against double free. */
    }
    if (hasNext && sz > h->_freeRanges[i].off - off) {
        return; /* Overlap guard against double free. */
    }
    const bool mergePrev = hasPrev && (h->_freeRanges[i - 1u].off + h->_freeRanges[i - 1u].len == off);
    const bool mergeNext = hasNext && (off + sz == h->_freeRanges[i].off);

    if (mergePrev && mergeNext) {
        h->_freeRanges[i - 1u].len += sz + h->_freeRanges[i].len;
        memmove(&h->_freeRanges[i], &h->_freeRanges[i + 1u],
                static_cast<size_t>(h->_freeCount - i - 1u) * sizeof(NinpiaHeapRange));
        --h->_freeCount;
    } else if (mergePrev) {
        h->_freeRanges[i - 1u].len += sz;
    } else if (mergeNext) {
        h->_freeRanges[i].off = off;
        h->_freeRanges[i].len += sz;
    } else {
        if (!ninpia_heap_grow_free(h)) {
            return;
        }
        memmove(&h->_freeRanges[i + 1u], &h->_freeRanges[i],
                static_cast<size_t>(h->_freeCount - i) * sizeof(NinpiaHeapRange));
        h->_freeRanges[i] = NinpiaHeapRange{ off, sz };
        ++h->_freeCount;
    }
    h->_usedSize = (h->_usedSize >= sz) ? (h->_usedSize - sz) : 0u;
}

bool ninpia_heap_alloc_locked(NinpiaMTLHeap *h,
                           NSUInteger size,
                           NSUInteger align,
                           NSUInteger *outOff,
                           ninpia_bo_t **outBo,
                           NSUInteger *outBoOff,
                           BOOL *outOwnsBo,
                           uint32_t *outBackingIdx)
{
    if (outBackingIdx) {
        *outBackingIdx = 0u;
    }
    const NSUInteger a = (align > 1u) ? align : 1u;
    if (!h || size == 0u || (a & (a - 1u)) != 0u || size > h->_size ||
        !h->_device || !h->_device->_dev) {
        return false;
    }

    uint32_t bestIdx = UINT32_MAX;
    NSUInteger bestOff = 0u;
    NSUInteger bestWaste = NSUIntegerMax;
    const NSUInteger slotBytes = h->_slotBytes;

    for (int pass = 0; pass < 2 && bestIdx == UINT32_MAX; ++pass) {
        for (uint32_t i = 0u; i < h->_freeCount; ++i) {
            const NSUInteger ro = h->_freeRanges[i].off;
            const NSUInteger rl = h->_freeRanges[i].len;
            if (ro > NSUIntegerMax - (a - 1u)) {
                continue;
            }
            NSUInteger o = (ro + (a - 1u)) & ~(a - 1u);
            if (o < ro || o > ro + rl || size > (ro + rl) - o) {
                continue;
            }
            if (pass == 0 && slotBytes > 0u) {
                const bool slotClean = (size > slotBytes)
                    ? ((o % slotBytes) == 0u)
                    : ((o / slotBytes) == ((o + size - 1u) / slotBytes));
                if (!slotClean) {
                    if (o > NSUIntegerMax - slotBytes) {
                        continue;
                    }
                    NSUInteger o2 = ((o / slotBytes) + 1u) * slotBytes;
                    if (o2 > NSUIntegerMax - (a - 1u)) {
                        continue;
                    }
                    o2 = (o2 + (a - 1u)) & ~(a - 1u);
                    if (o2 < ro || o2 > ro + rl || size > (ro + rl) - o2) {
                        continue;
                    }
                    o = o2;
                }
            }
            const NSUInteger waste = rl - size;
            if (waste < bestWaste) {
                bestWaste = waste;
                bestIdx = i;
                bestOff = o;
            }
        }
    }

    if (bestIdx == UINT32_MAX) {
        return false;
    }

    const NSUInteger ro = h->_freeRanges[bestIdx].off;
    const NSUInteger rl = h->_freeRanges[bestIdx].len;
    const NSUInteger lo = bestOff - ro;
    const NSUInteger hi = (ro + rl) - (bestOff + size);
    if (lo > 0u && hi > 0u) {
        if (!ninpia_heap_grow_free(h)) {
            return false;
        }
        memmove(&h->_freeRanges[bestIdx + 1u], &h->_freeRanges[bestIdx],
                static_cast<size_t>(h->_freeCount - bestIdx) * sizeof(NinpiaHeapRange));
        h->_freeRanges[bestIdx].len = lo;
        h->_freeRanges[bestIdx + 1u] = NinpiaHeapRange{ bestOff + size, hi };
        ++h->_freeCount;
    } else if (lo > 0u) {
        h->_freeRanges[bestIdx].len = lo;
    } else if (hi > 0u) {
        h->_freeRanges[bestIdx].off = bestOff + size;
        h->_freeRanges[bestIdx].len = hi;
    } else {
        memmove(&h->_freeRanges[bestIdx], &h->_freeRanges[bestIdx + 1u],
                static_cast<size_t>(h->_freeCount - bestIdx - 1u) * sizeof(NinpiaHeapRange));
        --h->_freeCount;
    }
    h->_usedSize += size;

    /* Resolve lazy slot backing BO or fall back to standalone BO. */
    ninpia_bo_t *resBo = nullptr;
    NSUInteger resBoOff = 0u;
    BOOL resOwns = NO;
    uint32_t resBackingIdx = 0u;

    if (h->_slotBytes > 0u && h->_slotOwner != nullptr && h->_numSlots > 0u) {
        const uint32_t s0 = static_cast<uint32_t>(bestOff / h->_slotBytes);
        const uint32_t s1 = static_cast<uint32_t>((bestOff + size - 1u) / h->_slotBytes);
        if (s0 < h->_numSlots && s1 < h->_numSlots) {
            const uint32_t own = h->_slotOwner[s0];
            bool same = true;
            for (uint32_t s = s0 + 1u; s <= s1; ++s) {
                if (h->_slotOwner[s] != own) {
                    same = false;
                    break;
                }
            }
            if (same && own > 0u && own <= h->_backingCount && h->_backings[own - 1u].bo != nullptr) {
                NinpiaHeapBacking &bk = h->_backings[own - 1u];
                bk.liveRefs++;
                resBo = bk.bo;
                resBoOff = bestOff - bk.base;
                resOwns = NO;
                resBackingIdx = own;
            } else if (same && own == 0u) {
                const NSUInteger base = static_cast<NSUInteger>(s0) * h->_slotBytes;
                const NSUInteger rawEnd = static_cast<NSUInteger>(s1 + 1u) * h->_slotBytes;
                const NSUInteger end = (rawEnd < h->_size) ? rawEnd : h->_size;
                const uint64_t span = static_cast<uint64_t>(end - base);
                /* Reuse an empty reclaimed backing entry before growing _backings. */
                uint32_t slotIdx = h->_backingCount;
                for (uint32_t k = 0u; k < h->_backingCount; ++k) {
                    if (h->_backings[k].bo == nullptr) {
                        slotIdx = k;
                        break;
                    }
                }
                if (slotIdx < h->_backingCount || ninpia_heap_grow_backings(h)) {
                    ninpia_bo_t *slotBo = nullptr;
                    if (ninpia_alloc_mtl_bo_for_device(h->_device, span, 65536ull,
                                                    h->_storageMode, 0u, false, &slotBo) == 0 && slotBo) {
                        if (slotIdx == h->_backingCount) {
                            h->_backingCount++;
                        }
                        h->_backings[slotIdx] = NinpiaHeapBacking{ slotBo, base, end, 1u };
                        const uint32_t newOwn = slotIdx + 1u;
                        for (uint32_t s = s0; s <= s1; ++s) {
                            h->_slotOwner[s] = newOwn;
                        }
                        h->_allocatedBytes += static_cast<NSUInteger>(slotBo->size);
                        resBo = slotBo;
                        resBoOff = bestOff - base;
                        resOwns = NO;
                        resBackingIdx = newOwn;
                    }
                }
            }
        }
    }

    if (!resBo) {
        if (size > UINT64_MAX - 4095ull) {
            ninpia_heap_free_locked(h, bestOff, size);
            return false;
        }
        const uint64_t fbSize = (static_cast<uint64_t>(size) + 4095ull) & ~4095ull;
        const uint64_t fbAlign = (a > 4096u) ? static_cast<uint64_t>(a) : 4096ull;
        ninpia_bo_t *fbBo = nullptr;
        if (ninpia_alloc_mtl_bo_for_device(h->_device, fbSize, fbAlign,
                                        h->_storageMode, 0u, false, &fbBo) != 0 || !fbBo) {
            ninpia_heap_free_locked(h, bestOff, size);
            return false;
        }
        resBo = fbBo;
        resBoOff = 0u;
        resOwns = YES;
        resBackingIdx = 0u;
    }

    *outOff = bestOff;
    *outBo = resBo;
    *outBoOff = resBoOff;
    *outOwnsBo = resOwns;
    if (outBackingIdx) {
        *outBackingIdx = resBackingIdx;
    }
    return true;
}

} /* namespace */

@implementation NinpiaMTLHeap

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLHeapDescriptor *)desc
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !device->_dev || !desc || desc.size == 0u) {
        return nil;
    }
    const NSUInteger devMaxBuf = [device maxBufferLength];
    const NSUInteger devMaxWs = static_cast<NSUInteger>([device recommendedMaxWorkingSetSize]);
    const NSUInteger maxPlacement = (devMaxBuf > kNinpiaHeapMaxPlacement) ? devMaxBuf : kNinpiaHeapMaxPlacement;
    const NSUInteger maxAutomatic = (devMaxWs > kNinpiaHeapMaxAutomatic) ? devMaxWs : kNinpiaHeapMaxAutomatic;
    const NSUInteger maxSz = (desc.type == MTLHeapTypePlacement) ? maxPlacement : maxAutomatic;
    if (desc.size > maxSz) {
        return nil;
    }
    if (pthread_mutex_init(&_lock, nullptr) != 0) {
        return nil;
    }
    _lockInit = true;

    const NSUInteger alignedSz = (desc.size + 65535u) & ~static_cast<NSUInteger>(65535u);
    _device = device;
    _size = alignedSz;
    _usedSize = 0u;
    _storageMode = desc.storageMode;
    _cpuCacheMode = desc.cpuCacheMode;
    _hazardTrackingMode = desc.hazardTrackingMode;
    _resourceOptions = desc.resourceOptions;
    _heapType = desc.type;
    _purgeableState = MTLPurgeableStateNonVolatile;

    if (desc.type == MTLHeapTypePlacement || desc.type == MTLHeapTypeSparse) {
        const MTLStorageMode effMode =
            (desc.type == MTLHeapTypeSparse) ? MTLStorageModePrivate : desc.storageMode;
        const int rc = ninpia_alloc_mtl_bo(device->_dev,
                                        static_cast<uint64_t>(alignedSz),
                                        65536ull,
                                        effMode,
                                        0u,
                                        &_bo);
        if (rc != 0 || !_bo || (!ninpia_storage_is_gpu_only(effMode) && !_bo->cpu_ptr)) {
            if (_bo) {
                ninpia_bo_free(device->_dev, _bo);
                _bo = nullptr;
            }
            pthread_mutex_destroy(&_lock);
            _lockInit = false;
            return nil;
        }
        _size = static_cast<NSUInteger>(_bo->size);
        _allocatedBytes = static_cast<NSUInteger>(_bo->size);
        if (desc.type == MTLHeapTypeSparse) {
            _storageMode = MTLStorageModePrivate;
            _sparseTotalTiles = static_cast<uint32_t>(_size / NINPIA_SPARSE_TILE_BYTES);
            const size_t bmBytes = (_sparseTotalTiles + 7u) / 8u;
            _sparseTileBitmap = static_cast<uint8_t *>(calloc(bmBytes ? bmBytes : 1u, 1u));
            if (!_sparseTileBitmap || _sparseTotalTiles == 0u) {
                free(_sparseTileBitmap);
                _sparseTileBitmap = nullptr;
                ninpia_bo_free(device->_dev, _bo);
                _bo = nullptr;
                pthread_mutex_destroy(&_lock);
                _lockInit = false;
                return nil;
            }
        }
    } else {
        _bo = nullptr;
        _allocatedBytes = 0u;
        _freeRanges = static_cast<NinpiaHeapRange *>(calloc(16u, sizeof(NinpiaHeapRange)));
        if (!_freeRanges) {
            pthread_mutex_destroy(&_lock);
            _lockInit = false;
            return nil;
        }
        _freeCap = 16u;
        _freeCount = 1u;
        _freeRanges[0] = NinpiaHeapRange{ 0u, _size };

        _slotBytes = (_size <= kNinpiaHeapLazySlotSize) ? _size : kNinpiaHeapLazySlotSize;
        _numSlots = static_cast<uint32_t>((_size + _slotBytes - 1u) / _slotBytes);
        _slotOwner = static_cast<uint32_t *>(calloc(_numSlots, sizeof(uint32_t)));
        if (!_slotOwner) {
            free(_freeRanges);
            _freeRanges = nullptr;
            _freeCount = 0u;
            _freeCap = 0u;
            pthread_mutex_destroy(&_lock);
            _lockInit = false;
            return nil;
        }
    }
    return self;
}

- (void)dealloc
{
    if (_purgeableState == MTLPurgeableStateVolatile && _device) {
        [_device ninpiaUnregisterVolatileResource:self];
    }
    std::vector<ninpia_bo_t *> heapBos;
    if (_bo) {
        heapBos.push_back(_bo);
        _bo = nullptr;
    }
    if (_backings) {
        for (uint32_t k = 0u; k < _backingCount; ++k) {
            if (_backings[k].bo) {
                heapBos.push_back(_backings[k].bo);
            }
        }
        free(_backings);
        _backings = nullptr;
        _backingCount = 0u;
        _backingCap = 0u;
    }
    if (!heapBos.empty()) {
        if (_device) {
            [_device ninpiaAsyncFreeBoBatch:heapBos.data() count:static_cast<uint32_t>(heapBos.size())];
        } else {
            ninpia_bo_free_batch(nullptr, heapBos.data(), static_cast<uint32_t>(heapBos.size()));
        }
    }
    free(_slotOwner);
    _slotOwner = nullptr;
    _numSlots = 0u;
    free(_freeRanges);
    _freeRanges = nullptr;
    _freeCount = 0u;
    _freeCap = 0u;
    free(_sparseTileBitmap);
    _sparseTileBitmap = nullptr;
    _sparseTotalTiles = 0u;
    if (_lockInit) {
        pthread_mutex_destroy(&_lock);
        _lockInit = false;
    }
}

- (void)ninpiaFreeRange:(NSUInteger)offset size:(NSUInteger)size
{
    if (size == 0u || _heapType != MTLHeapTypeAutomatic) {
        return;
    }
    pthread_mutex_lock(&_lock);
    ninpia_heap_free_locked(self, offset, size);
    pthread_mutex_unlock(&_lock);
}

- (void)ninpiaReleaseBackingRef:(uint32_t)backingIdx
{
    if (!_lockInit || backingIdx == 0u) {
        return;
    }
    pthread_mutex_lock(&_lock);
    if (backingIdx == UINT32_MAX) {
        if (_placementLiveRefs > 0u) {
            _placementLiveRefs--;
        }
    } else if (backingIdx <= _backingCount) {
        NinpiaHeapBacking &bk = _backings[backingIdx - 1u];
        if (bk.liveRefs > 0u) {
            bk.liveRefs--;
        }
    }
    pthread_mutex_unlock(&_lock);
}

- (uint64_t)ninpiaReclaimUnusedBackings
{
    if (!_lockInit || _heapType != MTLHeapTypeAutomatic || !_backings || _backingCount == 0u) {
        return 0ull;
    }
    std::vector<ninpia_bo_t *> toFree;
    uint64_t reclaimed = 0ull;
    pthread_mutex_lock(&_lock);
    for (uint32_t k = 0u; k < _backingCount; ++k) {
        NinpiaHeapBacking &bk = _backings[k];
        if (!bk.bo || bk.liveRefs != 0u || bk.end <= bk.base) {
            continue;
        }
        bool fullyFree = false;
        for (uint32_t r = 0u; r < _freeCount; ++r) {
            if (_freeRanges[r].off <= bk.base &&
                (_freeRanges[r].off + _freeRanges[r].len) >= bk.end) {
                fullyFree = true;
                break;
            }
        }
        if (!fullyFree) {
            continue;
        }
        const uint32_t ownId = k + 1u;
        for (uint32_t s = 0u; s < _numSlots; ++s) {
            if (_slotOwner[s] == ownId) {
                _slotOwner[s] = 0u;
            }
        }
        const uint64_t sz = bk.bo->size;
        _allocatedBytes = (_allocatedBytes >= sz) ? (_allocatedBytes - static_cast<NSUInteger>(sz)) : 0u;
        toFree.push_back(bk.bo);
        bk.bo = nullptr;
        bk.base = 0u;
        bk.end = 0u;
        reclaimed += sz;
    }
    pthread_mutex_unlock(&_lock);

    if (!toFree.empty()) {
        if (_device) {
            [_device ninpiaAsyncFreeBoBatch:toFree.data() count:static_cast<uint32_t>(toFree.size())];
        } else {
            ninpia_bo_free_batch(nullptr, toFree.data(), static_cast<uint32_t>(toFree.size()));
        }
    }
    return reclaimed;
}

- (uint64_t)ninpiaPurgeIfVolatileOlderThanNs:(uint64_t)nowNs minAgeNs:(uint64_t)minAgeNs
{
    bool isVol = false;
    @synchronized(self) {
        isVol = (_purgeableState == MTLPurgeableStateVolatile) &&
                (minAgeNs == 0ull || ninpia_mem_age_expired(nowNs, _volatileSinceNs, minAgeNs));
    }
    if (!isVol) {
        return 0ull;
    }
    if (_heapType == MTLHeapTypeAutomatic) {
        const uint64_t freed = [self ninpiaReclaimUnusedBackings];
        bool nowEmpty = false;
        pthread_mutex_lock(&_lock);
        nowEmpty = (_usedSize == 0u && _allocatedBytes == 0u);
        pthread_mutex_unlock(&_lock);
        if (nowEmpty) {
            @synchronized(self) {
                if (_purgeableState == MTLPurgeableStateVolatile) {
                    _purgeableState = MTLPurgeableStateEmpty;
                    _volatileSinceNs = 0ull;
                }
            }
            if (_device) {
                [_device ninpiaUnregisterVolatileResource:self];
            }
        }
        return freed;
    }
    ninpia_bo_t *dropBo = nullptr;
    uint64_t freed = 0ull;
    pthread_mutex_lock(&_lock);
    const bool idle = (_heapType == MTLHeapTypePlacement)
                          ? (_placementLiveRefs == 0u)
                          : (_usedSize == 0u && _placementLiveRefs == 0u);
    if (_bo && idle) {
        dropBo = _bo;
        freed = dropBo->size;
        _bo = nullptr;
        _allocatedBytes = 0u;
        _usedSize = 0u;
    }
    pthread_mutex_unlock(&_lock);
    if (dropBo) {
        @synchronized(self) {
            _purgeableState = MTLPurgeableStateEmpty;
            _volatileSinceNs = 0ull;
        }
        if (_device) {
            [_device ninpiaUnregisterVolatileResource:self];
            [_device ninpiaAsyncFreeBo:dropBo holdIOSurface:nullptr];
        } else {
            ninpia_bo_free(nullptr, dropBo);
        }
    }
    return freed;
}

- (uint64_t)ninpiaPurgeIfVolatile
{
    return [self ninpiaPurgeIfVolatileOlderThanNs:0ull minAgeNs:0ull];
}

- (uint32_t)ninpiaAllocSparseTile
{
    if (_heapType != MTLHeapTypeSparse || !_sparseTileBitmap || !_lockInit) {
        return UINT32_MAX;
    }
    pthread_mutex_lock(&_lock);
    uint32_t found = UINT32_MAX;
    for (uint32_t ti = 0u; ti < _sparseTotalTiles; ++ti) {
        if ((_sparseTileBitmap[ti >> 3] & (1u << (ti & 7u))) == 0u) {
            _sparseTileBitmap[ti >> 3] |= static_cast<uint8_t>(1u << (ti & 7u));
            _usedSize += static_cast<NSUInteger>(NINPIA_SPARSE_TILE_BYTES);
            found = ti;
            break;
        }
    }
    pthread_mutex_unlock(&_lock);
    return found;
}

- (void)ninpiaFreeSparseTile:(uint32_t)tileIdx
{
    if (_heapType != MTLHeapTypeSparse || !_sparseTileBitmap || !_lockInit ||
        tileIdx >= _sparseTotalTiles) {
        return;
    }
    pthread_mutex_lock(&_lock);
    const uint8_t bit = static_cast<uint8_t>(1u << (tileIdx & 7u));
    if ((_sparseTileBitmap[tileIdx >> 3] & bit) != 0u) {
        _sparseTileBitmap[tileIdx >> 3] &= static_cast<uint8_t>(~bit);
        if (_usedSize >= static_cast<NSUInteger>(NINPIA_SPARSE_TILE_BYTES)) {
            _usedSize -= static_cast<NSUInteger>(NINPIA_SPARSE_TILE_BYTES);
        } else {
            _usedSize = 0u;
        }
    }
    pthread_mutex_unlock(&_lock);
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    @synchronized(self) {
        _label = [label copy];
    }
}

- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _resourceOptions; }
- (MTLHeapType)type { return _heapType; }
- (NSUInteger)size { return _size; }

- (NSUInteger)currentAllocatedSize
{
    if (_heapType == MTLHeapTypePlacement || _heapType == MTLHeapTypeSparse) {
        pthread_mutex_lock(&_lock);
        const NSUInteger a = _bo ? _allocatedBytes : 0u;
        pthread_mutex_unlock(&_lock);
        return a;
    }
    pthread_mutex_lock(&_lock);
    const NSUInteger a = _allocatedBytes;
    pthread_mutex_unlock(&_lock);
    return a;
}

- (NSUInteger)usedSize
{
    pthread_mutex_lock(&_lock);
    const NSUInteger u = _usedSize;
    pthread_mutex_unlock(&_lock);
    return u;
}

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
    const NSUInteger a = (alignment > 1u) ? alignment : 1u;
    if ((a & (a - 1u)) != 0u || a > _size) {
        return 0u;
    }
    pthread_mutex_lock(&_lock);
    NSUInteger avail = 0u;
    if (_heapType == MTLHeapTypeSparse) {
        avail = (_size > _usedSize) ? (_size - _usedSize) : 0u;
    } else if (_heapType == MTLHeapTypePlacement) {
        if (_usedSize <= NSUIntegerMax - (a - 1u)) {
            const NSUInteger aligned = (_usedSize + (a - 1u)) & ~(a - 1u);
            avail = (aligned < _size) ? (_size - aligned) : 0u;
        }
    } else {
        for (uint32_t i = 0u; i < _freeCount; ++i) {
            const NSUInteger ro = _freeRanges[i].off;
            const NSUInteger rl = _freeRanges[i].len;
            if (ro > NSUIntegerMax - (a - 1u)) {
                continue;
            }
            const NSUInteger o = (ro + (a - 1u)) & ~(a - 1u);
            if (o < ro || o >= ro + rl) {
                continue;
            }
            const NSUInteger span = (ro + rl) - o;
            if (span > avail) {
                avail = span;
            }
        }
    }
    pthread_mutex_unlock(&_lock);
    return avail;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    MTLPurgeableState prev = MTLPurgeableStateNonVolatile;
    bool regVol = false;
    bool unregVol = false;
    bool doEmpty = false;
    @synchronized(self) {
        prev = _purgeableState;
        if (state == MTLPurgeableStateKeepCurrent) {
            return prev;
        }
        if (prev == MTLPurgeableStateEmpty) {
            return MTLPurgeableStateEmpty;
        }
        if (state == MTLPurgeableStateEmpty) {
            _purgeableState = MTLPurgeableStateEmpty;
            _volatileSinceNs = 0ull;
            doEmpty = true;
            if (prev == MTLPurgeableStateVolatile) {
                unregVol = true;
            }
        } else if (state == MTLPurgeableStateVolatile) {
            _purgeableState = MTLPurgeableStateVolatile;
            _volatileSinceNs = ninpia_uptime_ns();
            if (prev != MTLPurgeableStateVolatile) {
                regVol = true;
            }
        } else if (state == MTLPurgeableStateNonVolatile) {
            _purgeableState = MTLPurgeableStateNonVolatile;
            _volatileSinceNs = 0ull;
            if (prev == MTLPurgeableStateVolatile) {
                unregVol = true;
            }
        }
    }
    if (regVol && _device) {
        [_device ninpiaRegisterVolatileResource:self];
        [_device ninpiaArmIdleTrimIfNeeded];
    } else if (unregVol && _device) {
        [_device ninpiaUnregisterVolatileResource:self];
    }
    if (doEmpty) {
        if (_heapType == MTLHeapTypeAutomatic) {
            (void)[self ninpiaReclaimUnusedBackings];
        } else {
            ninpia_bo_t *dropBo = nullptr;
            pthread_mutex_lock(&_lock);
            const bool idle = (_heapType == MTLHeapTypePlacement)
                                  ? (_placementLiveRefs == 0u)
                                  : (_usedSize == 0u && _placementLiveRefs == 0u);
            if (_bo && idle) {
                dropBo = _bo;
                _bo = nullptr;
                _allocatedBytes = 0u;
                _usedSize = 0u;
            }
            pthread_mutex_unlock(&_lock);
            if (dropBo) {
                ninpia_bo_free(_device ? _device->_dev : nullptr, dropBo);
            }
        }
    }
    return prev;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                             options:(MTLResourceOptions)options
{
    if (length == 0u || length > _size || _heapType != MTLHeapTypeAutomatic) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newBuffer: nil (len=%lu heapSize=%lu type=%lu opts=0x%lx)",
                         (unsigned long)length, (unsigned long)_size,
                         (unsigned long)_heapType, (unsigned long)options);
        }
        return nil;
    }
    const NSUInteger align = 256u;
    if (length > NSUIntegerMax - (align - 1u)) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newBuffer: nil (align overflow len=%lu)", (unsigned long)length);
        }
        return nil;
    }
    const NSUInteger charge = (length + align - 1u) & ~(align - 1u);
    NSUInteger off = 0u;
    ninpia_bo_t *bo = nullptr;
    NSUInteger boOff = 0u;
    BOOL ownsBo = NO;
    uint32_t backingIdx = 0u;
    pthread_mutex_lock(&_lock);
    const bool ok = ninpia_heap_alloc_locked(self, charge, align, &off, &bo, &boOff, &ownsBo, &backingIdx);
    pthread_mutex_unlock(&_lock);
    if (!ok || !bo) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newBuffer: nil (alloc failed len=%lu charge=%lu heapSize=%lu used=%lu)",
                         (unsigned long)length, (unsigned long)charge,
                         (unsigned long)_size, (unsigned long)_usedSize);
        }
        return nil;
    }
    NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithHeap:self
                                                heapOffset:off
                                                        bo:bo
                                                  boOffset:boOff
                                                 allocSize:charge
                                                    ownsBo:ownsBo
                                                    length:length
                                                   options:options];
    if (!buf) {
        [self ninpiaFreeRange:off size:charge];
        if (backingIdx != 0u) {
            [self ninpiaReleaseBackingRef:backingIdx];
        }
        if (ownsBo) {
            ninpia_bo_free(_device ? _device->_dev : nullptr, bo);
        }
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newBuffer: nil (init failed len=%lu)", (unsigned long)length);
        }
        return nil;
    }
    buf->_heapBackingIdx = backingIdx;
    return buf;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                             options:(MTLResourceOptions)options
                              offset:(NSUInteger)offset
{
    if (_heapType != MTLHeapTypePlacement || !_bo || length == 0u || (offset & 255u) != 0u ||
        offset > _size || length > _size - offset) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newBuffer(offset): nil (len=%lu off=%lu heapSize=%lu type=%lu bo=%p)",
                         (unsigned long)length, (unsigned long)offset,
                         (unsigned long)_size, (unsigned long)_heapType,
                         (const void *)_bo);
        }
        return nil;
    }
    pthread_mutex_lock(&_lock);
    if (!_bo) {
        pthread_mutex_unlock(&_lock);
        return nil;
    }
    if (offset + length > _usedSize) {
        _usedSize = offset + length;
    }
    _placementLiveRefs++;
    ninpia_bo_t *pbo = _bo;
    pthread_mutex_unlock(&_lock);
    NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithHeap:self
                                                heapOffset:offset
                                                        bo:pbo
                                                  boOffset:offset
                                                 allocSize:0u
                                                    ownsBo:NO
                                                    length:length
                                                   options:options];
    if (!buf) {
        [self ninpiaReleaseBackingRef:UINT32_MAX];
        return nil;
    }
    buf->_heapBackingIdx = UINT32_MAX;
    return buf;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
    if (!descriptor) {
        return nil;
    }
    if (_heapType == MTLHeapTypeSparse) {
        return [[NinpiaMTLTexture alloc] initSparseWithHeap:self descriptor:descriptor];
    }
    if (_heapType != MTLHeapTypeAutomatic) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newTexture: nil (desc=%p type=%lu)",
                         (__bridge const void *)descriptor, (unsigned long)_heapType);
        }
        return nil;
    }
    const MTLSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:descriptor];
    if (sa.size == 0u || sa.align == 0u || (sa.align & (sa.align - 1u)) != 0u) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newTexture: nil (sizeAndAlign=0 fmt=%lu type=%lu %lux%lux%lu mip=%lu arr=%lu samp=%lu)",
                         (unsigned long)descriptor.pixelFormat,
                         (unsigned long)descriptor.textureType,
                         (unsigned long)descriptor.width,
                         (unsigned long)descriptor.height,
                         (unsigned long)descriptor.depth,
                         (unsigned long)descriptor.mipmapLevelCount,
                         (unsigned long)descriptor.arrayLength,
                         (unsigned long)descriptor.sampleCount);
        }
        return nil;
    }
    NSUInteger off = 0u;
    ninpia_bo_t *bo = nullptr;
    NSUInteger boOff = 0u;
    BOOL ownsBo = NO;
    uint32_t backingIdx = 0u;
    pthread_mutex_lock(&_lock);
    const bool ok = ninpia_heap_alloc_locked(self, sa.size, sa.align, &off, &bo, &boOff, &ownsBo, &backingIdx);
    pthread_mutex_unlock(&_lock);
    if (!ok || !bo) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newTexture: nil (alloc failed sa=%lu align=%lu heapSize=%lu used=%lu)",
                         (unsigned long)sa.size, (unsigned long)sa.align,
                         (unsigned long)_size, (unsigned long)_usedSize);
        }
        return nil;
    }
    NinpiaMTLTexture *tex = [[NinpiaMTLTexture alloc] initWithHeap:self
                                                  heapOffset:off
                                                          bo:bo
                                                    boOffset:boOff
                                                   allocSize:sa.size
                                                      ownsBo:ownsBo
                                                  descriptor:descriptor];
    if (!tex) {
        [self ninpiaFreeRange:off size:sa.size];
        if (backingIdx != 0u) {
            [self ninpiaReleaseBackingRef:backingIdx];
        }
        if (ownsBo) {
            ninpia_bo_free(_device ? _device->_dev : nullptr, bo);
        }
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newTexture: nil (init failed fmt=%lu %lux%lu)",
                         (unsigned long)descriptor.pixelFormat,
                         (unsigned long)descriptor.width,
                         (unsigned long)descriptor.height);
        }
        return nil;
    }
    tex->_heapBackingIdx = backingIdx;
    return tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
{
    if (_heapType != MTLHeapTypePlacement || !_bo || !descriptor) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newTexture(offset): nil (desc=%p type=%lu bo=%p off=%lu)",
                         (__bridge const void *)descriptor, (unsigned long)_heapType,
                         (const void *)_bo, (unsigned long)offset);
        }
        return nil;
    }
    const MTLSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:descriptor];
    if (sa.size == 0u || sa.align == 0u || (offset % sa.align) != 0u ||
        offset > _size || sa.size > _size - offset) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("heap.newTexture(offset): nil (fmt=%lu type=%lu %lux%lu sa=%lu align=%lu off=%lu heapSize=%lu)",
                         (unsigned long)descriptor.pixelFormat,
                         (unsigned long)descriptor.textureType,
                         (unsigned long)descriptor.width,
                         (unsigned long)descriptor.height,
                         (unsigned long)sa.size,
                         (unsigned long)sa.align,
                         (unsigned long)offset,
                         (unsigned long)_size);
        }
        return nil;
    }
    pthread_mutex_lock(&_lock);
    if (!_bo) {
        pthread_mutex_unlock(&_lock);
        return nil;
    }
    if (offset + sa.size > _usedSize) {
        _usedSize = offset + sa.size;
    }
    _placementLiveRefs++;
    ninpia_bo_t *pbo = _bo;
    pthread_mutex_unlock(&_lock);
    NinpiaMTLTexture *tex = [[NinpiaMTLTexture alloc] initWithHeap:self
                                                  heapOffset:offset
                                                          bo:pbo
                                                    boOffset:offset
                                                   allocSize:0u
                                                      ownsBo:NO
                                                  descriptor:descriptor];
    if (!tex) {
        [self ninpiaReleaseBackingRef:UINT32_MAX];
        return nil;
    }
    tex->_heapBackingIdx = UINT32_MAX;
    return tex;
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
{
    if (size == 0u || size > _size || _heapType != MTLHeapTypeAutomatic) {
        return nil;
    }
    const NSUInteger align = 256u;
    if (size > NSUIntegerMax - (align - 1u)) return nil;
    const NSUInteger charge = (size + align - 1u) & ~(align - 1u);
    NSUInteger off = 0u;
    ninpia_bo_t *bo = nullptr;
    NSUInteger boOff = 0u;
    BOOL ownsBo = NO;
    uint32_t backingIdx = 0u;
    pthread_mutex_lock(&_lock);
    const bool ok = ninpia_heap_alloc_locked(self, charge, align, &off, &bo, &boOff, &ownsBo, &backingIdx);
    pthread_mutex_unlock(&_lock);
    if (!ok || !bo) return nil;
    NinpiaMTLAccelerationStructure *as =
        [[NinpiaMTLAccelerationStructure alloc] initWithHeap:self
                                               heapOffset:off
                                                       bo:bo
                                                 boOffset:boOff
                                                allocSize:charge
                                                   ownsBo:ownsBo
                                                     size:size];
    if (!as) {
        [self ninpiaFreeRange:off size:charge];
        if (backingIdx != 0u) [self ninpiaReleaseBackingRef:backingIdx];
        if (ownsBo) ninpia_bo_free(_device ? _device->_dev : nullptr, bo);
        return nil;
    }
    as->_heapBackingIdx = backingIdx;
    return as;
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    const MTLAccelerationStructureSizes sz = ninpia_rt_calc_sizes(descriptor);
    return [self newAccelerationStructureWithSize:sz.accelerationStructureSize];
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
                                                                   offset:(NSUInteger)offset
{
    if (size == 0u || _heapType != MTLHeapTypePlacement || !_bo ||
        (offset & 255u) != 0u || offset > _size || size > _size - offset) {
        return nil;
    }
    pthread_mutex_lock(&_lock);
    if (!_bo) {
        pthread_mutex_unlock(&_lock);
        return nil;
    }
    if (offset + size > _usedSize) _usedSize = offset + size;
    _placementLiveRefs++;
    ninpia_bo_t *pbo = _bo;
    pthread_mutex_unlock(&_lock);
    NinpiaMTLAccelerationStructure *as =
        [[NinpiaMTLAccelerationStructure alloc] initWithHeap:self
                                               heapOffset:offset
                                                       bo:pbo
                                                 boOffset:offset
                                                allocSize:0u
                                                   ownsBo:NO
                                                     size:size];
    if (!as) {
        [self ninpiaReleaseBackingRef:UINT32_MAX];
        return nil;
    }
    as->_heapBackingIdx = UINT32_MAX;
    return as;
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
                                                                         offset:(NSUInteger)offset
{
    const MTLAccelerationStructureSizes sz = ninpia_rt_calc_sizes(descriptor);
    return [self newAccelerationStructureWithSize:sz.accelerationStructureSize offset:offset];
}

- (unsigned long long)protectionOptions { return 0ull; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

/* ==========================================================================
 * NinpiaMTLIndirectCommandBuffer / NinpiaMTLIndirectRenderCommand / ComputeCommand
 * (M9A — Unified CPU + GPU-Driven Indirect Command Buffers)
 * ========================================================================== */
static inline uint64_t ninpia_icb_buf_va(NinpiaMTLBuffer *buf, NSUInteger offset)
{
    if (!buf || !buf->_bo || offset >= buf->_length) return 0ull;
    return ninpia_va_canonical(buf->_bo->gpu_va +
                            static_cast<uint64_t>(buf->_boOffset) +
                            static_cast<uint64_t>(offset));
}

static inline uint32_t ninpia_icb_buf_rem32(NinpiaMTLBuffer *buf, NSUInteger offset)
{
    if (!buf || offset >= buf->_length) return 0u;
    const uint64_t rem = static_cast<uint64_t>(buf->_length - offset);
    return (rem > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(rem);
}

@implementation NinpiaMTLIndirectCommandBuffer

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLIndirectCommandBufferDescriptor *)desc
               maxCommandCount:(NSUInteger)maxCount
                       options:(MTLResourceOptions)options
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev || !desc || maxCount == 0u || maxCount > NINPIA_ICB_MAX_COMMANDS) {
        return nil;
    }

    const MTLIndirectCommandType ctype = desc.commandTypes;
    const MTLIndirectCommandType computeMask =
        (MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads);
    const bool hasCompute = (ctype & computeMask) != 0u;
    const bool hasRender = (ctype & ~computeMask) != 0u;
    if (hasCompute && hasRender) {
        /* Metal spec: compute dispatch types cannot be mixed with render command types. */
        return nil;
    }

    const uint64_t totalBytes = static_cast<uint64_t>(NINPIA_ICB_HEADER_BYTES) +
                                static_cast<uint64_t>(maxCount) * static_cast<uint64_t>(NINPIA_ICB_SLOT_SIZE);
    ninpia_bo_t *bo = nullptr;
    /* Back with host-coherent GTT + CPU map on Phoenix UMA so GPU-encoded slots
     * (even when caller requests StorageModePrivate) are directly readable after fence. */
    int rc = ninpia_alloc_mtl_bo_for_device(device,
                                         totalBytes,
                                         4096ull,
                                         MTLStorageModeShared,
                                         0u,
                                         /*needZero=*/true,
                                         &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) ninpia_bo_free(device->_dev, bo);
        return nil;
    }

    ninpia_icb_header_t *hdr = static_cast<ninpia_icb_header_t *>(bo->cpu_ptr);
    hdr->max_cmds = static_cast<uint32_t>(maxCount);
    hdr->command_types = static_cast<uint32_t>(ctype);
    hdr->magic = NINPIA_ICB_MAGIC;

    _device = device;
    _slotBo = bo;
    _resId = [device ninpiaAllocResId];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
    _size = maxCount;
    _commandTypes = ctype;
    _inheritPipelineState = desc.inheritPipelineState;
    _inheritBuffers = desc.inheritBuffers;
    _inheritDepthStencilState = YES;
    _inheritDepthBias = YES;
    _inheritDepthClipMode = YES;
    _inheritCullMode = YES;
    _inheritFrontFacingWinding = YES;
    _inheritTriangleFillMode = YES;
    if (@available(macOS 26.0, *)) {
        if ([desc respondsToSelector:@selector(inheritDepthStencilState)]) {
            _inheritDepthStencilState = desc.inheritDepthStencilState;
        }
        if ([desc respondsToSelector:@selector(inheritDepthBias)]) {
            _inheritDepthBias = desc.inheritDepthBias;
        }
        if ([desc respondsToSelector:@selector(inheritDepthClipMode)]) {
            _inheritDepthClipMode = desc.inheritDepthClipMode;
        }
        if ([desc respondsToSelector:@selector(inheritCullMode)]) {
            _inheritCullMode = desc.inheritCullMode;
        }
        if ([desc respondsToSelector:@selector(inheritFrontFacingWinding)]) {
            _inheritFrontFacingWinding = desc.inheritFrontFacingWinding;
        }
        if ([desc respondsToSelector:@selector(inheritTriangleFillMode)]) {
            _inheritTriangleFillMode = desc.inheritTriangleFillMode;
        }
    }
    _maxVertexBufferBindCount = desc.maxVertexBufferBindCount;
    _maxFragmentBufferBindCount = desc.maxFragmentBufferBindCount;
    _maxKernelBufferBindCount = desc.maxKernelBufferBindCount;
    _maxKernelThreadgroupMemoryBindCount = 31u;
    if ([desc respondsToSelector:@selector(maxKernelThreadgroupMemoryBindCount)]) {
        _maxKernelThreadgroupMemoryBindCount = desc.maxKernelThreadgroupMemoryBindCount;
    }
    if ([desc respondsToSelector:@selector(maxObjectBufferBindCount)]) {
        _maxObjectBufferBindCount = desc.maxObjectBufferBindCount;
    }
    if ([desc respondsToSelector:@selector(maxMeshBufferBindCount)]) {
        _maxMeshBufferBindCount = desc.maxMeshBufferBindCount;
    }
    if ([desc respondsToSelector:@selector(maxObjectThreadgroupMemoryBindCount)]) {
        _maxObjectThreadgroupMemoryBindCount = desc.maxObjectThreadgroupMemoryBindCount;
    }
    if ([desc respondsToSelector:@selector(supportRayTracing)]) {
        _supportRayTracing = desc.supportRayTracing;
    }
    if ([desc respondsToSelector:@selector(supportDynamicAttributeStride)]) {
        _supportDynamicAttributeStride = desc.supportDynamicAttributeStride;
    }
    _resourceOptions = options;
    _storageMode = static_cast<MTLStorageMode>((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (void)dealloc
{
    if (_slotBo && _device) {
        [_device ninpiaRecycleOrFreeBo:_slotBo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _slotBo = nullptr;
    }
}

- (ninpia_icb_slot_t *)ninpiaSlotAtIndex:(NSUInteger)index
{
    if (!_slotBo || !_slotBo->cpu_ptr || index >= _size) return nullptr;
    uint8_t *base = static_cast<uint8_t *>(_slotBo->cpu_ptr) + NINPIA_ICB_HEADER_BYTES;
    return reinterpret_cast<ninpia_icb_slot_t *>(base + index * static_cast<NSUInteger>(NINPIA_ICB_SLOT_SIZE));
}

- (NSUInteger)size { return _size; }

- (MTLResourceID)gpuResourceID
{
    const uint64_t va = _slotBo ? ninpia_va_canonical(_slotBo->gpu_va) : 0ull;
    return MTLResourceID{ va };
}

- (uint64_t)gpuHandle { return [self gpuResourceID]._impl; }

- (void)resetWithRange:(NSRange)range
{
    if (!_slotBo || !_slotBo->cpu_ptr || range.location >= _size || range.length == 0u) return;
    const NSUInteger end = (range.length > _size - range.location)
                               ? _size
                               : (range.location + range.length);
    uint8_t *base = static_cast<uint8_t *>(_slotBo->cpu_ptr) + NINPIA_ICB_HEADER_BYTES;
    memset(base + range.location * static_cast<NSUInteger>(NINPIA_ICB_SLOT_SIZE),
           0,
           (end - range.location) * static_cast<NSUInteger>(NINPIA_ICB_SLOT_SIZE));
}

- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)commandIndex
{
    if (commandIndex >= _size) return nil;
    return [[NinpiaMTLIndirectRenderCommand alloc] initWithICB:self index:commandIndex];
}

- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)commandIndex
{
    if (commandIndex >= _size) return nil;
    return [[NinpiaMTLIndirectComputeCommand alloc] initWithICB:self index:commandIndex];
}

/* MTLResource protocol */
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }
- (MTLCPUCacheMode)cpuCacheMode { return static_cast<MTLCPUCacheMode>(_resourceOptions & MTLResourceCPUCacheModeMask); }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLHazardTrackingMode)hazardTrackingMode {
    return static_cast<MTLHazardTrackingMode>(
        (_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift);
}
- (MTLResourceOptions)resourceOptions { return _resourceOptions; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    const MTLPurgeableState prev = _purgeableState;
    if (state != MTLPurgeableStateKeepCurrent) _purgeableState = state;
    return prev;
}
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0u; }
- (NSUInteger)allocatedSize { return _slotBo ? static_cast<NSUInteger>(_slotBo->size) : 0u; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (BOOL)isComplete { return YES; }
- (void)waitUntilComplete {}
- (unsigned long long)protectionOptions { return 0ull; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

@implementation NinpiaMTLIndirectRenderCommand

- (instancetype)initWithICB:(NinpiaMTLIndirectCommandBuffer *)icb index:(NSUInteger)index
{
    self = [super init];
    if (!self) return nil;
    _icb = icb;
    _index = index;
    return self;
}

- (void)reset
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (s) memset(s, 0, sizeof(*s));
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    if (pipelineState) {
        s->pso_id = [pipelineState gpuResourceID]._impl;
        s->flags |= NINPIA_ICB_FLAG_HAS_PSO;
    } else {
        s->pso_id = 0ull;
        s->flags &= ~NINPIA_ICB_FLAG_HAS_PSO;
    }
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s || index >= NINPIA_ICB_MAX_BUFS) return;
    if (buffer && [buffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        NinpiaMTLBuffer *b = static_cast<NinpiaMTLBuffer *>(buffer);
        const uint64_t va = ninpia_icb_buf_va(b, offset);
        const uint32_t rem = ninpia_icb_buf_rem32(b, offset);
        if (va != 0ull && rem > 0u) {
            s->buf_va[index] = va;
            s->buf_size[index] = rem;
            s->buf_mask |= (1u << index);
            return;
        }
    }
    s->buf_va[index] = 0ull;
    s->buf_size[index] = 0u;
    s->buf_mask &= ~(1u << index);
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer
                 offset:(NSUInteger)offset
        attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index
{
    [self setVertexBuffer:buffer offset:offset atIndex:index];
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s || index >= NINPIA_ICB_MAX_BUFS) return;
    if (stride != MTLAttributeStrideStatic && stride <= UINT32_MAX) {
        s->buf_stride[index] = static_cast<uint32_t>(stride);
        s->stride_mask |= (1u << index);
    } else {
        s->buf_stride[index] = NINPIA_ICB_STRIDE_UNSET;
        s->stride_mask &= ~(1u << index);
    }
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s || index >= NINPIA_ICB_MAX_BUFS) return;
    if (buffer && [buffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        NinpiaMTLBuffer *b = static_cast<NinpiaMTLBuffer *>(buffer);
        const uint64_t va = ninpia_icb_buf_va(b, offset);
        const uint32_t rem = ninpia_icb_buf_rem32(b, offset);
        if (va != 0ull && rem > 0u) {
            s->stage2.fs_buf_va[index] = va;
            s->fs_buf_size[index] = rem;
            s->fs_or_tg_mask |= (1u << index);
            return;
        }
    }
    s->stage2.fs_buf_va[index] = 0ull;
    s->fs_buf_size[index] = 0u;
    s->fs_or_tg_mask &= ~(1u << index);
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->cmd_type = NINPIA_ICB_CMD_DRAW;
    s->prim_type = static_cast<uint32_t>(primitiveType);
    s->count_or_gx = static_cast<uint32_t>(vertexCount);
    s->start_or_gy = static_cast<uint32_t>(vertexStart);
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->index_buf_va = 0ull;
    s->index_max_count = 0u;
    s->flags &= ~NINPIA_ICB_FLAG_INDEX_U32;
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    NinpiaMTLBuffer *ib = [indexBuffer isKindOfClass:[NinpiaMTLBuffer class]]
                           ? static_cast<NinpiaMTLBuffer *>(indexBuffer)
                           : nil;
    const bool isU32 = (indexType == MTLIndexTypeUInt32);
    const uint64_t idxSz = isU32 ? 4ull : 2ull;
    s->cmd_type = NINPIA_ICB_CMD_DRAW_INDEXED;
    s->prim_type = static_cast<uint32_t>(primitiveType);
    s->count_or_gx = static_cast<uint32_t>(indexCount);
    s->start_or_gy = static_cast<uint32_t>(static_cast<int32_t>(baseVertex));
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->index_buf_va = ninpia_icb_buf_va(ib, indexBufferOffset);
    if (ib && indexBufferOffset <= ib->_length) {
        const uint64_t mc = (static_cast<uint64_t>(ib->_length) - indexBufferOffset) / idxSz;
        s->index_max_count = (mc > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(mc);
    } else {
        s->index_max_count = 0u;
    }
    if (isU32) s->flags |= NINPIA_ICB_FLAG_INDEX_U32;
    else       s->flags &= ~NINPIA_ICB_FLAG_INDEX_U32;
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance
tessellationFactorBuffer:(id<MTLBuffer>)buffer
tessellationFactorBufferOffset:(NSUInteger)offset
tessellationFactorBufferInstanceStride:(NSUInteger)instanceStride
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    NinpiaMTLBuffer *tfb = [buffer isKindOfClass:[NinpiaMTLBuffer class]] ? static_cast<NinpiaMTLBuffer *>(buffer) : nil;
    NinpiaMTLBuffer *pib = [patchIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]] ? static_cast<NinpiaMTLBuffer *>(patchIndexBuffer) : nil;
    s->cmd_type = NINPIA_ICB_CMD_DRAW_PATCHES;
    s->prim_type = static_cast<uint32_t>(numberOfPatchControlPoints);
    s->count_or_gx = static_cast<uint32_t>(patchCount);
    s->start_or_gy = static_cast<uint32_t>(patchStart);
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->extra_a = static_cast<uint32_t>(instanceStride);
    s->extra_va = ninpia_icb_buf_va(tfb, offset);
    s->index_buf_va = ninpia_icb_buf_va(pib, patchIndexBufferOffset);
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance
  tessellationFactorBuffer:(id<MTLBuffer>)buffer
tessellationFactorBufferOffset:(NSUInteger)offset
tessellationFactorBufferInstanceStride:(NSUInteger)instanceStride
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    NinpiaMTLBuffer *tfb = [buffer isKindOfClass:[NinpiaMTLBuffer class]] ? static_cast<NinpiaMTLBuffer *>(buffer) : nil;
    NinpiaMTLBuffer *cpib = [controlPointIndexBuffer isKindOfClass:[NinpiaMTLBuffer class]] ? static_cast<NinpiaMTLBuffer *>(controlPointIndexBuffer) : nil;
    (void)patchIndexBuffer; (void)patchIndexBufferOffset;
    s->cmd_type = NINPIA_ICB_CMD_DRAW_IDX_PATCHES;
    s->prim_type = static_cast<uint32_t>(numberOfPatchControlPoints);
    s->count_or_gx = static_cast<uint32_t>(patchCount);
    s->start_or_gy = static_cast<uint32_t>(patchStart);
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->extra_a = static_cast<uint32_t>(instanceStride);
    s->extra_va = ninpia_icb_buf_va(tfb, offset);
    s->index_buf_va = ninpia_icb_buf_va(cpib, controlPointIndexBufferOffset);
}

- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { (void)length; (void)index; }
- (void)setObjectBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)setMeshBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid
 threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    (void)threadsPerObjectThreadgroup;
    s->cmd_type = NINPIA_ICB_CMD_DRAW_MESH_TG;
    s->count_or_gx = static_cast<uint32_t>(threadgroupsPerGrid.width);
    s->start_or_gy = static_cast<uint32_t>(threadgroupsPerGrid.height);
    s->inst_or_gz = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    s->base_inst_or_tx = static_cast<uint32_t>(threadsPerMeshThreadgroup.width);
    s->ty = static_cast<uint32_t>(threadsPerMeshThreadgroup.height);
    s->tz = static_cast<uint32_t>(threadsPerMeshThreadgroup.depth);
}
- (void)drawMeshThreads:(MTLSize)threadsPerGrid
threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    (void)threadsPerObjectThreadgroup;
    s->cmd_type = NINPIA_ICB_CMD_DRAW_MESH_TH;
    s->count_or_gx = static_cast<uint32_t>(threadsPerGrid.width);
    s->start_or_gy = static_cast<uint32_t>(threadsPerGrid.height);
    s->inst_or_gz = static_cast<uint32_t>(threadsPerGrid.depth);
    s->base_inst_or_tx = static_cast<uint32_t>(threadsPerMeshThreadgroup.width);
    s->ty = static_cast<uint32_t>(threadsPerMeshThreadgroup.height);
    s->tz = static_cast<uint32_t>(threadsPerMeshThreadgroup.depth);
}

- (void)setBarrier
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (s) s->flags |= NINPIA_ICB_FLAG_BARRIER;
}

- (void)clearBarrier
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (s) s->flags &= ~NINPIA_ICB_FLAG_BARRIER;
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    if (depthStencilState && [depthStencilState isKindOfClass:[NinpiaMTLDepthStencilState class]]) {
        s->dss_id = static_cast<NinpiaMTLDepthStencilState *>(depthStencilState)->_gpuHandle;
        s->flags |= NINPIA_ICB_FLAG_HAS_DSS;
    } else {
        s->dss_id = 0ull;
        s->flags &= ~NINPIA_ICB_FLAG_HAS_DSS;
    }
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->depth_bias = depthBias;
    s->depth_bias_slope = slopeScale;
    s->depth_bias_clamp = clamp;
    s->flags |= NINPIA_ICB_FLAG_HAS_DEPTH_BIAS;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->depth_clip_mode = static_cast<uint32_t>(depthClipMode);
    s->flags |= NINPIA_ICB_FLAG_HAS_DEPTH_CLIP;
}

- (void)setCullMode:(MTLCullMode)cullMode
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->cull_mode = static_cast<uint32_t>(cullMode);
    s->flags |= NINPIA_ICB_FLAG_HAS_CULL;
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->front_winding = static_cast<uint32_t>(frontFacingWinding);
    s->flags |= NINPIA_ICB_FLAG_HAS_WINDING;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->fill_mode = static_cast<uint32_t>(fillMode);
    s->flags |= NINPIA_ICB_FLAG_HAS_FILL;
}

@end

@implementation NinpiaMTLIndirectComputeCommand

- (instancetype)initWithICB:(NinpiaMTLIndirectCommandBuffer *)icb index:(NSUInteger)index
{
    self = [super init];
    if (!self) return nil;
    _icb = icb;
    _index = index;
    return self;
}

- (void)reset
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (s) memset(s, 0, sizeof(*s));
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipelineState
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    if (pipelineState) {
        s->pso_id = [pipelineState gpuResourceID]._impl;
        s->flags |= NINPIA_ICB_FLAG_HAS_PSO;
    } else {
        s->pso_id = 0ull;
        s->flags &= ~NINPIA_ICB_FLAG_HAS_PSO;
    }
}

- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s || index >= NINPIA_ICB_MAX_BUFS) return;
    if (buffer && [buffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        NinpiaMTLBuffer *b = static_cast<NinpiaMTLBuffer *>(buffer);
        const uint64_t va = ninpia_icb_buf_va(b, offset);
        const uint32_t rem = ninpia_icb_buf_rem32(b, offset);
        if (va != 0ull && rem > 0u) {
            s->buf_va[index] = va;
            s->buf_size[index] = rem;
            s->buf_mask |= (1u << index);
            return;
        }
    }
    s->buf_va[index] = 0ull;
    s->buf_size[index] = 0u;
    s->buf_mask &= ~(1u << index);
}

- (void)setKernelBuffer:(id<MTLBuffer>)buffer
                 offset:(NSUInteger)offset
        attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index
{
    [self setKernelBuffer:buffer offset:offset atIndex:index];
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s || index >= NINPIA_ICB_MAX_BUFS) return;
    if (stride != MTLAttributeStrideStatic && stride <= UINT32_MAX) {
        s->buf_stride[index] = static_cast<uint32_t>(stride);
        s->stride_mask |= (1u << index);
    } else {
        s->buf_stride[index] = NINPIA_ICB_STRIDE_UNSET;
        s->stride_mask &= ~(1u << index);
    }
}

- (void)concurrentDispatchThreadgroups:(MTLSize)threadgroupsPerGrid
                 threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->cmd_type = NINPIA_ICB_CMD_DISPATCH_TG;
    s->count_or_gx = static_cast<uint32_t>(threadgroupsPerGrid.width);
    s->start_or_gy = static_cast<uint32_t>(threadgroupsPerGrid.height);
    s->inst_or_gz = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    s->base_inst_or_tx = static_cast<uint32_t>(threadsPerThreadgroup.width);
    s->ty = static_cast<uint32_t>(threadsPerThreadgroup.height);
    s->tz = static_cast<uint32_t>(threadsPerThreadgroup.depth);
}

- (void)concurrentDispatchThreads:(MTLSize)threadsPerGrid
            threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->cmd_type = NINPIA_ICB_CMD_DISPATCH_THREADS;
    s->count_or_gx = static_cast<uint32_t>(threadsPerGrid.width);
    s->start_or_gy = static_cast<uint32_t>(threadsPerGrid.height);
    s->inst_or_gz = static_cast<uint32_t>(threadsPerGrid.depth);
    s->base_inst_or_tx = static_cast<uint32_t>(threadsPerThreadgroup.width);
    s->ty = static_cast<uint32_t>(threadsPerThreadgroup.height);
    s->tz = static_cast<uint32_t>(threadsPerThreadgroup.depth);
}

- (void)setBarrier
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (s) s->flags |= NINPIA_ICB_FLAG_BARRIER;
}

- (void)clearBarrier
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (s) s->flags &= ~NINPIA_ICB_FLAG_BARRIER;
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s || index >= NINPIA_ICB_MAX_TG_MEM) return;
    s->stage2.compute.tg_mem_len[index] = static_cast<uint32_t>(length);
    s->fs_or_tg_mask |= (1u << index);
}

- (void)setStageInRegion:(MTLRegion)region
{
    ninpia_icb_slot_t *s = [_icb ninpiaSlotAtIndex:_index];
    if (!s) return;
    s->stage2.compute.stage_in_origin[0] = static_cast<uint32_t>(region.origin.x);
    s->stage2.compute.stage_in_origin[1] = static_cast<uint32_t>(region.origin.y);
    s->stage2.compute.stage_in_origin[2] = static_cast<uint32_t>(region.origin.z);
    s->stage2.compute.stage_in_size[0] = static_cast<uint32_t>(region.size.width);
    s->stage2.compute.stage_in_size[1] = static_cast<uint32_t>(region.size.height);
    s->stage2.compute.stage_in_size[2] = static_cast<uint32_t>(region.size.depth);
    s->flags |= NINPIA_ICB_FLAG_HAS_STAGE_IN;
}

@end

/* ==========================================================================
 * M9E: Hardware Ray Tracing Objects
 *   - ninpia_rt_calc_sizes
 *   - NinpiaMTLFunctionHandle
 *   - NinpiaMTLAccelerationStructure
 *   - NinpiaMTLIntersectionFunctionTable
 * ========================================================================== */
MTLAccelerationStructureSizes ninpia_rt_calc_sizes(MTLAccelerationStructureDescriptor *desc)
{
    MTLAccelerationStructureSizes out{};
    uint64_t leafCount = 0ull;
    uint64_t leafStride = NINPIA_BVH_TRI_BYTES;

    if (desc && [desc isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        MTLPrimitiveAccelerationStructureDescriptor *pd =
            static_cast<MTLPrimitiveAccelerationStructureDescriptor *>(desc);
        for (MTLAccelerationStructureGeometryDescriptor *gd in pd.geometryDescriptors) {
            uint64_t add = 0ull;
            if ([gd isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                add = static_cast<uint64_t>(
                    static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(gd).triangleCount);
            } else if ([gd isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                add = static_cast<uint64_t>(
                    static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(gd).boundingBoxCount);
            }
            if (add > static_cast<uint64_t>(NINPIA_BVH_MAX_LEAVES) ||
                leafCount > static_cast<uint64_t>(NINPIA_BVH_MAX_LEAVES) - add) {
                leafCount = static_cast<uint64_t>(NINPIA_BVH_MAX_LEAVES);
                break;
            }
            leafCount += add;
        }
        leafStride = NINPIA_BVH_TRI_BYTES;
    } else if (desc && [desc isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        MTLInstanceAccelerationStructureDescriptor *id_desc =
            static_cast<MTLInstanceAccelerationStructureDescriptor *>(desc);
        leafCount = std::min<uint64_t>(static_cast<uint64_t>(id_desc.instanceCount),
                                       static_cast<uint64_t>(NINPIA_BVH_MAX_LEAVES));
        leafStride = NINPIA_BVH_INST_BYTES;
    } else if (desc && [desc isKindOfClass:[MTLIndirectInstanceAccelerationStructureDescriptor class]]) {
        MTLIndirectInstanceAccelerationStructureDescriptor *iid =
            static_cast<MTLIndirectInstanceAccelerationStructureDescriptor *>(desc);
        leafCount = std::min<uint64_t>(static_cast<uint64_t>(iid.maxInstanceCount),
                                       static_cast<uint64_t>(NINPIA_BVH_MAX_LEAVES));
        leafStride = NINPIA_BVH_INST_BYTES;
    }

    const uint32_t boxCount = ninpia_bvh4_box_count(static_cast<uint32_t>(leafCount));
    uint64_t asBytes = static_cast<uint64_t>(NINPIA_BVH_HEADER_BYTES) +
                       static_cast<uint64_t>(boxCount) * static_cast<uint64_t>(NINPIA_BVH_BOX32_BYTES) +
                       leafCount * leafStride;
    asBytes = (asBytes + 255ull) & ~255ull;
    if (asBytes < 4096ull) asBytes = 4096ull;

    uint64_t paddedN = (leafCount > 0ull) ? leafCount : 1ull;
    if (leafCount > 4ull && leafCount <= 16384ull) {
        uint64_t p2 = 1ull;
        while (p2 < leafCount) p2 <<= 1u;
        paddedN = p2;
    }
    const uint64_t pingBytes = ((paddedN * sizeof(NinpiaBvhBuildPrim)) + 63ull) & ~63ull;
    const uint64_t pongCount = (paddedN + 3ull) >> 2u;
    const uint64_t pongBytes = (((pongCount ? pongCount : 1ull) * sizeof(NinpiaBvhBuildPrim)) + 63ull) & ~63ull;
    uint64_t scratchBytes = 64ull + pingBytes + pongBytes + 256ull;
    scratchBytes = (scratchBytes + 255ull) & ~255ull;
    if (scratchBytes < 4096ull) scratchBytes = 4096ull;

    out.accelerationStructureSize = static_cast<NSUInteger>(asBytes);
    out.buildScratchBufferSize = static_cast<NSUInteger>(scratchBytes);
    out.refitScratchBufferSize = static_cast<NSUInteger>(scratchBytes);
    return out;
}

@implementation NinpiaMTLFunctionHandle

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                         index:(uint32_t)index
{
    self = [super init];
    if (!self) return nil;
    _device = device;
    _name = [name copy];
    _functionType = functionType;
    _index = index;
    return self;
}

- (MTLFunctionType)functionType { return _functionType; }
- (NSString *)name { return _name; }
- (id<MTLDevice>)device { return _device; }

@end

@implementation NinpiaMTLAccelerationStructure

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device size:(NSUInteger)size
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev || size == 0u || size > [device maxBufferLength]) return nil;

    const uint64_t allocBytes = (static_cast<uint64_t>(size) + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                               allocBytes,
                                               4096ull,
                                               MTLStorageModeShared,
                                               0u,
                                               /*needZero=*/true,
                                               &bo);
    if (rc != 0 || !bo) {
        if (bo) ninpia_bo_free(device->_dev, bo);
        return nil;
    }
    if (bo->cpu_ptr) {
        NinpiaAccelStructHeader *hdr = static_cast<NinpiaAccelStructHeader *>(bo->cpu_ptr);
        hdr->magic = NINPIA_BVH_MAGIC;
        hdr->bvh_offset = NINPIA_BVH_HEADER_BYTES;
        hdr->root_node_id = NINPIA_BVH_INVALID_NODE;
        hdr->compacted_size = NINPIA_BVH_HEADER_BYTES;
    }
    _device = device;
    _bo = bo;
    _boOffset = 0u;
    _size = size;
    _ownsBo = YES;
    _resId = [device ninpiaAllocResId];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (instancetype)initWithHeap:(NinpiaMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(ninpia_bo_t *)bo
                    boOffset:(NSUInteger)boOffset
                   allocSize:(NSUInteger)allocSize
                      ownsBo:(BOOL)ownsBo
                        size:(NSUInteger)size
{
    self = [super init];
    if (!self) return nil;
    if (!heap || !heap->_device || !bo || size == 0u) return nil;
    _device = heap->_device;
    _heap = heap;
    _heapOffset = heapOffset;
    _heapAllocSize = allocSize;
    _bo = bo;
    _boOffset = boOffset;
    _ownsBo = ownsBo;
    _size = size;
    _resId = [_device ninpiaAllocResId];
    _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (void)dealloc
{
    if (_heap) {
        if (_heapAllocSize > 0u) {
            [_heap ninpiaFreeRange:_heapOffset size:_heapAllocSize];
        }
        if (_heapBackingIdx != 0u) {
            [_heap ninpiaReleaseBackingRef:_heapBackingIdx];
            _heapBackingIdx = 0u;
        }
        if (_ownsBo && _bo && _device) {
            ninpia_bo_free(_device->_dev, _bo);
        }
        _bo = nullptr;
    } else if (_ownsBo && _bo && _device) {
        [_device ninpiaRecycleOrFreeBo:_bo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _bo = nullptr;
    }
}

- (uint64_t)ninpiaGpuVA
{
    if (!_bo) return 0ull;
    return ninpia_va_canonical(_bo->gpu_va + static_cast<uint64_t>(_boOffset));
}

- (NSUInteger)size { return _size; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{ [self ninpiaGpuVA] }; }
- (uint64_t)gpuHandle { return [self ninpiaGpuVA]; }

/* MTLResource protocol */
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return _heap ? _heap->_storageMode : MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    const MTLPurgeableState prev = _purgeableState;
    if (state != MTLPurgeableStateKeepCurrent) _purgeableState = state;
    return prev;
}
- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (NSUInteger)allocatedSize { return _bo ? static_cast<NSUInteger>(_size) : 0u; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (BOOL)isComplete { return YES; }
- (unsigned long long)protectionOptions { return 0ull; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

@implementation NinpiaMTLIntersectionFunctionTable

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLIntersectionFunctionTableDescriptor *)desc
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev) return nil;

    const NSUInteger cnt = (desc && desc.functionCount > 0u) ? desc.functionCount : 1u;
    if (cnt > 65536u) return nil;
    const uint64_t bytes = ((static_cast<uint64_t>(NINPIA_IFT_ENTRIES_OFFSET) +
                             static_cast<uint64_t>(cnt) * 4ull) + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                               bytes,
                                               4096ull,
                                               MTLStorageModeShared,
                                               0u,
                                               /*needZero=*/true,
                                               &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) ninpia_bo_free(device->_dev, bo);
        return nil;
    }
    uint32_t *hdr = static_cast<uint32_t *>(bo->cpu_ptr);
    hdr[0] = static_cast<uint32_t>(cnt);

    _device = device;
    _bo = bo;
    _functionCount = cnt;
    _boundBuffers = [NSMutableDictionary dictionary];
    _resId = [device ninpiaAllocResId];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (void)dealloc
{
    [_boundBuffers removeAllObjects];
    _boundBuffers = nil;
    if (_bo && _device) {
        [_device ninpiaRecycleOrFreeBo:_bo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _bo = nullptr;
    }
}

- (uint64_t)ninpiaGpuVA
{
    return _bo ? ninpia_va_canonical(_bo->gpu_va) : 0ull;
}

- (MTLResourceID)gpuResourceID { return MTLResourceID{ [self ninpiaGpuVA] }; }
- (uint64_t)gpuHandle { return [self ninpiaGpuVA]; }

- (void)setBuffer:(nullable id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (!_bo || !_bo->cpu_ptr || index >= NINPIA_IFT_MAX_BUFFERS) return;
    uint64_t va = 0ull;
    uint64_t sz = 0ull;
    if (buffer && [(id)buffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        NinpiaMTLBuffer *pb = static_cast<NinpiaMTLBuffer *>(buffer);
        const uint64_t baseVa = [pb gpuAddress];
        if (baseVa != 0ull && offset <= pb->_length) {
            va = ninpia_va_canonical(baseVa + static_cast<uint64_t>(offset));
            sz = static_cast<uint64_t>(pb->_length - offset);
        }
    }
    @synchronized(self) {
        uint8_t *base = static_cast<uint8_t *>(_bo->cpu_ptr);
        uint64_t *vas = reinterpret_cast<uint64_t *>(base + NINPIA_IFT_BUF_VA_OFFSET);
        uint64_t *sizes = reinterpret_cast<uint64_t *>(base + NINPIA_IFT_BUF_SIZE_OFFSET);
        vas[index] = va;
        sizes[index] = sz;
        if (buffer) {
            _boundBuffers[@(index)] = buffer;
        } else {
            [_boundBuffers removeObjectForKey:@(index)];
        }
    }
}

- (void)setBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers
           offsets:(const NSUInteger [__nonnull])offsets
         withRange:(NSRange)range
{
    if (!buffers || !offsets || range.location >= NINPIA_IFT_MAX_BUFFERS) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, NINPIA_IFT_MAX_BUFFERS - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:(range.location + i)];
    }
}

- (void)setFunction:(nullable id<MTLFunctionHandle>)function atIndex:(NSUInteger)index
{
    if (!_bo || !_bo->cpu_ptr || index >= _functionCount) return;
    uint32_t fid = NINPIA_IFT_ENTRY_NONE;
    if (function) {
        if ([(id)function isKindOfClass:[NinpiaMTLFunctionHandle class]]) {
            NinpiaMTLFunctionHandle *fh = static_cast<NinpiaMTLFunctionHandle *>(function);
            fid = (fh->_index != NINPIA_IFT_ENTRY_NONE)
                      ? fh->_index
                      : ninpia_rt_fn_name_id(fh->_name ? fh->_name.UTF8String : nullptr);
        } else {
            NSString *nm = function.name;
            fid = ninpia_rt_fn_name_id(nm ? nm.UTF8String : nullptr);
        }
    }
    uint32_t *entries = reinterpret_cast<uint32_t *>(
        static_cast<uint8_t *>(_bo->cpu_ptr) + NINPIA_IFT_ENTRIES_OFFSET);
    entries[index] = fid;
}

- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [__nonnull])functions
           withRange:(NSRange)range
{
    if (!functions || range.location >= _functionCount) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, _functionCount - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFunction:functions[i] atIndex:(range.location + i)];
    }
}

- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                   atIndex:(NSUInteger)index
{
    (void)signature;
    if (!_bo || !_bo->cpu_ptr || index >= _functionCount) return;
    uint32_t *entries = reinterpret_cast<uint32_t *>(
        static_cast<uint8_t *>(_bo->cpu_ptr) + NINPIA_IFT_ENTRIES_OFFSET);
    entries[index] = NINPIA_IFT_ENTRY_OPAQUE_TRI;
}

- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                 withRange:(NSRange)range
{
    if (range.location >= _functionCount) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, _functionCount - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setOpaqueTriangleIntersectionFunctionWithSignature:signature
                                                         atIndex:(range.location + i)];
    }
}

- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                atIndex:(NSUInteger)index
{
    (void)signature; (void)index;
}

- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                              withRange:(NSRange)range
{
    (void)signature; (void)range;
}

- (void)setVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)functionTable
                  atBufferIndex:(NSUInteger)bufferIndex
{
    if (!_bo || !_bo->cpu_ptr || bufferIndex >= NINPIA_IFT_MAX_BUFFERS) return;
    uint64_t va = 0ull;
    uint64_t sz = 0ull;
    if (functionTable && [(id)functionTable isKindOfClass:[NinpiaMTLVisibleFunctionTable class]]) {
        NinpiaMTLVisibleFunctionTable *vft = static_cast<NinpiaMTLVisibleFunctionTable *>(functionTable);
        va = [vft ninpiaGpuVA];
        sz = vft->_bo ? static_cast<uint64_t>(vft->_bo->size) : 0ull;
    }
    @synchronized(self) {
        uint8_t *base = static_cast<uint8_t *>(_bo->cpu_ptr);
        uint64_t *vas = reinterpret_cast<uint64_t *>(base + NINPIA_IFT_BUF_VA_OFFSET);
        uint64_t *sizes = reinterpret_cast<uint64_t *>(base + NINPIA_IFT_BUF_SIZE_OFFSET);
        vas[bufferIndex] = va;
        sizes[bufferIndex] = sz;
        if (functionTable) {
            _boundBuffers[@(bufferIndex)] = reinterpret_cast<id<MTLBuffer>>(functionTable);
        } else {
            [_boundBuffers removeObjectForKey:@(bufferIndex)];
        }
    }
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])functionTables
                 withBufferRange:(NSRange)bufferRange
{
    if (!functionTables || bufferRange.location >= NINPIA_IFT_MAX_BUFFERS) return;
    const NSUInteger n = std::min<NSUInteger>(bufferRange.length, NINPIA_IFT_MAX_BUFFERS - bufferRange.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setVisibleFunctionTable:functionTables[i] atBufferIndex:(bufferRange.location + i)];
    }
}

/* MTLResource protocol */
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    const MTLPurgeableState prev = _purgeableState;
    if (state != MTLPurgeableStateKeepCurrent) _purgeableState = state;
    return prev;
}
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0u; }
- (NSUInteger)allocatedSize { return _bo ? static_cast<NSUInteger>(_bo->size) : 0u; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (BOOL)isComplete { return YES; }
- (unsigned long long)protectionOptions { return 0ull; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

/* ==========================================================================
 * M15A: NinpiaMTLVisibleFunctionTable
 * ========================================================================== */
@implementation NinpiaMTLVisibleFunctionTable

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLVisibleFunctionTableDescriptor *)desc
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev) return nil;

    const NSUInteger cnt = (desc && desc.functionCount > 0u) ? desc.functionCount : 1u;
    if (cnt > 65536u) return nil;
    const uint64_t bytes = ((static_cast<uint64_t>(NINPIA_VFT_ENTRIES_OFFSET) +
                             static_cast<uint64_t>(cnt) * 4ull) + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                               bytes,
                                               4096ull,
                                               MTLStorageModeShared,
                                               0u,
                                               /*needZero=*/true,
                                               &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) ninpia_bo_free(device->_dev, bo);
        return nil;
    }
    uint32_t *hdr = static_cast<uint32_t *>(bo->cpu_ptr);
    hdr[0] = static_cast<uint32_t>(cnt);
    hdr[1] = 0u;
    __asm__ volatile("sfence" ::: "memory");

    _device = device;
    _bo = bo;
    _functionCount = cnt;
    _resId = [device ninpiaAllocResId];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (void)dealloc
{
    if (_bo && _device) {
        [_device ninpiaRecycleOrFreeBo:_bo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _bo = nullptr;
    }
}

- (uint64_t)ninpiaGpuVA
{
    return _bo ? ninpia_va_canonical(_bo->gpu_va) : 0ull;
}

- (MTLResourceID)gpuResourceID { return MTLResourceID{ [self ninpiaGpuVA] }; }
- (uint64_t)gpuHandle { return [self ninpiaGpuVA]; }

- (void)setFunction:(nullable id<MTLFunctionHandle>)function atIndex:(NSUInteger)index
{
    if (!_bo || !_bo->cpu_ptr || index >= _functionCount) return;
    uint32_t fid = NINPIA_IFT_ENTRY_NONE;
    if (function) {
        if ([(id)function isKindOfClass:[NinpiaMTLFunctionHandle class]]) {
            NinpiaMTLFunctionHandle *fh = static_cast<NinpiaMTLFunctionHandle *>(function);
            fid = (fh->_index != NINPIA_IFT_ENTRY_NONE)
                      ? fh->_index
                      : ninpia_rt_fn_name_id(fh->_name ? fh->_name.UTF8String : nullptr);
        } else {
            NSString *nm = function.name;
            fid = ninpia_rt_fn_name_id(nm ? nm.UTF8String : nullptr);
        }
    }
    uint32_t *entries = reinterpret_cast<uint32_t *>(
        static_cast<uint8_t *>(_bo->cpu_ptr) + NINPIA_VFT_ENTRIES_OFFSET);
    entries[index] = fid;
    __asm__ volatile("sfence" ::: "memory");
}

- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [__nonnull])functions
           withRange:(NSRange)range
{
    if (!functions || range.location >= _functionCount) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, _functionCount - range.location);
    for (NSUInteger i = 0u; i < n; ++i) {
        [self setFunction:functions[i] atIndex:(range.location + i)];
    }
}

/* MTLResource protocol */
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    const MTLPurgeableState prev = _purgeableState;
    if (state != MTLPurgeableStateKeepCurrent) _purgeableState = state;
    return prev;
}
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0u; }
- (NSUInteger)allocatedSize { return _bo ? static_cast<NSUInteger>(_bo->size) : 0u; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (BOOL)isComplete { return YES; }
- (unsigned long long)protectionOptions { return 0ull; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

/* ==========================================================================
 * M15A: Hardware GPU Timestamp Counter Set & MTLCounterSampleBuffer
 * ========================================================================== */
@implementation NinpiaMTLCounter

- (instancetype)initWithName:(NSString *)name {
    self = [super init];
    if (self) _name = [name copy];
    return self;
}

- (NSString *)name { return _name; }

@end

@implementation NinpiaMTLCounterSet

- (instancetype)initWithName:(NSString *)name counters:(NSArray<id<MTLCounter>> *)counters {
    self = [super init];
    if (self) {
        _name = [name copy];
        _counters = [counters copy];
    }
    return self;
}

- (NSString *)name { return _name; }
- (NSArray<id<MTLCounter>> *)counters { return _counters; }

@end

@implementation NinpiaMTLCounterSampleBuffer

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLCounterSampleBufferDescriptor *)desc
                         error:(NSError *__autoreleasing *)error
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev || !desc || desc.sampleCount == 0u || desc.sampleCount > (1u << 20)) {
        if (error) {
            *error = [NSError errorWithDomain:MTLCounterErrorDomain
                                         code:MTLCounterSampleBufferErrorInvalid
                                     userInfo:@{ NSLocalizedDescriptionKey: @"Invalid MTLCounterSampleBufferDescriptor" }];
        }
        return nil;
    }
    if (!desc.counterSet || ![desc.counterSet.name isEqualToString:MTLCommonCounterSetTimestamp]) {
        if (error) {
            *error = [NSError errorWithDomain:MTLCounterErrorDomain
                                         code:MTLCounterSampleBufferErrorInvalid
                                     userInfo:@{ NSLocalizedDescriptionKey: @"Unsupported MTLCounterSet (only timestamp supported)" }];
        }
        return nil;
    }
    const NSUInteger cnt = desc.sampleCount;
    const uint64_t bytes = ((static_cast<uint64_t>(cnt) * 8ull) + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    /* Back both Shared and Private sample buffers with a CPU-mapped GTT BO so
     * GPU COPY_DATA / RELEASE_MEM writes and resolveCounterRange: both work cleanly. */
    const int rc = ninpia_alloc_mtl_bo_for_device(device,
                                               bytes,
                                               4096ull,
                                               MTLStorageModeShared,
                                               0u,
                                               /*needZero=*/false,
                                               &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) ninpia_bo_free(device->_dev, bo);
        if (error) {
            *error = [NSError errorWithDomain:MTLCounterErrorDomain
                                         code:MTLCounterSampleBufferErrorOutOfMemory
                                     userInfo:@{ NSLocalizedDescriptionKey: @"Failed to allocate counter sample BO" }];
        }
        return nil;
    }
    uint64_t *slots = static_cast<uint64_t *>(bo->cpu_ptr);
    for (NSUInteger i = 0u; i < cnt; ++i) {
        slots[i] = MTLCounterErrorValue;
    }
    __asm__ volatile("sfence" ::: "memory");

    _device = device;
    _bo = bo;
    _sampleCount = cnt;
    _storageMode = desc.storageMode;
    _label = [desc.label copy];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    device->_liveCounterSampleBuffers.fetch_add(1u, std::memory_order_acq_rel);
    /* Calibrate GPU timestamp frequency eagerly outside command buffer commit locks. */
    [device ninpiaEnsureGpuTimestampCalibrated];
    return self;
}

- (void)dealloc
{
    if (_device) {
        _device->_liveCounterSampleBuffers.fetch_sub(1u, std::memory_order_acq_rel);
    }
    if (_bo && _device) {
        [_device ninpiaRecycleOrFreeBo:_bo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _bo = nullptr;
    }
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (NSUInteger)sampleCount { return _sampleCount; }

- (uint64_t)ninpiaSampleGpuVA:(NSUInteger)sampleIndex
{
    if (!_bo || sampleIndex >= _sampleCount) return 0ull;
    return ninpia_va_canonical(_bo->gpu_va + static_cast<uint64_t>(sampleIndex) * 8ull);
}

- (NSData *)ninpiaResolveCounterRangeData:(NSRange)range
{
    if (!_bo || !_bo->cpu_ptr || range.location >= _sampleCount ||
        range.length == 0u || range.location + range.length > _sampleCount) {
        return nil;
    }
    __asm__ volatile("lfence" ::: "memory");
    const uint64_t *raw = static_cast<const uint64_t *>(_bo->cpu_ptr);
    NSMutableData *out = [NSMutableData dataWithLength:range.length * sizeof(MTLCounterResultTimestamp)];
    if (!out) return nil;
    MTLCounterResultTimestamp *dst = static_cast<MTLCounterResultTimestamp *>(out.mutableBytes);
    for (NSUInteger i = 0u; i < range.length; ++i) {
        const uint64_t tick = raw[range.location + i];
        dst[i].timestamp = (tick == MTLCounterErrorValue)
                               ? MTLCounterErrorValue
                               : [_device ninpiaGpuTickToNs:tick];
    }
    return out;
}

/* Caller MUST already hold _device->_gpuSubmitLock (e.g. NinpiaBlitOpResolveCounters). */
- (NSData *)ninpiaResolveCounterRangeLocked:(NSRange)range
{
    if (!_bo || !_bo->cpu_ptr || range.location >= _sampleCount ||
        range.length == 0u || range.location + range.length > _sampleCount) {
        return nil;
    }
    [_device ninpiaEnsureGpuTimestampCalibratedLocked];
    return [self ninpiaResolveCounterRangeData:range];
}

- (nullable NSData *)resolveCounterRange:(NSRange)range
{
    if (!_bo || !_bo->cpu_ptr || range.location >= _sampleCount ||
        range.length == 0u || range.location + range.length > _sampleCount) {
        return nil;
    }
    [_device ninpiaEnsureGpuTimestampCalibrated];
    return [self ninpiaResolveCounterRangeData:range];
}

@end

#pragma clang diagnostic pop
