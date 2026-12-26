/*
 * PhxMTLResources.mm — PhxMTLBuffer, PhxMTLTexture, PhxMTLSamplerState,
 *                      PhxMTLEvent, and PhxMTLSharedEvent implementations.
 *
 * ZERO Vulkan. ZERO RADV. ZERO libnvmtl_translate. ZERO libLLVM.
 */

#import "PhxMTLInternal.h"

#import <dispatch/dispatch.h>
#import <objc/message.h>

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <vector>

namespace {

static inline void phx_copy_desc_fbo_drawable(MTLTextureDescriptor *desc,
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

static inline MTLTextureSwizzleChannels phx_swizzle_from_desc(MTLTextureDescriptor *desc)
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

static inline MTLTextureSwizzle phx_swizzle_apply_chan(MTLTextureSwizzleChannels parent,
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

static inline MTLTextureSwizzleChannels phx_swizzle_compose(MTLTextureSwizzleChannels parent,
                                                            MTLTextureSwizzleChannels view)
{
    MTLTextureSwizzleChannels out{};
    out.red   = phx_swizzle_apply_chan(parent, view.red);
    out.green = phx_swizzle_apply_chan(parent, view.green);
    out.blue  = phx_swizzle_apply_chan(parent, view.blue);
    out.alpha = phx_swizzle_apply_chan(parent, view.alpha);
    return out;
}

static inline uint32_t phx_swizzle_to_key(MTLTextureSwizzleChannels s)
{
    return (static_cast<uint32_t>(s.red)   & 0xFFu) |
           ((static_cast<uint32_t>(s.green) & 0xFFu) << 8) |
           ((static_cast<uint32_t>(s.blue)  & 0xFFu) << 16) |
           ((static_cast<uint32_t>(s.alpha) & 0xFFu) << 24);
}

static inline bool phx_dcc_format_supported(MTLPixelFormat fmt)
{
    switch (fmt) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGBA16Float:
        return true;
    default:
        return false;
    }
}

static inline bool phx_dcc_views_compatible(MTLPixelFormat a, MTLPixelFormat b)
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

constexpr NSUInteger kPhxMaxTextureDim = 16384u;
constexpr NSUInteger kPhxMaxArrayLength = 2048u;
constexpr NSUInteger kPhxMaxCubeArrayLength = 341u; /* 6 * 341 = 2046 <= 2048 */

NSUInteger phx_max_mips_for_dims(NSUInteger w, NSUInteger h, NSUInteger d)
{
    NSUInteger m = w;
    if (h > m) m = h;
    if (d > m) m = d;
    if (m == 0u) return 1u;
    NSUInteger levels = 1u;
    while (m > 1u && levels < PHX_COLOR_MAX_MIP_LEVELS) {
        m >>= 1u;
        ++levels;
    }
    return levels;
}

bool phx_validate_tex_descriptor(MTLTextureDescriptor *desc,
                                 phx_tex_dim_t *outDim,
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
    if (w < 1u || w > kPhxMaxTextureDim || h < 1u || h > kPhxMaxTextureDim) {
        return false;
    }
    const NSUInteger depth = desc.depth ? desc.depth : 1u;
    const NSUInteger mipCount = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1u;
    const NSUInteger arrLen = desc.arrayLength ? desc.arrayLength : 1u;
    const NSUInteger sampleCnt = desc.sampleCount ? desc.sampleCount : 1u;

    bool dimOk = false;
    const phx_tex_dim_t dim = phx_mtl_tex_type_to_dim(desc.textureType, &dimOk);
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
        if (h != 1u || depth != 1u || arrLen < 1u || arrLen > kPhxMaxArrayLength ||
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
        if (depth != 1u || arrLen < 1u || arrLen > kPhxMaxArrayLength ||
            sampleCnt != 1u) {
            return false;
        }
        totalSlices = arrLen;
        break;
    case MTLTextureType3D:
        if (depth < 1u || depth > kPhxMaxArrayLength || arrLen != 1u || sampleCnt != 1u) {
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
        if (w != h || depth != 1u || arrLen < 1u || arrLen > kPhxMaxCubeArrayLength ||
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

    const NSUInteger maxMips = phx_max_mips_for_dims(w, h, depth);
    if (mipCount < 1u || mipCount > maxMips || mipCount > PHX_COLOR_MAX_MIP_LEVELS) {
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

bool phx_dim_requires_tiled(phx_tex_dim_t dim)
{
    return (dim == PHX_TEX_DIM_2D_MSAA ||
            dim == PHX_TEX_DIM_3D ||
            dim == PHX_TEX_DIM_CUBE ||
            dim == PHX_TEX_DIM_CUBE_ARRAY);
}

gfx11_sampler_filter_t phx_map_sampler_filter(MTLSamplerMinMagFilter f)
{
    return (f == MTLSamplerMinMagFilterLinear) ? GFX11_FILTER_LINEAR : GFX11_FILTER_NEAREST;
}

gfx11_sampler_wrap_t phx_map_sampler_wrap(MTLSamplerAddressMode m)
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

gfx11_sampler_border_t phx_map_sampler_border(MTLSamplerBorderColor c)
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
 * PhxMTLBuffer
 * ========================================================================== */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

@implementation PhxMTLBuffer

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                            bo:(phx_bo_t *)bo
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
    _resId = device ? [device phxAllocResId] : 0u;
    _length = length;
    _resourceOptions = options;
    _storageMode = (MTLStorageMode)((options & MTLResourceStorageModeMask) >>
                                    MTLResourceStorageModeShift);
    _purgeableState = MTLPurgeableStateNonVolatile;
    _hostPtr = hostPtr;
    _boOffset = 0u;
    _heapAllocSize = 0u;
    _ownsBo = YES;
    _aliasable = NO;
    _allocTimeoutGen = device ? device->_gpuTimeoutGen.load(std::memory_order_acquire) : 0u;
    _zeroCopy = zeroCopy;
    _deallocator = [deallocator copy];
    return self;
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                     slabAlloc:(const phx_slab_alloc_t *)slabAlloc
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
    _resId = [device phxAllocResId];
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

- (instancetype)initWithHeap:(PhxMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(phx_bo_t *)bo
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
    _resId = [_device phxAllocResId];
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
    if (_heap && _heapAllocSize > 0u) {
        [_heap phxFreeRange:_heapOffset size:_heapAllocSize];
        _heapAllocSize = 0u;
    }
    if (_slabAlloc.pool) {
        const bool timedOut =
            (_device && _allocTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        phx_slab_free(&_slabAlloc, timedOut);
        _bo = nullptr;
    }
    if (_bo && _ownsBo) {
        if (_device && !_zeroCopy) {
            [_device phxRecycleOrFreeBo:_bo storageMode:_storageMode timeoutGen:_allocTimeoutGen];
        } else {
            phx_bo_free(_device ? _device->_dev : nullptr, _bo);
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
    if (_zeroCopy) {
        return _hostPtr;
    }
    if (_hostPtr && _storageMode == MTLStorageModeManaged) {
        return _hostPtr;
    }
    if (!_bo || !_bo->cpu_ptr) {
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
    return _bo ? phx_va_canonical(_bo->gpu_va + _boOffset) : 0ull;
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

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    @synchronized(self) {
        MTLPurgeableState prev = _purgeableState;
        if (state != MTLPurgeableStateKeepCurrent) {
            _purgeableState = state;
        }
        return prev;
    }
}

- (NSUInteger)allocatedSize
{
    if (_heap) {
        return _length;
    }
    if (_slabAlloc.pool) {
        return static_cast<NSUInteger>(_slabAlloc.size);
    }
    return _bo ? static_cast<NSUInteger>(_bo->size) : _length;
}

- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (BOOL)isAliasable {
    @synchronized(self) {
        return _aliasable;
    }
}
- (void)makeAliasable {
    PhxMTLHeap *h = nil;
    NSUInteger off = 0u;
    NSUInteger sz = 0u;
    @synchronized(self) {
        if (_aliasable) {
            return;
        }
        _aliasable = YES;
        h = _heap;
        off = _heapOffset;
        sz = _heapAllocSize;
        _heapAllocSize = 0u;
    }
    if (h && sz > 0u) {
        [h phxFreeRange:off size:sz];
    }
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }
- (MTLBufferSparseTier)sparseBufferTier API_AVAILABLE(macos(26.0)) { return MTLBufferSparseTierNone; }
- (BOOL)isComplete { return _device ? [_device phxIsGpuIdle] : YES; }
- (BOOL)isWriteComplete { return [self isComplete]; }
- (void)waitUntilComplete { if (_device) { [_device phxWaitGpuIdle]; } }

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow
{
    id<MTLTexture> tex = [[PhxMTLTexture alloc] initWithBuffer:self
                                                        offset:offset
                                                   bytesPerRow:bytesPerRow
                                                    descriptor:descriptor];
    if (!tex && phx_diag_level() >= 1) {
        phx_diag_log("buffer.newTexture: nil (fmt=%lu type=%lu %lux%lu mip=%lu arr=%lu off=%lu bpr=%lu bufLen=%lu)",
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
        if (w < 1u || h < 1u || !phx_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) ||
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
    if (w < 1u || w > kPhxMaxTextureDim || h < 1u || h > kPhxMaxTextureDim ||
        (descriptor.depth ? descriptor.depth : 1u) != 1u ||
        (descriptor.arrayLength ? descriptor.arrayLength : 1u) != 1u ||
        (descriptor.sampleCount ? descriptor.sampleCount : 1u) != 1u ||
        mipCount < 1u || mipCount > phx_max_mips_for_dims(w, h, 1u)) {
        return nil;
    }
    uint32_t bpe = 0u;
    if (!phx_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return nil;
    }
    if (bytesPerRow == 0u || (bytesPerRow % bpe) != 0u ||
        (static_cast<uint64_t>(bytesPerRow) / bpe) > kPhxMaxTextureDim ||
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
    PhxMTLTexture *tex = [[PhxMTLTexture alloc] initWithDevice:_device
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
        id<MTLCommandQueue> q = [_device newCommandQueue];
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
 * PhxIOSurfaceBacking
 * ========================================================================== */
@implementation PhxIOSurfaceBacking

- (void)dealloc
{
    PhxMTLDevice *dev = _unownedDevice;
    phx_bo_t *hostBo = _hostBo;
    phx_bo_t *bo = _bo;
    IOSurfaceRef surf = _iosurface;
    _hostBo = nullptr;
    _bo = nullptr;
    _iosurface = nullptr;

    if (dev && !dev->_drainingDealloc) {
        if (bo && _isShadow) {
            const MTLStorageMode mode = _swizzleMode ? MTLStorageModePrivate : MTLStorageModeShared;
            [dev phxRecycleOrFreeBo:bo storageMode:mode timeoutGen:_allocTimeoutGen];
            bo = nullptr;
        }
        if (hostBo || bo) {
            /* Free pinned IOSurface BOs on _reaperQueue BEFORE CFRelease(surf),
             * never blocking WindowServer's main thread inside PhxBringup::doBoFree. */
            [dev phxAsyncFreeIOSurfaceBosHost:hostBo bo:bo holdIOSurface:surf];
            return;
        }
        if (surf) {
            CFRelease(surf);
        }
        return;
    }

    phx_dev_t *rawDev = dev ? dev->_dev : nullptr;
    if (hostBo) {
        phx_bo_free(rawDev, hostBo);
    }
    if (bo) {
        phx_bo_free(rawDev, bo);
    }
    if (surf) {
        CFRelease(surf);
    }
}

@end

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

    /* Case A: Direct zero-copy import when base is page-aligned and pitch/planeOff are 256B-aligned. */
    if (basePageAligned && pitch256Aligned && allocSz <= SIZE_MAX - 4095u) {
        const uint64_t impSpan = (static_cast<uint64_t>(allocSz) + 4095ull) & ~4095ull;
        phx_bo_t *bo = nullptr;
        int rc = phx_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &bo);
        if (rc == ENOMEM) {
            [device phxDrainIOSurfaceCache];
            [device phxDrainBoCache];
            rc = phx_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &bo);
        }
        if (rc == 0 && bo) {
            if (static_cast<uint64_t>(h) > static_cast<uint64_t>(NSUIntegerMax) / bpr) {
                phx_bo_free(device->_dev, bo);
                return nil;
            }
            PhxIOSurfaceBacking *bk = [[PhxIOSurfaceBacking alloc] init];
            if (!bk) {
                phx_bo_free(device->_dev, bo);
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
            bk->_gpuVA = phx_va_canonical(bo->gpu_va + planeOff);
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
    phx_bo_t *hostBo = nullptr;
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
        int hrc = phx_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &hostBo);
        if (hrc == ENOMEM) {
            [device phxDrainIOSurfaceCache];
            [device phxDrainBoCache];
            hrc = phx_bo_import_host(device->_dev, base, impSpan, 0u, 0u, &hostBo);
        }
        if (hrc != 0 || !hostBo) {
            if (hostBo) {
                phx_bo_free(device->_dev, hostBo);
                hostBo = nullptr;
            }
        }
    }

    /* Try tiled SW_64KB_R_X VRAM shadow BO when GPU host import succeeded (DCC strictly OFF). */
    phx_bo_t *shadowBo = nullptr;
    uint32_t swizzleMode = 0u;
    uint32_t epitch = 0u;
    uint32_t tileSwizzle = 0u;
    NSUInteger shadowBytesPerRow = 0u;
    NSUInteger shadowSliceBytes = 0u;
    uint64_t shadowGpuVA = 0u;

    if (hostBo && is2D && arrLen == 1u && w >= 32u && h >= 32u &&
        w <= UINT32_MAX && h <= UINT32_MAX) {
        const struct phxn_info *info = phx_dev_info(device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_color_layout_t clay{};
        if (phx_compute_gfx11_color_layout_ex(bpe,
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
            phx_bo_t *tiledBo = nullptr;
            const int trc = phx_alloc_mtl_bo_for_device(device,
                                                        boSize,
                                                        align,
                                                        MTLStorageModePrivate,
                                                        0u,
                                                        /*needZero=*/false,
                                                        &tiledBo);
            if (trc == 0 && tiledBo) {
                const uint64_t cva = phx_va_canonical(tiledBo->gpu_va);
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
                    phx_bo_free(device->_dev, tiledBo);
                }
            }
        }
    }

    /* Linear shadow fallback (keeps hostBo if available for GPU b2t/t2b sync). */
    if (!shadowBo) {
        if (minRowBytes > UINT64_MAX - 255ull) {
            if (hostBo) phx_bo_free(device->_dev, hostBo);
            return nil;
        }
        const uint64_t linShadowBpr = (minRowBytes + 255ull) & ~255ull;
        if (linShadowBpr == 0ull || linShadowBpr > static_cast<uint64_t>(NSUIntegerMax) ||
            static_cast<uint64_t>(h) > (UINT64_MAX - 4095ull) / linShadowBpr) {
            if (hostBo) phx_bo_free(device->_dev, hostBo);
            return nil;
        }
        const uint64_t boSize = ((linShadowBpr * static_cast<uint64_t>(h)) + 4095ull) & ~4095ull;
        const int rc = phx_alloc_mtl_bo_for_device(device,
                                                   boSize,
                                                   4096ull,
                                                   MTLStorageModeShared,
                                                   PHX_BO_CPU_MAP,
                                                   /*needZero=*/false,
                                                   &shadowBo);
        if (rc != 0 || !shadowBo || !shadowBo->cpu_ptr) {
            if (shadowBo) {
                [device phxRecycleOrFreeBo:shadowBo storageMode:MTLStorageModeShared timeoutGen:tgen];
                shadowBo = nullptr;
            }
            if (hostBo) {
                phx_bo_free(device->_dev, hostBo);
            }
            return nil;
        }
        shadowBytesPerRow = static_cast<NSUInteger>(linShadowBpr);
        shadowSliceBytes = static_cast<NSUInteger>(linShadowBpr * static_cast<uint64_t>(h));
        shadowGpuVA = phx_va_canonical(shadowBo->gpu_va);
    }

    PhxIOSurfaceBacking *bk = [[PhxIOSurfaceBacking alloc] init];
    if (!bk) {
        if (shadowBo) {
            const MTLStorageMode mode = swizzleMode ? MTLStorageModePrivate : MTLStorageModeShared;
            [device phxRecycleOrFreeBo:shadowBo storageMode:mode timeoutGen:tgen];
        }
        if (hostBo) {
            phx_bo_free(device->_dev, hostBo);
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
 * PhxMTLTexture
 * ========================================================================== */
@implementation PhxMTLTexture

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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

    phx_tex_dim_t dim = PHX_TEX_DIM_2D;
    NSUInteger w = 0u;
    NSUInteger h = 0u;
    NSUInteger depth = 1u;
    NSUInteger mipCount = 1u;
    NSUInteger arrLen = 1u;
    NSUInteger totalSlices = 1u;
    NSUInteger sampleCnt = 1u;
    if (!phx_validate_tex_descriptor(desc, &dim, &w, &h, &depth,
                                     &mipCount, &arrLen, &totalSlices, &sampleCnt)) {
        return nil;
    }

    const bool is2D = (desc.textureType == MTLTextureType2D && arrLen == 1u);
    const bool is2DArray = (desc.textureType == MTLTextureType2DArray &&
                            arrLen >= 1u && arrLen <= kPhxMaxArrayLength);
    if (surf != nullptr && (!is2D || depth != 1u || mipCount != 1u || sampleCnt != 1u)) {
        return nil;
    }

    phx_ds_format_t dsFmt = PHX_DS_FMT_INVALID;
    if (phx_mtl_is_depth_stencil_format(desc.pixelFormat, &dsFmt)) {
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
        const struct phxn_info *info = phx_dev_info(device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_ds_layout_t lay{};
        if (phx_compute_gfx11_ds_layout_v2(dsFmt,
                                           static_cast<uint32_t>(w),
                                           static_cast<uint32_t>(h),
                                           static_cast<uint32_t>(totalSlices),
                                           static_cast<uint32_t>(mipCount),
                                           static_cast<uint32_t>(sampleCnt),
                                           isCubeDs,
                                           gbAddr,
                                           &lay) != 0 ||
            lay.total_size == 0ull) {
            return nil;
        }
        const uint64_t align = lay.alignment > 4096ull ? lay.alignment : 4096ull;
        const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
        const int rc = phx_alloc_mtl_bo_for_device(device,
                                                   lay.total_size,
                                                   align,
                                                   desc.storageMode,
                                                   0u,
                                                   /*needZero=*/false,
                                                   &_bo);
        if (rc != 0 || !_bo || (desc.storageMode != MTLStorageModePrivate && !_bo->cpu_ptr)) {
            if (_bo) {
                [device phxRecycleOrFreeBo:_bo storageMode:desc.storageMode timeoutGen:tgen];
                _bo = nullptr;
            }
            return nil;
        }

        _device = device;
        _resId = [device phxAllocResId];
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
        _bpe = (dsFmt == PHX_DS_FMT_S8_UINT) ? 1u :
               (dsFmt == PHX_DS_FMT_D16_UNORM) ? 2u : 4u;
        _bytesPerRow = 0u;
        _sliceBytes = static_cast<NSUInteger>(lay.z_slice_size ? lay.z_slice_size : lay.s_slice_size);
        _usage = desc.usage;
        _resourceOptions = desc.resourceOptions;
        _storageMode = desc.storageMode;
        _swizzle = phx_swizzle_from_desc(desc);
        phx_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
        _purgeableState = MTLPurgeableStateNonVolatile;
        _boOffset = 0u;
        _heapAllocSize = 0u;
        _ownsBo = YES;
        _aliasable = NO;
        _allocTimeoutGen = tgen;
        _renderable = YES;
        _sampleable = YES;
        _isDepthStencil = YES;
        _isStencilView = (dsFmt == PHX_DS_FMT_S8_UINT) ? YES : NO;
        _dsLayout = lay;
        _swizzleMode = lay.z_format ? lay.z_swizzle_mode : lay.s_swizzle_mode;
        _epitch = lay.z_format ? lay.z_epitch : lay.s_epitch;
        _gpuVA = phx_va_canonical(_bo->gpu_va);
        _zGpuVA = lay.z_format ? phx_va_canonical(_bo->gpu_va + lay.z_offset) : 0ull;
        _sGpuVA = lay.s_format ? phx_va_canonical(_bo->gpu_va + lay.s_offset) : 0ull;
        return self;
    }

    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!phx_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) || bpe == 0u) {
        return nil;
    }

    _device = device;
    _resId = [device phxAllocResId];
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
    _swizzle = phx_swizzle_from_desc(desc);
    _isFramebufferOnly = ([desc respondsToSelector:sel_registerName("framebufferOnly")] &&
                          ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("framebufferOnly")))
                             ? YES : NO;
    _isDrawable = ([desc respondsToSelector:sel_registerName("isDrawable")] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("isDrawable")))
                      ? YES : NO;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    const bool isBC = phx_mtl_is_bc_format(desc.pixelFormat);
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
        PhxIOSurfaceBacking *bk = phx_create_iosurface_backing(
            device, desc, surf, plane, surfId, base, allocSz, bpr, planeOff,
            bpe, is2D, w, h, arrLen);
        if (!bk) {
            return nil;
        }
        return [self initWithDevice:device descriptor:desc ioBacking:bk];
    } else {
        const struct phxn_info *info = phx_dev_info(device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
        const bool isRt = (desc.usage & MTLTextureUsageRenderTarget) != 0u;
        const bool isLegacyColor = !isBC &&
            ((is2D && arrLen == 1u && mipCount == 1u && sampleCnt == 1u) ||
             (is2DArray && mipCount == 1u && sampleCnt == 1u));

        if (!isLegacyColor) {
            if (desc.storageMode == MTLStorageModeMemoryless) {
                return nil;
            }
            phx_color_layout_v2_t v2{};
            const int layRc = isBC
                ? phx_compute_gfx11_bc_layout_v2(bpe,
                                                 dim,
                                                 static_cast<uint32_t>(w),
                                                 static_cast<uint32_t>(h),
                                                 static_cast<uint32_t>(depth),
                                                 static_cast<uint32_t>(totalSlices),
                                                 static_cast<uint32_t>(mipCount),
                                                 gbAddr,
                                                 &v2)
                : phx_compute_gfx11_color_layout_v2(bpe,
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
            if (phx_dim_requires_tiled(dim) && v2.swizzle_mode == 0u) {
                return nil;
            }
            if (device->_slabPoolsInit && v2.surf_size <= kPhxSlabMaxAlloc) {
                const uint64_t slabAlign = v2.swizzle_mode
                    ? ((v2.surf_alignment >= 65536ull) ? v2.surf_alignment : 65536ull)
                    : ((v2.surf_alignment >= kPhxSlabMinAlign) ? v2.surf_alignment : kPhxSlabMinAlign);
                if (slabAlign <= kPhxSlabMaxAlloc) {
                    phx_slab_pool_t *pool = (desc.storageMode == MTLStorageModePrivate)
                        ? &device->_privateSlabPool : &device->_sharedSlabPool;
                    phx_slab_alloc_t sa{};
                    if (phx_slab_alloc(pool, v2.surf_size, slabAlign, &sa) == 0) {
                        const uint64_t cva = phx_va_canonical(sa.gpu_va);
                        const bool cpuOk = (desc.storageMode == MTLStorageModePrivate) ||
                                           (sa.cpu_ptr != nullptr);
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
                        phx_slab_free(&sa, false);
                    }
                }
            }
            const uint64_t align = (v2.surf_alignment >= 4096ull) ? v2.surf_alignment : 4096ull;
            const uint64_t boSize = (v2.surf_size + 4095ull) & ~4095ull;
            phx_bo_t *v2Bo = nullptr;
            const int vrc = phx_alloc_mtl_bo_for_device(device,
                                                        boSize,
                                                        align,
                                                        desc.storageMode,
                                                        0u,
                                                        /*needZero=*/false,
                                                        &v2Bo);
            if (vrc != 0 || !v2Bo) {
                return nil;
            }
            const uint64_t cva = phx_va_canonical(v2Bo->gpu_va);
            const bool cpuOk = (desc.storageMode == MTLStorageModePrivate) ||
                               (v2Bo->cpu_ptr != nullptr);
            if (!cpuOk ||
                (cva & (align - 1ull)) != 0ull ||
                ((cva >> 8) & v2.tile_swizzle) != 0ull) {
                phx_bo_free(device->_dev, v2Bo);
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

        const bool tryTiled = (desc.storageMode != MTLStorageModeMemoryless) &&
                              is2D && (arrLen == 1u) &&
                              (w >= 32u) && (h >= 32u);
        const bool allowDcc =
            tryTiled && isRt &&
            (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(bpe) >= kPhxSlabMaxAlloc) &&
            ((desc.usage & MTLTextureUsageShaderWrite) == 0u) &&
            ((desc.usage & MTLTextureUsagePixelFormatView) == 0u) &&
            phx_dcc_format_supported(desc.pixelFormat);
        bool useTiled = false;
        if (tryTiled) {
            for (int dccPass = allowDcc ? 1 : 0; dccPass >= 0 && !useTiled; --dccPass) {
                phx_color_layout_t clay{};
                if (phx_compute_gfx11_color_layout_ex(bpe,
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
                if (!clay.dcc_enabled && device->_slabPoolsInit && clay.surf_size <= kPhxSlabMaxAlloc) {
                    const uint64_t slabAlign = (clay.surf_alignment >= 65536ull)
                        ? clay.surf_alignment : 65536ull;
                    if (slabAlign <= kPhxSlabMaxAlloc) {
                        phx_slab_pool_t *pool = (desc.storageMode == MTLStorageModePrivate)
                            ? &device->_privateSlabPool : &device->_sharedSlabPool;
                        phx_slab_alloc_t sa{};
                        if (phx_slab_alloc(pool, clay.surf_size, slabAlign, &sa) == 0) {
                            const uint64_t cva = phx_va_canonical(sa.gpu_va);
                            const bool cpuOk = (desc.storageMode == MTLStorageModePrivate) ||
                                               (sa.cpu_ptr != nullptr);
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
                            phx_slab_free(&sa, false);
                        }
                    }
                }
                uint64_t align = (clay.surf_alignment >= 4096ull) ? clay.surf_alignment : 4096ull;
                if (clay.dcc_enabled && clay.dcc_alignment > align) {
                    align = clay.dcc_alignment;
                }
                const uint64_t boSize = (clay.surf_size + 4095ull) & ~4095ull;
                phx_bo_t *tiledBo = nullptr;
                const int trc = phx_alloc_mtl_bo_for_device(device,
                                                            boSize,
                                                            align,
                                                            desc.storageMode,
                                                            0u,
                                                            /*needZero=*/false,
                                                            &tiledBo);
                if (trc != 0 || !tiledBo) {
                    continue;
                }
                const uint64_t cva = phx_va_canonical(tiledBo->gpu_va);
                const bool cpuOk = (desc.storageMode == MTLStorageModePrivate) ||
                                   (tiledBo->cpu_ptr != nullptr);
                bool dccOk = true;
                if (clay.dcc_enabled) {
                    dccOk = (tiledBo->cpu_ptr != nullptr) &&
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
                    if (clay.dcc_enabled) {
                        memset(static_cast<uint8_t *>(tiledBo->cpu_ptr) + clay.dcc_offset,
                               0,
                               static_cast<size_t>(clay.dcc_size));
                        __asm__ __volatile__("sfence" ::: "memory");
                        _dccEnabled = YES;
                        _dccMetaVA = phx_va_canonical(cva + clay.dcc_offset);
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
                    useTiled = true;
                } else {
                    phx_bo_free(device->_dev, tiledBo);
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
            if (device->_slabPoolsInit &&
                desc.storageMode != MTLStorageModeMemoryless &&
                totalBytes <= kPhxSlabMaxAlloc) {
                phx_slab_pool_t *pool = (desc.storageMode == MTLStorageModePrivate)
                    ? &device->_privateSlabPool : &device->_sharedSlabPool;
                phx_slab_alloc_t sa{};
                if (phx_slab_alloc(pool, totalBytes, kPhxSlabMinAlign, &sa) == 0) {
                    const bool cpuOk = (desc.storageMode == MTLStorageModePrivate) ||
                                       (sa.cpu_ptr != nullptr);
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
                        _gpuVA = phx_va_canonical(sa.gpu_va);
                        return self;
                    }
                    phx_slab_free(&sa, false);
                }
            }
            const uint64_t boSize = (totalBytes + 4095ull) & ~4095ull;

            const int rc = phx_alloc_mtl_bo_for_device(device,
                                                       boSize,
                                                       4096ull,
                                                       desc.storageMode,
                                                       0u,
                                                       /*needZero=*/false,
                                                       &_bo);
            if (rc != 0 || !_bo || (desc.storageMode != MTLStorageModePrivate && !_bo->cpu_ptr)) {
                if (_bo) {
                    [device phxRecycleOrFreeBo:_bo storageMode:desc.storageMode timeoutGen:tgen];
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
            _gpuVA = phx_va_canonical(_bo->gpu_va);
        }
    }

    return self;
}

- (instancetype)initWithHeap:(PhxMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(phx_bo_t *)bo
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
    phx_tex_dim_t dim = PHX_TEX_DIM_2D;
    NSUInteger w = 0u;
    NSUInteger h = 0u;
    NSUInteger depth = 1u;
    NSUInteger mipCount = 1u;
    NSUInteger arrLen = 1u;
    NSUInteger totalSlices = 1u;
    NSUInteger sampleCnt = 1u;
    if (!phx_validate_tex_descriptor(desc, &dim, &w, &h, &depth,
                                     &mipCount, &arrLen, &totalSlices, &sampleCnt)) {
        return nil;
    }
    const bool is2D = (desc.textureType == MTLTextureType2D && arrLen == 1u);
    const bool is2DArray = (desc.textureType == MTLTextureType2DArray &&
                            arrLen >= 1u && arrLen <= kPhxMaxArrayLength);

    phx_ds_format_t dsFmt = PHX_DS_FMT_INVALID;
    if (phx_mtl_is_depth_stencil_format(desc.pixelFormat, &dsFmt)) {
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
        const struct phxn_info *info = phx_dev_info(heap->_device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_ds_layout_t lay{};
        if (phx_compute_gfx11_ds_layout_v2(dsFmt,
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
        const uint64_t baseVa = phx_va_canonical(bo->gpu_va + boOffset);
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
        _resId = [_device phxAllocResId];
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
        _bpe = (dsFmt == PHX_DS_FMT_S8_UINT) ? 1u :
               (dsFmt == PHX_DS_FMT_D16_UNORM) ? 2u : 4u;
        _bytesPerRow = 0u;
        _sliceBytes = static_cast<NSUInteger>(lay.z_slice_size ? lay.z_slice_size : lay.s_slice_size);
        _usage = desc.usage;
        _resourceOptions = desc.resourceOptions;
        _storageMode = desc.storageMode;
        _swizzle = phx_swizzle_from_desc(desc);
        phx_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
        _purgeableState = MTLPurgeableStateNonVolatile;
        _renderable = YES;
        _sampleable = YES;
        _isDepthStencil = YES;
        _isStencilView = (dsFmt == PHX_DS_FMT_S8_UINT) ? YES : NO;
        _dsLayout = lay;
        _swizzleMode = lay.z_format ? lay.z_swizzle_mode : lay.s_swizzle_mode;
        _epitch = lay.z_format ? lay.z_epitch : lay.s_epitch;
        _gpuVA = baseVa;
        _zGpuVA = lay.z_format ? phx_va_canonical(_gpuVA + lay.z_offset) : 0ull;
        _sGpuVA = lay.s_format ? phx_va_canonical(_gpuVA + lay.s_offset) : 0ull;
        return self;
    }

    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!phx_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) || bpe == 0u) {
        return nil;
    }
    const bool isBC = phx_mtl_is_bc_format(desc.pixelFormat);
    const bool isLegacyColor = !isBC &&
        ((is2D && arrLen == 1u && mipCount == 1u && sampleCnt == 1u) ||
         (is2DArray && mipCount == 1u && sampleCnt == 1u));
    if (!isLegacyColor) {
        if (desc.storageMode == MTLStorageModeMemoryless ||
            (desc.storageMode != MTLStorageModePrivate && !bo->cpu_ptr)) {
            return nil;
        }
        const struct phxn_info *info = phx_dev_info(heap->_device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        const bool isRt = (desc.usage & MTLTextureUsageRenderTarget) != 0u;
        phx_color_layout_v2_t v2{};
        const int layRc = isBC
            ? phx_compute_gfx11_bc_layout_v2(bpe,
                                             dim,
                                             static_cast<uint32_t>(w),
                                             static_cast<uint32_t>(h),
                                             static_cast<uint32_t>(depth),
                                             static_cast<uint32_t>(totalSlices),
                                             static_cast<uint32_t>(mipCount),
                                             gbAddr,
                                             &v2)
            : phx_compute_gfx11_color_layout_v2(bpe,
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
        if (phx_dim_requires_tiled(dim) && v2.swizzle_mode == 0u) {
            return nil;
        }
        const uint64_t align = (v2.surf_alignment >= 4096ull) ? v2.surf_alignment : 4096ull;
        if (boOffset > bo->size ||
            v2.surf_size > bo->size - boOffset ||
            heapOffset > heap->_size ||
            v2.surf_size > heap->_size - heapOffset) {
            return nil;
        }
        const uint64_t cva = phx_va_canonical(bo->gpu_va + boOffset);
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
        _resId = [_device phxAllocResId];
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
        _swizzle = phx_swizzle_from_desc(desc);
        phx_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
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
        const struct phxn_info *info = phx_dev_info(heap->_device->_dev);
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_color_layout_t clay{};
        if (phx_compute_gfx11_color_layout_ex(bpe,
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
            const uint64_t cva = phx_va_canonical(bo->gpu_va + boOffset);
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
                _resId = [_device phxAllocResId];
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
                _swizzle = phx_swizzle_from_desc(desc);
                phx_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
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
    _resId = [_device phxAllocResId];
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
    _swizzle = phx_swizzle_from_desc(desc);
    _isFramebufferOnly = ([desc respondsToSelector:sel_registerName("framebufferOnly")] &&
                          ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("framebufferOnly")))
                             ? YES : NO;
    _isDrawable = ([desc respondsToSelector:sel_registerName("isDrawable")] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("isDrawable")))
                      ? YES : NO;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    _gpuVA = phx_va_canonical(bo->gpu_va + boOffset);
    return self;
}

- (instancetype)initWithBuffer:(PhxMTLBuffer *)buffer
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
    if (w < 1u || w > kPhxMaxTextureDim || h < 1u || h > kPhxMaxTextureDim) {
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
    if (phx_mtl_is_depth_stencil_format(desc.pixelFormat, nullptr) ||
        phx_mtl_is_bc_format(desc.pixelFormat)) {
        return nil;
    }
    uint32_t bpe = 0u;
    gfx11_color_format_t gfmt = GFX11_FMT_BGRA8_UNORM;
    bool sampleable = false;
    bool renderable = false;
    if (!phx_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) || bpe == 0u) {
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
        (static_cast<uint64_t>(bytesPerRow) / bpe) > kPhxMaxTextureDim) {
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
    const uint64_t gpuVa = phx_va_canonical(buffer->_bo->gpu_va + baseOff);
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
        _resId = [_device phxAllocResId];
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
        _swizzle = phx_swizzle_from_desc(desc);
        phx_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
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
        (linBpr / bpe) > kPhxMaxTextureDim ||
        static_cast<uint64_t>(h) > (UINT64_MAX - 4095ull) / linBpr) {
        return nil;
    }
    const uint64_t sliceBytes = linBpr * static_cast<uint64_t>(h);
    const uint64_t tgen = buffer->_device->_gpuTimeoutGen.load(std::memory_order_acquire);
    phx_bo_t *shadowBo = nullptr;
    bool usedSlab = false;
    phx_slab_alloc_t sa{};
    if (buffer->_device->_slabPoolsInit && sliceBytes <= kPhxSlabMaxAlloc) {
        if (phx_slab_alloc(&buffer->_device->_sharedSlabPool, sliceBytes, kPhxSlabMinAlign, &sa) == 0 &&
            sa.cpu_ptr != nullptr) {
            usedSlab = true;
            shadowBo = sa.bo;
        } else if (sa.pool) {
            phx_slab_free(&sa, false);
            sa = {};
        }
    }
    if (!usedSlab) {
        const uint64_t boSize = (sliceBytes + 4095ull) & ~4095ull;
        const int rc = phx_alloc_mtl_bo_for_device(buffer->_device,
                                                   boSize,
                                                   4096ull,
                                                   MTLStorageModeShared,
                                                   PHX_BO_CPU_MAP,
                                                   /*needZero=*/false,
                                                   &shadowBo);
        if (rc != 0 || !shadowBo || !shadowBo->cpu_ptr) {
            if (shadowBo) {
                [buffer->_device phxRecycleOrFreeBo:shadowBo storageMode:MTLStorageModeShared timeoutGen:tgen];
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
    _slabAlloc = usedSlab ? sa : phx_slab_alloc_t{};
    _ownsBo = usedSlab ? NO : YES;
    _allocTimeoutGen = tgen;
    _resId = [_device phxAllocResId];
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
    _swizzle = phx_swizzle_from_desc(desc);
    phx_copy_desc_fbo_drawable(desc, &_isFramebufferOnly, &_isDrawable);
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    _heapAllocSize = 0u;
    _aliasable = NO;
    _gpuVA = usedSlab ? phx_va_canonical(sa.gpu_va) : phx_va_canonical(shadowBo->gpu_va);
    [self phxSyncFromParentBuffer];
    return self;
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLTextureDescriptor *)desc
                     ioBacking:(PhxIOSurfaceBacking *)backing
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
    if (!phx_mtl_format_info(desc.pixelFormat, &bpe, &gfmt, &sampleable, &renderable) ||
        bpe == 0u || bpe != backing->_bpe) {
        return nil;
    }
    _device = device;
    _resId = [device phxAllocResId];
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
    _swizzle = phx_swizzle_from_desc(desc);
    _isFramebufferOnly = ([desc respondsToSelector:sel_registerName("framebufferOnly")] &&
                          ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("framebufferOnly")))
                             ? YES : NO;
    _isDrawable = ([desc respondsToSelector:sel_registerName("isDrawable")] &&
                   ((BOOL (*)(id, SEL))objc_msgSend)(desc, sel_registerName("isDrawable")))
                      ? YES : NO;
    _purgeableState = MTLPurgeableStateNonVolatile;
    _sampleable = sampleable ? YES : NO;
    _renderable = renderable ? YES : NO;
    return self;
}

- (instancetype)initSparseWithHeap:(PhxMTLHeap *)heap
                        descriptor:(MTLTextureDescriptor *)desc
{
    self = [super init];
    if (!self) return nil;
    if (!heap || !heap->_device || !heap->_device->_dev || !heap->_bo || !desc) {
        return nil;
    }
    PhxMTLDevice *device = heap->_device;
    bool dimOk = false;
    phx_tex_dim_t dim = phx_mtl_tex_type_to_dim(desc.textureType, &dimOk);
    uint32_t bpe = 0u;
    bool samp = false, rend = false;
    if (!dimOk || !phx_mtl_format_info(desc.pixelFormat, &bpe, nullptr, &samp, &rend) || bpe == 0u) {
        return nil;
    }
    const bool isBC = phx_mtl_is_bc_format(desc.pixelFormat);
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
    const struct phxn_info *info = phx_dev_info(device->_dev);
    const uint32_t cfg = info ? info->gb_addr_config : 0u;

    phx_sparse_layout_t sl{};
    if (phx_compute_gfx11_sparse_layout(bpe, isBC ? 4u : 1u, isBC ? 4u : 1u,
                                        dim, w, h, d, effLayers, lvls, sc,
                                        isRT, cfg, &sl) != 0) {
        return nil;
    }
    const uint64_t numTiles64 = sl.total_va_bytes / PHX_SPARSE_TILE_BYTES;
    if (numTiles64 == 0ull || numTiles64 > 4096ull) {
        return nil;
    }
    phx_bo_t *zeroBo = [device phxEnsureSparseZeroBo];
    if (!zeroBo) return nil;

    uint64_t reservedVa = 0ull;
    if (phx_va_reserve(device->_dev, sl.total_va_bytes, PHX_SPARSE_TILE_BYTES, &reservedVa) != 0) {
        return nil;
    }
    const uint32_t numTiles = static_cast<uint32_t>(numTiles64);
    PhxSparseTileEntry *tiles =
        static_cast<PhxSparseTileEntry *>(calloc(numTiles, sizeof(PhxSparseTileEntry)));
    if (!tiles) {
        phx_va_release(device->_dev, reservedVa, sl.total_va_bytes);
        return nil;
    }
    for (uint32_t ti = 0u; ti < numTiles; ++ti) {
        const uint64_t tva = reservedVa + static_cast<uint64_t>(ti) * PHX_SPARSE_TILE_BYTES;
        if (phx_va_map_bo_range(device->_dev, zeroBo->handle, tva, 0ull, PHX_SPARSE_TILE_BYTES, 0u) != 0) {
            for (uint32_t u = 0u; u < ti; ++u) {
                const uint64_t uva = reservedVa + static_cast<uint64_t>(u) * PHX_SPARSE_TILE_BYTES;
                (void)phx_va_unmap_bo_range(device->_dev, zeroBo->handle, uva, 0ull, PHX_SPARSE_TILE_BYTES);
            }
            free(tiles);
            phx_va_release(device->_dev, reservedVa, sl.total_va_bytes);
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
    _resId = [device phxAllocResId];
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
    _swizzle = phx_swizzle_from_desc(desc);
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
        if (![_device phxIsGpuIdle]) {
            [_device phxWaitGpuIdle];
        }
        for (uint32_t ti = 0u; ti < _sparseTileCount; ++ti) {
            const uint64_t tva = _gpuVA + static_cast<uint64_t>(ti) * PHX_SPARSE_TILE_BYTES;
            if (_sparseTiles[ti].mappedHandle != 0u) {
                (void)phx_va_unmap_bo_range(_device->_dev,
                                            _sparseTiles[ti].mappedHandle,
                                            tva,
                                            _sparseTiles[ti].mappedOffset,
                                            PHX_SPARSE_TILE_BYTES);
            }
            if (_sparseTiles[ti].isMapped && _heap && _sparseTiles[ti].heapTileIdx != UINT32_MAX) {
                [_heap phxFreeSparseTile:_sparseTiles[ti].heapTileIdx];
            }
        }
        free(_sparseTiles);
        _sparseTiles = nullptr;
        _sparseTileCount = 0u;
        phx_va_release(_device->_dev, _gpuVA, _sparseVaSize);
        _gpuVA = 0ull;
        _sparseVaSize = 0ull;
    }
    if (_srdAlloc.pool) {
        const bool timedOut =
            (_device && _srdTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        phx_slab_free(&_srdAlloc, timedOut);
    }
    if (_heap && _heapAllocSize > 0u) {
        [_heap phxFreeRange:_heapOffset size:_heapAllocSize];
        _heapAllocSize = 0u;
    }
    /* Release _ioBacking while _device is still alive and BEFORE releasing _iosurface. */
    _ioBacking = nil;
    if (_slabAlloc.pool) {
        const bool timedOut =
            (_device && _allocTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        phx_slab_free(&_slabAlloc, timedOut);
        _bo = nullptr;
    }
    if (_bo && _ownsBo) {
        if (_device && (!_iosurface || _iosurfaceShadow)) {
            [_device phxRecycleOrFreeBo:_bo storageMode:_storageMode timeoutGen:_allocTimeoutGen];
        } else if (_device && !_device->_drainingDealloc) {
            IOSurfaceRef surf = _iosurface;
            _iosurface = nullptr;
            [_device phxAsyncFreeBo:_bo holdIOSurface:surf];
        } else {
            phx_bo_free(_device ? _device->_dev : nullptr, _bo);
        }
    }
    _bo = nullptr;
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}

- (void *)phxCpuPtr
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

- (void)phxSyncFromParentBuffer
{
    PhxMTLTexture *root = [self phxSyncRoot];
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

- (void)phxSyncToParentBuffer
{
    PhxMTLTexture *root = [self phxSyncRoot];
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

- (PhxMTLTexture *)phxSyncRoot
{
    PhxMTLTexture *root = self;
    while (root->_parentTexture) {
        root = root->_parentTexture;
    }
    return root;
}

- (PhxIOSurfaceBacking *)phxSyncBacking
{
    if (_ioBacking) {
        return _ioBacking;
    }
    return [self phxSyncRoot]->_ioBacking;
}

- (BOOL)phxShadowNeedsSyncFromIOSurface
{
    if (!_iosurface || !_iosurfaceShadow) {
        return NO;
    }
    PhxIOSurfaceBacking *bk = [self phxSyncBacking];
    PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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

- (void)phxSyncFromIOSurfaceImpl:(BOOL)onlyIfNeeded
{
    if (!_iosurface || !_iosurfaceShadow || !_bo || !_bo->cpu_ptr || _bpe == 0u) {
        return;
    }
    PhxIOSurfaceBacking *bk = [self phxSyncBacking];
    PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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

- (void)phxSyncFromIOSurface
{
    [self phxSyncFromIOSurfaceImpl:NO];
}

- (void)phxSyncFromIOSurfaceIfNeeded
{
    [self phxSyncFromIOSurfaceImpl:YES];
}

- (void)phxMarkShadowSyncedFromGpu
{
    if (!_iosurface || !_iosurfaceShadow) {
        return;
    }
    PhxIOSurfaceBacking *bk = [self phxSyncBacking];
    PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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

- (void)phxBumpIOSurfaceSeedAfterGpuSync
{
    if (!_iosurface || !_iosurfaceShadow) {
        return;
    }
    PhxIOSurfaceBacking *bk = [self phxSyncBacking];
    PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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

- (void)phxSyncLinearToIOSurfaceLocked
{
    if (!_iosurface || !_iosurfaceShadow || !_bo || !_bo->cpu_ptr || _bpe == 0u) {
        return;
    }
    PhxIOSurfaceBacking *bk = [self phxSyncBacking];
    PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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

- (void)phxSyncToIOSurface
{
    if (!_iosurface || !_iosurfaceShadow || !_bo || _bpe == 0u) {
        return;
    }
    PhxIOSurfaceBacking *bk = [self phxSyncBacking];
    PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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
        const int trc = phx_tiled_texture_transfer(_device,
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
        [self phxSyncLinearToIOSurfaceLocked];
    }
}

- (uint32_t)phxPitchPixels
{
    if (_bpe == 0u) {
        return 0u;
    }
    return static_cast<uint32_t>(_bytesPerRow / _bpe);
}

- (NSUInteger)phxTotalSlices
{
    if (_textureType == MTLTextureTypeCube) {
        return 6u;
    }
    if (_textureType == MTLTextureTypeCubeArray) {
        return 6u * _arrayLength;
    }
    return _arrayLength;
}

- (NSUInteger)phxRootTotalSlices
{
    PhxMTLTexture *r = [self phxSyncRoot];
    return [r phxTotalSlices];
}

- (uint64_t)phxRootGpuVA
{
    return [self phxSyncRoot]->_gpuVA;
}

- (NSUInteger)phxMipWidth:(NSUInteger)level
{
    if (level >= 64u) {
        return 1u;
    }
    const NSUInteger v = _width >> level;
    return v ? v : 1u;
}

- (NSUInteger)phxMipHeight:(NSUInteger)level
{
    if (level >= 64u) {
        return 1u;
    }
    const NSUInteger v = _height >> level;
    return v ? v : 1u;
}

- (NSUInteger)phxMipDepth:(NSUInteger)level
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
- (BOOL)phxValidateRegion:(MTLRegion)region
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
    const NSUInteger totalSlices = [self phxTotalSlices];
    if (level >= _mipmapLevelCount || slice >= totalSlices) {
        return NO;
    }
    const NSUInteger mipW = [self phxMipWidth:level];
    const NSUInteger mipH = [self phxMipHeight:level];
    const NSUInteger mipD = [self phxMipDepth:level];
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

- (void)phxLinearColorLayoutV2TransferIsUpload:(BOOL)isUpload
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
            [self phxBlitTransferLinearPrivateIsUpload:isUpload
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
    if (absLevel >= PHX_COLOR_MAX_MIP_LEVELS || absLevel >= _colorLayout.num_levels) {
        return;
    }
    if (_textureType != MTLTextureType3D && absSlice >= _colorLayout.array_layers) {
        return;
    }
    const phx_color_mip_t &mip = _colorLayout.mips[absLevel];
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
    PhxMTLTexture *syncRoot = [self phxSyncRoot];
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

- (void)phxBlitTransferLinearPrivateIsUpload:(BOOL)isUpload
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
    id<MTLCommandQueue> q = stageBuf ? [_device newCommandQueue] : nil;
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
    if (![self phxValidateRegion:region
                           level:level
                           slice:slice
                     bytesPerRow:bytesPerRow
                   bytesPerImage:bytesPerImage
                     outRowBytes:&rowBytes
                    outCallerBpr:&srcBpr
                    outCallerBpi:&srcBpi]) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("tex.replaceRegion: rejected (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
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
        PhxIOSurfaceBacking *bk = [self phxSyncBacking];
        PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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
        const int trc = phx_tiled_texture_transfer_ex(_device,
                                                      self,
                                                      /*isUpload=*/true,
                                                      region,
                                                      level,
                                                      slice,
                                                      const_cast<void *>(pixelBytes),
                                                      srcBpr,
                                                      srcBpi);
        if (trc != 0 && phx_diag_level() >= 1) {
            phx_diag_log("tex.replaceRegion: tiled transfer failed rc=%d (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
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
        [self phxLinearColorLayoutV2TransferIsUpload:YES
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
        PhxIOSurfaceBacking *bk = [self phxSyncBacking];
        PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
        id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
        @synchronized(syncLock) {
            if (!isFullReplace) {
                /* Preserve unmodified host IOSurface pixels before partial shadow write. */
                [self phxSyncFromIOSurfaceIfNeeded];
            }
            uint8_t *dstBase = static_cast<uint8_t *>([self phxCpuPtr]);
            if (dstBase) {
                const uint8_t *src = static_cast<const uint8_t *>(pixelBytes);
                const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
                for (NSUInteger y = 0u; y < region.size.height; ++y) {
                    uint8_t *dstRow =
                        dstBase + (static_cast<size_t>(region.origin.y + y) * _bytesPerRow) + xOff;
                    const uint8_t *srcRow = src + static_cast<size_t>(y) * srcBpr;
                    memcpy(dstRow, srcRow, rowBytes);
                }
            } else if (phx_diag_level() >= 1) {
                phx_diag_log("tex.replaceRegion: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
                             (unsigned long)_pixelFormat,
                             (unsigned long)_width,
                             (unsigned long)_height,
                             (unsigned long)_storageMode,
                             (unsigned long)_bytesPerRow);
            }
            [self phxSyncLinearToIOSurfaceLocked];
        }
    } else {
        if (_bufferShadow && !isFullReplace) {
            [self phxSyncFromParentBuffer];
        }
        uint8_t *dstBase = static_cast<uint8_t *>([self phxCpuPtr]);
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
            [self phxBlitTransferLinearPrivateIsUpload:YES
                                                region:region
                                                 level:level
                                                 slice:slice
                                            pixelBytes:const_cast<void *>(pixelBytes)
                                              rowBytes:rowBytes
                                             callerBpr:srcBpr
                                             callerBpi:srcBpi];
        } else if (phx_diag_level() >= 1) {
            phx_diag_log("tex.replaceRegion: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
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
            [self phxSyncToParentBuffer];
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
    if (![self phxValidateRegion:region
                           level:level
                           slice:slice
                     bytesPerRow:bytesPerRow
                   bytesPerImage:bytesPerImage
                     outRowBytes:&rowBytes
                    outCallerBpr:&dstBpr
                    outCallerBpi:&dstBpi]) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("tex.getBytes: rejected (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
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
        PhxIOSurfaceBacking *bk = [self phxSyncBacking];
        PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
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
        const int trc = phx_tiled_texture_transfer_ex(_device,
                                                      self,
                                                      /*isUpload=*/false,
                                                      region,
                                                      level,
                                                      slice,
                                                      pixelBytes,
                                                      dstBpr,
                                                      dstBpi);
        if (trc != 0 && phx_diag_level() >= 1) {
            phx_diag_log("tex.getBytes: tiled transfer failed rc=%d (fmt=%lu %lux%lux%lu mode=%lu lvl=%lu sl=%lu reg=(%lu,%lu,%lu %lux%lux%lu) bpr=%lu bpi=%lu)",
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
        [self phxLinearColorLayoutV2TransferIsUpload:NO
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
        PhxIOSurfaceBacking *bk = [self phxSyncBacking];
        PhxMTLTexture *syncRoot = bk ? nil : [self phxSyncRoot];
        id syncLock = bk ? static_cast<id>(bk) : static_cast<id>(syncRoot);
        @synchronized(syncLock) {
            [self phxSyncFromIOSurfaceIfNeeded];
            const uint8_t *srcBase = static_cast<const uint8_t *>([self phxCpuPtr]);
            if (srcBase) {
                uint8_t *dst = static_cast<uint8_t *>(pixelBytes);
                const size_t xOff = static_cast<size_t>(region.origin.x) * static_cast<size_t>(_bpe);
                for (NSUInteger y = 0u; y < region.size.height; ++y) {
                    const uint8_t *srcRow =
                        srcBase + (static_cast<size_t>(region.origin.y + y) * _bytesPerRow) + xOff;
                    uint8_t *dstRow = dst + static_cast<size_t>(y) * dstBpr;
                    memcpy(dstRow, srcRow, rowBytes);
                }
            } else if (phx_diag_level() >= 1) {
                phx_diag_log("tex.getBytes: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
                             (unsigned long)_pixelFormat,
                             (unsigned long)_width,
                             (unsigned long)_height,
                             (unsigned long)_storageMode,
                             (unsigned long)_bytesPerRow);
            }
        }
    } else {
        if (_bufferShadow) {
            [self phxSyncFromParentBuffer];
        }
        const uint8_t *srcBase = static_cast<const uint8_t *>([self phxCpuPtr]);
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
            [self phxBlitTransferLinearPrivateIsUpload:NO
                                                region:region
                                                 level:level
                                                 slice:slice
                                            pixelBytes:pixelBytes
                                              rowBytes:rowBytes
                                             callerBpr:dstBpr
                                             callerBpi:dstBpi];
        } else if (phx_diag_level() >= 1) {
            phx_diag_log("tex.getBytes: nil cpuPtr (fmt=%lu %lux%lu mode=%lu bpr=%lu)",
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
            if (phx_diag_level() >= 1) {
                phx_diag_log("newTextureView: nil (depth-stencil src fmt=%lu -> %lu)",
                             (unsigned long)_pixelFormat, (unsigned long)pixelFormat);
            }
            return nil;
        }
        const NSUInteger selfTotalSlices = [self phxTotalSlices];
        if (levelRange.length == 0u ||
            levelRange.location >= _mipmapLevelCount ||
            levelRange.length > _mipmapLevelCount - levelRange.location ||
            sliceRange.length == 0u ||
            sliceRange.length > kPhxMaxArrayLength ||
            sliceRange.location >= selfTotalSlices ||
            sliceRange.length > selfTotalSlices - sliceRange.location) {
            return nil;
        }
        const NSUInteger viewW = [self phxMipWidth:levelRange.location];
        const NSUInteger viewH = [self phxMipHeight:levelRange.location];
        const NSUInteger srcSamples = _sampleCount ? _sampleCount : 1u;
        bool dsViewTypeOk = false;
        switch (textureType) {
        case MTLTextureType2D:
            dsViewTypeOk = (sliceRange.length == 1u && srcSamples == 1u);
            break;
        case MTLTextureType2DArray:
            dsViewTypeOk = (sliceRange.length <= kPhxMaxArrayLength && srcSamples == 1u);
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
        PhxMTLTexture *view = [[PhxMTLTexture alloc] init];
        if (!view) {
            return nil;
        }
        view->_device = _device;
        view->_bo = _bo;
        view->_gpuVA = [self phxRootGpuVA];
        view->_resId = _device ? [_device phxAllocResId] : 0u;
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
    if (!phx_mtl_format_info(pixelFormat, &newBpe, &gfmt, &newSampleable, &newRenderable) ||
        newBpe != _bpe) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("newTextureView: nil (fmt mismatch src=%lu/bpe=%lu -> dst=%lu/bpe=%u)",
                         (unsigned long)_pixelFormat, (unsigned long)_bpe,
                         (unsigned long)pixelFormat, newBpe);
        }
        return nil;
    }
    bool dimOk = false;
    (void)phx_mtl_tex_type_to_dim(textureType, &dimOk);
    if (!dimOk) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("newTextureView: nil (unsupported type=%lu srcType=%lu)",
                         (unsigned long)textureType, (unsigned long)_textureType);
        }
        return nil;
    }
    const NSUInteger selfTotalSlices = [self phxTotalSlices];
    if (levelRange.length == 0u ||
        levelRange.location >= _mipmapLevelCount ||
        levelRange.length > _mipmapLevelCount - levelRange.location ||
        sliceRange.length == 0u ||
        sliceRange.length > kPhxMaxArrayLength ||
        sliceRange.location >= selfTotalSlices ||
        sliceRange.length > selfTotalSlices - sliceRange.location) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("newTextureView: nil (range levels=%lu+%lu/%lu slices=%lu+%lu/%lu)",
                         (unsigned long)levelRange.location, (unsigned long)levelRange.length,
                         (unsigned long)_mipmapLevelCount,
                         (unsigned long)sliceRange.location, (unsigned long)sliceRange.length,
                         (unsigned long)selfTotalSlices);
        }
        return nil;
    }

    const NSUInteger viewW = [self phxMipWidth:levelRange.location];
    const NSUInteger viewH = [self phxMipHeight:levelRange.location];
    const NSUInteger viewD = [self phxMipDepth:levelRange.location];
    const NSUInteger srcSamples = _sampleCount ? _sampleCount : 1u;

    bool viewTypeOk = false;
    switch (textureType) {
    case MTLTextureType1D:
        viewTypeOk = (sliceRange.length == 1u && viewH == 1u && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureType1DArray:
        viewTypeOk = (sliceRange.length <= kPhxMaxArrayLength && viewH == 1u && viewD == 1u &&
                      srcSamples == 1u);
        break;
    case MTLTextureType2D:
        viewTypeOk = (sliceRange.length == 1u && viewD == 1u && srcSamples == 1u);
        break;
    case MTLTextureType2DArray:
        viewTypeOk = (sliceRange.length <= kPhxMaxArrayLength && viewD == 1u && srcSamples == 1u);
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
        if (phx_diag_level() >= 1) {
            phx_diag_log("newTextureView: nil (incompatible type=%lu srcType=%lu %lux%lux%lu samp=%lu slices=%lu)",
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
            if (phx_diag_level() >= 1) {
                phx_diag_log("newTextureView: nil (2DArray row overflow w=%lu bpe=%u)",
                             (unsigned long)_width, newBpe);
            }
            return nil;
        }
        const uint64_t natBpr = (rawRow + 255ull) & ~255ull;
        if (static_cast<uint64_t>(_bytesPerRow) != natBpr) {
            if (phx_diag_level() >= 1) {
                phx_diag_log("newTextureView: nil (2DArray bpr=%lu != natBpr=%llu)",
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
        viewGpuVA = [self phxRootGpuVA];
        viewByteOffset = 0u;
        viewBaseMip = _baseMipLevel + levelRange.location;
        viewBaseSlice = _baseArraySlice + sliceRange.location;
    } else {
        /* Preserve exact M7A legacy linear single-mip view behavior (Test 8a). */
        if (levelRange.location != 0u || levelRange.length != 1u) {
            if (phx_diag_level() >= 1) {
                phx_diag_log("newTextureView: nil (legacy linear levels=%lu+%lu)",
                             (unsigned long)levelRange.location, (unsigned long)levelRange.length);
            }
            return nil;
        }
        if (sliceRange.location > 0u && _sliceBytes > 0u &&
            static_cast<uint64_t>(sliceRange.location) > UINT64_MAX / static_cast<uint64_t>(_sliceBytes)) {
            if (phx_diag_level() >= 1) {
                phx_diag_log("newTextureView: nil (slice offset overflow)");
            }
            return nil;
        }
        const uint64_t sliceOffBytes =
            static_cast<uint64_t>(sliceRange.location) * static_cast<uint64_t>(_sliceBytes);
        if (sliceOffBytes > static_cast<uint64_t>(NSUIntegerMax) ||
            _viewByteOffset > NSUIntegerMax - static_cast<NSUInteger>(sliceOffBytes)) {
            if (phx_diag_level() >= 1) {
                phx_diag_log("newTextureView: nil (viewByteOffset overflow)");
            }
            return nil;
        }
        viewGpuVA = phx_va_canonical(_gpuVA + sliceOffBytes);
        viewByteOffset = _viewByteOffset + static_cast<NSUInteger>(sliceOffBytes);
        viewBaseMip = 0u;
        viewBaseSlice = 0u;
    }

    PhxMTLTexture *view = [[PhxMTLTexture alloc] init];
    if (!view) {
        return nil;
    }

    view->_device = _device;
    view->_bo = _bo;
    view->_ioBacking = _ioBacking;
    view->_gpuVA = viewGpuVA;
    view->_resId = _device ? [_device phxAllocResId] : 0u;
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
        textureType == MTLTextureType2D &&
        phx_dcc_views_compatible(_pixelFormat, pixelFormat) &&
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
    view->_isBC = phx_mtl_is_bc_format(pixelFormat) ? YES : NO;
    return view;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:_textureType
                                        levels:NSMakeRange(0u, _mipmapLevelCount)
                                        slices:NSMakeRange(0u, [self phxTotalSlices])];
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
    if ([raw isKindOfClass:[PhxMTLTexture class]]) {
        PhxMTLTexture *v = static_cast<PhxMTLTexture *>(raw);
        if (swizzle.red <= MTLTextureSwizzleAlpha &&
            swizzle.green <= MTLTextureSwizzleAlpha &&
            swizzle.blue <= MTLTextureSwizzleAlpha &&
            swizzle.alpha <= MTLTextureSwizzleAlpha) {
            v->_swizzle = phx_swizzle_compose(_swizzle, swizzle);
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
    NSRange slices = NSMakeRange(0u, [self phxTotalSlices]);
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
    PhxMTLTexture *cur = _parentTexture;
    while (cur && cur->_parentTexture) {
        cur = cur->_parentTexture;
    }
    return cur;
}

- (BOOL)isShareable { return _parentTexture ? NO : (_isShareable || _iosurface != nullptr); }
- (BOOL)isFramebufferOnly {
    PhxMTLTexture *r = _parentTexture ? [self phxSyncRoot] : self;
    return r ? r->_isFramebufferOnly : _isFramebufferOnly;
}
- (BOOL)allowGPUOptimizedContents { return NO; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLResourceID)gpuResourceID
{
    @synchronized(self) {
        if (_srdAlloc.pool && _srdAlloc.gpu_va != 0ull) {
            return MTLResourceID{ phx_va_canonical(_srdAlloc.gpu_va) };
        }
        if (!_device || !_device->_srdSlabPoolInit || _gpuVA == 0ull) {
            return MTLResourceID{ _resId };
        }
        uint32_t srd[8] = {};
        if (phx_make_tex_srd_for_argbuf(self, srd) != 0) {
            return MTLResourceID{ _resId };
        }
        phx_slab_alloc_t alloc{};
        if (phx_slab_alloc(&_device->_srdSlabPool, 32u, 32u, &alloc) != 0) {
            return MTLResourceID{ _resId };
        }
        memcpy(alloc.cpu_ptr, srd, sizeof(srd));
        __asm__ volatile("sfence" ::: "memory");
        _srdAlloc = alloc;
        _srdTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
        return MTLResourceID{ phx_va_canonical(_srdAlloc.gpu_va) };
    }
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

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
    @synchronized(self) {
        MTLPurgeableState prev = _purgeableState;
        if (state != MTLPurgeableStateKeepCurrent) {
            _purgeableState = state;
        }
        return prev;
    }
}

- (NSUInteger)allocatedSize
{
    if (_isDepthStencil) {
        return static_cast<NSUInteger>(_dsLayout.total_size);
    }
    if (_heap) {
        if (_hasColorLayout && _colorLayout.surf_size > 0ull) {
            return static_cast<NSUInteger>(_colorLayout.surf_size);
        }
        const NSUInteger slices = [self phxTotalSlices];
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
    return _bo ? static_cast<NSUInteger>(_bo->size) : (_bytesPerRow * _height);
}

- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (BOOL)isAliasable {
    @synchronized(self) {
        return _aliasable;
    }
}
- (void)makeAliasable {
    PhxMTLHeap *h = nil;
    NSUInteger off = 0u;
    NSUInteger sz = 0u;
    @synchronized(self) {
        if (_aliasable) {
            return;
        }
        _aliasable = YES;
        h = _heap;
        off = _heapOffset;
        sz = _heapAllocSize;
        _heapAllocSize = 0u;
    }
    if (h && sz > 0u) {
        [h phxFreeRange:off size:sz];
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
- (BOOL)isComplete { return _device ? [_device phxIsGpuIdle] : YES; }
- (BOOL)isWriteComplete { return [self isComplete]; }
- (void)waitUntilComplete { if (_device) { [_device phxWaitGpuIdle]; } }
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
        PhxIOSurfaceBacking *bk = [self phxSyncBacking];
        if (bk) {
            bk->_dirtyGen.fetch_add(1ull, std::memory_order_release);
        } else {
            PhxMTLTexture *syncRoot = [self phxSyncRoot];
            if (syncRoot) {
                syncRoot->_dirtyGen.fetch_add(1ull, std::memory_order_release);
            }
        }
    }
}
- (unsigned long long)protectionOptions { return 0ull; }
- (uint32_t)swizzleKey { return phx_swizzle_to_key(_swizzle); }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (unsigned long long)globalTraceObjectID {
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self));
}

@end

/* ==========================================================================
 * PhxMTLSamplerState
 * ========================================================================== */
@implementation PhxMTLSamplerState

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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
    sdesc.min_filter = phx_map_sampler_filter(desc.minFilter);
    sdesc.mag_filter = phx_map_sampler_filter(desc.magFilter);
    sdesc.wrap_u = phx_map_sampler_wrap(desc.sAddressMode);
    sdesc.wrap_v = phx_map_sampler_wrap(desc.tAddressMode);
    sdesc.wrap_w = phx_map_sampler_wrap(desc.rAddressMode);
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
    if (desc.sAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        desc.tAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        desc.rAddressMode == MTLSamplerAddressModeClampToBorderColor) {
        sdesc.border_color = phx_map_sampler_border(desc.borderColor);
    } else {
        sdesc.border_color = GFX11_BORDER_TRANS_BLACK;
    }

    if (gfx11_make_sampler_srd(_srd, &sdesc) != 0) {
        return nil;
    }

    _device = device;
    _label = [desc.label copy];
    return self;
}

- (void)dealloc
{
    if (_srdAlloc.pool) {
        const bool timedOut =
            (_device && _srdTimeoutGen != _device->_gpuTimeoutGen.load(std::memory_order_acquire));
        phx_slab_free(&_srdAlloc, timedOut);
    }
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (MTLResourceID)gpuResourceID
{
    @synchronized(self) {
        if (_srdAlloc.pool && _srdAlloc.gpu_va != 0ull) {
            return MTLResourceID{ phx_va_canonical(_srdAlloc.gpu_va) };
        }
        if (!_device || !_device->_srdSlabPoolInit) {
            return MTLResourceID{ static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) };
        }
        phx_slab_alloc_t alloc{};
        if (phx_slab_alloc(&_device->_srdSlabPool, 32u, 32u, &alloc) != 0) {
            return MTLResourceID{ static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) };
        }
        memcpy(alloc.cpu_ptr, _srd, sizeof(_srd));
        memset(static_cast<uint8_t *>(alloc.cpu_ptr) + sizeof(_srd), 0, 32u - sizeof(_srd));
        __asm__ volatile("sfence" ::: "memory");
        _srdAlloc = alloc;
        _srdTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_acquire);
        return MTLResourceID{ phx_va_canonical(_srdAlloc.gpu_va) };
    }
}

@end

/* ==========================================================================
 * PhxMTLEvent
 * ========================================================================== */
@implementation PhxMTLEvent

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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

@implementation PhxMTLBinaryArchive

- (instancetype)initWithDevice:(PhxMTLDevice *)device label:(NSString *)label
{
    self = [super init];
    if (self) {
        _device = device;
        _label = [label copy];
    }
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)d library:(id<MTLLibrary>)l error:(NSError **)e { (void)d; (void)l; if (e) *e = nil; return YES; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)e { (void)url; if (e) *e = nil; return YES; }

@end

@implementation PhxMTLResidencySet

- (instancetype)initWithDevice:(PhxMTLDevice *)device label:(NSString *)label
{
    self = [super init];
    if (self) {
        _device = device;
        _label = [label copy];
        _allocations = [NSMutableSet set];
    }
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return _label; } }
- (void)setLabel:(NSString *)label { @synchronized(self) { _label = [label copy]; } }
- (uint64_t)allocatedSize { return 0ull; }
- (NSUInteger)allocationCount { @synchronized(self) { return _allocations.count; } }
- (NSArray *)allAllocations { @synchronized(self) { return [_allocations allObjects]; } }
- (BOOL)containsAllocation:(id)a { if (!a) return NO; @synchronized(self) { return [_allocations containsObject:a]; } }
- (void)addAllocation:(id)a { if (!a) return; @synchronized(self) { [_allocations addObject:a]; } }
- (void)addAllocations:(const id __unsafe_unretained *)a count:(NSUInteger)c { if (!a) return; @synchronized(self) { for (NSUInteger i = 0; i < c; ++i) if (a[i]) [_allocations addObject:a[i]]; } }
- (void)removeAllocation:(id)a { if (!a) return; @synchronized(self) { [_allocations removeObject:a]; } }
- (void)removeAllocations:(const id __unsafe_unretained *)a count:(NSUInteger)c { if (!a) return; @synchronized(self) { for (NSUInteger i = 0; i < c; ++i) if (a[i]) [_allocations removeObject:a[i]]; } }
- (void)removeAllAllocations { @synchronized(self) { [_allocations removeAllObjects]; } }
- (void)commit {}
- (void)requestResidency {}
- (void)endResidency {}

@end

/* ==========================================================================
 * PhxMTLSharedEvent (event-driven waiter list — zero parked GCD threads)
 * ========================================================================== */
@interface PhxSharedEventWaiter : NSObject {
  @public
    uint64_t _value;
    dispatch_queue_t _queue;
    MTLSharedEventNotificationBlock _block;
}
@end

@implementation PhxSharedEventWaiter
@end

static inline uint64_t phx_mono_ns_res(void)
{
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ull;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

@implementation PhxMTLSharedEvent

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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
    pthread_mutex_lock(&_mutex);
    const uint64_t v = _signaledValue;
    pthread_mutex_unlock(&_mutex);
    return v;
}

- (void)phxDispatchReadyWaiters:(NSArray<PhxSharedEventWaiter *> *)ready
                          value:(uint64_t)reached
{
    if (ready.count == 0u) {
        return;
    }
    PhxMTLSharedEvent *strongSelf = self;
    for (PhxSharedEventWaiter *w in ready) {
        MTLSharedEventNotificationBlock cb = w->_block;
        dispatch_queue_t q = w->_queue;
        if (cb && q) {
            dispatch_async(q, ^{
                cb(strongSelf, reached);
            });
        }
    }
}

- (void)phxUpdateSignaledValue:(uint64_t)newValue monotonicOnly:(BOOL)monotonicOnly
{
    NSMutableArray<PhxSharedEventWaiter *> *ready = nil;
    uint64_t reached = 0ull;

    pthread_mutex_lock(&_mutex);
    if (!monotonicOnly || newValue > _signaledValue) {
        _signaledValue = newValue;
    }
    reached = _signaledValue;
    pthread_cond_broadcast(&_cond);

    if (_waiters.count > 0u) {
        NSMutableIndexSet *toRemove = nil;
        const NSUInteger n = _waiters.count;
        for (NSUInteger i = 0u; i < n; ++i) {
            PhxSharedEventWaiter *w = _waiters[i];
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

    [self phxDispatchReadyWaiters:ready value:reached];
}

- (void)setSignaledValue:(uint64_t)signaledValue
{
    [self phxUpdateSignaledValue:signaledValue monotonicOnly:NO];
}

- (void)phxSignalMonotonic:(uint64_t)value
{
    [self phxUpdateSignaledValue:value monotonicOnly:YES];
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

    pthread_mutex_lock(&_mutex);
    if (_signaledValue >= value) {
        const uint64_t cur = _signaledValue;
        pthread_mutex_unlock(&_mutex);
        PhxMTLSharedEvent *strongSelf = self;
        dispatch_async(targetQueue, ^{
            cb(strongSelf, cur);
        });
        return;
    }

    PhxSharedEventWaiter *w = [[PhxSharedEventWaiter alloc] init];
    w->_value = value;
    w->_queue = targetQueue;
    w->_block = cb;
    [_waiters addObject:w];
    pthread_mutex_unlock(&_mutex);
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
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
    const uint64_t startNs = infinite ? 0ull : phx_mono_ns_res();
    const uint64_t totalWaitNs = infinite ? 0ull : (milliseconds * 1000000ull);
    constexpr uint64_t kMaxStepSec = 86400ull; /* 1 day per relative wait call */

    while (_signaledValue < value) {
        struct timespec rel{};
        if (infinite) {
            rel.tv_sec = static_cast<time_t>(kMaxStepSec);
            rel.tv_nsec = 0;
        } else {
            const uint64_t elapsedNs = phx_mono_ns_res() - startNs;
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
                if ((phx_mono_ns_res() - startNs) >= totalWaitNs) {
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
    return nil;
}

@end

/* ==========================================================================
 * PhxMTLDepthStencilState
 * ========================================================================== */
static uint8_t phx_map_stencil_op(MTLStencilOperation op)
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

static uint8_t phx_map_compare_func(MTLCompareFunction f)
{
    return (f <= MTLCompareFunctionAlways) ? static_cast<uint8_t>(f) : 7u;
}

@implementation PhxMTLDepthStencilState

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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
    _state.z_func = phx_map_compare_func(desc.depthCompareFunction);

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
        _state.s_func_f = phx_map_compare_func(f.stencilCompareFunction);
        _state.s_fail_f = phx_map_stencil_op(f.stencilFailureOperation);
        _state.s_zfail_f = phx_map_stencil_op(f.depthFailureOperation);
        _state.s_zpass_f = phx_map_stencil_op(f.depthStencilPassOperation);
        _state.s_read_mask = static_cast<uint8_t>(f.readMask & 0xFFu);
        _state.s_write_mask = static_cast<uint8_t>(f.writeMask & 0xFFu);
    } else {
        _state.s_func_f = 7u;
        _state.s_read_mask = 0xFFu;
        _state.s_write_mask = 0xFFu;
    }

    if (b) {
        _state.s_func_b = phx_map_compare_func(b.stencilCompareFunction);
        _state.s_fail_b = phx_map_stencil_op(b.stencilFailureOperation);
        _state.s_zfail_b = phx_map_stencil_op(b.depthFailureOperation);
        _state.s_zpass_b = phx_map_stencil_op(b.depthStencilPassOperation);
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
    _gpuHandle = [_device phxRegisterGpuHandleForObject:self];
    return self;
}

- (void)dealloc
{
    if (_device && _gpuHandle != 0ull) {
        [_device phxUnregisterGpuHandle:_gpuHandle];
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
 * PhxMTLFence
 * ========================================================================== */
@implementation PhxMTLFence

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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

- (void)phxEncodeUpdate
{
    pthread_mutex_lock(&_mutex);
    _encodedGen++;
    pthread_mutex_unlock(&_mutex);
}

- (uint64_t)phxReserveWaitTarget
{
    pthread_mutex_lock(&_mutex);
    /* Wait for latest encoded update if one is still pending; otherwise wait for next signal. */
    const uint64_t target = (_encodedGen > _generation) ? _encodedGen : (_generation + 1ull);
    pthread_mutex_unlock(&_mutex);
    return target;
}

- (void)phxSignalNext
{
    pthread_mutex_lock(&_mutex);
    _generation++;
    if (_encodedGen < _generation) {
        _encodedGen = _generation;
    }
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mutex);
}

- (void)phxAbortSignal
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

- (int)phxWaitForGenerationAtLeast:(uint64_t)target timeoutNS:(uint64_t)timeoutNS
{
    pthread_mutex_lock(&_mutex);
    const uint64_t startNs = phx_mono_ns_res();
    while (_generation < target) {
        const uint64_t elapsed = phx_mono_ns_res() - startNs;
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
 * PhxMTLHeap (coalescing free-list + lazy 16 MiB slot backing + reclamation)
 * ========================================================================== */
namespace {

constexpr NSUInteger kPhxHeapMaxPlacement = 1024ULL << 20; /* 1 GiB */
constexpr NSUInteger kPhxHeapMaxAutomatic = 2048ULL << 20; /* 2 GiB */
constexpr NSUInteger kPhxHeapLazySlotSize = 16ULL << 20;   /* 16 MiB */

bool phx_heap_grow_free(PhxMTLHeap *h)
{
    if (h->_freeCount < h->_freeCap) {
        return true;
    }
    const uint32_t newCap = h->_freeCap ? (h->_freeCap * 2u) : 16u;
    if (newCap < h->_freeCap) {
        return false;
    }
    auto *nb = static_cast<PhxHeapRange *>(
        realloc(h->_freeRanges, static_cast<size_t>(newCap) * sizeof(PhxHeapRange)));
    if (!nb) {
        return false;
    }
    h->_freeRanges = nb;
    h->_freeCap = newCap;
    return true;
}

bool phx_heap_grow_backings(PhxMTLHeap *h)
{
    if (h->_backingCount < h->_backingCap) {
        return true;
    }
    const uint32_t newCap = h->_backingCap ? (h->_backingCap * 2u) : 8u;
    if (newCap < h->_backingCap) {
        return false;
    }
    auto *nb = static_cast<PhxHeapBacking *>(
        realloc(h->_backings, static_cast<size_t>(newCap) * sizeof(PhxHeapBacking)));
    if (!nb) {
        return false;
    }
    h->_backings = nb;
    h->_backingCap = newCap;
    return true;
}

void phx_heap_free_locked(PhxMTLHeap *h, NSUInteger off, NSUInteger sz)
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
                static_cast<size_t>(h->_freeCount - i - 1u) * sizeof(PhxHeapRange));
        --h->_freeCount;
    } else if (mergePrev) {
        h->_freeRanges[i - 1u].len += sz;
    } else if (mergeNext) {
        h->_freeRanges[i].off = off;
        h->_freeRanges[i].len += sz;
    } else {
        if (!phx_heap_grow_free(h)) {
            return;
        }
        memmove(&h->_freeRanges[i + 1u], &h->_freeRanges[i],
                static_cast<size_t>(h->_freeCount - i) * sizeof(PhxHeapRange));
        h->_freeRanges[i] = PhxHeapRange{ off, sz };
        ++h->_freeCount;
    }
    h->_usedSize = (h->_usedSize >= sz) ? (h->_usedSize - sz) : 0u;
}

bool phx_heap_alloc_locked(PhxMTLHeap *h,
                           NSUInteger size,
                           NSUInteger align,
                           NSUInteger *outOff,
                           phx_bo_t **outBo,
                           NSUInteger *outBoOff,
                           BOOL *outOwnsBo)
{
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
        if (!phx_heap_grow_free(h)) {
            return false;
        }
        memmove(&h->_freeRanges[bestIdx + 1u], &h->_freeRanges[bestIdx],
                static_cast<size_t>(h->_freeCount - bestIdx) * sizeof(PhxHeapRange));
        h->_freeRanges[bestIdx].len = lo;
        h->_freeRanges[bestIdx + 1u] = PhxHeapRange{ bestOff + size, hi };
        ++h->_freeCount;
    } else if (lo > 0u) {
        h->_freeRanges[bestIdx].len = lo;
    } else if (hi > 0u) {
        h->_freeRanges[bestIdx].off = bestOff + size;
        h->_freeRanges[bestIdx].len = hi;
    } else {
        memmove(&h->_freeRanges[bestIdx], &h->_freeRanges[bestIdx + 1u],
                static_cast<size_t>(h->_freeCount - bestIdx - 1u) * sizeof(PhxHeapRange));
        --h->_freeCount;
    }
    h->_usedSize += size;

    /* Resolve lazy slot backing BO or fall back to standalone BO. */
    phx_bo_t *resBo = nullptr;
    NSUInteger resBoOff = 0u;
    BOOL resOwns = NO;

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
            if (same && own > 0u && own <= h->_backingCount) {
                const PhxHeapBacking &bk = h->_backings[own - 1u];
                resBo = bk.bo;
                resBoOff = bestOff - bk.base;
                resOwns = NO;
            } else if (same && own == 0u && phx_heap_grow_backings(h)) {
                const NSUInteger base = static_cast<NSUInteger>(s0) * h->_slotBytes;
                const NSUInteger rawEnd = static_cast<NSUInteger>(s1 + 1u) * h->_slotBytes;
                const NSUInteger end = (rawEnd < h->_size) ? rawEnd : h->_size;
                const uint64_t span = static_cast<uint64_t>(end - base);
                phx_bo_t *slotBo = nullptr;
                if (phx_alloc_mtl_bo(h->_device->_dev, span, 65536ull,
                                     h->_storageMode, 0u, &slotBo) == 0 && slotBo) {
                    h->_backings[h->_backingCount++] = PhxHeapBacking{ slotBo, base };
                    for (uint32_t s = s0; s <= s1; ++s) {
                        h->_slotOwner[s] = h->_backingCount;
                    }
                    h->_allocatedBytes += static_cast<NSUInteger>(slotBo->size);
                    resBo = slotBo;
                    resBoOff = bestOff - base;
                    resOwns = NO;
                }
            }
        }
    }

    if (!resBo) {
        if (size > UINT64_MAX - 4095ull) {
            phx_heap_free_locked(h, bestOff, size);
            return false;
        }
        const uint64_t fbSize = (static_cast<uint64_t>(size) + 4095ull) & ~4095ull;
        const uint64_t fbAlign = (a > 4096u) ? static_cast<uint64_t>(a) : 4096ull;
        phx_bo_t *fbBo = nullptr;
        if (phx_alloc_mtl_bo(h->_device->_dev, fbSize, fbAlign,
                             h->_storageMode, 0u, &fbBo) != 0 || !fbBo) {
            phx_heap_free_locked(h, bestOff, size);
            return false;
        }
        resBo = fbBo;
        resBoOff = 0u;
        resOwns = YES;
    }

    *outOff = bestOff;
    *outBo = resBo;
    *outBoOff = resBoOff;
    *outOwnsBo = resOwns;
    return true;
}

} /* namespace */

@implementation PhxMTLHeap

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLHeapDescriptor *)desc
{
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !device->_dev || !desc || desc.size == 0u) {
        return nil;
    }
    const NSUInteger maxSz = (desc.type == MTLHeapTypePlacement)
                                 ? kPhxHeapMaxPlacement
                                 : kPhxHeapMaxAutomatic;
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
        const int rc = phx_alloc_mtl_bo(device->_dev,
                                        static_cast<uint64_t>(alignedSz),
                                        65536ull,
                                        effMode,
                                        0u,
                                        &_bo);
        if (rc != 0 || !_bo || (effMode != MTLStorageModePrivate && !_bo->cpu_ptr)) {
            if (_bo) {
                phx_bo_free(device->_dev, _bo);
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
            _sparseTotalTiles = static_cast<uint32_t>(_size / PHX_SPARSE_TILE_BYTES);
            const size_t bmBytes = (_sparseTotalTiles + 7u) / 8u;
            _sparseTileBitmap = static_cast<uint8_t *>(calloc(bmBytes ? bmBytes : 1u, 1u));
            if (!_sparseTileBitmap || _sparseTotalTiles == 0u) {
                free(_sparseTileBitmap);
                _sparseTileBitmap = nullptr;
                phx_bo_free(device->_dev, _bo);
                _bo = nullptr;
                pthread_mutex_destroy(&_lock);
                _lockInit = false;
                return nil;
            }
        }
    } else {
        _bo = nullptr;
        _allocatedBytes = 0u;
        _freeRanges = static_cast<PhxHeapRange *>(calloc(16u, sizeof(PhxHeapRange)));
        if (!_freeRanges) {
            pthread_mutex_destroy(&_lock);
            _lockInit = false;
            return nil;
        }
        _freeCap = 16u;
        _freeCount = 1u;
        _freeRanges[0] = PhxHeapRange{ 0u, _size };

        _slotBytes = (_size <= kPhxHeapLazySlotSize) ? _size : kPhxHeapLazySlotSize;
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
    if (_bo) {
        phx_bo_free(_device ? _device->_dev : nullptr, _bo);
        _bo = nullptr;
    }
    if (_backings) {
        for (uint32_t k = 0u; k < _backingCount; ++k) {
            if (_backings[k].bo) {
                phx_bo_free(_device ? _device->_dev : nullptr, _backings[k].bo);
            }
        }
        free(_backings);
        _backings = nullptr;
        _backingCount = 0u;
        _backingCap = 0u;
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

- (void)phxFreeRange:(NSUInteger)offset size:(NSUInteger)size
{
    if (size == 0u || _heapType != MTLHeapTypeAutomatic) {
        return;
    }
    pthread_mutex_lock(&_lock);
    phx_heap_free_locked(self, offset, size);
    pthread_mutex_unlock(&_lock);
}

- (uint32_t)phxAllocSparseTile
{
    if (_heapType != MTLHeapTypeSparse || !_sparseTileBitmap || !_lockInit) {
        return UINT32_MAX;
    }
    pthread_mutex_lock(&_lock);
    uint32_t found = UINT32_MAX;
    for (uint32_t ti = 0u; ti < _sparseTotalTiles; ++ti) {
        if ((_sparseTileBitmap[ti >> 3] & (1u << (ti & 7u))) == 0u) {
            _sparseTileBitmap[ti >> 3] |= static_cast<uint8_t>(1u << (ti & 7u));
            _usedSize += static_cast<NSUInteger>(PHX_SPARSE_TILE_BYTES);
            found = ti;
            break;
        }
    }
    pthread_mutex_unlock(&_lock);
    return found;
}

- (void)phxFreeSparseTile:(uint32_t)tileIdx
{
    if (_heapType != MTLHeapTypeSparse || !_sparseTileBitmap || !_lockInit ||
        tileIdx >= _sparseTotalTiles) {
        return;
    }
    pthread_mutex_lock(&_lock);
    const uint8_t bit = static_cast<uint8_t>(1u << (tileIdx & 7u));
    if ((_sparseTileBitmap[tileIdx >> 3] & bit) != 0u) {
        _sparseTileBitmap[tileIdx >> 3] &= static_cast<uint8_t>(~bit);
        if (_usedSize >= static_cast<NSUInteger>(PHX_SPARSE_TILE_BYTES)) {
            _usedSize -= static_cast<NSUInteger>(PHX_SPARSE_TILE_BYTES);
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
        return _size;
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
    @synchronized(self) {
        MTLPurgeableState prev = _purgeableState;
        if (state != MTLPurgeableStateKeepCurrent) {
            _purgeableState = state;
        }
        return prev;
    }
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                             options:(MTLResourceOptions)options
{
    if (length == 0u || length > _size || _heapType != MTLHeapTypeAutomatic) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newBuffer: nil (len=%lu heapSize=%lu type=%lu opts=0x%lx)",
                         (unsigned long)length, (unsigned long)_size,
                         (unsigned long)_heapType, (unsigned long)options);
        }
        return nil;
    }
    const NSUInteger align = 256u;
    if (length > NSUIntegerMax - (align - 1u)) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newBuffer: nil (align overflow len=%lu)", (unsigned long)length);
        }
        return nil;
    }
    const NSUInteger charge = (length + align - 1u) & ~(align - 1u);
    NSUInteger off = 0u;
    phx_bo_t *bo = nullptr;
    NSUInteger boOff = 0u;
    BOOL ownsBo = NO;
    pthread_mutex_lock(&_lock);
    const bool ok = phx_heap_alloc_locked(self, charge, align, &off, &bo, &boOff, &ownsBo);
    pthread_mutex_unlock(&_lock);
    if (!ok || !bo) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newBuffer: nil (alloc failed len=%lu charge=%lu heapSize=%lu used=%lu)",
                         (unsigned long)length, (unsigned long)charge,
                         (unsigned long)_size, (unsigned long)_usedSize);
        }
        return nil;
    }
    PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithHeap:self
                                                heapOffset:off
                                                        bo:bo
                                                  boOffset:boOff
                                                 allocSize:charge
                                                    ownsBo:ownsBo
                                                    length:length
                                                   options:options];
    if (!buf) {
        [self phxFreeRange:off size:charge];
        if (ownsBo) {
            phx_bo_free(_device ? _device->_dev : nullptr, bo);
        }
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newBuffer: nil (init failed len=%lu)", (unsigned long)length);
        }
        return nil;
    }
    return buf;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                             options:(MTLResourceOptions)options
                              offset:(NSUInteger)offset
{
    if (_heapType != MTLHeapTypePlacement || !_bo || length == 0u || (offset & 255u) != 0u ||
        offset > _size || length > _size - offset) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newBuffer(offset): nil (len=%lu off=%lu heapSize=%lu type=%lu bo=%p)",
                         (unsigned long)length, (unsigned long)offset,
                         (unsigned long)_size, (unsigned long)_heapType,
                         (const void *)_bo);
        }
        return nil;
    }
    pthread_mutex_lock(&_lock);
    if (offset + length > _usedSize) {
        _usedSize = offset + length;
    }
    pthread_mutex_unlock(&_lock);
    return [[PhxMTLBuffer alloc] initWithHeap:self
                                   heapOffset:offset
                                           bo:_bo
                                     boOffset:offset
                                    allocSize:0u
                                       ownsBo:NO
                                       length:length
                                      options:options];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
    if (!descriptor) {
        return nil;
    }
    if (_heapType == MTLHeapTypeSparse) {
        return [[PhxMTLTexture alloc] initSparseWithHeap:self descriptor:descriptor];
    }
    if (_heapType != MTLHeapTypeAutomatic) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newTexture: nil (desc=%p type=%lu)",
                         (__bridge const void *)descriptor, (unsigned long)_heapType);
        }
        return nil;
    }
    const MTLSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:descriptor];
    if (sa.size == 0u || sa.align == 0u || (sa.align & (sa.align - 1u)) != 0u) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newTexture: nil (sizeAndAlign=0 fmt=%lu type=%lu %lux%lux%lu mip=%lu arr=%lu samp=%lu)",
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
    phx_bo_t *bo = nullptr;
    NSUInteger boOff = 0u;
    BOOL ownsBo = NO;
    pthread_mutex_lock(&_lock);
    const bool ok = phx_heap_alloc_locked(self, sa.size, sa.align, &off, &bo, &boOff, &ownsBo);
    pthread_mutex_unlock(&_lock);
    if (!ok || !bo) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newTexture: nil (alloc failed sa=%lu align=%lu heapSize=%lu used=%lu)",
                         (unsigned long)sa.size, (unsigned long)sa.align,
                         (unsigned long)_size, (unsigned long)_usedSize);
        }
        return nil;
    }
    PhxMTLTexture *tex = [[PhxMTLTexture alloc] initWithHeap:self
                                                  heapOffset:off
                                                          bo:bo
                                                    boOffset:boOff
                                                   allocSize:sa.size
                                                      ownsBo:ownsBo
                                                  descriptor:descriptor];
    if (!tex) {
        [self phxFreeRange:off size:sa.size];
        if (ownsBo) {
            phx_bo_free(_device ? _device->_dev : nullptr, bo);
        }
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newTexture: nil (init failed fmt=%lu %lux%lu)",
                         (unsigned long)descriptor.pixelFormat,
                         (unsigned long)descriptor.width,
                         (unsigned long)descriptor.height);
        }
        return nil;
    }
    return tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
{
    if (_heapType != MTLHeapTypePlacement || !_bo || !descriptor) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newTexture(offset): nil (desc=%p type=%lu bo=%p off=%lu)",
                         (__bridge const void *)descriptor, (unsigned long)_heapType,
                         (const void *)_bo, (unsigned long)offset);
        }
        return nil;
    }
    const MTLSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:descriptor];
    if (sa.size == 0u || sa.align == 0u || (offset % sa.align) != 0u ||
        offset > _size || sa.size > _size - offset) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("heap.newTexture(offset): nil (fmt=%lu type=%lu %lux%lu sa=%lu align=%lu off=%lu heapSize=%lu)",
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
    if (offset + sa.size > _usedSize) {
        _usedSize = offset + sa.size;
    }
    pthread_mutex_unlock(&_lock);
    return [[PhxMTLTexture alloc] initWithHeap:self
                                    heapOffset:offset
                                            bo:_bo
                                      boOffset:offset
                                     allocSize:0u
                                        ownsBo:NO
                                    descriptor:descriptor];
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
    phx_bo_t *bo = nullptr;
    NSUInteger boOff = 0u;
    BOOL ownsBo = NO;
    pthread_mutex_lock(&_lock);
    const bool ok = phx_heap_alloc_locked(self, charge, align, &off, &bo, &boOff, &ownsBo);
    pthread_mutex_unlock(&_lock);
    if (!ok || !bo) return nil;
    PhxMTLAccelerationStructure *as =
        [[PhxMTLAccelerationStructure alloc] initWithHeap:self
                                               heapOffset:off
                                                       bo:bo
                                                 boOffset:boOff
                                                allocSize:charge
                                                   ownsBo:ownsBo
                                                     size:size];
    if (!as) {
        [self phxFreeRange:off size:charge];
        if (ownsBo) phx_bo_free(_device ? _device->_dev : nullptr, bo);
        return nil;
    }
    return as;
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    const MTLAccelerationStructureSizes sz = phx_rt_calc_sizes(descriptor);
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
    if (offset + size > _usedSize) _usedSize = offset + size;
    pthread_mutex_unlock(&_lock);
    return [[PhxMTLAccelerationStructure alloc] initWithHeap:self
                                                  heapOffset:offset
                                                          bo:_bo
                                                    boOffset:offset
                                                   allocSize:0u
                                                      ownsBo:NO
                                                        size:size];
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
                                                                         offset:(NSUInteger)offset
{
    const MTLAccelerationStructureSizes sz = phx_rt_calc_sizes(descriptor);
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
 * PhxMTLIndirectCommandBuffer / PhxMTLIndirectRenderCommand / ComputeCommand
 * (M9A — Unified CPU + GPU-Driven Indirect Command Buffers)
 * ========================================================================== */
static inline uint64_t phx_icb_buf_va(PhxMTLBuffer *buf, NSUInteger offset)
{
    if (!buf || !buf->_bo || offset >= buf->_length) return 0ull;
    return phx_va_canonical(buf->_bo->gpu_va +
                            static_cast<uint64_t>(buf->_boOffset) +
                            static_cast<uint64_t>(offset));
}

static inline uint32_t phx_icb_buf_rem32(PhxMTLBuffer *buf, NSUInteger offset)
{
    if (!buf || offset >= buf->_length) return 0u;
    const uint64_t rem = static_cast<uint64_t>(buf->_length - offset);
    return (rem > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(rem);
}

@implementation PhxMTLIndirectCommandBuffer

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLIndirectCommandBufferDescriptor *)desc
               maxCommandCount:(NSUInteger)maxCount
                       options:(MTLResourceOptions)options
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev || !desc || maxCount == 0u || maxCount > PHX_ICB_MAX_COMMANDS) {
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

    const uint64_t totalBytes = static_cast<uint64_t>(PHX_ICB_HEADER_BYTES) +
                                static_cast<uint64_t>(maxCount) * static_cast<uint64_t>(PHX_ICB_SLOT_SIZE);
    phx_bo_t *bo = nullptr;
    /* Back with host-coherent GTT + CPU map on Phoenix UMA so GPU-encoded slots
     * (even when caller requests StorageModePrivate) are directly readable after fence. */
    int rc = phx_alloc_mtl_bo_for_device(device,
                                         totalBytes,
                                         4096ull,
                                         MTLStorageModeShared,
                                         0u,
                                         /*needZero=*/true,
                                         &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) phx_bo_free(device->_dev, bo);
        return nil;
    }

    phx_icb_header_t *hdr = static_cast<phx_icb_header_t *>(bo->cpu_ptr);
    hdr->max_cmds = static_cast<uint32_t>(maxCount);
    hdr->command_types = static_cast<uint32_t>(ctype);
    hdr->magic = PHX_ICB_MAGIC;

    _device = device;
    _slotBo = bo;
    _resId = [device phxAllocResId];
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
        [_device phxRecycleOrFreeBo:_slotBo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _slotBo = nullptr;
    }
}

- (phx_icb_slot_t *)phxSlotAtIndex:(NSUInteger)index
{
    if (!_slotBo || !_slotBo->cpu_ptr || index >= _size) return nullptr;
    uint8_t *base = static_cast<uint8_t *>(_slotBo->cpu_ptr) + PHX_ICB_HEADER_BYTES;
    return reinterpret_cast<phx_icb_slot_t *>(base + index * static_cast<NSUInteger>(PHX_ICB_SLOT_SIZE));
}

- (NSUInteger)size { return _size; }

- (MTLResourceID)gpuResourceID
{
    const uint64_t va = _slotBo ? phx_va_canonical(_slotBo->gpu_va) : 0ull;
    return MTLResourceID{ va };
}

- (uint64_t)gpuHandle { return [self gpuResourceID]._impl; }

- (void)resetWithRange:(NSRange)range
{
    if (!_slotBo || !_slotBo->cpu_ptr || range.location >= _size || range.length == 0u) return;
    const NSUInteger end = (range.length > _size - range.location)
                               ? _size
                               : (range.location + range.length);
    uint8_t *base = static_cast<uint8_t *>(_slotBo->cpu_ptr) + PHX_ICB_HEADER_BYTES;
    memset(base + range.location * static_cast<NSUInteger>(PHX_ICB_SLOT_SIZE),
           0,
           (end - range.location) * static_cast<NSUInteger>(PHX_ICB_SLOT_SIZE));
}

- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)commandIndex
{
    if (commandIndex >= _size) return nil;
    return [[PhxMTLIndirectRenderCommand alloc] initWithICB:self index:commandIndex];
}

- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)commandIndex
{
    if (commandIndex >= _size) return nil;
    return [[PhxMTLIndirectComputeCommand alloc] initWithICB:self index:commandIndex];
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

@implementation PhxMTLIndirectRenderCommand

- (instancetype)initWithICB:(PhxMTLIndirectCommandBuffer *)icb index:(NSUInteger)index
{
    self = [super init];
    if (!self) return nil;
    _icb = icb;
    _index = index;
    return self;
}

- (void)reset
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (s) memset(s, 0, sizeof(*s));
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    if (pipelineState) {
        s->pso_id = [pipelineState gpuResourceID]._impl;
        s->flags |= PHX_ICB_FLAG_HAS_PSO;
    } else {
        s->pso_id = 0ull;
        s->flags &= ~PHX_ICB_FLAG_HAS_PSO;
    }
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s || index >= PHX_ICB_MAX_BUFS) return;
    if (buffer && [buffer isKindOfClass:[PhxMTLBuffer class]]) {
        PhxMTLBuffer *b = static_cast<PhxMTLBuffer *>(buffer);
        const uint64_t va = phx_icb_buf_va(b, offset);
        const uint32_t rem = phx_icb_buf_rem32(b, offset);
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s || index >= PHX_ICB_MAX_BUFS) return;
    if (stride != MTLAttributeStrideStatic && stride <= UINT32_MAX) {
        s->buf_stride[index] = static_cast<uint32_t>(stride);
        s->stride_mask |= (1u << index);
    } else {
        s->buf_stride[index] = PHX_ICB_STRIDE_UNSET;
        s->stride_mask &= ~(1u << index);
    }
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s || index >= PHX_ICB_MAX_BUFS) return;
    if (buffer && [buffer isKindOfClass:[PhxMTLBuffer class]]) {
        PhxMTLBuffer *b = static_cast<PhxMTLBuffer *>(buffer);
        const uint64_t va = phx_icb_buf_va(b, offset);
        const uint32_t rem = phx_icb_buf_rem32(b, offset);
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->cmd_type = PHX_ICB_CMD_DRAW;
    s->prim_type = static_cast<uint32_t>(primitiveType);
    s->count_or_gx = static_cast<uint32_t>(vertexCount);
    s->start_or_gy = static_cast<uint32_t>(vertexStart);
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->index_buf_va = 0ull;
    s->index_max_count = 0u;
    s->flags &= ~PHX_ICB_FLAG_INDEX_U32;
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    PhxMTLBuffer *ib = [indexBuffer isKindOfClass:[PhxMTLBuffer class]]
                           ? static_cast<PhxMTLBuffer *>(indexBuffer)
                           : nil;
    const bool isU32 = (indexType == MTLIndexTypeUInt32);
    const uint64_t idxSz = isU32 ? 4ull : 2ull;
    s->cmd_type = PHX_ICB_CMD_DRAW_INDEXED;
    s->prim_type = static_cast<uint32_t>(primitiveType);
    s->count_or_gx = static_cast<uint32_t>(indexCount);
    s->start_or_gy = static_cast<uint32_t>(static_cast<int32_t>(baseVertex));
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->index_buf_va = phx_icb_buf_va(ib, indexBufferOffset);
    if (ib && indexBufferOffset <= ib->_length) {
        const uint64_t mc = (static_cast<uint64_t>(ib->_length) - indexBufferOffset) / idxSz;
        s->index_max_count = (mc > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(mc);
    } else {
        s->index_max_count = 0u;
    }
    if (isU32) s->flags |= PHX_ICB_FLAG_INDEX_U32;
    else       s->flags &= ~PHX_ICB_FLAG_INDEX_U32;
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    PhxMTLBuffer *tfb = [buffer isKindOfClass:[PhxMTLBuffer class]] ? static_cast<PhxMTLBuffer *>(buffer) : nil;
    PhxMTLBuffer *pib = [patchIndexBuffer isKindOfClass:[PhxMTLBuffer class]] ? static_cast<PhxMTLBuffer *>(patchIndexBuffer) : nil;
    s->cmd_type = PHX_ICB_CMD_DRAW_PATCHES;
    s->prim_type = static_cast<uint32_t>(numberOfPatchControlPoints);
    s->count_or_gx = static_cast<uint32_t>(patchCount);
    s->start_or_gy = static_cast<uint32_t>(patchStart);
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->extra_a = static_cast<uint32_t>(instanceStride);
    s->extra_va = phx_icb_buf_va(tfb, offset);
    s->index_buf_va = phx_icb_buf_va(pib, patchIndexBufferOffset);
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    PhxMTLBuffer *tfb = [buffer isKindOfClass:[PhxMTLBuffer class]] ? static_cast<PhxMTLBuffer *>(buffer) : nil;
    PhxMTLBuffer *cpib = [controlPointIndexBuffer isKindOfClass:[PhxMTLBuffer class]] ? static_cast<PhxMTLBuffer *>(controlPointIndexBuffer) : nil;
    (void)patchIndexBuffer; (void)patchIndexBufferOffset;
    s->cmd_type = PHX_ICB_CMD_DRAW_IDX_PATCHES;
    s->prim_type = static_cast<uint32_t>(numberOfPatchControlPoints);
    s->count_or_gx = static_cast<uint32_t>(patchCount);
    s->start_or_gy = static_cast<uint32_t>(patchStart);
    s->inst_or_gz = static_cast<uint32_t>(instanceCount);
    s->base_inst_or_tx = static_cast<uint32_t>(baseInstance);
    s->extra_a = static_cast<uint32_t>(instanceStride);
    s->extra_va = phx_icb_buf_va(tfb, offset);
    s->index_buf_va = phx_icb_buf_va(cpib, controlPointIndexBufferOffset);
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    (void)threadsPerObjectThreadgroup;
    s->cmd_type = PHX_ICB_CMD_DRAW_MESH_TG;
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    (void)threadsPerObjectThreadgroup;
    s->cmd_type = PHX_ICB_CMD_DRAW_MESH_TH;
    s->count_or_gx = static_cast<uint32_t>(threadsPerGrid.width);
    s->start_or_gy = static_cast<uint32_t>(threadsPerGrid.height);
    s->inst_or_gz = static_cast<uint32_t>(threadsPerGrid.depth);
    s->base_inst_or_tx = static_cast<uint32_t>(threadsPerMeshThreadgroup.width);
    s->ty = static_cast<uint32_t>(threadsPerMeshThreadgroup.height);
    s->tz = static_cast<uint32_t>(threadsPerMeshThreadgroup.depth);
}

- (void)setBarrier
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (s) s->flags |= PHX_ICB_FLAG_BARRIER;
}

- (void)clearBarrier
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (s) s->flags &= ~PHX_ICB_FLAG_BARRIER;
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    if (depthStencilState && [depthStencilState isKindOfClass:[PhxMTLDepthStencilState class]]) {
        s->dss_id = static_cast<PhxMTLDepthStencilState *>(depthStencilState)->_gpuHandle;
        s->flags |= PHX_ICB_FLAG_HAS_DSS;
    } else {
        s->dss_id = 0ull;
        s->flags &= ~PHX_ICB_FLAG_HAS_DSS;
    }
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->depth_bias = depthBias;
    s->depth_bias_slope = slopeScale;
    s->depth_bias_clamp = clamp;
    s->flags |= PHX_ICB_FLAG_HAS_DEPTH_BIAS;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->depth_clip_mode = static_cast<uint32_t>(depthClipMode);
    s->flags |= PHX_ICB_FLAG_HAS_DEPTH_CLIP;
}

- (void)setCullMode:(MTLCullMode)cullMode
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->cull_mode = static_cast<uint32_t>(cullMode);
    s->flags |= PHX_ICB_FLAG_HAS_CULL;
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->front_winding = static_cast<uint32_t>(frontFacingWinding);
    s->flags |= PHX_ICB_FLAG_HAS_WINDING;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->fill_mode = static_cast<uint32_t>(fillMode);
    s->flags |= PHX_ICB_FLAG_HAS_FILL;
}

@end

@implementation PhxMTLIndirectComputeCommand

- (instancetype)initWithICB:(PhxMTLIndirectCommandBuffer *)icb index:(NSUInteger)index
{
    self = [super init];
    if (!self) return nil;
    _icb = icb;
    _index = index;
    return self;
}

- (void)reset
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (s) memset(s, 0, sizeof(*s));
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipelineState
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    if (pipelineState) {
        s->pso_id = [pipelineState gpuResourceID]._impl;
        s->flags |= PHX_ICB_FLAG_HAS_PSO;
    } else {
        s->pso_id = 0ull;
        s->flags &= ~PHX_ICB_FLAG_HAS_PSO;
    }
}

- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s || index >= PHX_ICB_MAX_BUFS) return;
    if (buffer && [buffer isKindOfClass:[PhxMTLBuffer class]]) {
        PhxMTLBuffer *b = static_cast<PhxMTLBuffer *>(buffer);
        const uint64_t va = phx_icb_buf_va(b, offset);
        const uint32_t rem = phx_icb_buf_rem32(b, offset);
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s || index >= PHX_ICB_MAX_BUFS) return;
    if (stride != MTLAttributeStrideStatic && stride <= UINT32_MAX) {
        s->buf_stride[index] = static_cast<uint32_t>(stride);
        s->stride_mask |= (1u << index);
    } else {
        s->buf_stride[index] = PHX_ICB_STRIDE_UNSET;
        s->stride_mask &= ~(1u << index);
    }
}

- (void)concurrentDispatchThreadgroups:(MTLSize)threadgroupsPerGrid
                 threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->cmd_type = PHX_ICB_CMD_DISPATCH_TG;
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
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->cmd_type = PHX_ICB_CMD_DISPATCH_THREADS;
    s->count_or_gx = static_cast<uint32_t>(threadsPerGrid.width);
    s->start_or_gy = static_cast<uint32_t>(threadsPerGrid.height);
    s->inst_or_gz = static_cast<uint32_t>(threadsPerGrid.depth);
    s->base_inst_or_tx = static_cast<uint32_t>(threadsPerThreadgroup.width);
    s->ty = static_cast<uint32_t>(threadsPerThreadgroup.height);
    s->tz = static_cast<uint32_t>(threadsPerThreadgroup.depth);
}

- (void)setBarrier
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (s) s->flags |= PHX_ICB_FLAG_BARRIER;
}

- (void)clearBarrier
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (s) s->flags &= ~PHX_ICB_FLAG_BARRIER;
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s || index >= PHX_ICB_MAX_TG_MEM) return;
    s->stage2.compute.tg_mem_len[index] = static_cast<uint32_t>(length);
    s->fs_or_tg_mask |= (1u << index);
}

- (void)setStageInRegion:(MTLRegion)region
{
    phx_icb_slot_t *s = [_icb phxSlotAtIndex:_index];
    if (!s) return;
    s->stage2.compute.stage_in_origin[0] = static_cast<uint32_t>(region.origin.x);
    s->stage2.compute.stage_in_origin[1] = static_cast<uint32_t>(region.origin.y);
    s->stage2.compute.stage_in_origin[2] = static_cast<uint32_t>(region.origin.z);
    s->stage2.compute.stage_in_size[0] = static_cast<uint32_t>(region.size.width);
    s->stage2.compute.stage_in_size[1] = static_cast<uint32_t>(region.size.height);
    s->stage2.compute.stage_in_size[2] = static_cast<uint32_t>(region.size.depth);
    s->flags |= PHX_ICB_FLAG_HAS_STAGE_IN;
}

@end

/* ==========================================================================
 * M9E: Hardware Ray Tracing Objects
 *   - phx_rt_calc_sizes
 *   - PhxMTLFunctionHandle
 *   - PhxMTLAccelerationStructure
 *   - PhxMTLIntersectionFunctionTable
 * ========================================================================== */
MTLAccelerationStructureSizes phx_rt_calc_sizes(MTLAccelerationStructureDescriptor *desc)
{
    MTLAccelerationStructureSizes out{};
    uint64_t leafCount = 0ull;
    uint64_t leafStride = PHX_BVH_TRI_BYTES;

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
            if (add > static_cast<uint64_t>(PHX_BVH_MAX_LEAVES) ||
                leafCount > static_cast<uint64_t>(PHX_BVH_MAX_LEAVES) - add) {
                leafCount = static_cast<uint64_t>(PHX_BVH_MAX_LEAVES);
                break;
            }
            leafCount += add;
        }
        leafStride = PHX_BVH_TRI_BYTES;
    } else if (desc && [desc isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        MTLInstanceAccelerationStructureDescriptor *id_desc =
            static_cast<MTLInstanceAccelerationStructureDescriptor *>(desc);
        leafCount = std::min<uint64_t>(static_cast<uint64_t>(id_desc.instanceCount),
                                       static_cast<uint64_t>(PHX_BVH_MAX_LEAVES));
        leafStride = PHX_BVH_INST_BYTES;
    } else if (desc && [desc isKindOfClass:[MTLIndirectInstanceAccelerationStructureDescriptor class]]) {
        MTLIndirectInstanceAccelerationStructureDescriptor *iid =
            static_cast<MTLIndirectInstanceAccelerationStructureDescriptor *>(desc);
        leafCount = std::min<uint64_t>(static_cast<uint64_t>(iid.maxInstanceCount),
                                       static_cast<uint64_t>(PHX_BVH_MAX_LEAVES));
        leafStride = PHX_BVH_INST_BYTES;
    }

    const uint32_t boxCount = phx_bvh4_box_count(static_cast<uint32_t>(leafCount));
    uint64_t asBytes = static_cast<uint64_t>(PHX_BVH_HEADER_BYTES) +
                       static_cast<uint64_t>(boxCount) * static_cast<uint64_t>(PHX_BVH_BOX32_BYTES) +
                       leafCount * leafStride;
    asBytes = (asBytes + 255ull) & ~255ull;
    if (asBytes < 4096ull) asBytes = 4096ull;

    uint64_t paddedN = (leafCount > 0ull) ? leafCount : 1ull;
    if (leafCount > 4ull && leafCount <= 16384ull) {
        uint64_t p2 = 1ull;
        while (p2 < leafCount) p2 <<= 1u;
        paddedN = p2;
    }
    const uint64_t pingBytes = ((paddedN * sizeof(PhxBvhBuildPrim)) + 63ull) & ~63ull;
    const uint64_t pongCount = (paddedN + 3ull) >> 2u;
    const uint64_t pongBytes = (((pongCount ? pongCount : 1ull) * sizeof(PhxBvhBuildPrim)) + 63ull) & ~63ull;
    uint64_t scratchBytes = 64ull + pingBytes + pongBytes + 256ull;
    scratchBytes = (scratchBytes + 255ull) & ~255ull;
    if (scratchBytes < 4096ull) scratchBytes = 4096ull;

    out.accelerationStructureSize = static_cast<NSUInteger>(asBytes);
    out.buildScratchBufferSize = static_cast<NSUInteger>(scratchBytes);
    out.refitScratchBufferSize = static_cast<NSUInteger>(scratchBytes);
    return out;
}

@implementation PhxMTLFunctionHandle

- (instancetype)initWithDevice:(PhxMTLDevice *)device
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

@implementation PhxMTLAccelerationStructure

- (instancetype)initWithDevice:(PhxMTLDevice *)device size:(NSUInteger)size
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev || size == 0u || size > [device maxBufferLength]) return nil;

    const uint64_t allocBytes = (static_cast<uint64_t>(size) + 4095ull) & ~4095ull;
    phx_bo_t *bo = nullptr;
    const int rc = phx_alloc_mtl_bo_for_device(device,
                                               allocBytes,
                                               4096ull,
                                               MTLStorageModeShared,
                                               0u,
                                               /*needZero=*/true,
                                               &bo);
    if (rc != 0 || !bo) {
        if (bo) phx_bo_free(device->_dev, bo);
        return nil;
    }
    if (bo->cpu_ptr) {
        PhxAccelStructHeader *hdr = static_cast<PhxAccelStructHeader *>(bo->cpu_ptr);
        hdr->magic = PHX_BVH_MAGIC;
        hdr->bvh_offset = PHX_BVH_HEADER_BYTES;
        hdr->root_node_id = PHX_BVH_INVALID_NODE;
        hdr->compacted_size = PHX_BVH_HEADER_BYTES;
    }
    _device = device;
    _bo = bo;
    _boOffset = 0u;
    _size = size;
    _ownsBo = YES;
    _resId = [device phxAllocResId];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (instancetype)initWithHeap:(PhxMTLHeap *)heap
                  heapOffset:(NSUInteger)heapOffset
                          bo:(phx_bo_t *)bo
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
    _resId = [_device phxAllocResId];
    _allocTimeoutGen = _device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (void)dealloc
{
    if (_heap) {
        if (_heapAllocSize > 0u) {
            [_heap phxFreeRange:_heapOffset size:_heapAllocSize];
        }
        if (_ownsBo && _bo && _device) {
            phx_bo_free(_device->_dev, _bo);
        }
        _bo = nullptr;
    } else if (_ownsBo && _bo && _device) {
        [_device phxRecycleOrFreeBo:_bo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _bo = nullptr;
    }
}

- (uint64_t)phxGpuVA
{
    if (!_bo) return 0ull;
    return phx_va_canonical(_bo->gpu_va + static_cast<uint64_t>(_boOffset));
}

- (NSUInteger)size { return _size; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{ [self phxGpuVA] }; }
- (uint64_t)gpuHandle { return [self phxGpuVA]; }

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

@implementation PhxMTLIntersectionFunctionTable

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLIntersectionFunctionTableDescriptor *)desc
{
    self = [super init];
    if (!self) return nil;
    if (!device || !device->_dev) return nil;

    const NSUInteger cnt = (desc && desc.functionCount > 0u) ? desc.functionCount : 1u;
    if (cnt > 65536u) return nil;
    const uint64_t bytes = ((16ull + static_cast<uint64_t>(cnt) * 4ull) + 4095ull) & ~4095ull;
    phx_bo_t *bo = nullptr;
    const int rc = phx_alloc_mtl_bo_for_device(device,
                                               bytes,
                                               4096ull,
                                               MTLStorageModeShared,
                                               0u,
                                               /*needZero=*/true,
                                               &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) phx_bo_free(device->_dev, bo);
        return nil;
    }
    uint32_t *hdr = static_cast<uint32_t *>(bo->cpu_ptr);
    hdr[0] = static_cast<uint32_t>(cnt);

    _device = device;
    _bo = bo;
    _functionCount = cnt;
    _resId = [device phxAllocResId];
    _allocTimeoutGen = device->_gpuTimeoutGen.load(std::memory_order_relaxed);
    _purgeableState = MTLPurgeableStateNonVolatile;
    return self;
}

- (void)dealloc
{
    if (_bo && _device) {
        [_device phxRecycleOrFreeBo:_bo storageMode:MTLStorageModeShared timeoutGen:_allocTimeoutGen];
        _bo = nullptr;
    }
}

- (uint64_t)phxGpuVA
{
    return _bo ? phx_va_canonical(_bo->gpu_va) : 0ull;
}

- (MTLResourceID)gpuResourceID { return MTLResourceID{ [self phxGpuVA] }; }
- (uint64_t)gpuHandle { return [self phxGpuVA]; }

- (void)setBuffer:(nullable id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    (void)buffer; (void)offset; (void)index;
}

- (void)setBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers
           offsets:(const NSUInteger [__nonnull])offsets
         withRange:(NSRange)range
{
    (void)buffers; (void)offsets; (void)range;
}

- (void)setFunction:(nullable id<MTLFunctionHandle>)function atIndex:(NSUInteger)index
{
    if (!_bo || !_bo->cpu_ptr || index >= _functionCount) return;
    uint32_t *entries = static_cast<uint32_t *>(_bo->cpu_ptr) + 4u;
    entries[index] = function ? 1u : 0u;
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
    uint32_t *entries = static_cast<uint32_t *>(_bo->cpu_ptr) + 4u;
    entries[index] = 1u;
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
    (void)functionTable; (void)bufferIndex;
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])functionTables
                 withBufferRange:(NSRange)bufferRange
{
    (void)functionTables; (void)bufferRange;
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

#pragma clang diagnostic pop
