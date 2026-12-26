/*
 * PhxMTLPipeline.mm — PhxMTLLibrary, PhxMTLFunction, PhxMTLComputePipelineState,
 *                     and PhxMTLRenderPipelineState implementations.
 *
 * ZERO Vulkan. ZERO RADV. ZERO libnvmtl_translate. ZERO libLLVM.
 */

#import "PhxMTLInternal.h"

#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"

extern void phx_resolve_entry_arg_fc_locations(
    const nm::air::AirModule &mod,
    nm::air::AirEntryPointMeta &entry,
    const std::unordered_map<uint32_t, nm::air::FuncConstBinding> &func_constants);

#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

struct PhxFuncConstEntry {
    uint32_t index;
    uint32_t offset;
    uint32_t size;
};

MTLFunctionType phx_stage_from_air(nm::air::AirStage stage)
{
    switch (stage) {
    case nm::air::AirStage::Vertex:   return MTLFunctionTypeVertex;
    case nm::air::AirStage::Fragment: return MTLFunctionTypeFragment;
    case nm::air::AirStage::Compute:  return MTLFunctionTypeKernel;
    case nm::air::AirStage::Visible:  return MTLFunctionTypeVisible;
    case nm::air::AirStage::Mesh:     return MTLFunctionTypeMesh;
    case nm::air::AirStage::Object:   return MTLFunctionTypeObject;
    default:                          return MTLFunctionTypeKernel;
    }
}

bool phx_stage_from_mtlb_type(uint8_t mtlb_type, MTLFunctionType &out_type)
{
    switch (mtlb_type) {
    case 0u: out_type = MTLFunctionTypeVertex;       return true;
    case 1u: out_type = MTLFunctionTypeFragment;     return true;
    case 2u: out_type = MTLFunctionTypeKernel;       return true;
    case 4u: out_type = MTLFunctionTypeVisible;      return true;
    case 6u: out_type = MTLFunctionTypeIntersection; return true;
    case 7u: out_type = MTLFunctionTypeMesh;         return true;
    case 8u: out_type = MTLFunctionTypeObject;       return true;
    default: return false;
    }
}

bool phx_read_nsuinteger_ivar(id obj, Ivar iv, NSUInteger *outVal)
{
    if (!obj || !iv || !outVal) return false;
    const ptrdiff_t off = ivar_getOffset(iv);
    const char *enc = ivar_getTypeEncoding(iv);
    const size_t instSz = class_getInstanceSize(object_getClass(obj));
    if (off < 0 || !enc || static_cast<size_t>(off) > instSz ||
        sizeof(*outVal) > instSz - static_cast<size_t>(off)) {
        return false;
    }
    /* Accept 64-bit unsigned/signed integer ObjC encodings on x86_64 LP64. */
    if (enc[0] != 'Q' && enc[0] != 'L' && enc[0] != 'q' && enc[0] != 'l') {
        return false;
    }
    const uint8_t *base = reinterpret_cast<const uint8_t *>((__bridge void *)obj);
    memcpy(outVal, base + off, sizeof(*outVal));
    return true;
}

bool phx_read_ptr_ivar(id obj, Ivar iv, const void **outPtr)
{
    if (!obj || !iv || !outPtr) return false;
    const ptrdiff_t off = ivar_getOffset(iv);
    const char *enc = ivar_getTypeEncoding(iv);
    const size_t instSz = class_getInstanceSize(object_getClass(obj));
    if (off < 0 || !enc || (enc[0] != '^' && enc[0] != '*') ||
        static_cast<size_t>(off) > instSz ||
        sizeof(*outPtr) > instSz - static_cast<size_t>(off)) {
        return false;
    }
    const uint8_t *base = reinterpret_cast<const uint8_t *>((__bridge void *)obj);
    memcpy(outPtr, base + off, sizeof(*outPtr));
    return true;
}

bool phx_fc_probe_readable(const void *ptr, size_t len)
{
    if (!ptr || len == 0u) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr > UINTPTR_MAX - len) return false;
    uint8_t byte = 0u;
    mach_vm_size_t got = 0u;
    if (mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(addr),
                               1u, reinterpret_cast<mach_vm_address_t>(&byte), &got) != KERN_SUCCESS ||
        got != 1u) {
        return false;
    }
    if (len > 1u) {
        if (mach_vm_read_overwrite(mach_task_self(),
                                   static_cast<mach_vm_address_t>(addr + len - 1u),
                                   1u, reinterpret_cast<mach_vm_address_t>(&byte), &got) != KERN_SUCCESS ||
            got != 1u) {
            return false;
        }
    }
    return true;
}

size_t phx_mtl_data_type_size(NSUInteger dt)
{
    switch (static_cast<MTLDataType>(dt)) {
    case MTLDataTypeBool:   case MTLDataTypeChar:   case MTLDataTypeUChar:   return 1u;
    case MTLDataTypeBool2:  case MTLDataTypeChar2:  case MTLDataTypeUChar2:  return 2u;
    case MTLDataTypeBool3:  case MTLDataTypeChar3:  case MTLDataTypeUChar3:  return 3u;
    case MTLDataTypeBool4:  case MTLDataTypeChar4:  case MTLDataTypeUChar4:  return 4u;
    case MTLDataTypeShort:  case MTLDataTypeUShort: case MTLDataTypeHalf:    return 2u;
    case MTLDataTypeShort2: case MTLDataTypeUShort2:case MTLDataTypeHalf2:   return 4u;
    case MTLDataTypeShort3: case MTLDataTypeUShort3:case MTLDataTypeHalf3:   return 6u;
    case MTLDataTypeShort4: case MTLDataTypeUShort4:case MTLDataTypeHalf4:   return 8u;
    case MTLDataTypeInt:    case MTLDataTypeUInt:   case MTLDataTypeFloat:   return 4u;
    case MTLDataTypeInt2:   case MTLDataTypeUInt2:  case MTLDataTypeFloat2:  return 8u;
    case MTLDataTypeInt3:   case MTLDataTypeUInt3:  case MTLDataTypeFloat3:  return 12u;
    case MTLDataTypeInt4:   case MTLDataTypeUInt4:  case MTLDataTypeFloat4:  return 16u;
    case MTLDataTypeLong:   case MTLDataTypeULong:                           return 8u;
    case MTLDataTypeLong2:  case MTLDataTypeULong2:                          return 16u;
    case MTLDataTypeLong3:  case MTLDataTypeULong3:                          return 24u;
    case MTLDataTypeLong4:  case MTLDataTypeULong4:                          return 32u;
    default:                                                                 return 0u;
    }
}

void phx_extract_named_fc_indices(NSData *mtlbData,
                                  const char *funcName,
                                  std::unordered_map<std::string, uint32_t> &outNameToIdx)
{
    if (!mtlbData || mtlbData.length == 0u || !funcName || funcName[0] == '\0') {
        return;
    }
    try {
        nm::air::MtlbArchive archive;
        std::string err;
        if (!nm::air::parse_mtlb(static_cast<const uint8_t *>(mtlbData.bytes),
                                 mtlbData.length,
                                 /*verify_sha256=*/false,
                                 archive,
                                 err)) {
            return;
        }
        const nm::air::MtlbFunctionEntry *mfn = archive.find_function(funcName);
        if (!mfn || !mfn->has_bitcode || !mfn->bitcode_ptr || mfn->bitcode_size == 0u) {
            return;
        }
        nm::air::AirModule mod;
        if (!nm::air::parse_air_bitcode(mfn->bitcode_ptr, mfn->bitcode_size, mod, err)) {
            return;
        }
        if (!nm::air::parse_air_metadata(mod, err)) {
            return;
        }
        for (const auto &fc : mod.func_constants) {
            if (!fc.user_name.empty()) {
                outNameToIdx[fc.user_name] = fc.index;
            }
        }
    } catch (...) {
        outNameToIdx.clear();
    }
}

bool phx_map_blend_factor(MTLBlendFactor f, uint8_t *out)
{
    /* Exact GFX11 CB_BLEND0_CONTROL renumbering (amdgfxregs.h:12740-12800). */
    switch (f) {
    case MTLBlendFactorZero:                     *out = GFX11_BLEND_ZERO; return true;
    case MTLBlendFactorOne:                      *out = GFX11_BLEND_ONE; return true;
    case MTLBlendFactorSourceColor:              *out = GFX11_BLEND_SRC_COLOR; return true;
    case MTLBlendFactorOneMinusSourceColor:      *out = GFX11_BLEND_INV_SRC_COLOR; return true;
    case MTLBlendFactorSourceAlpha:              *out = GFX11_BLEND_SRC_ALPHA; return true;
    case MTLBlendFactorOneMinusSourceAlpha:      *out = GFX11_BLEND_INV_SRC_ALPHA; return true;
    case MTLBlendFactorDestinationColor:         *out = GFX11_BLEND_DST_COLOR; return true;
    case MTLBlendFactorOneMinusDestinationColor: *out = GFX11_BLEND_INV_DST_COLOR; return true;
    case MTLBlendFactorDestinationAlpha:         *out = GFX11_BLEND_DST_ALPHA; return true;
    case MTLBlendFactorOneMinusDestinationAlpha: *out = GFX11_BLEND_INV_DST_ALPHA; return true;
    case MTLBlendFactorSourceAlphaSaturated:     *out = GFX11_BLEND_SRC_ALPHA_SAT; return true;
    case MTLBlendFactorBlendColor:               *out = GFX11_BLEND_CONSTANT_COLOR; return true;
    case MTLBlendFactorOneMinusBlendColor:       *out = GFX11_BLEND_INV_CONSTANT_COLOR; return true;
    case MTLBlendFactorBlendAlpha:               *out = GFX11_BLEND_CONSTANT_ALPHA; return true;
    case MTLBlendFactorOneMinusBlendAlpha:       *out = GFX11_BLEND_INV_CONSTANT_ALPHA; return true;
    case MTLBlendFactorSource1Color:             *out = GFX11_BLEND_SRC1_COLOR; return true;
    case MTLBlendFactorOneMinusSource1Color:     *out = GFX11_BLEND_INV_SRC1_COLOR; return true;
    case MTLBlendFactorSource1Alpha:             *out = GFX11_BLEND_SRC1_ALPHA; return true;
    case MTLBlendFactorOneMinusSource1Alpha:     *out = GFX11_BLEND_INV_SRC1_ALPHA; return true;
    default: return false;
    }
}

bool phx_map_blend_op(MTLBlendOperation op, uint8_t *out)
{
    switch (op) {
    case MTLBlendOperationAdd:             *out = GFX11_COMB_ADD; return true;
    case MTLBlendOperationSubtract:        *out = GFX11_COMB_SUB; return true;
    case MTLBlendOperationReverseSubtract: *out = GFX11_COMB_REVSUB; return true;
    case MTLBlendOperationMin:             *out = GFX11_COMB_MIN; return true;
    case MTLBlendOperationMax:             *out = GFX11_COMB_MAX; return true;
    default: return false;
    }
}

bool phx_map_vertex_format(MTLVertexFormat fmt, phx_vertex_format_t *out)
{
    switch (fmt) {
    case MTLVertexFormatFloat:            *out = PHX_VTX_FMT_FLOAT; return true;
    case MTLVertexFormatFloat2:           *out = PHX_VTX_FMT_FLOAT2; return true;
    case MTLVertexFormatFloat3:           *out = PHX_VTX_FMT_FLOAT3; return true;
    case MTLVertexFormatFloat4:           *out = PHX_VTX_FMT_FLOAT4; return true;
    case MTLVertexFormatHalf:             *out = PHX_VTX_FMT_HALF; return true;
    case MTLVertexFormatHalf2:            *out = PHX_VTX_FMT_HALF2; return true;
    case MTLVertexFormatHalf3:            *out = PHX_VTX_FMT_HALF3; return true;
    case MTLVertexFormatHalf4:            *out = PHX_VTX_FMT_HALF4; return true;
    case MTLVertexFormatUInt:             *out = PHX_VTX_FMT_UINT; return true;
    case MTLVertexFormatUInt2:            *out = PHX_VTX_FMT_UINT2; return true;
    case MTLVertexFormatUInt3:            *out = PHX_VTX_FMT_UINT3; return true;
    case MTLVertexFormatUInt4:            *out = PHX_VTX_FMT_UINT4; return true;
    case MTLVertexFormatInt:              *out = PHX_VTX_FMT_INT; return true;
    case MTLVertexFormatInt2:             *out = PHX_VTX_FMT_INT2; return true;
    case MTLVertexFormatInt3:             *out = PHX_VTX_FMT_INT3; return true;
    case MTLVertexFormatInt4:             *out = PHX_VTX_FMT_INT4; return true;
    case MTLVertexFormatUChar:            *out = PHX_VTX_FMT_UCHAR; return true;
    case MTLVertexFormatUChar2:           *out = PHX_VTX_FMT_UCHAR2; return true;
    case MTLVertexFormatUChar3:           *out = PHX_VTX_FMT_UCHAR3; return true;
    case MTLVertexFormatUChar4:           *out = PHX_VTX_FMT_UCHAR4; return true;
    case MTLVertexFormatChar:             *out = PHX_VTX_FMT_CHAR; return true;
    case MTLVertexFormatChar2:            *out = PHX_VTX_FMT_CHAR2; return true;
    case MTLVertexFormatChar3:            *out = PHX_VTX_FMT_CHAR3; return true;
    case MTLVertexFormatChar4:            *out = PHX_VTX_FMT_CHAR4; return true;
    case MTLVertexFormatUCharNormalized:  *out = PHX_VTX_FMT_UCHAR_NORM; return true;
    case MTLVertexFormatUChar2Normalized: *out = PHX_VTX_FMT_UCHAR2_NORM; return true;
    case MTLVertexFormatUChar3Normalized: *out = PHX_VTX_FMT_UCHAR3_NORM; return true;
    case MTLVertexFormatUChar4Normalized: *out = PHX_VTX_FMT_UCHAR4_NORM; return true;
    case MTLVertexFormatCharNormalized:   *out = PHX_VTX_FMT_CHAR_NORM; return true;
    case MTLVertexFormatChar2Normalized:  *out = PHX_VTX_FMT_CHAR2_NORM; return true;
    case MTLVertexFormatChar3Normalized:  *out = PHX_VTX_FMT_CHAR3_NORM; return true;
    case MTLVertexFormatChar4Normalized:  *out = PHX_VTX_FMT_CHAR4_NORM; return true;
    case MTLVertexFormatUChar4Normalized_BGRA: *out = PHX_VTX_FMT_UCHAR4_NORM_BGRA; return true;
    case MTLVertexFormatUShort:           *out = PHX_VTX_FMT_USHORT; return true;
    case MTLVertexFormatUShort2:          *out = PHX_VTX_FMT_USHORT2; return true;
    case MTLVertexFormatUShort3:          *out = PHX_VTX_FMT_USHORT3; return true;
    case MTLVertexFormatUShort4:          *out = PHX_VTX_FMT_USHORT4; return true;
    case MTLVertexFormatShort:            *out = PHX_VTX_FMT_SHORT; return true;
    case MTLVertexFormatShort2:           *out = PHX_VTX_FMT_SHORT2; return true;
    case MTLVertexFormatShort3:           *out = PHX_VTX_FMT_SHORT3; return true;
    case MTLVertexFormatShort4:           *out = PHX_VTX_FMT_SHORT4; return true;
    case MTLVertexFormatUShortNormalized: *out = PHX_VTX_FMT_USHORT_NORM; return true;
    case MTLVertexFormatUShort2Normalized:*out = PHX_VTX_FMT_USHORT2_NORM; return true;
    case MTLVertexFormatUShort3Normalized:*out = PHX_VTX_FMT_USHORT3_NORM; return true;
    case MTLVertexFormatUShort4Normalized:*out = PHX_VTX_FMT_USHORT4_NORM; return true;
    case MTLVertexFormatShortNormalized:  *out = PHX_VTX_FMT_SHORT_NORM; return true;
    case MTLVertexFormatShort2Normalized: *out = PHX_VTX_FMT_SHORT2_NORM; return true;
    case MTLVertexFormatShort3Normalized: *out = PHX_VTX_FMT_SHORT3_NORM; return true;
    case MTLVertexFormatShort4Normalized: *out = PHX_VTX_FMT_SHORT4_NORM; return true;
    case MTLVertexFormatUInt1010102Normalized: *out = PHX_VTX_FMT_UINT1010102_NORM; return true;
    case MTLVertexFormatInt1010102Normalized:  *out = PHX_VTX_FMT_INT1010102_NORM; return true;
    default: return false;
    }
}

bool phx_build_vertex_input_desc(MTLVertexDescriptor *vd,
                                 phx_vertex_input_desc_t *outDesc,
                                 bool *outHasAny,
                                 NSError *__autoreleasing *err)
{
    memset(outDesc, 0, sizeof(*outDesc));
    *outHasAny = false;
    if (!vd) {
        return true;
    }
    for (NSUInteger loc = 0u; loc < PHX_GFX_MAX_VERTEX_ATTRS; ++loc) {
        MTLVertexAttributeDescriptor *attr = vd.attributes[loc];
        if (!attr || attr.format == MTLVertexFormatInvalid) {
            continue;
        }
        if (outDesc->num_attrs >= PHX_GFX_MAX_VERTEX_ATTRS) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: too many vertex attributes (>31)", 315);
            }
            return false;
        }
        phx_vertex_format_t vfmt = PHX_VTX_FMT_INVALID;
        if (!phx_map_vertex_format(attr.format, &vfmt)) {
            if (err) {
                *err = phx_mtl_make_error(
                    [NSString stringWithFormat:@"Render pipeline: unsupported MTLVertexFormat %lu",
                                               static_cast<unsigned long>(attr.format)], 316);
            }
            return false;
        }
        if (attr.bufferIndex >= PHX_GFX_MAX_BUF_SLOTS) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: vertex attribute bufferIndex >= 32", 317);
            }
            return false;
        }
        MTLVertexBufferLayoutDescriptor *lay = vd.layouts[attr.bufferIndex];
        if (!lay) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: vertex attribute missing buffer layout", 318);
            }
            return false;
        }
        phx_vertex_step_t step = PHX_VTX_STEP_PER_VERTEX;
        switch (lay.stepFunction) {
        case MTLVertexStepFunctionConstant:              step = PHX_VTX_STEP_CONSTANT; break;
        case MTLVertexStepFunctionPerVertex:             step = PHX_VTX_STEP_PER_VERTEX; break;
        case MTLVertexStepFunctionPerInstance:           step = PHX_VTX_STEP_PER_INSTANCE; break;
        case MTLVertexStepFunctionPerPatch:              step = PHX_VTX_STEP_PER_PATCH; break;
        case MTLVertexStepFunctionPerPatchControlPoint:  step = PHX_VTX_STEP_PER_PATCH_CONTROL_POINT; break;
        default:
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: unsupported MTLVertexStepFunction", 319);
            }
            return false;
        }
        const bool isDynStride = (lay.stride == MTLBufferLayoutStrideDynamic);
        if (attr.offset > UINT32_MAX || (!isDynStride && lay.stride > UINT32_MAX) || lay.stepRate > UINT32_MAX) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: vertex layout offset/stride/stepRate overflow", 320);
            }
            return false;
        }
        phx_vertex_attr_t &dst = outDesc->attrs[outDesc->num_attrs++];
        dst.location = static_cast<uint32_t>(loc);
        dst.buffer_index = static_cast<uint32_t>(attr.bufferIndex);
        dst.offset = static_cast<uint32_t>(attr.offset);
        dst.stride = isDynStride ? PHX_VTX_STRIDE_DYNAMIC : static_cast<uint32_t>(lay.stride);
        dst.step_rate = static_cast<uint32_t>(lay.stepRate);
        dst.format = vfmt;
        dst.step_func = step;
        *outHasAny = true;
    }
    return true;
}

static bool phx_blend_factor_is_src1(MTLBlendFactor f)
{
    return (f == MTLBlendFactorSource1Color ||
            f == MTLBlendFactorOneMinusSource1Color ||
            f == MTLBlendFactorSource1Alpha ||
            f == MTLBlendFactorOneMinusSource1Alpha);
}

} /* namespace */

/* ==========================================================================
 * PhxMTLLibrary
 * ========================================================================== */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

@implementation PhxMTLLibrary

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      mtlbData:(NSData *)data
                         error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !data || data.length < 4u) {
        if (err) {
            *err = phx_mtl_make_error(@"PhxMTLLibrary: invalid device or empty metallib", 120);
        }
        return nil;
    }

    _device = device;
    _mtlbData = [data copy];
    _libraryType = MTLLibraryTypeExecutable;
    _installName = nil;

    NSMutableArray<NSString *> *names = [NSMutableArray array];
    NSMutableArray<NSString *> *extNames = [NSMutableArray array];
    NSMutableSet<NSString *> *extSet = [NSMutableSet set];
    NSMutableDictionary<NSString *, NSNumber *> *stages = [NSMutableDictionary dictionary];

    bool parseOk = false;
    std::string parseErr;

    try {
        nm::air::MtlbArchive archive;
        const uint8_t *bytes = static_cast<const uint8_t *>(_mtlbData.bytes);
        const size_t len = _mtlbData.length;

        if (!nm::air::parse_mtlb(bytes, len, /*verify_sha256=*/false, archive, parseErr)) {
            parseOk = false;
        } else {
            /* Cache bitcode metadata stage lookups per unique bitcode module slice. */
            std::map<std::pair<const uint8_t *, size_t>,
                     std::unordered_map<std::string, MTLFunctionType>> moduleStageCache;

            for (const auto &fn : archive.functions) {
                if (fn.name.empty()) {
                    continue;
                }
                if (fn.name == "*" && fn.has_bitcode && fn.bitcode_ptr && fn.bitcode_size > 0u) {
                    nm::air::AirModule mod;
                    std::string bcErr;
                    bool addedAny = false;
                    if (nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, bcErr) &&
                        nm::air::parse_air_metadata(mod, bcErr)) {
                        for (const auto &entry : mod.entries) {
                            if (entry.func_name.empty()) continue;
                            NSString *nsEntry = [NSString stringWithUTF8String:entry.func_name.c_str()];
                            if (!nsEntry) continue;
                            if (!stages[nsEntry]) {
                                [names addObject:nsEntry];
                                stages[nsEntry] = @(phx_stage_from_air(entry.stage));
                                addedAny = true;
                            }
                        }
                    }
                    if (addedAny) {
                        continue;
                    }
                }
                MTLFunctionType fnType = MTLFunctionTypeKernel;
                if (!phx_stage_from_mtlb_type(fn.type, fnType)) {
                    fnType = MTLFunctionTypeKernel;
                    if (fn.has_bitcode && fn.bitcode_ptr && fn.bitcode_size > 0u) {
                        const auto key = std::make_pair(fn.bitcode_ptr, fn.bitcode_size);
                        auto it = moduleStageCache.find(key);
                        if (it == moduleStageCache.end()) {
                            std::unordered_map<std::string, MTLFunctionType> stageMap;
                            nm::air::AirModule mod;
                            std::string bcErr;
                            if (nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size,
                                                           mod, bcErr) &&
                                nm::air::parse_air_metadata(mod, bcErr)) {
                                for (const auto &entry : mod.entries) {
                                    stageMap[entry.func_name] = phx_stage_from_air(entry.stage);
                                }
                            }
                            it = moduleStageCache.emplace(key, std::move(stageMap)).first;
                        }
                        auto stIt = it->second.find(fn.name);
                        if (stIt != it->second.end()) {
                            fnType = stIt->second;
                        }
                    }
                }

                NSString *nsName = [NSString stringWithUTF8String:fn.name.c_str()];
                if (!nsName) {
                    continue;
                }
                if (fn.type == 5u) {
                    if (![extSet containsObject:nsName]) {
                        [extSet addObject:nsName];
                        [extNames addObject:nsName];
                    }
                    continue;
                }
                if (!stages[nsName]) {
                    [names addObject:nsName];
                }
                stages[nsName] = @(static_cast<NSUInteger>(fnType));
            }
            parseOk = true;
        }
    } catch (const std::bad_alloc &) {
        parseOk = false;
        parseErr = "out of memory parsing metallib";
    } catch (...) {
        parseOk = false;
        parseErr = "unexpected exception parsing metallib";
    }

    if (!parseOk) {
        if (err) {
            NSString *msg = parseErr.empty()
                                ? @"Failed to parse metallib container"
                                : [NSString stringWithFormat:@"Failed to parse metallib: %s",
                                                             parseErr.c_str()];
            *err = phx_mtl_make_error(msg, 121);
        }
        return nil;
    }

    _functionNames = [names copy];
    _externFunctionNames = [extNames copy];
    _externFunctionSet = [extSet copy];
    _stageByName = [stages copy];
    return self;
}

- (id<MTLDevice>)device
{
    return _device;
}

- (NSArray<NSString *> *)functionNames
{
    return _functionNames ?: @[];
}

- (NSArray<NSString *> *)externFunctionNames
{
    return _externFunctionNames ?: @[];
}

- (id)newExternFunctionWithName:(NSString *)name
{
    if (!name || ![_externFunctionSet containsObject:name]) {
        return nil;
    }
    id twin = [_device phxAppleTwinOfLibrary:self];
    SEL sel = sel_registerName("newExternFunctionWithName:");
    if (!twin || ![twin respondsToSelector:sel]) {
        return nil;
    }
    typedef void *(*NewExtFn)(id, SEL, NSString *);
    return (__bridge_transfer id)reinterpret_cast<NewExtFn>(objc_msgSend)(twin, sel, name);
}

- (MTLLibraryType)type
{
    return _libraryType;
}

- (NSString *)installName
{
    return _installName;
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

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
{
    if (!functionName) {
        return nil;
    }
    NSNumber *stageNum = _stageByName[functionName];
    if (!stageNum) {
        return nil;
    }
    return [[PhxMTLFunction alloc] initWithLibrary:self
                                              name:functionName
                                              type:static_cast<MTLFunctionType>(stageNum.unsignedIntegerValue)];
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!name) {
        if (error) {
            *error = phx_mtl_make_error(@"newFunctionWithName: name is nil",
                                        MTLLibraryErrorFunctionNotFound);
        }
        return nil;
    }

    NSNumber *stageNum = _stageByName[name];
    if (!stageNum) {
        if (error) {
            *error = phx_mtl_make_error(
                [NSString stringWithFormat:@"Function '%@' not found in library", name],
                MTLLibraryErrorFunctionNotFound);
        }
        return nil;
    }

    PhxMTLFunction *fn =
        [[PhxMTLFunction alloc] initWithLibrary:self
                                           name:name
                                           type:static_cast<MTLFunctionType>(stageNum.unsignedIntegerValue)];
    if (!fn) {
        if (error) {
            *error = phx_mtl_make_error(@"Failed to allocate PhxMTLFunction",
                                        MTLLibraryErrorInternal);
        }
        return nil;
    }

    if (!constantValues) {
        return fn;
    }

    NSMutableArray<NSValue *> *entries = [NSMutableArray array];
    NSMutableData *payload = [NSMutableData data];
    std::unordered_map<uint32_t, size_t> seenIndexPos;

    auto appendConstant = [&](uint32_t idx, const void *dataPtr, size_t byteSize) -> bool {
        if (!dataPtr || byteSize == 0u || byteSize > UINT32_MAX ||
            payload.length > UINT32_MAX - byteSize ||
            !phx_fc_probe_readable(dataPtr, byteSize)) {
            if (error) {
                *error = phx_mtl_make_error(@"Function constant payload invalid or unreadable",
                                            MTLLibraryErrorCompileFailure);
            }
            return false;
        }
        PhxFuncConstEntry entry{};
        entry.index = idx;
        entry.offset = static_cast<uint32_t>(payload.length);
        entry.size = static_cast<uint32_t>(byteSize);
        [payload appendBytes:dataPtr length:byteSize];
        NSValue *wrapped = [NSValue valueWithBytes:&entry objCType:@encode(PhxFuncConstEntry)];
        auto it = seenIndexPos.find(idx);
        if (it != seenIndexPos.end()) {
            entries[it->second] = wrapped;
        } else {
            seenIndexPos[idx] = entries.count;
            [entries addObject:wrapped];
        }
        return true;
    };

    typedef void *(*NewArrayFn)(id, SEL);

    SEL namedSel = sel_registerName("newNamedConstantArray");
    if ([constantValues respondsToSelector:namedSel]) {
        __attribute__((objc_precise_lifetime))
        NSArray *namedArr = (__bridge_transfer NSArray *)reinterpret_cast<NewArrayFn>(objc_msgSend)(
            constantValues, namedSel);
        if ([namedArr isKindOfClass:[NSArray class]] && namedArr.count > 0u) {
            std::unordered_map<std::string, uint32_t> nameToIdx;
            phx_extract_named_fc_indices(_mtlbData, name.UTF8String, nameToIdx);
            for (__attribute__((objc_precise_lifetime)) id item in namedArr) {
                Class cls = object_getClass(item);
                Ivar ni = class_getInstanceVariable(cls, "_name");
                Ivar ti = class_getInstanceVariable(cls, "_dataType");
                Ivar di = class_getInstanceVariable(cls, "_data");
                if (!ni || !ti || !di) {
                    continue;
                }
                id keyObj = object_getIvar(item, ni);
                if (![keyObj isKindOfClass:[NSString class]]) {
                    continue;
                }
                const char *keyUtf8 = ((NSString *)keyObj).UTF8String;
                if (!keyUtf8) {
                    continue;
                }
                auto idxIt = nameToIdx.find(keyUtf8);
                if (idxIt == nameToIdx.end()) {
                    continue;
                }
                NSUInteger dtype = 0u;
                const void *dptr = nullptr;
                if (!phx_read_nsuinteger_ivar(item, ti, &dtype) ||
                    !phx_read_ptr_ivar(item, di, &dptr)) {
                    if (error) {
                        *error = phx_mtl_make_error(
                            @"Function constant SPI layout mismatch (named)",
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
                const size_t sz = phx_mtl_data_type_size(dtype);
                if (sz == 0u || !dptr) {
                    if (error) {
                        *error = phx_mtl_make_error(
                            [NSString stringWithFormat:@"Unsupported function constant dataType=%lu",
                                                       static_cast<unsigned long>(dtype)],
                            MTLLibraryErrorUnsupported);
                    }
                    return nil;
                }
                if (!appendConstant(idxIt->second, dptr, sz)) {
                    return nil;
                }
            }
        }
    }

    SEL indexedSel = sel_registerName("newIndexedConstantArray");
    if ([constantValues respondsToSelector:indexedSel]) {
        __attribute__((objc_precise_lifetime))
        NSArray *indexedArr = (__bridge_transfer NSArray *)reinterpret_cast<NewArrayFn>(objc_msgSend)(
            constantValues, indexedSel);
        if ([indexedArr isKindOfClass:[NSArray class]]) {
            for (__attribute__((objc_precise_lifetime)) id item in indexedArr) {
                Class cls = object_getClass(item);
                Ivar ii = class_getInstanceVariable(cls, "_index");
                Ivar ti = class_getInstanceVariable(cls, "_dataType");
                Ivar di = class_getInstanceVariable(cls, "_data");
                if (!ii || !ti || !di) {
                    continue;
                }
                NSUInteger idxVal = 0u;
                NSUInteger dtype = 0u;
                const void *dptr = nullptr;
                if (!phx_read_nsuinteger_ivar(item, ii, &idxVal) ||
                    !phx_read_nsuinteger_ivar(item, ti, &dtype) ||
                    !phx_read_ptr_ivar(item, di, &dptr)) {
                    if (error) {
                        *error = phx_mtl_make_error(
                            @"Function constant SPI layout mismatch (indexed)",
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
                const size_t sz = phx_mtl_data_type_size(dtype);
                if (sz == 0u || !dptr) {
                    if (error) {
                        *error = phx_mtl_make_error(
                            [NSString stringWithFormat:@"Unsupported function constant dataType=%lu",
                                                       static_cast<unsigned long>(dtype)],
                            MTLLibraryErrorUnsupported);
                    }
                    return nil;
                }
                if (idxVal > UINT32_MAX) {
                    if (error) {
                        *error = phx_mtl_make_error(@"Function constant index exceeds uint32_t",
                                                    MTLLibraryErrorUnsupported);
                    }
                    return nil;
                }
                if (!appendConstant(static_cast<uint32_t>(idxVal), dptr, sz)) {
                    return nil;
                }
            }
        }
    }

    if (entries.count > 0u) {
        fn->_funcConstEntries = [entries copy];
        fn->_funcConstPayload = [payload copy];
    }
    fn->_constantValues = [constantValues copy];
    return fn;
}

- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
    NSString *nameCopy = [name copy];
    MTLFunctionConstantValues *cvCopy = [constantValues copy];
    void (^handler)(id<MTLFunction>, NSError *) = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLFunction> fn = [self newFunctionWithName:nameCopy constantValues:cvCopy error:&err];
        if (handler) {
            handler(fn, err);
        }
    });
}

- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                       error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!descriptor || !descriptor.name) {
        if (error) {
            *error = phx_mtl_make_error(@"newFunctionWithDescriptor: missing descriptor or name",
                                        MTLLibraryErrorFunctionNotFound);
        }
        return nil;
    }
    PhxMTLFunction *fn = nil;
    if (descriptor.constantValues) {
        id<MTLFunction> raw = [self newFunctionWithName:descriptor.name
                                         constantValues:descriptor.constantValues
                                                  error:error];
        fn = [raw isKindOfClass:[PhxMTLFunction class]] ? static_cast<PhxMTLFunction *>(raw) : nil;
    } else {
        id<MTLFunction> raw = [self newFunctionWithName:descriptor.name];
        fn = [raw isKindOfClass:[PhxMTLFunction class]] ? static_cast<PhxMTLFunction *>(raw) : nil;
        if (!fn && error) {
            *error = phx_mtl_make_error(
                [NSString stringWithFormat:@"Function '%@' not found in library", descriptor.name],
                MTLLibraryErrorFunctionNotFound);
        }
    }
    if (fn) {
        fn->_functionDescriptor = [descriptor copy];
    }
    return fn;
}

- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
    MTLFunctionDescriptor *descCopy = [descriptor copy];
    void (^handler)(id<MTLFunction>, NSError *) = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLFunction> fn = [self newFunctionWithDescriptor:descCopy error:&err];
        if (handler) {
            handler(fn, err);
        }
    });
}

@end

/* ==========================================================================
 * PhxMTLDynamicLibrary
 * ========================================================================== */
@implementation PhxMTLDynamicLibrary

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                       library:(PhxMTLLibrary *)library
                         error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !library || !library->_mtlbData || library->_mtlbData.length < 4u) {
        if (err) {
            *err = phx_mtl_make_error(@"PhxMTLDynamicLibrary: invalid device or library", 132);
        }
        return nil;
    }
    _device = device;
    _mtlbData = [library->_mtlbData copy];
    _airData = dispatch_data_create(_mtlbData.bytes, _mtlbData.length, NULL,
                                    DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if (!_airData) {
        if (err) {
            *err = phx_mtl_make_error(@"PhxMTLDynamicLibrary: failed to create airData", 132);
        }
        return nil;
    }
    _installName = [library.installName copy] ?: [library.label copy] ?: @"";
    return self;
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                           url:(NSURL *)url
                         error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!device || !url) {
        if (err) {
            *err = phx_mtl_make_error(@"PhxMTLDynamicLibrary: invalid device or url", 133);
        }
        return nil;
    }

    NSError *readErr = nil;
    NSData *d = [NSData dataWithContentsOfURL:url options:0 error:&readErr];
    if (!d && url.path.length > 0u) {
        readErr = nil;
        d = [NSData dataWithContentsOfFile:url.path options:0 error:&readErr];
    }
    if (!d || d.length < 4u) {
        if (err) {
            *err = readErr ?: phx_mtl_make_error(@"PhxMTLDynamicLibrary: failed to read metallib", 134);
        }
        return nil;
    }

    bool parseOk = false;
    std::string parseErr;
    try {
        nm::air::MtlbArchive archive;
        parseOk = nm::air::parse_mtlb(static_cast<const uint8_t *>(d.bytes),
                                      d.length,
                                      /*verify_sha256=*/false,
                                      archive,
                                      parseErr);
    } catch (const std::bad_alloc &) {
        parseOk = false;
        parseErr = "out of memory parsing dynamic metallib";
    } catch (...) {
        parseOk = false;
        parseErr = "unexpected exception parsing dynamic metallib";
    }
    if (!parseOk) {
        if (err) {
            NSString *msg = parseErr.empty()
                                ? @"Failed to parse dynamic metallib container"
                                : [NSString stringWithFormat:@"Failed to parse dynamic metallib: %s",
                                                             parseErr.c_str()];
            *err = phx_mtl_make_error(msg, 134);
        }
        return nil;
    }

    _device = device;
    _mtlbData = [d copy];
    _airData = dispatch_data_create(_mtlbData.bytes, _mtlbData.length, NULL,
                                    DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if (!_airData) {
        if (err) {
            *err = phx_mtl_make_error(@"PhxMTLDynamicLibrary: failed to create airData", 134);
        }
        return nil;
    }
    _installName = [url.path copy] ?: [url.absoluteString copy] ?: @"";
    return self;
}

- (id<MTLDevice>)device
{
    return _device;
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

- (NSString *)installName
{
    return _installName ?: @"";
}

/* Metal.framework's MTLLibraryBuilder calls dispatch_release on the returned
 * dispatch_data_t, so airData must return a +1 retained reference. */
- (dispatch_data_t)airData NS_RETURNS_RETAINED
{
    return _airData;
}

- (NSData *)binaryData
{
    return nil;
}

- (NSArray *)exportedFunctions
{
    return @[];
}

- (NSArray *)exportedVariables
{
    return @[];
}

- (NSString *)libraryPath
{
    return nil;
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!url || !_mtlbData) {
        if (error) {
            *error = phx_mtl_make_error(@"PhxMTLDynamicLibrary serializeToURL: invalid url or empty data", 135);
        }
        return NO;
    }
    return [_mtlbData writeToURL:url options:NSDataWritingAtomic error:error];
}

- (BOOL)serializeToURL:(NSURL *)url
               options:(NSUInteger)options
                 error:(NSError *__autoreleasing *)error
{
    (void)options;
    return [self serializeToURL:url error:error];
}

@end

/* ==========================================================================
 * Clean-Room Native AIR Reflection Model Classes
 * ========================================================================== */
static MTLDataType phx_mtl_datatype_from_air_name(const std::string &tn,
                                                  MTLDataType fallback = MTLDataTypeStruct)
{
    if (tn.empty()) {
        return fallback;
    }
    if (tn.rfind("texture", 0) == 0 || tn.rfind("depth", 0) == 0) {
        return MTLDataTypeTexture;
    }
    if (tn == "sampler") {
        return MTLDataTypeSampler;
    }
    std::string norm = tn;
    if (norm.rfind("packed_", 0) == 0) {
        norm.erase(0, 7);
    }
    static const struct {
        const char *name;
        MTLDataType type;
    } kTable[] = {
        { "float",    MTLDataTypeFloat    }, { "float2",   MTLDataTypeFloat2   },
        { "float3",   MTLDataTypeFloat3   }, { "float4",   MTLDataTypeFloat4   },
        { "float2x2", MTLDataTypeFloat2x2 }, { "float2x3", MTLDataTypeFloat2x3 },
        { "float2x4", MTLDataTypeFloat2x4 }, { "float3x2", MTLDataTypeFloat3x2 },
        { "float3x3", MTLDataTypeFloat3x3 }, { "float3x4", MTLDataTypeFloat3x4 },
        { "float4x2", MTLDataTypeFloat4x2 }, { "float4x3", MTLDataTypeFloat4x3 },
        { "float4x4", MTLDataTypeFloat4x4 },
        { "half",     MTLDataTypeHalf     }, { "half2",    MTLDataTypeHalf2    },
        { "half3",    MTLDataTypeHalf3    }, { "half4",    MTLDataTypeHalf4    },
        { "half2x2",  MTLDataTypeHalf2x2  }, { "half2x3",  MTLDataTypeHalf2x3  },
        { "half2x4",  MTLDataTypeHalf2x4  }, { "half3x2",  MTLDataTypeHalf3x2  },
        { "half3x3",  MTLDataTypeHalf3x3  }, { "half3x4",  MTLDataTypeHalf3x4  },
        { "half4x2",  MTLDataTypeHalf4x2  }, { "half4x3",  MTLDataTypeHalf4x3  },
        { "half4x4",  MTLDataTypeHalf4x4  },
        { "int",      MTLDataTypeInt      }, { "int2",     MTLDataTypeInt2     },
        { "int3",     MTLDataTypeInt3     }, { "int4",     MTLDataTypeInt4     },
        { "uint",     MTLDataTypeUInt     }, { "uint2",    MTLDataTypeUInt2    },
        { "uint3",    MTLDataTypeUInt3    }, { "uint4",    MTLDataTypeUInt4    },
        { "short",    MTLDataTypeShort    }, { "short2",   MTLDataTypeShort2   },
        { "short3",   MTLDataTypeShort3   }, { "short4",   MTLDataTypeShort4   },
        { "ushort",   MTLDataTypeUShort   }, { "ushort2",  MTLDataTypeUShort2  },
        { "ushort3",  MTLDataTypeUShort3  }, { "ushort4",  MTLDataTypeUShort4  },
        { "char",     MTLDataTypeChar     }, { "char2",    MTLDataTypeChar2    },
        { "char3",    MTLDataTypeChar3    }, { "char4",    MTLDataTypeChar4    },
        { "uchar",    MTLDataTypeUChar    }, { "uchar2",   MTLDataTypeUChar2   },
        { "uchar3",   MTLDataTypeUChar3   }, { "uchar4",   MTLDataTypeUChar4   },
        { "bool",     MTLDataTypeBool     }, { "bool2",    MTLDataTypeBool2    },
        { "bool3",    MTLDataTypeBool3    }, { "bool4",    MTLDataTypeBool4    },
        { "long",     MTLDataTypeLong     }, { "ulong",    MTLDataTypeULong    },
        { "bfloat",   MTLDataTypeBFloat   }, { "bfloat2",  MTLDataTypeBFloat2  },
        { "bfloat3",  MTLDataTypeBFloat3  }, { "bfloat4",  MTLDataTypeBFloat4  },
        { "command_buffer",                   MTLDataTypeIndirectCommandBuffer          },
        { "render_pipeline_state",            MTLDataTypeRenderPipeline                 },
        { "compute_pipeline_state",           MTLDataTypeComputePipeline                },
        { "visible_function_table",           MTLDataTypeVisibleFunctionTable           },
        { "intersection_function_table",      MTLDataTypeIntersectionFunctionTable      },
        { "primitive_acceleration_structure", MTLDataTypePrimitiveAccelerationStructure },
        { "instance_acceleration_structure",  MTLDataTypeInstanceAccelerationStructure  },
    };
    for (const auto &e : kTable) {
        if (norm == e.name) {
            return e.type;
        }
    }
    if (tn.back() == '*' || tn.rfind("device ", 0) == 0 || tn.rfind("constant ", 0) == 0) {
        return MTLDataTypePointer;
    }
    return fallback;
}

static MTLDataType phx_tex_data_type_from_air_name(const std::string &tn)
{
    if (tn.find("<uint") != std::string::npos || tn.find("<ushort") != std::string::npos) {
        return MTLDataTypeUInt;
    }
    if (tn.find("<int") != std::string::npos || tn.find("<short") != std::string::npos) {
        return MTLDataTypeInt;
    }
    if (tn.find("<half") != std::string::npos) {
        return MTLDataTypeHalf;
    }
    return MTLDataTypeFloat;
}

static MTLTextureType phx_mtl_tex_type_from_air(uint32_t texDim, bool texArray)
{
    switch (texDim) {
    case 1u: return texArray ? MTLTextureType1DArray : MTLTextureType1D;
    case 3u: return MTLTextureType3D;
    case 4u: return texArray ? MTLTextureTypeCubeArray : MTLTextureTypeCube;
    case 5u: return MTLTextureTypeTextureBuffer;
    case 6u: return texArray ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample;
    default: return texArray ? MTLTextureType2DArray : MTLTextureType2D;
    }
}

static MTLBindingAccess phx_mtl_access_from_air(uint32_t access)
{
    if ((access & 3u) == 3u) return MTLBindingAccessReadWrite;
    if ((access & 2u) != 0u) return MTLBindingAccessWriteOnly;
    return MTLBindingAccessReadOnly;
}

static const nm::air::AirMetadata *phx_get_md(const nm::air::AirModule &mod, uint32_t id)
{
    if (id == 0u || id >= mod.metadata.size()) {
        return nullptr;
    }
    return &mod.metadata[id];
}

static bool phx_md_str(const nm::air::AirModule &mod, uint32_t id, std::string &out)
{
    const nm::air::AirMetadata *m = phx_get_md(mod, id);
    if (!m || m->kind != nm::air::MdKind::String) {
        return false;
    }
    out = m->str;
    return true;
}

static bool phx_md_uint(const nm::air::AirModule &mod, uint32_t id, uint64_t &out)
{
    const nm::air::AirMetadata *m = phx_get_md(mod, id);
    if (!m || m->kind != nm::air::MdKind::Value) {
        return false;
    }
    const nm::air::AirConstant *c = mod.lookup_constant(nullptr, m->val_id);
    if (!c) {
        return false;
    }
    if (c->kind == nm::air::ValueKind::ConstInt) {
        out = c->int_val;
        return true;
    }
    if (c->kind == nm::air::ValueKind::ConstNull) {
        out = 0u;
        return true;
    }
    return false;
}

static void phx_parse_indirect_arg_md(const nm::air::AirModule &mod,
                                      uint32_t mdId,
                                      uint32_t &outLoc,
                                      uint32_t &outArrayLen,
                                      uint32_t &outAccess,
                                      uint32_t &outArgKind,
                                      uint32_t &outBufSize,
                                      std::string &outTypeName)
{
    /* outArgKind: 0=unknown, 1=buffer, 2=texture, 3=sampler */
    outLoc = 0u;
    outArrayLen = 1u;
    outAccess = 1u;
    outArgKind = 0u;
    outBufSize = 0u;
    outTypeName.clear();
    const nm::air::AirMetadata *m = phx_get_md(mod, mdId);
    if (!m || m->kind != nm::air::MdKind::Node) {
        return;
    }
    size_t i = 0u;
    uint64_t v = 0u;
    if (!m->operands.empty() && phx_md_uint(mod, m->operands[0], v)) {
        outLoc = static_cast<uint32_t>(v);
        i = 1u;
    }
    while (i < m->operands.size()) {
        std::string key;
        if (!phx_md_str(mod, m->operands[i], key)) {
            ++i;
            continue;
        }
        ++i;
        if (key == "air.buffer" || key == "air.constant") {
            outArgKind = 1u;
        } else if (key == "air.texture") {
            outArgKind = 2u;
        } else if (key == "air.sampler") {
            outArgKind = 3u;
        } else if (key == "air.location_index") {
            if (i < m->operands.size() && phx_md_uint(mod, m->operands[i], v)) {
                outLoc = static_cast<uint32_t>(v);
                ++i;
            }
            if (i < m->operands.size() && phx_md_uint(mod, m->operands[i], v)) {
                outArrayLen = (v > 0u) ? static_cast<uint32_t>(v) : 1u;
                ++i;
            }
        } else if (key == "air.buffer_size") {
            if (i < m->operands.size() && phx_md_uint(mod, m->operands[i], v)) {
                outBufSize = static_cast<uint32_t>(v);
                ++i;
            }
        } else if (key == "air.read" || key == "air.sample") {
            outAccess |= 1u;
        } else if (key == "air.write") {
            outAccess |= 2u;
        } else if (key == "air.read_write") {
            outAccess |= 3u;
        } else if (key == "air.arg_type_name") {
            std::string s;
            if (i < m->operands.size() && phx_md_str(mod, m->operands[i], s)) {
                outTypeName = s;
                ++i;
            }
        }
    }
}

static PhxMTLStructType *phx_build_struct_type_from_md(const nm::air::AirModule &mod,
                                                       uint32_t mdId,
                                                       uint32_t *outEndBytes,
                                                       int depth);

static PhxMTLArrayType *phx_build_array_type_from_md(const nm::air::AirModule &mod,
                                                     uint32_t mdId,
                                                     MTLDataType fallbackElem,
                                                     NSUInteger fallbackLen,
                                                     NSUInteger fallbackStride,
                                                     int depth)
{
    PhxMTLArrayType *arr = [[PhxMTLArrayType alloc] init];
    arr->_dataType = MTLDataTypeArray;
    arr->_elem = fallbackElem;
    arr->_len = fallbackLen;
    arr->_stride = fallbackStride;
    arr->_argIndexStride = 1u;
    if (depth > 8) {
        return arr;
    }
    const nm::air::AirMetadata *m = phx_get_md(mod, mdId);
    if (!m || m->kind != nm::air::MdKind::Node) {
        return arr;
    }
    const auto &ops = m->operands;
    uint64_t a0 = 0u, a1 = 0u, a2 = 0u;
    std::string elemName;
    if (ops.size() >= 4u &&
        phx_md_uint(mod, ops[0], a0) &&
        phx_md_uint(mod, ops[1], a1) &&
        phx_md_uint(mod, ops[2], a2) &&
        phx_md_str(mod, ops[3], elemName)) {
        if (a1 > 0u) arr->_stride = static_cast<NSUInteger>(a1);
        if (a2 > 0u) arr->_len = static_cast<NSUInteger>(a2);
        arr->_elem = phx_mtl_datatype_from_air_name(elemName, fallbackElem);
        for (size_t j = 4u; j + 1u < ops.size(); ++j) {
            std::string tag;
            if (!phx_md_str(mod, ops[j], tag)) continue;
            if (tag == "air.struct_type_info") {
                arr->_elemStruct = phx_build_struct_type_from_md(mod, ops[j + 1u], nullptr, depth + 1);
                if (arr->_elemStruct) arr->_elem = MTLDataTypeStruct;
                ++j;
            } else if (tag == "air.array_type_info") {
                arr->_elemArray = phx_build_array_type_from_md(mod, ops[j + 1u], arr->_elem, 1u, arr->_stride, depth + 1);
                if (arr->_elemArray) arr->_elem = MTLDataTypeArray;
                ++j;
            }
        }
    }
    return arr;
}

static PhxMTLStructType *phx_build_struct_type_from_md(const nm::air::AirModule &mod,
                                                       uint32_t mdId,
                                                       uint32_t *outEndBytes,
                                                       int depth)
{
    if (outEndBytes) {
        *outEndBytes = 0u;
    }
    if (depth > 8) {
        return nil;
    }
    const nm::air::AirMetadata *sti = phx_get_md(mod, mdId);
    if (!sti || sti->kind != nm::air::MdKind::Node) {
        return nil;
    }
    NSMutableArray<PhxMTLStructMember *> *members = [NSMutableArray array];
    const auto &ops = sti->operands;
    uint32_t endMax = 0u;
    size_t j = 0u;
    uint32_t fallbackIdx = 0u;
    while (j < ops.size()) {
        uint64_t bo = 0u, bs = 0u, cnt = 0u;
        std::string tn, fn;
        if (j + 4u < ops.size() &&
            phx_md_uint(mod, ops[j], bo) &&
            phx_md_uint(mod, ops[j + 1u], bs) &&
            phx_md_uint(mod, ops[j + 2u], cnt) &&
            phx_md_str(mod, ops[j + 3u], tn) &&
            phx_md_str(mod, ops[j + 4u], fn)) {
            j += 5u;
            PhxMTLStructMember *mem = [[PhxMTLStructMember alloc] init];
            mem->_offset = static_cast<NSUInteger>(bo);
            NSString *fallbackName = [NSString stringWithFormat:@"field%u", fallbackIdx];
            mem->_name = (!fn.empty() ? [NSString stringWithUTF8String:fn.c_str()] : nil) ?: fallbackName;
            mem->_argIndex = fallbackIdx++;
            mem->_dataType = phx_mtl_datatype_from_air_name(tn, MTLDataTypeStruct);
            bool hasIndirect = false;
            uint32_t indLoc = 0u, indArrayLen = 1u, indAccess = 1u, indKind = 0u, indBufSize = 0u;
            std::string indTypeName;
            PhxMTLStructType *nestedStruct = nil;
            PhxMTLArrayType *nestedArr = nil;

            while (j < ops.size()) {
                std::string tag;
                if (!phx_md_str(mod, ops[j], tag)) {
                    break;
                }
                if (tag == "air.indirect_argument" && j + 1u < ops.size()) {
                    phx_parse_indirect_arg_md(mod, ops[j + 1u], indLoc, indArrayLen, indAccess,
                                              indKind, indBufSize, indTypeName);
                    hasIndirect = true;
                    j += 2u;
                } else if (tag == "air.struct_type_info" && j + 1u < ops.size()) {
                    nestedStruct = phx_build_struct_type_from_md(mod, ops[j + 1u], nullptr, depth + 1);
                    j += 2u;
                } else if (tag == "air.array_type_info" && j + 1u < ops.size()) {
                    nestedArr = phx_build_array_type_from_md(
                        mod, ops[j + 1u], mem->_dataType,
                        cnt > 0u ? static_cast<NSUInteger>(cnt) : 1u,
                        static_cast<NSUInteger>(bs), depth + 1);
                    j += 2u;
                } else {
                    ++j;
                }
            }

            if (hasIndirect) {
                mem->_argIndex = indLoc;
                const std::string &effTn = indTypeName.empty() ? tn : indTypeName;
                const NSUInteger effArrLen = (indArrayLen > 1u)
                                                 ? static_cast<NSUInteger>(indArrayLen)
                                                 : ((nestedArr && nestedArr->_len > 1u)
                                                        ? nestedArr->_len
                                                        : ((cnt > 1u) ? static_cast<NSUInteger>(cnt) : 1u));
                if (indKind == 2u) {
                    PhxMTLTextureReferenceType *tr = [[PhxMTLTextureReferenceType alloc] init];
                    tr->_dataType = MTLDataTypeTexture;
                    tr->_texDataType = phx_tex_data_type_from_air_name(effTn);
                    uint32_t td = 2u;
                    if (effTn.find("texture_buffer") != std::string::npos) td = 5u;
                    else if (effTn.find("2d_ms") != std::string::npos) td = 6u;
                    else if (effTn.find("cube") != std::string::npos) td = 4u;
                    else if (effTn.find("3d") != std::string::npos) td = 3u;
                    else if (effTn.find("1d") != std::string::npos) td = 1u;
                    const bool isArr = (effTn.find("_array") != std::string::npos);
                    tr->_texType = phx_mtl_tex_type_from_air(td, isArr);
                    tr->_access = phx_mtl_access_from_air(indAccess);
                    tr->_depth = (effTn.find("depth") != std::string::npos);
                    if (effArrLen > 1u) {
                        PhxMTLArrayType *arr = [[PhxMTLArrayType alloc] init];
                        arr->_dataType = MTLDataTypeArray;
                        arr->_elem = MTLDataTypeTexture;
                        arr->_len = effArrLen;
                        arr->_stride = 8u;
                        arr->_argIndexStride = 1u;
                        arr->_elemTexRef = tr;
                        mem->_dataType = MTLDataTypeArray;
                        mem->_arrayType = arr;
                    } else {
                        mem->_dataType = MTLDataTypeTexture;
                        mem->_texRefType = tr;
                    }
                } else if (indKind == 3u) {
                    if (effArrLen > 1u) {
                        PhxMTLArrayType *arr = [[PhxMTLArrayType alloc] init];
                        arr->_dataType = MTLDataTypeArray;
                        arr->_elem = MTLDataTypeSampler;
                        arr->_len = effArrLen;
                        arr->_stride = 8u;
                        arr->_argIndexStride = 1u;
                        mem->_dataType = MTLDataTypeArray;
                        mem->_arrayType = arr;
                    } else {
                        mem->_dataType = MTLDataTypeSampler;
                    }
                } else if (indKind == 1u) {
                    PhxMTLPointerType *pt = [[PhxMTLPointerType alloc] init];
                    pt->_dataType = MTLDataTypePointer;
                    pt->_elem = nestedStruct ? MTLDataTypeStruct
                                             : phx_mtl_datatype_from_air_name(effTn, MTLDataTypeStruct);
                    pt->_access = phx_mtl_access_from_air(indAccess);
                    pt->_align = 16u;
                    pt->_size = indBufSize;
                    pt->_isArgBuf = (nestedStruct != nil);
                    pt->_elemStruct = nestedStruct;
                    if (effArrLen > 1u) {
                        PhxMTLArrayType *arr = [[PhxMTLArrayType alloc] init];
                        arr->_dataType = MTLDataTypeArray;
                        arr->_elem = MTLDataTypePointer;
                        arr->_len = effArrLen;
                        arr->_stride = 8u;
                        arr->_argIndexStride = 1u;
                        arr->_elemPtr = pt;
                        mem->_dataType = MTLDataTypeArray;
                        mem->_arrayType = arr;
                    } else {
                        mem->_dataType = MTLDataTypePointer;
                        mem->_ptrType = pt;
                    }
                } else if (nestedArr) {
                    mem->_dataType = MTLDataTypeArray;
                    mem->_arrayType = nestedArr;
                } else if (nestedStruct) {
                    mem->_dataType = MTLDataTypeStruct;
                    mem->_structType = nestedStruct;
                }
            } else if (nestedArr) {
                mem->_dataType = MTLDataTypeArray;
                mem->_arrayType = nestedArr;
            } else if (cnt > 1u) {
                PhxMTLArrayType *arr = [[PhxMTLArrayType alloc] init];
                arr->_dataType = MTLDataTypeArray;
                arr->_elem = nestedStruct ? MTLDataTypeStruct : mem->_dataType;
                arr->_len = static_cast<NSUInteger>(cnt);
                arr->_stride = static_cast<NSUInteger>(bs);
                arr->_argIndexStride = 1u;
                arr->_elemStruct = nestedStruct;
                mem->_dataType = MTLDataTypeArray;
                mem->_arrayType = arr;
            } else if (nestedStruct) {
                mem->_dataType = MTLDataTypeStruct;
                mem->_structType = nestedStruct;
            }

            uint64_t arrLen = 1u;
            uint64_t effStride = bs;
            if (mem->_dataType == MTLDataTypeArray && mem->_arrayType) {
                arrLen = mem->_arrayType->_len ? static_cast<uint64_t>(mem->_arrayType->_len) : 1u;
                effStride = mem->_arrayType->_stride ? static_cast<uint64_t>(mem->_arrayType->_stride) : bs;
            } else if (!hasIndirect && cnt > 1u) {
                arrLen = cnt;
            }
            if (hasIndirect && (indKind == 1u || indKind == 2u || indKind == 3u) && effStride < 8u) {
                effStride = 8u;
            }
            if (arrLen > 0u && effStride <= (static_cast<uint64_t>(UINT32_MAX) / arrLen)) {
                const uint64_t arrBytes = std::max<uint64_t>(effStride * arrLen, bs);
                if (bo <= (static_cast<uint64_t>(UINT32_MAX) - arrBytes)) {
                    const uint32_t elemEnd = static_cast<uint32_t>(bo + arrBytes);
                    if (elemEnd > endMax) {
                        endMax = elemEnd;
                    }
                }
            }
            [members addObject:mem];
        } else {
            ++j;
        }
    }
    if (members.count == 0u) {
        return nil;
    }
    [members sortUsingComparator:^NSComparisonResult(PhxMTLStructMember *a, PhxMTLStructMember *b) {
        if (a->_offset != b->_offset) {
            return (a->_offset < b->_offset) ? NSOrderedAscending : NSOrderedDescending;
        }
        return (a->_argIndex < b->_argIndex) ? NSOrderedAscending
             : (a->_argIndex > b->_argIndex) ? NSOrderedDescending : NSOrderedSame;
    }];
    PhxMTLStructType *st = [[PhxMTLStructType alloc] init];
    st->_dataType = MTLDataTypeStruct;
    st->_members = [members copy];
    if (outEndBytes) {
        *outEndBytes = endMax;
    }
    return st;
}

@implementation PhxMTLType
- (MTLDataType)dataType { return _dataType; }
- (NSString *)typeName { return _typeName ?: @""; }
@end

@implementation PhxMTLVertexAttribute
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)attributeIndex { return _index; }
- (MTLDataType)attributeType { return _dataType; }
- (BOOL)isActive { return _active; }
- (BOOL)isPatchData { return NO; }
- (BOOL)isPatchControlPointData { return NO; }
@end

@implementation PhxMTLTextureReferenceType
- (MTLDataType)textureDataType { return _texDataType; }
- (MTLTextureType)textureType { return _texType; }
- (MTLBindingAccess)access { return _access; }
- (BOOL)isDepthTexture { return _depth; }
@end

@implementation PhxMTLStructType
- (NSArray *)members { return _members ?: @[]; }
- (id)memberByName:(NSString *)name
{
    if (!name) return nil;
    for (PhxMTLStructMember *m in _members) {
        if (m && [m->_name isEqualToString:name]) {
            return m;
        }
    }
    return nil;
}
@end

@implementation PhxMTLArrayType
- (MTLDataType)elementType { return _elem; }
- (NSUInteger)arrayLength { return _len; }
- (NSUInteger)stride { return _stride; }
- (NSUInteger)argumentIndexStride { return _argIndexStride; }
- (id)elementStructType { return _elemStruct; }
- (id)elementArrayType { return _elemArray; }
- (id)elementTextureReferenceType { return _elemTexRef; }
- (id)elementPointerType { return _elemPtr; }
@end

@implementation PhxMTLPointerType
- (MTLDataType)elementType { return _elem; }
- (MTLBindingAccess)access { return _access; }
- (NSUInteger)alignment { return _align ? _align : 16u; }
- (NSUInteger)dataSize { return _size; }
- (BOOL)elementIsArgumentBuffer { return _isArgBuf; }
- (id)elementStructType { return _elemStruct; }
- (id)elementArrayType { return _elemArray; }
@end

@implementation PhxMTLStructMember
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _dataType; }
- (NSUInteger)argumentIndex { return _argIndex; }
- (id)structType { return _structType; }
- (id)arrayType { return _arrayType; }
- (id)textureReferenceType { return _texRefType; }
- (id)pointerType { return _ptrType; }
- (NSString *)description
{
    return [NSString stringWithFormat:@"<PhxMTLStructMember %@ id=%lu off=%lu type=%lu>",
                                      self.name,
                                      static_cast<unsigned long>(_argIndex),
                                      static_cast<unsigned long>(_offset),
                                      static_cast<unsigned long>(_dataType)];
}
@end

@implementation PhxMTLArgument
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)type { return _type; }
- (MTLBindingAccess)access { return _access; }
- (NSUInteger)index { return _index; }
- (BOOL)isActive { return _active; }
- (BOOL)isUsed { return _active; }
- (BOOL)isArgument { return YES; }
- (NSUInteger)arrayLength { return _arrayLength ? _arrayLength : 1u; }
- (NSUInteger)bufferAlignment { return _bufAlign ? _bufAlign : 16u; }
- (NSUInteger)bufferDataSize { return _bufSize; }
- (MTLDataType)bufferDataType { return _bufDataType; }
- (id)bufferStructType { return _bufStruct; }
- (id)bufferPointerType { return _bufPtr; }
- (MTLTextureType)textureType { return _texType; }
- (MTLDataType)textureDataType { return _texDataType; }
- (BOOL)isDepthTexture { return _depth; }
- (NSUInteger)threadgroupMemoryAlignment { return _tgAlign ? _tgAlign : 16u; }
- (NSUInteger)threadgroupMemoryDataSize { return _tgSize; }
- (NSUInteger)imageblockDataSize { return _imageblockDataSize; }
- (MTLDataType)imageblockDataType { return _imageblockDataType; }
- (id)dataTypeDescription
{
    if (_dataTypeDescription) {
        return _dataTypeDescription;
    }
    if (_bufStruct) {
        return _bufStruct;
    }
    if (_bufPtr) {
        return _bufPtr;
    }
    PhxMTLType *t = [[PhxMTLType alloc] init];
    t->_dataType = (_type == MTLBindingTypeTexture)
                       ? MTLDataTypeTexture
                       : (_type == MTLBindingTypeSampler ? MTLDataTypeSampler : _bufDataType);
    return t;
}
- (MTLDataType)dataType
{
    return _dataTypeDescription ? _dataTypeDescription->_dataType : _bufDataType;
}
- (NSString *)description
{
    return [NSString stringWithFormat:@"<PhxMTLArgument %@ type=%lu idx=%lu size=%lu>",
                                      self.name,
                                      static_cast<unsigned long>(_type),
                                      static_cast<unsigned long>(_index),
                                      static_cast<unsigned long>(_bufSize)];
}
@end

@implementation PhxMTLBufferArgument
@dynamic access, argument, bufferAlignment, bufferDataSize, bufferDataType,
         bufferPointerType, bufferStructType, index, name, type, used;
@end

@implementation PhxMTLTextureArgument
@dynamic access, argument, arrayLength, depthTexture, index, name,
         textureDataType, textureType, type, used;
@end

@implementation PhxMTLStageInArgument
- (BOOL)isArgument { return NO; }
@end

@implementation PhxMTLFunctionConstant
- (NSString *)name { return _name ?: @""; }
- (MTLDataType)type { return _type; }
- (NSUInteger)index { return _index; }
- (BOOL)required { return _required; }
@end

@implementation PhxMTLRenderPipelineReflection
- (NSArray *)vertexArguments { return _vertexArguments ?: @[]; }
- (NSArray *)fragmentArguments { return _fragmentArguments ?: @[]; }
- (NSArray *)tileArguments { return _tileArguments ?: @[]; }
- (NSArray *)vertexBindings { return _vertexArguments ?: @[]; }
- (NSArray *)fragmentBindings { return _fragmentArguments ?: @[]; }
- (NSArray *)tileBindings { return _tileArguments ?: @[]; }
- (NSArray *)objectBindings { return _objectBindings ?: @[]; }
- (NSArray *)meshBindings { return _meshBindings ?: @[]; }
- (NSArray *)vertexBuiltInArguments { return @[]; }
- (NSArray *)postVertexDumpArguments { return @[]; }
- (NSArray *)builtInArguments { return @[]; }
- (NSData *)vertexPluginReturnData { return _vertexPluginReturnData; }
- (NSData *)fragmentPluginReturnData { return _fragmentPluginReturnData; }
- (NSDictionary *)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0ull; }
- (uint32_t)traceBufferIndex { return 0u; }
@end

@implementation PhxMTLComputePipelineReflection
- (NSArray *)arguments { return _arguments ?: @[]; }
- (NSArray *)bindings { return _arguments ?: @[]; }
- (NSArray *)builtInArguments { return @[]; }
- (NSData *)pluginReturnData { return _pluginReturnData; }
- (NSDictionary *)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0ull; }
- (uint32_t)traceBufferIndex { return 0u; }
@end

id phx_build_compute_reflection(PhxMTLFunction *fn)
{
    PhxMTLComputePipelineReflection *r = [[PhxMTLComputePipelineReflection alloc] init];
    r->_arguments = fn ? [fn phxArguments] : @[];
    r->_pluginReturnData = fn ? fn->_pluginReturnData : nil;
    return r;
}

id phx_build_render_reflection_with_fns(MTLRenderPipelineDescriptor *desc,
                                        PhxMTLFunction *vsFn,
                                        PhxMTLFunction *fsFn)
{
    PhxMTLRenderPipelineReflection *r = [[PhxMTLRenderPipelineReflection alloc] init];
    if (!vsFn && desc && [(id)desc.vertexFunction isKindOfClass:[PhxMTLFunction class]]) {
        vsFn = static_cast<PhxMTLFunction *>(desc.vertexFunction);
    }
    if (!fsFn && desc && [(id)desc.fragmentFunction isKindOfClass:[PhxMTLFunction class]]) {
        fsFn = static_cast<PhxMTLFunction *>(desc.fragmentFunction);
    }

    NSMutableArray *vArgs = [NSMutableArray array];
    MTLVertexDescriptor *vd = desc ? desc.vertexDescriptor : nil;
    if (vd && vsFn) {
        NSMutableSet<NSNumber *> *usedLocs = [NSMutableSet set];
        for (MTLVertexAttribute *va in [vsFn vertexAttributes]) {
            if (va.isActive) {
                [usedLocs addObject:@(va.attributeIndex)];
            }
        }
        NSMutableIndexSet *bufs = [NSMutableIndexSet indexSet];
        NSMutableIndexSet *live = [NSMutableIndexSet indexSet];
        for (NSUInteger i = 0u; i < 31u; ++i) {
            MTLVertexAttributeDescriptor *ad = vd.attributes[i];
            if (!ad || ad.format == MTLVertexFormatInvalid || ad.bufferIndex >= 31u) continue;
            [bufs addIndex:ad.bufferIndex];
            if ([usedLocs containsObject:@(i)]) {
                [live addIndex:ad.bufferIndex];
            }
        }
        __block NSUInteger n = 0u;
        [bufs enumerateIndexesUsingBlock:^(NSUInteger bi, BOOL *stop) {
            (void)stop;
            PhxMTLStageInArgument *a = [[PhxMTLStageInArgument alloc] init];
            a->_type = MTLBindingTypeBuffer;
            a->_index = bi;
            a->_active = [live containsIndex:bi];
            a->_arrayLength = 1u;
            a->_bufAlign = 4u;
            a->_access = MTLBindingAccessReadOnly;
            MTLVertexBufferLayoutDescriptor *lay = vd.layouts[bi];
            a->_bufSize = lay ? lay.stride : 0u;
            a->_bufDataType = MTLDataTypeStruct;
            a->_name = [NSString stringWithFormat:@"vertexBuffer.%lu", static_cast<unsigned long>(n++)];
            [vArgs addObject:a];
        }];
    }
    if (vsFn) {
        [vArgs addObjectsFromArray:[vsFn phxArguments]];
    }
    r->_vertexArguments = [vArgs copy];
    r->_fragmentArguments = fsFn ? [fsFn phxArguments] : @[];
    r->_tileArguments = @[];
    r->_objectBindings = @[];
    r->_meshBindings = @[];
    r->_vertexPluginReturnData = vsFn ? vsFn->_pluginReturnData : nil;
    r->_fragmentPluginReturnData = fsFn ? fsFn->_pluginReturnData : nil;
    return r;
}

id phx_build_render_reflection(MTLRenderPipelineDescriptor *desc)
{
    return phx_build_render_reflection_with_fns(desc, nil, nil);
}

/* ==========================================================================
 * Lazy in-process OpenGL GLCoreIR -> AIR lowering bridge
 * (strictly lazy dlopen of Apple's libGLDPlugin32023 + GPUCompiler libLLVM
 *  ONLY when an OpenGL-over-Metal app submits GLCoreIR / pluginData;
 *  ZERO link-time dependency on LLVM, Vulkan, or RADV.)
 * ========================================================================== */
namespace {

struct PhxGlApi {
    void *(*LLVMContextCreate)(void);
    void (*LLVMContextDispose)(void *);
    void (*LLVMDisposeModule)(void *);
    void *(*LLVMWriteBitcodeToMemoryBuffer)(void *);
    const char *(*LLVMGetBufferStart)(void *);
    size_t (*LLVMGetBufferSize)(void *);
    void (*LLVMDisposeMemoryBuffer)(void *);
    void (*oglInitialize)(void);
    void *(*oglGenerateIR)(void *llvmCtx,
                           const void *glirBytes, size_t glirLen,
                           const void *pluginBytes, size_t pluginLen,
                           void **outReturnPtr, size_t *outReturnLen);
    bool ready;
};

static PhxGlApi gPhxGlApi{};
static dispatch_once_t gPhxGlInitOnce = 0;
static pthread_mutex_t gPhxGlLowerLock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSArray<NSData *> *> *gPhxGlCache = nil;
static NSMutableArray<NSString *> *gPhxGlCacheOrder = nil;
static constexpr NSUInteger kPhxGlCacheMaxEntries = 512u;

static bool phx_gl_ensure_loaded(void)
{
    dispatch_once(&gPhxGlInitOnce, ^{
        void *llvmH = dlopen(
            "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib",
            RTLD_LAZY | RTLD_LOCAL);
        void *gldH = dlopen(
            "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib",
            RTLD_LAZY | RTLD_LOCAL);
        if (!llvmH || !gldH) {
            if (phx_diag_level() >= 1) {
                phx_diag_log("gl_lower: dlopen failed llvm=%p gld=%p err=%s",
                             llvmH, gldH, dlerror() ?: "none");
            }
            return;
        }
        gPhxGlApi.LLVMContextCreate =
            reinterpret_cast<void *(*)(void)>(dlsym(llvmH, "LLVMContextCreate"));
        gPhxGlApi.LLVMContextDispose =
            reinterpret_cast<void (*)(void *)>(dlsym(llvmH, "LLVMContextDispose"));
        gPhxGlApi.LLVMDisposeModule =
            reinterpret_cast<void (*)(void *)>(dlsym(llvmH, "LLVMDisposeModule"));
        gPhxGlApi.LLVMWriteBitcodeToMemoryBuffer =
            reinterpret_cast<void *(*)(void *)>(dlsym(llvmH, "LLVMWriteBitcodeToMemoryBuffer"));
        gPhxGlApi.LLVMGetBufferStart =
            reinterpret_cast<const char *(*)(void *)>(dlsym(llvmH, "LLVMGetBufferStart"));
        gPhxGlApi.LLVMGetBufferSize =
            reinterpret_cast<size_t (*)(void *)>(dlsym(llvmH, "LLVMGetBufferSize"));
        gPhxGlApi.LLVMDisposeMemoryBuffer =
            reinterpret_cast<void (*)(void *)>(dlsym(llvmH, "LLVMDisposeMemoryBuffer"));
        gPhxGlApi.oglInitialize =
            reinterpret_cast<void (*)(void)>(dlsym(gldH, "oglCodeGenServiceInitialize"));
        gPhxGlApi.oglGenerateIR =
            reinterpret_cast<void *(*)(void *, const void *, size_t, const void *, size_t, void **, size_t *)>(
                dlsym(gldH, "oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData"));
        if (gPhxGlApi.LLVMContextCreate &&
            gPhxGlApi.LLVMContextDispose &&
            gPhxGlApi.LLVMDisposeModule &&
            gPhxGlApi.LLVMWriteBitcodeToMemoryBuffer &&
            gPhxGlApi.LLVMGetBufferStart &&
            gPhxGlApi.LLVMGetBufferSize &&
            gPhxGlApi.LLVMDisposeMemoryBuffer &&
            gPhxGlApi.oglInitialize &&
            gPhxGlApi.oglGenerateIR) {
            gPhxGlApi.oglInitialize();
            gPhxGlApi.ready = true;
        }
    });
    return gPhxGlApi.ready;
}

static NSString *phx_gl_cache_key(NSData *glir, NSData *pluginData)
{
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const uint64_t l1 = glir ? static_cast<uint64_t>(glir.length) : 0ull;
    const uint64_t l2 = pluginData ? static_cast<uint64_t>(pluginData.length) : 0ull;
    CC_SHA256_Update(&ctx, &l1, sizeof(l1));
    if (l1 > 0ull) {
        CC_SHA256_Update(&ctx, glir.bytes, static_cast<CC_LONG>(l1));
    }
    CC_SHA256_Update(&ctx, &l2, sizeof(l2));
    if (l2 > 0ull) {
        CC_SHA256_Update(&ctx, pluginData.bytes, static_cast<CC_LONG>(l2));
    }
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        hex[i * 2] = kHex[digest[i] >> 4];
        hex[i * 2 + 1] = kHex[digest[i] & 0xFu];
    }
    hex[CC_SHA256_DIGEST_LENGTH * 2] = '\0';
    return [NSString stringWithUTF8String:hex];
}

static NSData *phx_gl_lower_ir(NSData *glirData,
                               NSData *pluginData,
                               NSData *__autoreleasing *outPluginReturnData,
                               NSError *__autoreleasing *err)
{
    if (outPluginReturnData) *outPluginReturnData = nil;
    if (err) *err = nil;
    if (!glirData || glirData.length == 0u) {
        if (err) *err = phx_mtl_make_error(@"GLIR lower: empty input bitcode", 340);
        return nil;
    }
    if (!phx_gl_ensure_loaded()) {
        if (err) *err = phx_mtl_make_error(@"GLIR lower: libGLDPlugin32023 unavailable", 341);
        return nil;
    }

    NSString *key = phx_gl_cache_key(glirData, pluginData);
    pthread_mutex_lock(&gPhxGlLowerLock);
    if (!gPhxGlCache) {
        gPhxGlCache = [NSMutableDictionary dictionary];
        gPhxGlCacheOrder = [NSMutableArray array];
    }
    NSArray<NSData *> *cached = gPhxGlCache[key];
    if (cached && cached.count >= 1u) {
        NSData *airHit = cached[0];
        NSData *retHit = (cached.count >= 2u && cached[1].length > 0u) ? cached[1] : nil;
        pthread_mutex_unlock(&gPhxGlLowerLock);
        if (outPluginReturnData) *outPluginReturnData = retHit;
        return airHit;
    }

    void *llvmCtx = gPhxGlApi.LLVMContextCreate();
    if (!llvmCtx) {
        pthread_mutex_unlock(&gPhxGlLowerLock);
        if (err) *err = phx_mtl_make_error(@"GLIR lower: LLVMContextCreate failed", 342);
        return nil;
    }

    void *retPtr = nullptr;
    size_t retLen = 0u;
    void *mod = gPhxGlApi.oglGenerateIR(
        llvmCtx,
        glirData.bytes,
        glirData.length,
        pluginData ? pluginData.bytes : nullptr,
        pluginData ? pluginData.length : 0u,
        &retPtr,
        &retLen);

    NSData *airData = nil;
    NSData *retData = nil;
    if (retPtr && retLen > 0u) {
        retData = [NSData dataWithBytes:retPtr length:retLen];
    }
    if (retPtr) {
        free(retPtr);
        retPtr = nullptr;
    }

    if (mod) {
        void *mb = gPhxGlApi.LLVMWriteBitcodeToMemoryBuffer(mod);
        if (mb) {
            const char *buf = gPhxGlApi.LLVMGetBufferStart(mb);
            const size_t sz = gPhxGlApi.LLVMGetBufferSize(mb);
            if (buf && sz > 0u) {
                airData = [NSData dataWithBytes:buf length:sz];
            }
            gPhxGlApi.LLVMDisposeMemoryBuffer(mb);
        }
        gPhxGlApi.LLVMDisposeModule(mod);
    }
    gPhxGlApi.LLVMContextDispose(llvmCtx);

    if (airData && airData.length > 0u) {
        if (gPhxGlCacheOrder.count >= kPhxGlCacheMaxEntries) {
            NSString *evict = gPhxGlCacheOrder.firstObject;
            if (evict) {
                [gPhxGlCache removeObjectForKey:evict];
                [gPhxGlCacheOrder removeObjectAtIndex:0u];
            }
        }
        gPhxGlCache[key] = retData ? @[airData, retData] : @[airData, [NSData data]];
        [gPhxGlCacheOrder addObject:key];
    }
    pthread_mutex_unlock(&gPhxGlLowerLock);

    if (!airData || airData.length == 0u) {
        if (err) {
            *err = phx_mtl_make_error(@"GLIR lower: oglCodeGenService returned empty AIR module", 343);
        }
        return nil;
    }
    if (outPluginReturnData) *outPluginReturnData = retData;
    return airData;
}

static NSData *phx_flatten_nsdata_obj(id obj)
{
    if (!obj) return nil;
    if ([obj isKindOfClass:[NSData class]]) {
        NSData *d = static_cast<NSData *>(obj);
        return (d.length > 0u) ? [NSData dataWithBytes:d.bytes length:d.length] : nil;
    }
    return nil;
}

} /* anonymous namespace */

PhxMTLFunction *phx_resolve_gl_function(PhxMTLDevice *device,
                                        id<MTLFunction> fn,
                                        NSError *__autoreleasing *err)
{
    if (err) *err = nil;
    if (!device || !fn) return nil;
    if ([(id)fn isKindOfClass:[PhxMTLFunction class]]) {
        return static_cast<PhxMTLFunction *>(fn);
    }

    SEL bcIntSel = sel_registerName("bitcodeDataInternal");
    SEL bcSel = sel_registerName("bitcodeData");
    SEL pdSel = sel_registerName("pluginData");
    SEL btSel = sel_registerName("bitcodeType");

    id rawBc = nil;
    if ([(id)fn respondsToSelector:bcIntSel]) {
        rawBc = ((id (*)(id, SEL))objc_msgSend)(fn, bcIntSel);
    } else if ([(id)fn respondsToSelector:bcSel]) {
        rawBc = ((id (*)(id, SEL))objc_msgSend)(fn, bcSel);
    }
    NSData *bcData = phx_flatten_nsdata_obj(rawBc);
    if (!bcData || bcData.length < 4u) {
        return nil;
    }

    id rawPd = [(id)fn respondsToSelector:pdSel]
                   ? ((id (*)(id, SEL))objc_msgSend)(fn, pdSel)
                   : nil;
    NSData *pluginData = phx_flatten_nsdata_obj(rawPd);
    const uint8_t bt = [(id)fn respondsToSelector:btSel]
                           ? ((uint8_t (*)(id, SEL))objc_msgSend)(fn, btSel)
                           : 0u;

    const uint8_t *b = static_cast<const uint8_t *>(bcData.bytes);
    const bool isMtlb = (bcData.length >= 4u && b[0] == 'M' && b[1] == 'T' && b[2] == 'L' && b[3] == 'B');

    NSData *airData = bcData;
    NSData *pluginRet = nil;
    if (!isMtlb && (bt != 0u || (pluginData && pluginData.length > 0u))) {
        airData = phx_gl_lower_ir(bcData, pluginData, &pluginRet, err);
        if (!airData) {
            return nil;
        }
    }

    PhxMTLLibrary *lib = [[PhxMTLLibrary alloc] initWithDevice:device mtlbData:airData error:err];
    if (!lib) {
        return nil;
    }

    NSString *fnName = nil;
    if ([(id)fn respondsToSelector:@selector(name)]) {
        NSString *cand = fn.name;
        if (cand.length > 0u && lib->_stageByName[cand] != nil) {
            fnName = cand;
        }
    }
    if (!fnName) {
        fnName = lib->_functionNames.firstObject ?: @"*";
    }
    MTLFunctionType fnType = MTLFunctionTypeKernel;
    if ([(id)fn respondsToSelector:@selector(functionType)]) {
        fnType = fn.functionType;
    } else if (lib->_stageByName[fnName]) {
        fnType = static_cast<MTLFunctionType>([lib->_stageByName[fnName] unsignedIntegerValue]);
    }

    PhxMTLFunction *outFn = [[PhxMTLFunction alloc] initWithLibrary:lib name:fnName type:fnType];
    if (outFn) {
        outFn->_pluginReturnData = pluginRet;
    }
    return outFn;
}

/* ==========================================================================
 * PhxMTLFunction
 * ========================================================================== */
@implementation PhxMTLFunction

- (instancetype)initWithLibrary:(PhxMTLLibrary *)lib
                           name:(NSString *)name
                           type:(MTLFunctionType)type
{
    self = [super init];
    if (!self) {
        return nil;
    }
    _library = lib;
    _name = [name copy];
    _functionType = type;
    return self;
}

- (id<MTLDevice>)device
{
    return _library ? _library->_device : nil;
}

- (NSString *)name
{
    if (_functionDescriptor && _functionDescriptor.specializedName.length > 0u) {
        return _functionDescriptor.specializedName;
    }
    return _name;
}

- (MTLFunctionType)functionType
{
    return _functionType;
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

static MTLDataType phx_stitch_scalar_datatype(const std::string &tag)
{
    if (tag == "air.float_type")  return MTLDataTypeFloat;
    if (tag == "air.half_type")   return MTLDataTypeHalf;
    if (tag == "air.bfloat_type") return MTLDataTypeBFloat;
    if (tag == "air.int_type")    return MTLDataTypeInt;
    if (tag == "air.uint_type")   return MTLDataTypeUInt;
    if (tag == "air.short_type")  return MTLDataTypeShort;
    if (tag == "air.ushort_type") return MTLDataTypeUShort;
    if (tag == "air.char_type")   return MTLDataTypeChar;
    if (tag == "air.uchar_type")  return MTLDataTypeUChar;
    if (tag == "air.bool_type")   return MTLDataTypeBool;
    if (tag == "air.long_type")   return MTLDataTypeLong;
    if (tag == "air.ulong_type")  return MTLDataTypeULong;
    return MTLDataTypeNone;
}

static MTLDataType phx_stitch_vector_datatype(MTLDataType base, uint64_t count)
{
    if (count < 2u || count > 4u) {
        return base;
    }
    switch (base) {
    case MTLDataTypeFloat:
    case MTLDataTypeHalf:
    case MTLDataTypeBFloat:
    case MTLDataTypeInt:
    case MTLDataTypeUInt:
    case MTLDataTypeShort:
    case MTLDataTypeUShort:
    case MTLDataTypeChar:
    case MTLDataTypeUChar:
    case MTLDataTypeBool:
    case MTLDataTypeLong:
    case MTLDataTypeULong:
        return static_cast<MTLDataType>(static_cast<NSUInteger>(base) + (count - 1u));
    default:
        return base;
    }
}

static MTLDataType phx_stitch_matrix_datatype(MTLDataType base, uint64_t cols, uint64_t rows)
{
    if (cols < 2u || cols > 4u || rows < 2u || rows > 4u) {
        return MTLDataTypeNone;
    }
    const NSUInteger idx = static_cast<NSUInteger>((cols - 2u) * 3u + (rows - 2u));
    if (base == MTLDataTypeFloat) {
        return static_cast<MTLDataType>(static_cast<NSUInteger>(MTLDataTypeFloat2x2) + idx);
    }
    if (base == MTLDataTypeHalf) {
        return static_cast<MTLDataType>(static_cast<NSUInteger>(MTLDataTypeHalf2x2) + idx);
    }
    return MTLDataTypeNone;
}

static PhxMTLType *phx_parse_stitch_type_node(const nm::air::AirModule &mod,
                                              uint32_t typeMdId,
                                              int depth)
{
    if (depth > 12) {
        return nil;
    }
    const nm::air::AirMetadata *node = phx_get_md(mod, typeMdId);
    if (!node || node->kind != nm::air::MdKind::Node || node->operands.empty()) {
        return nil;
    }
    std::string tag;
    if (!phx_md_str(mod, node->operands[0], tag)) {
        return nil;
    }
    if (tag == "air.stitching_type") {
        return (node->operands.size() >= 2u)
                   ? phx_parse_stitch_type_node(mod, node->operands[1], depth + 1)
                   : nil;
    }

    const MTLDataType scalarDt = phx_stitch_scalar_datatype(tag);
    if (scalarDt != MTLDataTypeNone) {
        PhxMTLType *t = [[PhxMTLType alloc] init];
        t->_dataType = scalarDt;
        return t;
    }

    if (tag == "air.void_type") {
        PhxMTLType *t = [[PhxMTLType alloc] init];
        t->_dataType = MTLDataTypeNone;
        return t;
    }

    if (tag == "air.vector_type" && node->operands.size() >= 6u) {
        PhxMTLType *elem = phx_parse_stitch_type_node(mod, node->operands[4], depth + 1);
        uint64_t count = 0u;
        if (elem && phx_md_uint(mod, node->operands[5], count)) {
            PhxMTLType *t = [[PhxMTLType alloc] init];
            t->_dataType = phx_stitch_vector_datatype(elem->_dataType, count);
            return t;
        }
        return nil;
    }

    if (tag == "air.matrix_type" && node->operands.size() >= 7u) {
        PhxMTLType *elem = phx_parse_stitch_type_node(mod, node->operands[4], depth + 1);
        uint64_t cols = 0u, rows = 0u;
        if (elem && phx_md_uint(mod, node->operands[5], cols) &&
            phx_md_uint(mod, node->operands[6], rows)) {
            PhxMTLType *t = [[PhxMTLType alloc] init];
            t->_dataType = phx_stitch_matrix_datatype(elem->_dataType, cols, rows);
            return t;
        }
        return nil;
    }

    if (tag == "air.struct_type") {
        PhxMTLStructType *st = [[PhxMTLStructType alloc] init];
        st->_dataType = MTLDataTypeStruct;
        std::string sname;
        if (node->operands.size() >= 5u && phx_md_str(mod, node->operands[4], sname)) {
            st->_typeName = [NSString stringWithUTF8String:sname.c_str()];
        }
        NSMutableArray<PhxMTLStructMember *> *members = [NSMutableArray array];
        if (node->operands.size() >= 6u) {
            const nm::air::AirMetadata *fieldsMd = phx_get_md(mod, node->operands[5]);
            if (fieldsMd && fieldsMd->kind == nm::air::MdKind::Node) {
                for (uint32_t fId : fieldsMd->operands) {
                    const nm::air::AirMetadata *fmd = phx_get_md(mod, fId);
                    if (!fmd || fmd->kind != nm::air::MdKind::Node || fmd->operands.size() < 5u) {
                        continue;
                    }
                    std::string ftag;
                    if (!phx_md_str(mod, fmd->operands[0], ftag) || ftag != "air.record_field") {
                        continue;
                    }
                    uint64_t foff = 0u;
                    (void)phx_md_uint(mod, fmd->operands[1], foff);
                    PhxMTLType *ft = phx_parse_stitch_type_node(mod, fmd->operands[3], depth + 1);
                    std::string fname;
                    (void)phx_md_str(mod, fmd->operands[4], fname);

                    PhxMTLStructMember *mem = [[PhxMTLStructMember alloc] init];
                    mem->_name = (!fname.empty() ? [NSString stringWithUTF8String:fname.c_str()] : nil) ?: @"";
                    mem->_offset = static_cast<NSUInteger>(foff);
                    mem->_dataType = ft ? ft->_dataType : MTLDataTypeNone;
                    if ([ft isKindOfClass:[PhxMTLStructType class]]) {
                        mem->_structType = static_cast<PhxMTLStructType *>(ft);
                    } else if ([ft isKindOfClass:[PhxMTLArrayType class]]) {
                        mem->_arrayType = static_cast<PhxMTLArrayType *>(ft);
                    } else if ([ft isKindOfClass:[PhxMTLTextureReferenceType class]]) {
                        mem->_texRefType = static_cast<PhxMTLTextureReferenceType *>(ft);
                    } else if ([ft isKindOfClass:[PhxMTLPointerType class]]) {
                        mem->_ptrType = static_cast<PhxMTLPointerType *>(ft);
                    }
                    [members addObject:mem];
                }
            }
        }
        st->_members = [members copy];
        return st;
    }

    if ((tag == "air.array_of_type" || tag == "air.array_type") && node->operands.size() >= 6u) {
        PhxMTLType *elem = phx_parse_stitch_type_node(mod, node->operands[4], depth + 1);
        uint64_t totalSz = 0u, count = 0u;
        (void)phx_md_uint(mod, node->operands[1], totalSz);
        (void)phx_md_uint(mod, node->operands[5], count);
        PhxMTLArrayType *arr = [[PhxMTLArrayType alloc] init];
        arr->_dataType = MTLDataTypeArray;
        arr->_elem = elem ? elem->_dataType : MTLDataTypeNone;
        arr->_len = static_cast<NSUInteger>(count);
        arr->_stride = (count > 0u) ? static_cast<NSUInteger>(totalSz / count) : 0u;
        if ([elem isKindOfClass:[PhxMTLStructType class]]) {
            arr->_elemStruct = static_cast<PhxMTLStructType *>(elem);
        } else if ([elem isKindOfClass:[PhxMTLArrayType class]]) {
            arr->_elemArray = static_cast<PhxMTLArrayType *>(elem);
        } else if ([elem isKindOfClass:[PhxMTLTextureReferenceType class]]) {
            arr->_elemTexRef = static_cast<PhxMTLTextureReferenceType *>(elem);
        } else if ([elem isKindOfClass:[PhxMTLPointerType class]]) {
            arr->_elemPtr = elem;
        }
        return arr;
    }

    if (tag.rfind("air.texture_", 0) == 0 || tag.rfind("air.depth_", 0) == 0) {
        PhxMTLTextureReferenceType *tr = [[PhxMTLTextureReferenceType alloc] init];
        tr->_dataType = MTLDataTypeTexture;
        tr->_depth = (tag.find("depth") != std::string::npos) ? YES : NO;
        const bool isArr = (tag.find("array") != std::string::npos);
        if (tag.find("buffer") != std::string::npos) {
            tr->_texType = MTLTextureTypeTextureBuffer;
        } else if (tag.find("2d_ms") != std::string::npos) {
            tr->_texType = isArr ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample;
        } else if (tag.find("cube") != std::string::npos) {
            tr->_texType = isArr ? MTLTextureTypeCubeArray : MTLTextureTypeCube;
        } else if (tag.find("3d") != std::string::npos) {
            tr->_texType = MTLTextureType3D;
        } else if (tag.find("1d") != std::string::npos) {
            tr->_texType = isArr ? MTLTextureType1DArray : MTLTextureType1D;
        } else {
            tr->_texType = isArr ? MTLTextureType2DArray : MTLTextureType2D;
        }
        PhxMTLType *elem = (node->operands.size() >= 5u)
                               ? phx_parse_stitch_type_node(mod, node->operands[4], depth + 1)
                               : nil;
        tr->_texDataType = elem ? elem->_dataType : MTLDataTypeFloat;
        std::string accStr;
        if (node->operands.size() >= 6u && phx_md_str(mod, node->operands[5], accStr)) {
            if (accStr == "write") tr->_access = MTLBindingAccessWriteOnly;
            else if (accStr == "read_write") tr->_access = MTLBindingAccessReadWrite;
            else tr->_access = MTLBindingAccessReadOnly;
        } else {
            tr->_access = MTLBindingAccessReadOnly;
        }
        return tr;
    }

    if (tag == "air.sampler_type") {
        PhxMTLType *t = [[PhxMTLType alloc] init];
        t->_dataType = MTLDataTypeSampler;
        return t;
    }

    if (tag == "air.pointer_type" ||
        tag == "air.lvalue_reference_type" ||
        tag == "air.rvalue_reference_type") {
        PhxMTLType *ptee = (node->operands.size() >= 5u)
                               ? phx_parse_stitch_type_node(mod, node->operands[4], depth + 1)
                               : nil;
        PhxMTLPointerType *pt = [[PhxMTLPointerType alloc] init];
        pt->_dataType = MTLDataTypePointer;
        pt->_elem = ptee ? ptee->_dataType : MTLDataTypeNone;
        pt->_access = MTLBindingAccessReadOnly;
        if ([ptee isKindOfClass:[PhxMTLStructType class]]) {
            pt->_elemStruct = static_cast<PhxMTLStructType *>(ptee);
        } else if ([ptee isKindOfClass:[PhxMTLArrayType class]]) {
            pt->_elemArray = static_cast<PhxMTLArrayType *>(ptee);
        }
        return pt;
    }

    return nil;
}

static bool phx_parse_stitching_reflection(const nm::air::AirModule &mod,
                                           const std::string &fnName,
                                           const std::string &fnBase,
                                           PhxMTLType *__strong *outReturnType,
                                           NSMutableArray<PhxMTLArgument *> *outArgs)
{
    auto it = mod.named_metadata.find("air.visible");
    if (it == mod.named_metadata.end() || it->second.empty()) {
        return false;
    }

    const nm::air::AirMetadata *matchedVis = nullptr;
    for (uint32_t nid : it->second) {
        const nm::air::AirMetadata *vis = phx_get_md(mod, nid);
        if (!vis || vis->kind != nm::air::MdKind::Node || vis->operands.empty()) {
            continue;
        }
        const nm::air::AirMetadata *fnMd = phx_get_md(mod, vis->operands[0]);
        if (!fnMd || fnMd->kind != nm::air::MdKind::Value) {
            continue;
        }
        const nm::air::AirFunction *f = mod.lookup_function(fnMd->val_id);
        if (!f) {
            continue;
        }
        if (f->name == fnName ||
            (!fnBase.empty() && nm::air::extract_itanium_base_name(f->name) == fnBase)) {
            matchedVis = vis;
            break;
        }
    }
    if (!matchedVis && it->second.size() == 1u) {
        matchedVis = phx_get_md(mod, it->second[0]);
    }
    if (!matchedVis || matchedVis->kind != nm::air::MdKind::Node) {
        return false;
    }

    const nm::air::AirMetadata *si = nullptr;
    for (size_t opi = 1u; opi < matchedVis->operands.size(); ++opi) {
        const nm::air::AirMetadata *cand = phx_get_md(mod, matchedVis->operands[opi]);
        std::string tag;
        if (cand && cand->kind == nm::air::MdKind::Node && !cand->operands.empty() &&
            phx_md_str(mod, cand->operands[0], tag) && tag == "air.stitching_info") {
            si = cand;
            break;
        }
    }

    bool parsedAny = false;
    if (si && si->operands.size() >= 2u) {
        PhxMTLType *retType = phx_parse_stitch_type_node(mod, si->operands[1], 0);
        if (retType && outReturnType) {
            *outReturnType = retType;
            parsedAny = true;
        }
        uint32_t argIdx = 0u;
        for (size_t k = 2u; k < si->operands.size(); ++k) {
            const nm::air::AirMetadata *argMd = phx_get_md(mod, si->operands[k]);
            if (!argMd || argMd->kind != nm::air::MdKind::Node || argMd->operands.size() < 2u) {
                continue;
            }
            std::string atag;
            if (!phx_md_str(mod, argMd->operands[0], atag) || atag != "air.stitching_argument") {
                continue;
            }
            PhxMTLType *dtDesc = phx_parse_stitch_type_node(mod, argMd->operands[1], 0);
            std::string aname;
            if (argMd->operands.size() >= 3u) {
                (void)phx_md_str(mod, argMd->operands[2], aname);
            }
            PhxMTLArgument *a = [[PhxMTLArgument alloc] init];
            NSString *fb = [NSString stringWithFormat:@"arg%u", argIdx];
            a->_name = (!aname.empty() ? [NSString stringWithUTF8String:aname.c_str()] : nil) ?: fb;
            a->_index = argIdx++;
            a->_type = (dtDesc && dtDesc->_dataType == MTLDataTypeStruct) ? 29u : 18u;
            a->_access = MTLBindingAccessReadOnly;
            a->_active = NO;
            a->_arrayLength = 1u;
            a->_dataTypeDescription = dtDesc;
            a->_bufDataType = dtDesc ? dtDesc->_dataType : MTLDataTypeNone;
            if ([dtDesc isKindOfClass:[PhxMTLStructType class]]) {
                a->_bufStruct = static_cast<PhxMTLStructType *>(dtDesc);
            }
            if (outArgs) {
                [outArgs addObject:a];
            }
            parsedAny = true;
        }
    }

    /* Fallback return type from air.visible outputs if stitching_info had none. */
    if (outReturnType && !(*outReturnType) && matchedVis->operands.size() >= 2u) {
        const nm::air::AirMetadata *outs = phx_get_md(mod, matchedVis->operands[1]);
        if (outs && outs->kind == nm::air::MdKind::Node) {
            for (uint32_t oid : outs->operands) {
                const nm::air::AirMetadata *omd = phx_get_md(mod, oid);
                if (!omd || omd->kind != nm::air::MdKind::Node) continue;
                for (size_t j = 0u; j + 1u < omd->operands.size(); ++j) {
                    std::string k, tn;
                    if (phx_md_str(mod, omd->operands[j], k) && k == "air.arg_type_name" &&
                        phx_md_str(mod, omd->operands[j + 1u], tn)) {
                        MTLDataType dt = phx_mtl_datatype_from_air_name(tn, MTLDataTypeNone);
                        if (dt != MTLDataTypeNone) {
                            PhxMTLType *rt = [[PhxMTLType alloc] init];
                            rt->_dataType = dt;
                            *outReturnType = rt;
                            parsedAny = true;
                            break;
                        }
                    }
                }
                if (*outReturnType) break;
            }
        }
    }
    return parsedAny;
}

- (void)phxEnsureReflectionParsed
{
    @synchronized(self) {
        if (_reflParsed) {
            return;
        }
        _reflParsed = YES;
        _returnType = nil;
        _vertexAttributes = @[];
        _arguments = @[];
        _funcConstantsDict = @{};

        if (!_library || !_library->_mtlbData || _library->_mtlbData.length < 4u || !_name) {
            return;
        }
        const char *targetUtf8 = _name.UTF8String;
        if (!targetUtf8 || targetUtf8[0] == '\0') {
            return;
        }

        try {
            nm::air::MtlbArchive archive;
            std::string err;
            if (!nm::air::parse_mtlb(static_cast<const uint8_t *>(_library->_mtlbData.bytes),
                                     _library->_mtlbData.length,
                                     /*verify_sha256=*/false,
                                     archive,
                                     err)) {
                return;
            }
            const std::string targetName(targetUtf8);
            const std::string targetBase = nm::air::extract_itanium_base_name(targetName);
            const nm::air::MtlbFunctionEntry *matchedFn = nullptr;
            for (const auto &fn : archive.functions) {
                if (fn.name == targetName) {
                    matchedFn = &fn;
                    break;
                }
            }
            if (!matchedFn && !targetBase.empty()) {
                for (const auto &fn : archive.functions) {
                    if (nm::air::extract_itanium_base_name(fn.name) == targetBase) {
                        matchedFn = &fn;
                        break;
                    }
                }
            }
            if (!matchedFn && archive.functions.size() == 1u && archive.functions[0].name == "*") {
                matchedFn = &archive.functions[0];
            }
            if (!matchedFn || !matchedFn->has_bitcode ||
                !matchedFn->bitcode_ptr || matchedFn->bitcode_size == 0u) {
                return;
            }

            {
                CC_SHA256_CTX sha;
                CC_SHA256_Init(&sha);
                CC_SHA256_Update(&sha, matchedFn->name.data(),
                                 static_cast<CC_LONG>(matchedFn->name.size()));
                CC_SHA256_Update(&sha, matchedFn->bitcode_ptr,
                                 static_cast<CC_LONG>(matchedFn->bitcode_size));
                if (_funcConstPayload && _funcConstPayload.length > 0u) {
                    CC_SHA256_Update(&sha, _funcConstPayload.bytes,
                                     static_cast<CC_LONG>(_funcConstPayload.length));
                }
                CC_SHA256_Final(_bitCodeHash.key, &sha);
                _bitCodeHashValid = YES;
            }

            nm::air::AirModule mod;
            if (!nm::air::parse_air_bitcode(matchedFn->bitcode_ptr,
                                            matchedFn->bitcode_size, mod, err) ||
                !nm::air::parse_air_metadata(mod, err)) {
                return;
            }

            NSMutableDictionary<NSString *, PhxMTLFunctionConstant *> *fcDict = [NSMutableDictionary dictionary];
            for (const auto &fc : mod.func_constants) {
                const std::string &nmStr = !fc.user_name.empty() ? fc.user_name : fc.global_name;
                if (nmStr.empty()) continue;
                NSString *key = [NSString stringWithUTF8String:nmStr.c_str()];
                if (!key) continue;
                PhxMTLFunctionConstant *obj = [[PhxMTLFunctionConstant alloc] init];
                obj->_name = key;
                obj->_type = phx_mtl_datatype_from_air_name(fc.type_name, MTLDataTypeNone);
                obj->_index = fc.index;
                obj->_required = fc.required ? YES : NO;
                fcDict[key] = obj;
            }
            _funcConstantsDict = [fcDict copy];

            const nm::air::AirEntryPointMeta *ep = nullptr;
            for (const auto &cand : mod.entries) {
                if (cand.func_name == matchedFn->name || cand.func_name == targetName) {
                    ep = &cand;
                    break;
                }
            }
            if (!ep && !targetBase.empty()) {
                for (const auto &cand : mod.entries) {
                    if (nm::air::extract_itanium_base_name(cand.func_name) == targetBase) {
                        ep = &cand;
                        break;
                    }
                }
            }
            if (!ep && mod.entries.size() == 1u) {
                ep = &mod.entries[0];
            }
            if (!ep) {
                return;
            }

            nm::air::AirEntryPointMeta epResolved = *ep;
            bool hasDynFcAttrs = false;
            for (const auto &inArg : epResolved.inputs) {
                if (inArg.location_index_global_val_id != UINT32_MAX ||
                    inArg.array_length_global_val_id != UINT32_MAX ||
                    inArg.fc_pred_global_val_id != UINT32_MAX) {
                    hasDynFcAttrs = true;
                    break;
                }
            }
            if (hasDynFcAttrs) {
                std::unordered_map<uint32_t, nm::air::FuncConstBinding> fcMap;
                if (_funcConstEntries.count > 0u && _funcConstPayload != nil) {
                    const uint8_t *pBase = static_cast<const uint8_t *>(_funcConstPayload.bytes);
                    const size_t pLen = _funcConstPayload.length;
                    for (NSValue *val in _funcConstEntries) {
                        PhxFuncConstEntry fe{};
                        [val getValue:&fe size:sizeof(fe)];
                        if (fe.size > 0u && fe.size <= sizeof(nm::air::FuncConstBinding::data) &&
                            fe.offset <= pLen && fe.size <= pLen - fe.offset) {
                            nm::air::FuncConstBinding b{};
                            b.index = fe.index;
                            b.size = fe.size;
                            memcpy(b.data, pBase + fe.offset, fe.size);
                            fcMap[fe.index] = b;
                        }
                    }
                }
                phx_resolve_entry_arg_fc_locations(mod, epResolved, fcMap);
            }

            NSMutableArray<PhxMTLVertexAttribute *> *vAttrs = [NSMutableArray array];
            NSMutableArray<PhxMTLArgument *> *args = [NSMutableArray array];
            NSMutableDictionary<NSNumber *, NSNumber *> *seenKeyToIdx = [NSMutableDictionary dictionary];
            uint32_t nextVtxLoc = 0u;
            auto recordArgDedup = [&](uint64_t dedupKey, PhxMTLArgument *a) {
                NSNumber *k = @(dedupKey);
                NSNumber *prevIdx = seenKeyToIdx[k];
                if (prevIdx) {
                    const NSUInteger pi = prevIdx.unsignedIntegerValue;
                    if (pi < args.count && !args[pi]->_active && a->_active) {
                        args[pi] = a;
                    }
                    return;
                }
                seenKeyToIdx[k] = @(args.count);
                [args addObject:a];
            };

            for (const auto &inArg : epResolved.inputs) {
                if (inArg.kind == nm::air::AirArgKind::VertexInput) {
                    const uint32_t loc = inArg.has_location_index ? inArg.location_index : nextVtxLoc;
                    if (loc + 1u > nextVtxLoc) {
                        nextVtxLoc = loc + 1u;
                    }
                    PhxMTLVertexAttribute *va = [[PhxMTLVertexAttribute alloc] init];
                    va->_index = loc;
                    NSString *fb = [NSString stringWithFormat:@"attribute%u", loc];
                    va->_name = (!inArg.arg_name.empty()
                                     ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                     : nil) ?: fb;
                    va->_dataType = phx_mtl_datatype_from_air_name(inArg.type_name, MTLDataTypeFloat4);
                    va->_active = inArg.unused ? NO : YES;
                    [vAttrs addObject:va];
                    continue;
                }

                if (inArg.kind == nm::air::AirArgKind::Buffer ||
                    inArg.kind == nm::air::AirArgKind::ArgumentBuffer) {
                    if (inArg.address_space == 3u) {
                        const uint64_t dedup = (static_cast<uint64_t>(MTLBindingTypeThreadgroupMemory) << 32) |
                                               inArg.location_index;
                        PhxMTLArgument *a = [[PhxMTLArgument alloc] init];
                        a->_type = MTLBindingTypeThreadgroupMemory;
                        a->_index = inArg.location_index;
                        NSString *fb = [NSString stringWithFormat:@"threadgroup%u", inArg.location_index];
                        a->_name = (!inArg.arg_name.empty()
                                        ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                        : nil) ?: fb;
                        a->_access = MTLBindingAccessReadWrite;
                        a->_active = inArg.unused ? NO : YES;
                        a->_arrayLength = inArg.array_length ? inArg.array_length : 1u;
                        a->_tgAlign = inArg.type_align ? inArg.type_align : 16u;
                        a->_tgSize = inArg.buffer_size ? inArg.buffer_size : inArg.type_size;
                        recordArgDedup(dedup, a);
                        continue;
                    }
                    const uint64_t dedup = (static_cast<uint64_t>(MTLBindingTypeBuffer) << 32) |
                                           inArg.location_index;

                    PhxMTLBufferArgument *a = [[PhxMTLBufferArgument alloc] init];
                    a->_type = MTLBindingTypeBuffer;
                    a->_index = inArg.location_index;
                    NSString *fb = [NSString stringWithFormat:@"buffer%u", inArg.location_index];
                    a->_name = (!inArg.arg_name.empty()
                                    ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                    : nil) ?: fb;
                    a->_access = phx_mtl_access_from_air(inArg.access);
                    a->_active = inArg.unused ? NO : YES;
                    a->_arrayLength = inArg.array_length ? inArg.array_length : 1u;
                    a->_bufAlign = inArg.type_align ? inArg.type_align : 16u;
                    a->_bufSize = inArg.buffer_size ? inArg.buffer_size : inArg.type_size;

                    uint32_t stiEnd = 0u;
                    PhxMTLStructType *st = (inArg.struct_type_info_md_id != 0u)
                                               ? phx_build_struct_type_from_md(mod, inArg.struct_type_info_md_id, &stiEnd, 0)
                                               : nil;
                    if (st) {
                        a->_bufStruct = st;
                        a->_bufDataType = MTLDataTypeStruct;
                        if (a->_bufSize == 0u) {
                            a->_bufSize = stiEnd;
                        }
                    } else {
                        MTLDataType dt = phx_mtl_datatype_from_air_name(inArg.type_name, MTLDataTypeStruct);
                        if (dt == MTLDataTypeTexture || dt == MTLDataTypeSampler) {
                            dt = MTLDataTypeStruct;
                        }
                        a->_bufDataType = dt;
                    }
                    PhxMTLPointerType *pt = [[PhxMTLPointerType alloc] init];
                    pt->_dataType = MTLDataTypePointer;
                    pt->_elem = a->_bufDataType;
                    pt->_access = a->_access;
                    pt->_align = a->_bufAlign;
                    pt->_size = a->_bufSize;
                    pt->_isArgBuf = (inArg.kind == nm::air::AirArgKind::ArgumentBuffer);
                    pt->_elemStruct = a->_bufStruct;
                    a->_bufPtr = pt;
                    recordArgDedup(dedup, a);
                } else if (inArg.kind == nm::air::AirArgKind::Texture) {
                    const uint64_t dedup = (static_cast<uint64_t>(MTLBindingTypeTexture) << 32) |
                                           inArg.location_index;

                    PhxMTLTextureArgument *a = [[PhxMTLTextureArgument alloc] init];
                    a->_type = MTLBindingTypeTexture;
                    a->_index = inArg.location_index;
                    NSString *fb = [NSString stringWithFormat:@"texture%u", inArg.location_index];
                    a->_name = (!inArg.arg_name.empty()
                                    ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                    : nil) ?: fb;
                    a->_access = phx_mtl_access_from_air(inArg.access);
                    a->_active = inArg.unused ? NO : YES;
                    a->_arrayLength = inArg.array_length ? inArg.array_length : 1u;
                    a->_texType = phx_mtl_tex_type_from_air(inArg.tex_dim, inArg.tex_array);
                    a->_texDataType = phx_tex_data_type_from_air_name(inArg.type_name);
                    a->_depth = inArg.tex_depth ? YES : NO;
                    recordArgDedup(dedup, a);
                } else if (inArg.kind == nm::air::AirArgKind::Sampler) {
                    const uint64_t dedup = (static_cast<uint64_t>(MTLBindingTypeSampler) << 32) |
                                           inArg.location_index;

                    PhxMTLArgument *a = [[PhxMTLArgument alloc] init];
                    a->_type = MTLBindingTypeSampler;
                    a->_index = inArg.location_index;
                    NSString *fb = [NSString stringWithFormat:@"sampler%u", inArg.location_index];
                    a->_name = (!inArg.arg_name.empty()
                                    ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                    : nil) ?: fb;
                    a->_access = MTLBindingAccessReadOnly;
                    a->_active = inArg.unused ? NO : YES;
                    a->_arrayLength = inArg.array_length ? inArg.array_length : 1u;
                    recordArgDedup(dedup, a);
                }
            }

            [vAttrs sortUsingComparator:^NSComparisonResult(PhxMTLVertexAttribute *a, PhxMTLVertexAttribute *b) {
                return (a->_index < b->_index) ? NSOrderedAscending
                     : (a->_index > b->_index) ? NSOrderedDescending : NSOrderedSame;
            }];
            [args sortUsingComparator:^NSComparisonResult(PhxMTLArgument *a, PhxMTLArgument *b) {
                if (a->_type != b->_type) {
                    return (a->_type < b->_type) ? NSOrderedAscending : NSOrderedDescending;
                }
                return (a->_index < b->_index) ? NSOrderedAscending
                     : (a->_index > b->_index) ? NSOrderedDescending : NSOrderedSame;
            }];

            if (_functionType == MTLFunctionTypeVisible || epResolved.stage == nm::air::AirStage::Visible) {
                PhxMTLType *stitchRet = nil;
                NSMutableArray<PhxMTLArgument *> *stitchArgs = [NSMutableArray array];
                if (phx_parse_stitching_reflection(mod, matchedFn->name, targetBase,
                                                   &stitchRet, stitchArgs)) {
                    if (stitchRet) {
                        _returnType = stitchRet;
                    }
                    if (args.count == 0u && stitchArgs.count > 0u) {
                        args = stitchArgs;
                    }
                }
            }

            _vertexAttributes = [vAttrs copy];
            _arguments = [args copy];
        } catch (...) {
            /* Keep empty fallback reflection on malformed bitcode or OOM. */
        }
    }
}

- (NSArray<PhxMTLArgument *> *)phxArguments
{
    [self phxEnsureReflectionParsed];
    return _arguments ?: @[];
}

- (id)returnType
{
    [self phxEnsureReflectionParsed];
    return _returnType;
}

- (NSArray *)arguments
{
    [self phxEnsureReflectionParsed];
    return _arguments ?: @[];
}

- (const PhxMTLBitCodeHash *)bitCodeHash
{
    [self phxEnsureReflectionParsed];
    @synchronized(self) {
        if (!_bitCodeHashValid) {
            CC_SHA256_CTX sha;
            CC_SHA256_Init(&sha);
            if (_name) {
                const char *u = _name.UTF8String;
                if (u) {
                    CC_SHA256_Update(&sha, u, static_cast<CC_LONG>(strlen(u)));
                }
            }
            if (_library && _library->_mtlbData && _library->_mtlbData.length > 0u) {
                CC_SHA256_Update(&sha, _library->_mtlbData.bytes,
                                 static_cast<CC_LONG>(_library->_mtlbData.length));
            }
            if (_funcConstPayload && _funcConstPayload.length > 0u) {
                CC_SHA256_Update(&sha, _funcConstPayload.bytes,
                                 static_cast<CC_LONG>(_funcConstPayload.length));
            }
            CC_SHA256_Final(_bitCodeHash.key, &sha);
            _bitCodeHashValid = YES;
        }
        return &_bitCodeHash;
    }
}

- (NSArray<id<MTLLibrary>> *)importedLibraries
{
    return @[];
}

- (NSArray *)importedSymbols
{
    return @[];
}

- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes
{
    [self phxEnsureReflectionParsed];
    return (NSArray<MTLVertexAttribute *> *)(_vertexAttributes ?: @[]);
}
- (NSArray<MTLAttribute *> *)stageInputAttributes
{
    [self phxEnsureReflectionParsed];
    return (NSArray<MTLAttribute *> *)(_vertexAttributes ?: @[]);
}
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary
{
    [self phxEnsureReflectionParsed];
    return (NSDictionary<NSString *, MTLFunctionConstant *> *)(_funcConstantsDict ?: @{});
}
- (MTLFunctionOptions)options
{
    return _functionDescriptor ? _functionDescriptor.options : MTLFunctionOptionNone;
}
- (id<MTLFunction>)newFunctionWithPluginData:(NSData *)pluginData
                                 bitcodeType:(uint8_t)bitcodeType
{
    (void)bitcodeType;
    if (!_library || !_library->_device || !_library->_mtlbData || _library->_mtlbData.length < 4u) {
        return nil;
    }
    NSData *rawBc = _library->_mtlbData;
    const uint8_t *b = static_cast<const uint8_t *>(rawBc.bytes);
    if (rawBc.length >= 4u && b[0] == 'M' && b[1] == 'T' && b[2] == 'L' && b[3] == 'B') {
        try {
            nm::air::MtlbArchive archive;
            std::string err;
            if (nm::air::parse_mtlb(b, rawBc.length, /*verify_sha256=*/false, archive, err)) {
                const nm::air::MtlbFunctionEntry *m =
                    _name ? archive.find_function(_name.UTF8String) : nullptr;
                if (m && m->has_bitcode && m->bitcode_ptr && m->bitcode_size > 0u) {
                    rawBc = [NSData dataWithBytes:m->bitcode_ptr length:m->bitcode_size];
                }
            }
        } catch (...) {
        }
    }

    NSData *pluginRet = nil;
    NSError *lerr = nil;
    NSData *airData = phx_gl_lower_ir(rawBc, pluginData, &pluginRet, &lerr);
    if (!airData) {
        return nil;
    }
    PhxMTLLibrary *newLib = [[PhxMTLLibrary alloc] initWithDevice:_library->_device
                                                         mtlbData:airData
                                                            error:&lerr];
    if (!newLib) {
        return nil;
    }
    NSString *newName = (_name && newLib->_stageByName[_name] != nil)
                            ? _name
                            : (newLib->_functionNames.firstObject ?: (_name ?: @"*"));
    PhxMTLFunction *res = [[PhxMTLFunction alloc] initWithLibrary:newLib
                                                             name:newName
                                                             type:_functionType];
    if (res) {
        res->_pluginReturnData = pluginRet;
    }
    return res;
}

- (id)reflectionWithOptions:(NSUInteger)options
{
    (void)options;
    return phx_build_compute_reflection(self);
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [self newArgumentEncoderWithBufferIndex:bufferIndex reflection:nil];
#pragma clang diagnostic pop
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                 reflection:(MTLAutoreleasedArgument *)reflection
{
    if (reflection) {
        *reflection = nil;
    }
    if (!_library || !_library->_device) {
        return nil;
    }
    NSArray<PhxMTLArgument *> *args = [self phxArguments];
    PhxMTLArgument *match = nil;
    for (PhxMTLArgument *a in args) {
        if (a->_type == MTLBindingTypeBuffer && a->_index == bufferIndex) {
            match = a;
            break;
        }
    }
    if (!match) {
        return nil;
    }
    PhxMTLStructType *st = match->_bufStruct ?: (match->_bufPtr ? match->_bufPtr->_elemStruct : nil);
    if (!st) {
        return nil;
    }
    if (reflection) {
        *reflection = (MTLArgument *)match;
    }
    return [[PhxMTLArgumentEncoder alloc] initWithDevice:_library->_device
                                              structType:st
                                           encodedLength:match->_bufSize
                                               alignment:match->_bufAlign];
}
#pragma clang diagnostic pop

@end

/* ==========================================================================
 * PhxMTLArgumentEncoder (M8C — Tier 1 & Tier 2 GPU-Resident Argument Buffers)
 * ========================================================================== */
struct PhxArgEncSlot {
    NSUInteger offset = 0u;
    NSUInteger size = 0u;
    MTLDataType dataType = MTLDataTypeNone;
    __strong PhxMTLStructType *nestedStruct = nil;
    NSUInteger nestedSize = 0u;
    NSUInteger nestedAlign = 8u;
};

static void phx_mtl_datatype_layout(MTLDataType dt, NSUInteger &outSize, NSUInteger &outAlign)
{
    switch (dt) {
    case MTLDataTypePointer:
    case MTLDataTypeTexture:
    case MTLDataTypeSampler:
    case MTLDataTypeRenderPipeline:
    case MTLDataTypeComputePipeline:
    case MTLDataTypeIndirectCommandBuffer:
    case MTLDataTypeVisibleFunctionTable:
    case MTLDataTypeIntersectionFunctionTable:
    case MTLDataTypePrimitiveAccelerationStructure:
    case MTLDataTypeInstanceAccelerationStructure:
        outSize = 8u; outAlign = 8u; return;
    case MTLDataTypeBool:
    case MTLDataTypeChar:
    case MTLDataTypeUChar:
    case MTLDataTypeR8Unorm:
    case MTLDataTypeR8Snorm:
        outSize = 1u; outAlign = 1u; return;
    case MTLDataTypeBool2:
    case MTLDataTypeChar2:
    case MTLDataTypeUChar2:
    case MTLDataTypeShort:
    case MTLDataTypeUShort:
    case MTLDataTypeHalf:
    case MTLDataTypeRG8Unorm:
    case MTLDataTypeRG8Snorm:
    case MTLDataTypeR16Unorm:
    case MTLDataTypeR16Snorm:
        outSize = 2u; outAlign = 2u; return;
    case MTLDataTypeBool3:
    case MTLDataTypeChar3:
    case MTLDataTypeUChar3:
    case MTLDataTypeBool4:
    case MTLDataTypeChar4:
    case MTLDataTypeUChar4:
    case MTLDataTypeShort2:
    case MTLDataTypeUShort2:
    case MTLDataTypeHalf2:
    case MTLDataTypeInt:
    case MTLDataTypeUInt:
    case MTLDataTypeFloat:
    case MTLDataTypeRGBA8Unorm:
    case MTLDataTypeRGBA8Unorm_sRGB:
    case MTLDataTypeRGBA8Snorm:
    case MTLDataTypeRGB10A2Unorm:
    case MTLDataTypeRG11B10Float:
    case MTLDataTypeRGB9E5Float:
    case MTLDataTypeRG16Unorm:
    case MTLDataTypeRG16Snorm:
        outSize = 4u; outAlign = 4u; return;
    case MTLDataTypeShort3:
    case MTLDataTypeUShort3:
    case MTLDataTypeShort4:
    case MTLDataTypeUShort4:
    case MTLDataTypeHalf3:
    case MTLDataTypeHalf4:
    case MTLDataTypeInt2:
    case MTLDataTypeUInt2:
    case MTLDataTypeFloat2:
    case MTLDataTypeLong:
    case MTLDataTypeULong:
    case MTLDataTypeRGBA16Unorm:
    case MTLDataTypeRGBA16Snorm:
        outSize = 8u; outAlign = 8u; return;
    case MTLDataTypeInt3:
    case MTLDataTypeUInt3:
    case MTLDataTypeInt4:
    case MTLDataTypeUInt4:
    case MTLDataTypeFloat3:
    case MTLDataTypeFloat4:
    case MTLDataTypeLong2:
    case MTLDataTypeULong2:
        outSize = 16u; outAlign = 16u; return;
    case MTLDataTypeLong3:
    case MTLDataTypeULong3:
    case MTLDataTypeLong4:
    case MTLDataTypeULong4:
        outSize = 32u; outAlign = 32u; return;
    case MTLDataTypeHalf2x2:   outSize = 8u;  outAlign = 4u;  return;
    case MTLDataTypeHalf2x3:
    case MTLDataTypeHalf2x4:   outSize = 16u; outAlign = 8u;  return;
    case MTLDataTypeHalf3x2:   outSize = 12u; outAlign = 4u;  return;
    case MTLDataTypeHalf3x3:
    case MTLDataTypeHalf3x4:   outSize = 24u; outAlign = 8u;  return;
    case MTLDataTypeHalf4x2:   outSize = 16u; outAlign = 4u;  return;
    case MTLDataTypeHalf4x3:
    case MTLDataTypeHalf4x4:   outSize = 32u; outAlign = 8u;  return;
    case MTLDataTypeFloat2x2:  outSize = 16u; outAlign = 8u;  return;
    case MTLDataTypeFloat2x3:
    case MTLDataTypeFloat2x4:  outSize = 32u; outAlign = 16u; return;
    case MTLDataTypeFloat3x2:  outSize = 24u; outAlign = 8u;  return;
    case MTLDataTypeFloat3x3:
    case MTLDataTypeFloat3x4:  outSize = 48u; outAlign = 16u; return;
    case MTLDataTypeFloat4x2:  outSize = 32u; outAlign = 8u;  return;
    case MTLDataTypeFloat4x3:
    case MTLDataTypeFloat4x4:  outSize = 64u; outAlign = 16u; return;
    default:
        outSize = 8u; outAlign = 8u; return;
    }
}

static void phx_argenc_collect_struct(PhxMTLStructType *st,
                                      NSUInteger baseOff,
                                      NSUInteger baseArgIdx,
                                      bool addBaseIdx,
                                      std::unordered_map<NSUInteger, PhxArgEncSlot> &slots,
                                      NSUInteger &maxEnd,
                                      NSUInteger &maxAlign,
                                      int depth);

static void phx_argenc_collect_array(PhxMTLArrayType *arr,
                                     NSUInteger baseOff,
                                     NSUInteger baseArgIdx,
                                     std::unordered_map<NSUInteger, PhxArgEncSlot> &slots,
                                     NSUInteger &maxEnd,
                                     NSUInteger &maxAlign,
                                     int depth)
{
    if (!arr || depth > 8) return;
    const NSUInteger len = arr->_len ? arr->_len : 1u;
    NSUInteger elemSz = 0u, elemAl = 1u;
    phx_mtl_datatype_layout(arr->_elem, elemSz, elemAl);
    const NSUInteger stride = arr->_stride ? arr->_stride : elemSz;
    const NSUInteger idxStride = arr->_argIndexStride ? arr->_argIndexStride : 1u;
    if (elemAl > maxAlign) maxAlign = elemAl;

    PhxMTLPointerType *elemPtr = [arr->_elemPtr isKindOfClass:[PhxMTLPointerType class]]
                                     ? static_cast<PhxMTLPointerType *>(arr->_elemPtr)
                                     : nil;
    for (NSUInteger k = 0u; k < len; ++k) {
        const NSUInteger eOff = baseOff + k * stride;
        const NSUInteger eIdx = baseArgIdx + k * idxStride;
        if (arr->_elem == MTLDataTypeStruct && arr->_elemStruct) {
            phx_argenc_collect_struct(arr->_elemStruct, eOff, eIdx, /*addBaseIdx=*/true,
                                      slots, maxEnd, maxAlign, depth + 1);
        } else if (arr->_elem == MTLDataTypeArray && arr->_elemArray) {
            phx_argenc_collect_array(arr->_elemArray, eOff, eIdx,
                                     slots, maxEnd, maxAlign, depth + 1);
        } else {
            PhxArgEncSlot s{};
            s.offset = eOff;
            s.size = (arr->_elem == MTLDataTypePointer || arr->_elem == MTLDataTypeTexture ||
                      arr->_elem == MTLDataTypeSampler)
                         ? 8u
                         : (elemSz ? elemSz : stride);
            s.dataType = arr->_elem;
            if (elemPtr && elemPtr->_elemStruct) {
                s.nestedStruct = elemPtr->_elemStruct;
                s.nestedSize = elemPtr->_size;
                s.nestedAlign = elemPtr->_align ? elemPtr->_align : 8u;
            }
            slots[eIdx] = s;
            if (eOff + s.size > maxEnd) maxEnd = eOff + s.size;
        }
    }
    if (baseOff + len * stride > maxEnd) {
        maxEnd = baseOff + len * stride;
    }
}

static void phx_argenc_collect_struct(PhxMTLStructType *st,
                                      NSUInteger baseOff,
                                      NSUInteger baseArgIdx,
                                      bool addBaseIdx,
                                      std::unordered_map<NSUInteger, PhxArgEncSlot> &slots,
                                      NSUInteger &maxEnd,
                                      NSUInteger &maxAlign,
                                      int depth)
{
    if (!st || depth > 8) return;
    for (PhxMTLStructMember *m in st->_members) {
        if (!m) continue;
        const NSUInteger mOff = baseOff + m->_offset;
        const NSUInteger mIdx = addBaseIdx ? (baseArgIdx + m->_argIndex) : m->_argIndex;
        if (m->_dataType == MTLDataTypeArray && m->_arrayType) {
            phx_argenc_collect_array(m->_arrayType, mOff, mIdx,
                                     slots, maxEnd, maxAlign, depth + 1);
        } else if (m->_dataType == MTLDataTypeStruct && m->_structType) {
            phx_argenc_collect_struct(m->_structType, mOff, mIdx, addBaseIdx,
                                      slots, maxEnd, maxAlign, depth + 1);
        } else {
            NSUInteger sz = 0u, al = 1u;
            phx_mtl_datatype_layout(m->_dataType, sz, al);
            if (al > maxAlign) maxAlign = al;
            PhxArgEncSlot s{};
            s.offset = mOff;
            s.size = sz;
            s.dataType = m->_dataType;
            if (m->_ptrType && m->_ptrType->_elemStruct) {
                s.nestedStruct = m->_ptrType->_elemStruct;
                s.nestedSize = m->_ptrType->_size;
                s.nestedAlign = m->_ptrType->_align ? m->_ptrType->_align : 8u;
            }
            slots[mIdx] = s;
            if (mOff + sz > maxEnd) maxEnd = mOff + sz;
        }
    }
}

@implementation PhxMTLArgumentEncoder {
    PhxMTLDevice *_device;
    NSString *_label;
    NSUInteger _encodedLength;
    NSUInteger _alignment;
    std::unordered_map<NSUInteger, PhxArgEncSlot> _slots;
    PhxMTLBuffer *_argBuf;
    NSUInteger _argBufOffset;
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                     arguments:(NSArray<MTLArgumentDescriptor *> *)arguments
{
    self = [super init];
    if (!self) return nil;
    if (!device || !arguments || arguments.count == 0u) return nil;
    _device = device;

    NSArray<MTLArgumentDescriptor *> *sorted = [arguments sortedArrayUsingComparator:
        ^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
            if (a.index < b.index) return NSOrderedAscending;
            if (a.index > b.index) return NSOrderedDescending;
            return NSOrderedSame;
        }];

    NSUInteger curOff = 0u;
    NSUInteger maxAlign = 8u;
    for (MTLArgumentDescriptor *d in sorted) {
        NSUInteger sz = 0u, al = 1u;
        phx_mtl_datatype_layout(d.dataType, sz, al);
        if (d.constantBlockAlignment > al && (d.constantBlockAlignment & (d.constantBlockAlignment - 1u)) == 0u) {
            al = d.constantBlockAlignment;
        }
        if (al < 1u) al = 1u;
        if (al > maxAlign) maxAlign = al;
        curOff = (curOff + al - 1u) & ~(al - 1u);

        const NSUInteger count = (d.arrayLength > 0u) ? d.arrayLength : 1u;
        for (NSUInteger k = 0u; k < count; ++k) {
            PhxArgEncSlot s{};
            s.offset = curOff + k * sz;
            s.size = sz;
            s.dataType = d.dataType;
            _slots[d.index + k] = s;
        }
        curOff += count * sz;
    }
    _alignment = maxAlign;
    _encodedLength = (curOff == 0u) ? _alignment : ((curOff + _alignment - 1u) & ~(_alignment - 1u));
    return self;
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    structType:(PhxMTLStructType *)structType
                 encodedLength:(NSUInteger)encodedLength
                     alignment:(NSUInteger)alignment
{
    self = [super init];
    if (!self) return nil;
    if (!device || !structType) return nil;
    _device = device;

    NSUInteger maxEnd = 0u;
    NSUInteger maxAlign = (alignment >= 8u && (alignment & (alignment - 1u)) == 0u) ? alignment : 8u;
    phx_argenc_collect_struct(structType, 0u, 0u, /*addBaseIdx=*/false, _slots, maxEnd, maxAlign, 0);
    if (encodedLength > maxEnd) maxEnd = encodedLength;
    _alignment = maxAlign;
    _encodedLength = (maxEnd == 0u) ? _alignment : ((maxEnd + _alignment - 1u) & ~(_alignment - 1u));
    return self;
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

- (NSUInteger)encodedLength { return _encodedLength; }
- (NSUInteger)alignment { return _alignment; }

- (void)setArgumentBuffer:(nullable id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset
{
    if ([argumentBuffer isKindOfClass:[PhxMTLBuffer class]]) {
        _argBuf = static_cast<PhxMTLBuffer *>(argumentBuffer);
        _argBufOffset = offset;
    } else {
        _argBuf = nil;
        _argBufOffset = 0u;
    }
}

- (void)setArgumentBuffer:(nullable id<MTLBuffer>)argumentBuffer
              startOffset:(NSUInteger)startOffset
             arrayElement:(NSUInteger)arrayElement
{
    const NSUInteger stride = (_encodedLength + _alignment - 1u) & ~(_alignment - 1u);
    [self setArgumentBuffer:argumentBuffer offset:(startOffset + arrayElement * stride)];
}

- (void)phxWriteU64:(uint64_t)val atIndex:(NSUInteger)index
{
    if (!_argBuf) return;
    auto it = _slots.find(index);
    if (it == _slots.end()) return;
    void *base = [_argBuf contents];
    if (!base) return;
    const NSUInteger off = _argBufOffset + it->second.offset;
    if (off > _argBuf->_length || (_argBuf->_length - off) < sizeof(uint64_t)) return;
    memcpy(static_cast<uint8_t *>(base) + off, &val, sizeof(uint64_t));
    __asm__ volatile("sfence" ::: "memory");
}

- (void)setBuffer:(nullable id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    uint64_t va = 0ull;
    if ([buffer isKindOfClass:[PhxMTLBuffer class]]) {
        PhxMTLBuffer *b = static_cast<PhxMTLBuffer *>(buffer);
        if (b->_bo && offset <= b->_length) {
            va = phx_va_canonical(b->_bo->gpu_va + b->_boOffset + offset);
        }
    }
    [self phxWriteU64:va atIndex:index];
}

- (void)setBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers
           offsets:(const NSUInteger [__nonnull])offsets
         withRange:(NSRange)range
{
    if (!buffers || !offsets) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:(range.location + i)];
    }
}

- (void)setTexture:(nullable id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    uint64_t rid = 0ull;
    if (texture) {
        rid = [texture gpuResourceID]._impl;
    }
    [self phxWriteU64:rid atIndex:index];
}

- (void)setTextures:(const id<MTLTexture> __nullable [__nonnull])textures withRange:(NSRange)range
{
    if (!textures) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setTexture:textures[i] atIndex:(range.location + i)];
    }
}

- (void)setSamplerState:(nullable id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    uint64_t rid = 0ull;
    if (sampler) {
        rid = [sampler gpuResourceID]._impl;
    }
    [self phxWriteU64:rid atIndex:index];
}

- (void)setSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])samplers withRange:(NSRange)range
{
    if (!samplers) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setSamplerState:samplers[i] atIndex:(range.location + i)];
    }
}

- (void *)constantDataAtIndex:(NSUInteger)index
{
    if (!_argBuf) return nullptr;
    auto it = _slots.find(index);
    if (it == _slots.end()) return nullptr;
    void *base = [_argBuf contents];
    if (!base) return nullptr;
    const NSUInteger off = _argBufOffset + it->second.offset;
    if (off > _argBuf->_length || (_argBuf->_length - off) < it->second.size) return nullptr;
    return static_cast<uint8_t *>(base) + off;
}

- (void)setRenderPipelineState:(nullable id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index
{
    [self phxWriteU64:(pipeline ? [pipeline gpuResourceID]._impl : 0ull) atIndex:index];
}

- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __nullable [__nonnull])pipelines
                      withRange:(NSRange)range
{
    if (!pipelines) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setRenderPipelineState:pipelines[i] atIndex:(range.location + i)];
    }
}

- (void)setComputePipelineState:(nullable id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index
{
    [self phxWriteU64:(pipeline ? [pipeline gpuResourceID]._impl : 0ull) atIndex:index];
}

- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __nullable [__nonnull])pipelines
                       withRange:(NSRange)range
{
    if (!pipelines) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setComputePipelineState:pipelines[i] atIndex:(range.location + i)];
    }
}

- (void)setIndirectCommandBuffer:(nullable id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                         atIndex:(NSUInteger)index
{
    uint64_t rid = 0ull;
    if (indirectCommandBuffer) {
        rid = [indirectCommandBuffer gpuResourceID]._impl;
    }
    [self phxWriteU64:rid atIndex:index];
}

- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __nullable [__nonnull])buffers
                        withRange:(NSRange)range
{
    if (!buffers) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setIndirectCommandBuffer:buffers[i] atIndex:(range.location + i)];
    }
}

- (void)setAccelerationStructure:(nullable id<MTLAccelerationStructure>)accelerationStructure
                         atIndex:(NSUInteger)index
{
    uint64_t rid = 0ull;
    if (accelerationStructure) {
        rid = [accelerationStructure gpuResourceID]._impl;
    }
    [self phxWriteU64:rid atIndex:index];
}

- (nullable id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
    auto it = _slots.find(index);
    if (it == _slots.end() || !it->second.nestedStruct) {
        return nil;
    }
    return [[PhxMTLArgumentEncoder alloc] initWithDevice:_device
                                              structType:it->second.nestedStruct
                                           encodedLength:it->second.nestedSize
                                               alignment:it->second.nestedAlign];
}

- (void)setVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)visibleFunctionTable
                        atIndex:(NSUInteger)index
{
    (void)visibleFunctionTable;
    [self phxWriteU64:0ull atIndex:index];
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])visibleFunctionTables
                       withRange:(NSRange)range
{
    if (!visibleFunctionTables) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setVisibleFunctionTable:visibleFunctionTables[i] atIndex:(range.location + i)];
    }
}

- (void)setIntersectionFunctionTable:(nullable id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                             atIndex:(NSUInteger)index
{
    uint64_t rid = 0ull;
    if (intersectionFunctionTable) {
        rid = [intersectionFunctionTable gpuResourceID]._impl;
    }
    [self phxWriteU64:rid atIndex:index];
}

- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])intersectionFunctionTables
                            withRange:(NSRange)range
{
    if (!intersectionFunctionTables) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        [self setIntersectionFunctionTable:intersectionFunctionTables[i] atIndex:(range.location + i)];
    }
}

- (void)setDepthStencilState:(nullable id<MTLDepthStencilState>)depthStencilState
                     atIndex:(NSUInteger)index
{
    (void)depthStencilState;
    [self phxWriteU64:0ull atIndex:index];
}

- (void)setDepthStencilStates:(const id<MTLDepthStencilState> __nullable [__nonnull])depthStencilStates
                    withRange:(NSRange)range
{
    if (!depthStencilStates) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        (void)depthStencilStates[i];
        [self phxWriteU64:0ull atIndex:(range.location + i)];
    }
}

@end

static void phx_free_isa_for_device(PhxMTLDevice *device,
                                    phx_slab_alloc_t *alloc,
                                    uint64_t allocTimeoutGen)
{
    if (!alloc) {
        return;
    }
    const bool timedOut =
        (device && allocTimeoutGen != device->_gpuTimeoutGen.load(std::memory_order_acquire));
    if (alloc->pool != nullptr) {
        phx_slab_free(alloc, timedOut);
    } else if (alloc->bo != nullptr) {
        if (timedOut && device) {
            [device phxQuarantineBo:alloc->bo];
        } else {
            phx_bo_free(device ? device->_dev : nullptr, alloc->bo);
        }
        memset(alloc, 0, sizeof(*alloc));
    }
}

static BOOL phx_alloc_isa_for_device(PhxMTLDevice *device,
                                     const uint32_t *code,
                                     uint32_t codeDw,
                                     NSString *label,
                                     NSInteger errCodeLen,
                                     NSInteger errCodeAlloc,
                                     phx_slab_alloc_t *outAlloc,
                                     uint64_t *outTimeoutGen,
                                     NSError *__autoreleasing *err)
{
    constexpr uint64_t kPhxIsaPrefetchPad = 512ull;
    if (outAlloc) {
        memset(outAlloc, 0, sizeof(*outAlloc));
    }
    if (outTimeoutGen) {
        *outTimeoutGen = 0ull;
    }
    const uint64_t codeBytes = static_cast<uint64_t>(codeDw) * 4ull;
    if (!device || !device->_dev || !code || !outAlloc ||
        codeBytes == 0ull || codeBytes > UINT64_MAX - (kPhxIsaPrefetchPad + 4095ull)) {
        if (err) {
            *err = phx_mtl_make_error(
                [NSString stringWithFormat:@"%@: invalid ISA byte length", label ?: @"Shader"],
                errCodeLen);
        }
        return NO;
    }

    const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
    const uint64_t subSize = (codeBytes + kPhxIsaPrefetchPad + 255ull) & ~255ull;
    if (device->_slabPoolsInit && subSize <= kPhxSlabMaxAlloc) {
        phx_slab_alloc_t sa{};
        if (phx_slab_alloc(&device->_isaSlabPool, subSize, 256ull, &sa) == 0) {
            if (sa.cpu_ptr != nullptr &&
                sa.size >= codeBytes + kPhxIsaPrefetchPad &&
                (sa.gpu_va & 0xFFull) == 0ull &&
                (sa.gpu_va >> 32) == 0ull &&
                ((sa.gpu_va + sa.size - 1ull) >> 32) == 0ull) {
                memset(sa.cpu_ptr, 0, static_cast<size_t>(sa.size));
                memcpy(sa.cpu_ptr, code, static_cast<size_t>(codeBytes));
                __asm__ __volatile__("sfence" ::: "memory");
                *outAlloc = sa;
                if (outTimeoutGen) {
                    *outTimeoutGen = tgen;
                }
                return YES;
            }
            phx_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (codeBytes + kPhxIsaPrefetchPad + 4095ull) & ~4095ull;
    phx_bo_t *bo = nullptr;
    int rc = phx_bo_alloc(device->_dev,
                          boSize,
                          4096ull,
                          PHX_AMDGPU_GEM_DOMAIN_GTT,
                          PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          PHX_BO_CPU_MAP | PHX_BO_EXEC | PHX_BO_LOW_VA,
                          0u,
                          &bo);
    if (rc == ENOMEM || rc == ENOSPC) {
        [device phxDrainCachesForBoPressure];
        rc = phx_bo_alloc(device->_dev,
                          boSize,
                          4096ull,
                          PHX_AMDGPU_GEM_DOMAIN_GTT,
                          PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          PHX_BO_CPU_MAP | PHX_BO_EXEC | PHX_BO_LOW_VA,
                          0u,
                          &bo);
    }
    if (rc != 0 || !bo || !bo->cpu_ptr ||
        bo->size < codeBytes + kPhxIsaPrefetchPad ||
        (bo->gpu_va & 0xFFull) != 0ull ||
        (bo->gpu_va >> 32) != 0ull ||
        ((bo->gpu_va + bo->size - 1ull) >> 32) != 0ull) {
        if (bo) {
            phx_bo_free(device->_dev, bo);
        }
        if (err) {
            *err = phx_mtl_make_error(
                [NSString stringWithFormat:@"%@: failed to allocate low-VA ISA BO", label ?: @"Shader"],
                errCodeAlloc);
        }
        return NO;
    }
    memset(bo->cpu_ptr, 0, static_cast<size_t>(bo->size));
    memcpy(bo->cpu_ptr, code, static_cast<size_t>(codeBytes));
    __asm__ __volatile__("sfence" ::: "memory");

    outAlloc->pool = nullptr;
    outAlloc->bo = bo;
    outAlloc->offset = 0ull;
    outAlloc->size = bo->size;
    outAlloc->gpu_va = phx_va_canonical(bo->gpu_va);
    outAlloc->cpu_ptr = bo->cpu_ptr;
    outAlloc->slab_id = 0ull;
    if (outTimeoutGen) {
        *outTimeoutGen = tgen;
    }
    return YES;
}

@interface PhxComputeWGVariant : NSObject {
  @public
    PhxMTLDevice *_device;
    phx_compiled_shader_t _compiled;
    phx_slab_alloc_t _isaAlloc;
    uint64_t _isaTimeoutGen;
}
@end

@implementation PhxComputeWGVariant
- (void)dealloc
{
    phx_free_isa_for_device(_device, &_isaAlloc, _isaTimeoutGen);
    phx_compiled_shader_free(&_compiled);
}
@end

static void phx_collect_func_consts(PhxMTLFunction *fn,
                                    std::vector<phx_func_const_t> &outConsts)
{
    outConsts.clear();
    if (!fn || fn->_funcConstEntries.count == 0u || fn->_funcConstPayload == nil) {
        return;
    }
    const uint8_t *payloadBase =
        static_cast<const uint8_t *>(fn->_funcConstPayload.bytes);
    const size_t payloadLen = fn->_funcConstPayload.length;
    outConsts.reserve(fn->_funcConstEntries.count);
    for (NSValue *val in fn->_funcConstEntries) {
        PhxFuncConstEntry entry{};
        [val getValue:&entry size:sizeof(entry)];
        if (entry.size > 0u &&
            entry.offset <= payloadLen &&
            entry.size <= payloadLen - entry.offset) {
            phx_func_const_t fc{};
            fc.index = entry.index;
            fc.size = entry.size;
            fc.data = payloadBase + entry.offset;
            outConsts.push_back(fc);
        }
    }
}

static bool phx_extract_reqd_workgroup_size(PhxMTLFunction *fn, uint32_t outWg[3])
{
    outWg[0] = outWg[1] = outWg[2] = 0u;
    if (!fn || !fn->_library || !fn->_library->_mtlbData || !fn->_name) {
        return false;
    }
    const char *fnUtf8 = fn->_name.UTF8String;
    if (!fnUtf8 || fnUtf8[0] == '\0') {
        return false;
    }
    try {
        nm::air::MtlbArchive archive;
        std::string err;
        if (!nm::air::parse_mtlb(static_cast<const uint8_t *>(fn->_library->_mtlbData.bytes),
                                 fn->_library->_mtlbData.length,
                                 /*verify_sha256=*/false,
                                 archive,
                                 err)) {
            return false;
        }
        const nm::air::MtlbFunctionEntry *mfn = archive.find_function(fnUtf8);
        if (!mfn || !mfn->has_bitcode || !mfn->bitcode_ptr || mfn->bitcode_size == 0u) {
            return false;
        }
        nm::air::AirModule mod;
        if (!nm::air::parse_air_bitcode(mfn->bitcode_ptr, mfn->bitcode_size, mod, err) ||
            !nm::air::parse_air_metadata(mod, err)) {
            return false;
        }
        for (const auto &ep : mod.entries) {
            if (ep.stage != nm::air::AirStage::Compute) continue;
            if (ep.func_name == mfn->name ||
                nm::air::extract_itanium_base_name(ep.func_name) == fnUtf8) {
                if (ep.reqd_workgroup_size[0] > 0u ||
                    ep.reqd_workgroup_size[1] > 0u ||
                    ep.reqd_workgroup_size[2] > 0u) {
                    outWg[0] = ep.reqd_workgroup_size[0] ? ep.reqd_workgroup_size[0] : 1u;
                    outWg[1] = ep.reqd_workgroup_size[1] ? ep.reqd_workgroup_size[1] : 1u;
                    outWg[2] = ep.reqd_workgroup_size[2] ? ep.reqd_workgroup_size[2] : 1u;
                    return true;
                }
            }
        }
    } catch (...) {
        return false;
    }
    return false;
}

static void phx_collect_extra_mtlbs(NSArray<NSData *> *extraMtlbs,
                                    std::vector<const uint8_t *> &outPtrs,
                                    std::vector<size_t> &outLens)
{
    outPtrs.clear();
    outLens.clear();
    if (!extraMtlbs || extraMtlbs.count == 0u) {
        return;
    }
    outPtrs.reserve(extraMtlbs.count);
    outLens.reserve(extraMtlbs.count);
    for (NSData *d in extraMtlbs) {
        if (!d || d.length == 0u || !d.bytes) {
            continue;
        }
        outPtrs.push_back(static_cast<const uint8_t *>(d.bytes));
        outLens.push_back(d.length);
    }
}

static NSArray<PhxMTLFunction *> *phx_extract_linked_fns(MTLLinkedFunctions *lf)
{
    if (!lf) return nil;
    NSMutableArray<PhxMTLFunction *> *out = [NSMutableArray array];
    auto addArr = [&](NSArray *arr) {
        if (!arr) return;
        for (id f in arr) {
            if ([f isKindOfClass:[PhxMTLFunction class]]) {
                [out addObject:static_cast<PhxMTLFunction *>(f)];
            }
        }
    };
    addArr(lf.functions);
    addArr(lf.privateFunctions);
    addArr(lf.binaryFunctions);
    return out.count > 0u ? [out copy] : nil;
}

struct PhxLinkedFuncPack {
    std::vector<std::string> linkNames;
    std::vector<std::string> entryNames;
    std::vector<std::vector<phx_func_const_t>> fcs;
    std::vector<phx_linked_func_t> ptrs;

    void populate(NSArray<PhxMTLFunction *> *linkedFns) {
        if (!linkedFns || linkedFns.count == 0u) return;
        std::vector<PhxMTLFunction *> valid;
        linkNames.reserve(linkedFns.count);
        entryNames.reserve(linkedFns.count);
        fcs.reserve(linkedFns.count);
        valid.reserve(linkedFns.count);
        for (PhxMTLFunction *lf in linkedFns) {
            if (!lf || !lf->_library || !lf->_library->_mtlbData ||
                lf->_library->_mtlbData.length == 0u || !lf->_name) {
                continue;
            }
            NSString *lnameNs = lf.name;
            const char *lUtf8 = lnameNs ? lnameNs.UTF8String : nullptr;
            const char *eUtf8 = lf->_name.UTF8String;
            if (!lUtf8 || lUtf8[0] == '\0' || !eUtf8 || eUtf8[0] == '\0') continue;
            linkNames.emplace_back(lUtf8);
            entryNames.emplace_back(eUtf8);
            std::vector<phx_func_const_t> fc;
            phx_collect_func_consts(lf, fc);
            fcs.push_back(std::move(fc));
            valid.push_back(lf);
        }
        ptrs.reserve(valid.size());
        for (size_t i = 0u; i < valid.size(); ++i) {
            phx_linked_func_t e{};
            e.link_name = linkNames[i].c_str();
            e.entry_name = entryNames[i].c_str();
            e.mtlb = static_cast<const uint8_t *>(valid[i]->_library->_mtlbData.bytes);
            e.mtlb_size = valid[i]->_library->_mtlbData.length;
            e.func_consts = fcs[i].empty() ? nullptr : fcs[i].data();
            e.num_func_consts = fcs[i].size();
            ptrs.push_back(e);
        }
    }
};

static NSArray<NSData *> *phx_collect_dynlib_mtlbs(NSArray<id<MTLDynamicLibrary>> *libs)
{
    if (!libs || libs.count == 0u) {
        return nil;
    }
    NSMutableArray<NSData *> *out = nil;
    for (id<MTLDynamicLibrary> dl in libs) {
        if (![(id)dl isKindOfClass:[PhxMTLDynamicLibrary class]]) {
            continue;
        }
        NSData *d = static_cast<PhxMTLDynamicLibrary *>(dl)->_mtlbData;
        if (!d || d.length == 0u) {
            continue;
        }
        if (!out) {
            out = [NSMutableArray array];
        }
        bool dup = false;
        for (NSData *existing in out) {
            if (existing == d || (existing.length == d.length && [existing isEqualToData:d])) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            [out addObject:d];
        }
    }
    return out ? [out copy] : nil;
}

static uint32_t phx_spi_col_fmt_for_pixel_format(MTLPixelFormat fmt)
{
    switch (fmt) {
    case MTLPixelFormatInvalid:
        return 0u;
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Unorm_sRGB:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRG8Unorm_sRGB:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatR16Float:
        /* amdgfxregs.h:12519 — V_028714_SPI_SHADER_FP16_ABGR == 4u (NOT 8u!). */
        return GFX11_SPI_COL0_FP16_ABGR;
    default:
        return GFX11_SPI_COL0_32_ABGR;
    }
}

static BOOL phx_compile_compute_variant(PhxMTLDevice *device,
                                        PhxMTLFunction *fn,
                                        NSArray<PhxMTLFunction *> *linkedFns,
                                        NSArray<NSData *> *extraMtlbs,
                                        uint32_t wgx,
                                        uint32_t wgy,
                                        uint32_t wgz,
                                        phx_compiled_shader_t *outCompiled,
                                        phx_slab_alloc_t *outIsaAlloc,
                                        uint64_t *outTimeoutGen,
                                        NSError *__autoreleasing *err)
{
    std::vector<phx_func_const_t> funcConsts;
    phx_collect_func_consts(fn, funcConsts);

    std::vector<std::string> linkNames;
    std::vector<std::string> entryNames;
    std::vector<std::vector<phx_func_const_t>> linkedFCs;
    std::vector<PhxMTLFunction *> validLinked;
    if (linkedFns && linkedFns.count > 0u) {
        linkNames.reserve(linkedFns.count);
        entryNames.reserve(linkedFns.count);
        linkedFCs.reserve(linkedFns.count);
        validLinked.reserve(linkedFns.count);
        for (PhxMTLFunction *lf in linkedFns) {
            if (!lf || !lf->_library || !lf->_library->_mtlbData ||
                lf->_library->_mtlbData.length == 0u || !lf->_name) {
                continue;
            }
            NSString *lnameNs = lf.name;
            const char *lUtf8 = lnameNs ? lnameNs.UTF8String : nullptr;
            const char *eUtf8 = lf->_name.UTF8String;
            if (!lUtf8 || lUtf8[0] == '\0' || !eUtf8 || eUtf8[0] == '\0') {
                continue;
            }
            linkNames.emplace_back(lUtf8);
            entryNames.emplace_back(eUtf8);
            std::vector<phx_func_const_t> fcs;
            phx_collect_func_consts(lf, fcs);
            linkedFCs.push_back(std::move(fcs));
            validLinked.push_back(lf);
        }
    }
    /* Populate pointer table AFTER all backing vectors are completely built (no reallocation). */
    std::vector<phx_linked_func_t> linkedArr(validLinked.size());
    for (size_t i = 0u; i < validLinked.size(); ++i) {
        PhxMTLFunction *lf = validLinked[i];
        linkedArr[i].link_name = linkNames[i].c_str();
        linkedArr[i].entry_name = entryNames[i].c_str();
        linkedArr[i].mtlb = static_cast<const uint8_t *>(lf->_library->_mtlbData.bytes);
        linkedArr[i].mtlb_size = lf->_library->_mtlbData.length;
        linkedArr[i].func_consts = linkedFCs[i].empty() ? nullptr : linkedFCs[i].data();
        linkedArr[i].num_func_consts = linkedFCs[i].size();
    }

    phx_compile_opts_t opts{};
    opts.allow_fp16 = true;
    opts.capture_disasm = false;
    opts.capture_nir = false;
    opts.bypass_cache = false;
    opts.workgroup_size[0] = wgx;
    opts.workgroup_size[1] = wgy;
    opts.workgroup_size[2] = wgz;
    opts.func_consts = funcConsts.empty() ? nullptr : funcConsts.data();
    opts.num_func_consts = funcConsts.size();
    opts.linked_funcs = linkedArr.empty() ? nullptr : linkedArr.data();
    opts.num_linked_funcs = linkedArr.size();

    const uint8_t *mtlbBytes = static_cast<const uint8_t *>(fn->_library->_mtlbData.bytes);
    const size_t mtlbLen = fn->_library->_mtlbData.length;
    const char *fnUtf8 = fn->_name.UTF8String;
    if (!mtlbBytes || mtlbLen == 0u || !fnUtf8) {
        if (err) {
            *err = phx_mtl_make_error(@"Compute pipeline: invalid library payload", 212);
        }
        return NO;
    }

    std::vector<const uint8_t *> extraPtrs;
    std::vector<size_t> extraLens;
    phx_collect_extra_mtlbs(extraMtlbs, extraPtrs, extraLens);

    const int rc = phx_compile_metallib_compute_v2(device->_compiler,
                                                   mtlbBytes,
                                                   mtlbLen,
                                                   fnUtf8,
                                                   &opts,
                                                   extraPtrs.empty() ? nullptr : extraPtrs.data(),
                                                   extraLens.empty() ? nullptr : extraLens.data(),
                                                   static_cast<uint32_t>(extraPtrs.size()),
                                                   outCompiled);
    if (rc != 0 || !outCompiled->code || outCompiled->code_dw == 0u) {
        if (err) {
            NSString *msg = (outCompiled->error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:outCompiled->error_msg]
                                : [NSString stringWithFormat:@"Compute shader compile failed (rc=%d)", rc];
            *err = phx_mtl_make_error(msg, 213);
        }
        phx_compiled_shader_free(outCompiled);
        return NO;
    }

    /* GFX11 SQ prefetches ahead of PC across 64 B cache lines (Mesa ac_align_shader_binary_for_prefetch).
     * Reserve +512 B zero-filled tail padding via phx_alloc_isa_for_device so SQ prefetch
     * never crosses into an unmapped page (e.g. 24,532 B shaders sitting 44 B shy of 24 KiB). */
    if (!phx_alloc_isa_for_device(device,
                                  outCompiled->code,
                                  outCompiled->code_dw,
                                  @"Compute pipeline",
                                  214,
                                  215,
                                  outIsaAlloc,
                                  outTimeoutGen,
                                  err)) {
        phx_compiled_shader_free(outCompiled);
        return NO;
    }
    return YES;
}

/* ==========================================================================
 * PhxMTLComputePipelineState
 * ========================================================================== */
@implementation PhxMTLComputePipelineState

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      function:(PhxMTLFunction *)fn
               linkedFunctions:(NSArray<PhxMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                         error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    self = [super init];
    if (!self) {
        return nil;
    }

    if (!device || !device->_dev || !device->_compiler ||
        !fn || !fn->_library || !fn->_library->_mtlbData || !fn->_name) {
        if (err) {
            *err = phx_mtl_make_error(@"Compute pipeline: invalid device or function", 210);
        }
        return nil;
    }
    if (fn->_functionType != MTLFunctionTypeKernel) {
        if (err) {
            *err = phx_mtl_make_error(
                [NSString stringWithFormat:@"Function '%@' is not a compute kernel", fn->_name],
                211);
        }
        return nil;
    }

    _device = device;
    _function = fn;
    _linkedFunctions = [linkedFns copy];
    _extraMtlbs = [extraMtlbs copy];
    _wgVariants = [NSMutableDictionary dictionary];
    _maxTotalThreadsPerTG = 1024u;

    uint32_t preX = 32u, preY = 1u, preZ = 1u;
    uint32_t reqd[3] = {};
    if (phx_extract_reqd_workgroup_size(fn, reqd)) {
        preX = reqd[0];
        preY = reqd[1];
        preZ = reqd[2];
    }
    if (!phx_compile_compute_variant(device, fn, _linkedFunctions, _extraMtlbs,
                                     preX, preY, preZ,
                                     &_compiled, &_isaAlloc, &_isaTimeoutGen, err)) {
        return nil;
    }
    _primaryWG[0] = preX;
    _primaryWG[1] = preY;
    _primaryWG[2] = preZ;
    _gpuHandle = [_device phxRegisterGpuHandleForObject:self];
    return self;
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      function:(PhxMTLFunction *)fn
               linkedFunctions:(NSArray<PhxMTLFunction *> *)linkedFns
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device
                       function:fn
                linkedFunctions:linkedFns
                     extraMtlbs:nil
                          error:err];
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                      function:(PhxMTLFunction *)fn
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device
                       function:fn
                linkedFunctions:nil
                     extraMtlbs:nil
                          error:err];
}

- (BOOL)phxVariantForWGX:(uint32_t)wgx
                       y:(uint32_t)wgy
                       z:(uint32_t)wgz
               outShader:(const phx_compiled_shader_t **)outSh
                outIsaVa:(uint64_t *)outIsaVa
                   error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    if (!outSh || !outIsaVa || wgx == 0u || wgy == 0u || wgz == 0u) {
        if (err) {
            *err = phx_mtl_make_error(@"Invalid workgroup dimensions for compute variant", 216);
        }
        return NO;
    }
    if (wgx == _primaryWG[0] && wgy == _primaryWG[1] && wgz == _primaryWG[2]) {
        *outSh = &_compiled;
        *outIsaVa = _isaAlloc.gpu_va;
        return YES;
    }
    NSString *key = [NSString stringWithFormat:@"%u,%u,%u", wgx, wgy, wgz];
    @synchronized(self) {
        PhxComputeWGVariant *hit = _wgVariants[key];
        if (hit) {
            *outSh = &hit->_compiled;
            *outIsaVa = hit->_isaAlloc.gpu_va;
            return YES;
        }
        PhxComputeWGVariant *var = [[PhxComputeWGVariant alloc] init];
        var->_device = _device;
        if (!phx_compile_compute_variant(_device, _function, _linkedFunctions, _extraMtlbs,
                                         wgx, wgy, wgz,
                                         &var->_compiled, &var->_isaAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }
        _wgVariants[key] = var;
        *outSh = &var->_compiled;
        *outIsaVa = var->_isaAlloc.gpu_va;
        return YES;
    }
}

- (void)dealloc
{
    if (_device && _gpuHandle != 0ull) {
        [_device phxUnregisterGpuHandle:_gpuHandle];
        _gpuHandle = 0ull;
    }
    [_wgVariants removeAllObjects];
    _wgVariants = nil;
    phx_free_isa_for_device(_device, &_isaAlloc, _isaTimeoutGen);
    phx_compiled_shader_free(&_compiled);
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (NSUInteger)maxTotalThreadsPerThreadgroup
{
    return _maxTotalThreadsPerTG ? _maxTotalThreadsPerTG : 1024u;
}

- (NSUInteger)threadExecutionWidth
{
    /* Match RADV NVMTL_TEW=32 so Metal apps sizing threadgroup arrays never break. */
    return 32u;
}

- (NSUInteger)staticThreadgroupMemoryLength
{
    return static_cast<NSUInteger>(_compiled.lds_bytes);
}

- (BOOL)supportIndirectCommandBuffers { return YES; }

- (NSUInteger)allocatedSize
{
    NSUInteger total = static_cast<NSUInteger>(_isaAlloc.size);
    @synchronized(self) {
        for (NSString *k in _wgVariants) {
            PhxComputeWGVariant *v = _wgVariants[k];
            if (v) {
                total += static_cast<NSUInteger>(v->_isaAlloc.size);
            }
        }
    }
    return total;
}

- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions
{
    (void)imageblockDimensions;
    return 0u;
}

- (MTLComputePipelineReflection *)reflection { return nil; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{ _gpuHandle }; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
- (MTLSize)requiredThreadsPerThreadgroup { return MTLSizeMake(0u, 0u, 0u); }

- (nullable id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function
{
    if (!function) return nil;
    return [[PhxMTLFunctionHandle alloc] initWithDevice:_device
                                                   name:function.name
                                           functionType:function.functionType
                                                  index:0u];
}

- (nullable id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
{
    return [[PhxMTLIntersectionFunctionTable alloc] initWithDevice:_device descriptor:descriptor];
}

@end

/* M9D: Compile an Apple AIR [[object]] shader variant for a given workgroup size. */
static BOOL phx_compile_object_variant(PhxMTLDevice *device,
                                       PhxMTLFunction *fn,
                                       NSArray<PhxMTLFunction *> *linkedFns,
                                       NSArray<NSData *> *extraMtlbs,
                                       uint32_t wgx,
                                       uint32_t wgy,
                                       uint32_t wgz,
                                       phx_compiled_shader_t *outCompiled,
                                       phx_slab_alloc_t *outIsaAlloc,
                                       uint64_t *outTimeoutGen,
                                       NSError *__autoreleasing *err)
{
    if (!device || !device->_dev || !device->_compiler || !fn ||
        !fn->_library || !fn->_library->_mtlbData || !fn->_name) {
        if (err) *err = phx_mtl_make_error(@"Object shader: invalid device or function", 340);
        return NO;
    }
    std::vector<phx_func_const_t> funcConsts;
    phx_collect_func_consts(fn, funcConsts);
    PhxLinkedFuncPack linkPack;
    linkPack.populate(linkedFns);
    std::vector<const uint8_t *> extraPtrs;
    std::vector<size_t> extraLens;
    phx_collect_extra_mtlbs(extraMtlbs, extraPtrs, extraLens);

    phx_compile_opts_t opts{};
    opts.allow_fp16 = true;
    opts.capture_disasm = false;
    opts.capture_nir = false;
    opts.bypass_cache = false;
    opts.workgroup_size[0] = wgx;
    opts.workgroup_size[1] = wgy;
    opts.workgroup_size[2] = wgz;
    opts.func_consts = funcConsts.empty() ? nullptr : funcConsts.data();
    opts.num_func_consts = funcConsts.size();
    opts.linked_funcs = linkPack.ptrs.empty() ? nullptr : linkPack.ptrs.data();
    opts.num_linked_funcs = linkPack.ptrs.size();

    const uint8_t *mtlbBytes = static_cast<const uint8_t *>(fn->_library->_mtlbData.bytes);
    const size_t mtlbLen = fn->_library->_mtlbData.length;
    const char *fnUtf8 = fn->_name.UTF8String;
    if (!mtlbBytes || mtlbLen == 0u || !fnUtf8) {
        if (err) *err = phx_mtl_make_error(@"Object shader: invalid library payload", 341);
        return NO;
    }
    const int rc = phx_compile_metallib_object(device->_compiler,
                                               mtlbBytes, mtlbLen, fnUtf8, &opts,
                                               extraPtrs.empty() ? nullptr : extraPtrs.data(),
                                               extraLens.empty() ? nullptr : extraLens.data(),
                                               static_cast<uint32_t>(extraPtrs.size()),
                                               outCompiled);
    if (rc != 0 || !outCompiled->code || outCompiled->code_dw == 0u) {
        if (err) {
            NSString *msg = (outCompiled->error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:outCompiled->error_msg]
                                : [NSString stringWithFormat:@"Object shader compile failed (rc=%d)", rc];
            *err = phx_mtl_make_error(msg, 342);
        }
        phx_compiled_shader_free(outCompiled);
        return NO;
    }
    if (!phx_alloc_isa_for_device(device, outCompiled->code, outCompiled->code_dw,
                                  @"Mesh pipeline Object", 343, 344,
                                  outIsaAlloc, outTimeoutGen, err)) {
        phx_compiled_shader_free(outCompiled);
        return NO;
    }
    return YES;
}

/* ==========================================================================
 * PhxVsTopologyVariant
 * ========================================================================== */
@interface PhxVsTopologyVariant : NSObject {
  @public
    PhxMTLDevice *_device;
    phx_compiled_vs_t _vs;
    phx_slab_alloc_t _vsAlloc;
    uint64_t _isaTimeoutGen;
}
@end

@implementation PhxVsTopologyVariant
- (void)dealloc
{
    phx_free_isa_for_device(_device, &_vsAlloc, _isaTimeoutGen);
    phx_compiled_vs_free(&_vs);
}
@end

/* ==========================================================================
 * PhxMTLRenderPipelineState
 * ========================================================================== */
@implementation PhxMTLRenderPipelineState

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)desc
                         error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    self = [super init];
    if (!self) {
        return nil;
    }

    if (!device || !device->_dev || !desc) {
        if (err) {
            *err = phx_mtl_make_error(@"Render pipeline: invalid device or descriptor", 300);
        }
        return nil;
    }
    desc = [desc copy];

    const NSUInteger rawSamples = desc.rasterSampleCount ? desc.rasterSampleCount : 1u;
    if (rawSamples != 1u && rawSamples != 2u && rawSamples != 4u && rawSamples != 8u) {
        if (err) {
            *err = phx_mtl_make_error(
                [NSString stringWithFormat:@"Render pipeline: unsupported rasterSampleCount=%lu",
                                           static_cast<unsigned long>(rawSamples)],
                323);
        }
        return nil;
    }

    uint32_t primaryNumVerts = 3u;
    switch (desc.inputPrimitiveTopology) {
    case MTLPrimitiveTopologyClassPoint:
        primaryNumVerts = 1u;
        break;
    case MTLPrimitiveTopologyClassLine:
        primaryNumVerts = 2u;
        break;
    case MTLPrimitiveTopologyClassTriangle:
    case MTLPrimitiveTopologyClassUnspecified:
        primaryNumVerts = 3u;
        break;
    default:
        if (err) {
            *err = phx_mtl_make_error(
                [NSString stringWithFormat:@"Render pipeline: unsupported inputPrimitiveTopology=%lu",
                                           static_cast<unsigned long>(desc.inputPrimitiveTopology)],
                324);
        }
        return nil;
    }

    if (!desc.vertexFunction) {
        if (err) {
            *err = phx_mtl_make_error(@"Render pipeline: invalid or missing vertexFunction", 301);
        }
        return nil;
    }
    PhxMTLFunction *vsFn = phx_resolve_gl_function(device, desc.vertexFunction, err);
    if (!vsFn) {
        if (err && !*err) {
            *err = phx_mtl_make_error(@"Render pipeline: invalid or missing vertexFunction", 301);
        }
        return nil;
    }
    const bool useNullPs = (desc.fragmentFunction == nil);
    PhxMTLFunction *psFn = useNullPs ? nil : phx_resolve_gl_function(device, desc.fragmentFunction, err);
    if (!useNullPs && !psFn) {
        if (err && !*err) {
            *err = phx_mtl_make_error(@"Render pipeline: invalid fragmentFunction", 302);
        }
        return nil;
    }
    if (!vsFn->_library || !vsFn->_library->_mtlbData || !vsFn->_name ||
        (!useNullPs && (!psFn->_library || !psFn->_library->_mtlbData || !psFn->_name))) {
        if (err) {
            *err = phx_mtl_make_error(@"Render pipeline: shader function missing library data", 303);
        }
        return nil;
    }

    MTLPixelFormat colorFormats[8] = {};
    gfx11_blend_state_t blends[8] = {};
    uint32_t mrtColFmts[8] = {};
    uint32_t numColorAttachments = 0u;
    bool dualSrcBlend = false;
    uint8_t a8MrtMask = 0u;

    for (NSUInteger i = 0u; i < 8u; ++i) {
        colorFormats[i] = MTLPixelFormatInvalid;
        blends[i].write_mask = 0xFu;
        mrtColFmts[i] = 0u;

        MTLRenderPipelineColorAttachmentDescriptor *att = desc.colorAttachments[i];
        if (!att) {
            continue;
        }
        const MTLPixelFormat fmt = att.pixelFormat;
        colorFormats[i] = fmt;
        if (fmt == MTLPixelFormatA8Unorm) {
            a8MrtMask |= static_cast<uint8_t>(1u << i);
        }

        const MTLColorWriteMask wm = att.writeMask;
        if (wm == MTLColorWriteMaskAll || (wm & 0x10u) != 0u) {
            blends[i].write_mask = 0xFu;
        } else {
            /* Metal bits are R=3,G=2,B=1,A=0; AMD CB_TARGET_MASK bits are R=0,G=1,B=2,A=3. */
            blends[i].write_mask =
                static_cast<uint8_t>(((wm & MTLColorWriteMaskRed)   ? 0x1u : 0u) |
                                     ((wm & MTLColorWriteMaskGreen) ? 0x2u : 0u) |
                                     ((wm & MTLColorWriteMaskBlue)  ? 0x4u : 0u) |
                                     ((wm & MTLColorWriteMaskAlpha) ? 0x8u : 0u));
        }
        blends[i].enable = att.blendingEnabled ? true : false;
        if (blends[i].enable) {
            if (i == 0u &&
                (phx_blend_factor_is_src1(att.sourceRGBBlendFactor) ||
                 phx_blend_factor_is_src1(att.destinationRGBBlendFactor) ||
                 phx_blend_factor_is_src1(att.sourceAlphaBlendFactor) ||
                 phx_blend_factor_is_src1(att.destinationAlphaBlendFactor))) {
                dualSrcBlend = true;
            }
            if (!phx_map_blend_factor(att.sourceRGBBlendFactor, &blends[i].src_rgb) ||
                !phx_map_blend_factor(att.destinationRGBBlendFactor, &blends[i].dst_rgb) ||
                !phx_map_blend_op(att.rgbBlendOperation, &blends[i].op_rgb) ||
                !phx_map_blend_factor(att.sourceAlphaBlendFactor, &blends[i].src_a) ||
                !phx_map_blend_factor(att.destinationAlphaBlendFactor, &blends[i].dst_a) ||
                !phx_map_blend_op(att.alphaBlendOperation, &blends[i].op_a)) {
                if (err) {
                    *err = phx_mtl_make_error(
                        [NSString stringWithFormat:@"Render pipeline: unsupported blend factor or operation at attachment %lu",
                                                   static_cast<unsigned long>(i)],
                        312);
                }
                return nil;
            }
        }
        if (fmt != MTLPixelFormatInvalid) {
            bool rend = false;
            if (!phx_mtl_format_info(fmt, nullptr, nullptr, nullptr, &rend) || !rend) {
                if (err) {
                    *err = phx_mtl_make_error(
                        [NSString stringWithFormat:@"Render pipeline: unsupported or non-renderable colorAttachments[%lu].pixelFormat",
                                                   static_cast<unsigned long>(i)],
                        314);
                }
                return nil;
            }
            mrtColFmts[i] = phx_spi_col_fmt_for_pixel_format(fmt);
            numColorAttachments = static_cast<uint32_t>(i + 1u);
        }
    }
    if (dualSrcBlend && numColorAttachments >= 1u) {
        mrtColFmts[1] = mrtColFmts[0];
    }

    if (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid) {
        phx_ds_format_t dFmt = PHX_DS_FMT_INVALID;
        if (!phx_mtl_is_depth_stencil_format(desc.depthAttachmentPixelFormat, &dFmt) ||
            dFmt == PHX_DS_FMT_S8_UINT) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: unsupported depthAttachmentPixelFormat", 321);
            }
            return nil;
        }
    }
    if (desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) {
        phx_ds_format_t sFmt = PHX_DS_FMT_INVALID;
        if (!phx_mtl_is_depth_stencil_format(desc.stencilAttachmentPixelFormat, &sFmt) ||
            (sFmt != PHX_DS_FMT_S8_UINT && sFmt != PHX_DS_FMT_D32_FLOAT_S8_UINT &&
             sFmt != PHX_DS_FMT_D24_UNORM_S8_UINT)) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: unsupported stencilAttachmentPixelFormat", 322);
            }
            return nil;
        }
    }

    phx_vertex_input_desc_t vtxDesc{};
    bool hasVtxDesc = false;
    if (!phx_build_vertex_input_desc(desc.vertexDescriptor, &vtxDesc, &hasVtxDesc, err)) {
        return nil;
    }

    _device = device;
    _label = [desc.label copy];
    _numColorAttachments = numColorAttachments;
    for (NSUInteger i = 0u; i < 8u; ++i) {
        _colorFormats[i] = colorFormats[i];
        _blends[i] = blends[i];
    }
    _colorFormat0 = _colorFormats[0];
    _blend0 = _blends[0];
    _rasterSampleCount = static_cast<uint32_t>(rawSamples);
    _inputTopology = desc.inputPrimitiveTopology;
    _depthFormat = desc.depthAttachmentPixelFormat;
    _stencilFormat = desc.stencilAttachmentPixelFormat;
    _vsFn = vsFn;
    _psFn = psFn;
    _fsName = (psFn && psFn->_name) ? [psFn->_name copy] : @"<null>";
    _vtxDesc = vtxDesc;
    _hasVtxDesc = hasVtxDesc ? YES : NO;
    _rasterizationEnabled = desc.isRasterizationEnabled ? YES : NO;
    _alphaToCoverageEnabled = desc.isAlphaToCoverageEnabled ? YES : NO;
    _dualSrcBlend = dualSrcBlend ? YES : NO;
    _tessPartitionMode = desc.tessellationPartitionMode;
    _maxTessellationFactor = desc.maxTessellationFactor ? desc.maxTessellationFactor : 16u;
    if (_maxTessellationFactor > 64u) _maxTessellationFactor = 64u;
    _tessFactorScaleEnabled = desc.isTessellationFactorScaleEnabled ? YES : NO;
    _tessFactorFormat = desc.tessellationFactorFormat;
    _tessControlPointIndexType = desc.tessellationControlPointIndexType;
    _tessFactorStepFunction = desc.tessellationFactorStepFunction;
    _tessOutputWindingOrder = desc.tessellationOutputWindingOrder;
    _vsExtraMtlbs = phx_collect_dynlib_mtlbs(desc.vertexPreloadedLibraries);
    _vsLinkedFns = phx_extract_linked_fns(desc.vertexLinkedFunctions);
    NSArray<NSData *> *psExtraMtlbs = phx_collect_dynlib_mtlbs(desc.fragmentPreloadedLibraries);
    NSArray<PhxMTLFunction *> *psLinkedFns = phx_extract_linked_fns(desc.fragmentLinkedFunctions);
    _vsVariants = [NSMutableDictionary dictionary];

    const uint8_t *vsBytes = static_cast<const uint8_t *>(vsFn->_library->_mtlbData.bytes);
    const size_t vsLen = vsFn->_library->_mtlbData.length;
    const char *vsName = vsFn->_name.UTF8String;
    if (!vsBytes || vsLen == 0u || !vsName) {
        if (err) {
            *err = phx_mtl_make_error(@"Render pipeline: invalid VS library payload", 304);
        }
        return nil;
    }

    std::vector<phx_func_const_t> vsConsts;
    phx_collect_func_consts(vsFn, vsConsts);
    std::vector<const uint8_t *> vsExtraPtrs;
    std::vector<size_t> vsExtraLens;
    phx_collect_extra_mtlbs(_vsExtraMtlbs, vsExtraPtrs, vsExtraLens);
    PhxLinkedFuncPack vsLinkPack;
    vsLinkPack.populate(_vsLinkedFns);

    phx_vs_compile_opts_t vsOpts{};
    vsOpts.vtx_desc = hasVtxDesc ? &vtxDesc : nullptr;
    vsOpts.func_consts = vsConsts.empty() ? nullptr : vsConsts.data();
    vsOpts.num_func_consts = static_cast<uint32_t>(vsConsts.size());
    vsOpts.num_verts_per_prim = primaryNumVerts;
    vsOpts.extra_mtlbs = vsExtraPtrs.empty() ? nullptr : vsExtraPtrs.data();
    vsOpts.extra_mtlb_lens = vsExtraLens.empty() ? nullptr : vsExtraLens.data();
    vsOpts.num_extra_mtlbs = static_cast<uint32_t>(vsExtraPtrs.size());
    vsOpts.linked_funcs = vsLinkPack.ptrs.empty() ? nullptr : vsLinkPack.ptrs.data();
    vsOpts.num_linked_funcs = static_cast<uint32_t>(vsLinkPack.ptrs.size());
    vsOpts.capture_disasm = false;
    vsOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;

    int rc = phx_compile_metallib_vertex_v5(vsBytes, vsLen, vsName, &vsOpts, &_vs);
    if (rc != 0 || !_vs.code || _vs.code_dw == 0u) {
        if (err) {
            NSString *msg = (_vs.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_vs.error_msg]
                                : [NSString stringWithFormat:@"Vertex shader compile failed (rc=%d)", rc];
            *err = phx_mtl_make_error(msg, 305);
        }
        return nil;
    }
    if (_vs.num_verts_per_prim == 0u) {
        _vs.num_verts_per_prim = primaryNumVerts;
    }

    if (useNullPs) {
        rc = phx_compile_builtin_null_ps(false, &_ps);
    } else {
        const uint8_t *psBytes = static_cast<const uint8_t *>(psFn->_library->_mtlbData.bytes);
        const size_t psLen = psFn->_library->_mtlbData.length;
        const char *psName = psFn->_name.UTF8String;
        if (!psBytes || psLen == 0u || !psName) {
            if (err) {
                *err = phx_mtl_make_error(@"Render pipeline: invalid PS library payload", 306);
            }
            return nil;
        }
        std::vector<phx_func_const_t> psConsts;
        phx_collect_func_consts(psFn, psConsts);
        std::vector<const uint8_t *> psExtraPtrs;
        std::vector<size_t> psExtraLens;
        phx_collect_extra_mtlbs(psExtraMtlbs, psExtraPtrs, psExtraLens);
        PhxLinkedFuncPack psLinkPack;
        psLinkPack.populate(psLinkedFns);

        phx_ps_compile_opts_t psOpts{};
        psOpts.vs_param_slots = _vs.param_slots;
        psOpts.vs_param_names = _vs.param_names;
        psOpts.num_vs_params = _vs.num_param_exports;
        psOpts.func_consts = psConsts.empty() ? nullptr : psConsts.data();
        psOpts.num_func_consts = static_cast<uint32_t>(psConsts.size());
        psOpts.mrt_col_fmts = mrtColFmts;
        psOpts.sample_count = _rasterSampleCount;
        psOpts.extra_mtlbs = psExtraPtrs.empty() ? nullptr : psExtraPtrs.data();
        psOpts.extra_mtlb_lens = psExtraLens.empty() ? nullptr : psExtraLens.data();
        psOpts.num_extra_mtlbs = static_cast<uint32_t>(psExtraPtrs.size());
        psOpts.linked_funcs = psLinkPack.ptrs.empty() ? nullptr : psLinkPack.ptrs.data();
        psOpts.num_linked_funcs = static_cast<uint32_t>(psLinkPack.ptrs.size());
        psOpts.dual_src_blend = dualSrcBlend;
        /* GFX11_FMT_A8_UNORM now renders natively via CB COLOR_8 + SWAP_ALT_REV (___X),
         * so PS exports normal .a and hardware blends/masks alpha directly without swizzle hack. */
        (void)a8MrtMask;
        psOpts.a8_mrt_mask = 0u;
        psOpts.capture_disasm = false;
        psOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;

        rc = phx_compile_metallib_fragment_v6(psBytes, psLen, psName, &psOpts, &_ps);
    }
    if (rc != 0 || !_ps.code || _ps.code_dw == 0u) {
        if (err) {
            NSString *msg = (_ps.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_ps.error_msg]
                                : [NSString stringWithFormat:@"Fragment shader compile failed (rc=%d)", rc];
            *err = phx_mtl_make_error(msg, 307);
        }
        return nil;
    }

    if (!phx_alloc_isa_for_device(device, _vs.code, _vs.code_dw,
                                  @"Render pipeline VS", 308, 309,
                                  &_vsAlloc, &_vsTimeoutGen, err)) {
        return nil;
    }
    if (!phx_alloc_isa_for_device(device, _ps.code, _ps.code_dw,
                                  @"Render pipeline PS", 308, 310,
                                  &_psAlloc, &_psTimeoutGen, err)) {
        return nil;
    }

    _gpuHandle = [_device phxRegisterGpuHandleForObject:self];
    return self;
}

- (BOOL)phxVsVariantForNumVerts:(uint32_t)numVerts
                          outVs:(const phx_compiled_vs_t **)outVs
                          outVa:(uint64_t *)outVa
                          error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    if (!outVs || !outVa || numVerts < 1u || numVerts > 3u) {
        if (err) {
            *err = phx_mtl_make_error(@"Invalid primitive vertex count for VS variant", 325);
        }
        return NO;
    }
    const uint32_t primN = _vs.num_verts_per_prim ? _vs.num_verts_per_prim : 3u;
    if (numVerts == primN) {
        *outVs = &_vs;
        *outVa = _vsAlloc.gpu_va;
        return YES;
    }
    NSNumber *key = @(numVerts);
    @synchronized(self) {
        PhxVsTopologyVariant *hit = _vsVariants[key];
        if (hit) {
            *outVs = &hit->_vs;
            *outVa = hit->_vsAlloc.gpu_va;
            return YES;
        }
        if (!_device || !_device->_dev || !_vsFn || !_vsFn->_library ||
            !_vsFn->_library->_mtlbData || !_vsFn->_name) {
            if (err) {
                *err = phx_mtl_make_error(@"VS variant: missing source function state", 326);
            }
            return NO;
        }
        const uint8_t *vsBytes = static_cast<const uint8_t *>(_vsFn->_library->_mtlbData.bytes);
        const size_t vsLen = _vsFn->_library->_mtlbData.length;
        const char *vsName = _vsFn->_name.UTF8String;
        if (!vsBytes || vsLen == 0u || !vsName) {
            if (err) {
                *err = phx_mtl_make_error(@"VS variant: invalid VS library payload", 327);
            }
            return NO;
        }

        PhxVsTopologyVariant *var = [[PhxVsTopologyVariant alloc] init];
        var->_device = _device;

        std::vector<phx_func_const_t> vsConsts;
        phx_collect_func_consts(_vsFn, vsConsts);
        std::vector<const uint8_t *> vsExtraPtrs;
        std::vector<size_t> vsExtraLens;
        phx_collect_extra_mtlbs(_vsExtraMtlbs, vsExtraPtrs, vsExtraLens);
        PhxLinkedFuncPack vsLinkPack;
        vsLinkPack.populate(_vsLinkedFns);

        phx_vs_compile_opts_t vsOpts{};
        vsOpts.vtx_desc = _hasVtxDesc ? &_vtxDesc : nullptr;
        vsOpts.func_consts = vsConsts.empty() ? nullptr : vsConsts.data();
        vsOpts.num_func_consts = static_cast<uint32_t>(vsConsts.size());
        vsOpts.num_verts_per_prim = numVerts;
        vsOpts.extra_mtlbs = vsExtraPtrs.empty() ? nullptr : vsExtraPtrs.data();
        vsOpts.extra_mtlb_lens = vsExtraLens.empty() ? nullptr : vsExtraLens.data();
        vsOpts.num_extra_mtlbs = static_cast<uint32_t>(vsExtraPtrs.size());
        vsOpts.linked_funcs = vsLinkPack.ptrs.empty() ? nullptr : vsLinkPack.ptrs.data();
        vsOpts.num_linked_funcs = static_cast<uint32_t>(vsLinkPack.ptrs.size());
        vsOpts.capture_disasm = false;
        vsOpts.cache_dir = _device->_cacheDir ? _device->_cacheDir.UTF8String : nullptr;

        const int rc = phx_compile_metallib_vertex_v5(vsBytes, vsLen, vsName, &vsOpts, &var->_vs);
        if (rc != 0 || !var->_vs.code || var->_vs.code_dw == 0u) {
            if (err) {
                NSString *msg = (var->_vs.error_msg[0] != '\0')
                                    ? [NSString stringWithUTF8String:var->_vs.error_msg]
                                    : [NSString stringWithFormat:@"VS topology variant compile failed (rc=%d)", rc];
                *err = phx_mtl_make_error(msg, 328);
            }
            return NO;
        }
        if (var->_vs.num_verts_per_prim == 0u) {
            var->_vs.num_verts_per_prim = numVerts;
        }
        const uint32_t nexp = _vs.num_param_exports;
        if (var->_vs.num_param_exports != nexp ||
            nexp > PHX_GFX_MAX_VARYINGS ||
            (nexp > 0u &&
             memcmp(var->_vs.param_slots, _vs.param_slots,
                    static_cast<size_t>(nexp) * sizeof(uint32_t)) != 0)) {
            if (err) {
                *err = phx_mtl_make_error(@"VS topology variant param_slots mismatch with primary VS", 329);
            }
            return NO;
        }

        if (!phx_alloc_isa_for_device(_device, var->_vs.code, var->_vs.code_dw,
                                      @"VS variant", 330, 331,
                                      &var->_vsAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }

        _vsVariants[key] = var;
        *outVs = &var->_vs;
        *outVa = var->_vsAlloc.gpu_va;
        return YES;
    }
}

- (instancetype)initWithDevice:(PhxMTLDevice *)device
                meshDescriptor:(MTLMeshRenderPipelineDescriptor *)desc
                         error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    self = [super init];
    if (!self) return nil;

    if (!device || !device->_dev || !desc) {
        if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: invalid device or descriptor", 350);
        return nil;
    }
    desc = [desc copy];

    const NSUInteger rawSamples = desc.rasterSampleCount ? desc.rasterSampleCount : 1u;
    if (rawSamples != 1u && rawSamples != 2u && rawSamples != 4u && rawSamples != 8u) {
        if (err) {
            *err = phx_mtl_make_error(
                [NSString stringWithFormat:@"Mesh render pipeline: unsupported rasterSampleCount=%lu",
                                           static_cast<unsigned long>(rawSamples)],
                351);
        }
        return nil;
    }

    if (!desc.meshFunction) {
        if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: missing meshFunction", 352);
        return nil;
    }
    PhxMTLFunction *meshFn = phx_resolve_gl_function(device, desc.meshFunction, err);
    if (!meshFn || !meshFn->_library || !meshFn->_library->_mtlbData || !meshFn->_name) {
        if (err && !*err) *err = phx_mtl_make_error(@"Mesh render pipeline: invalid meshFunction", 352);
        return nil;
    }

    PhxMTLFunction *objFn = nil;
    if (desc.objectFunction) {
        objFn = phx_resolve_gl_function(device, desc.objectFunction, err);
        if (!objFn || !objFn->_library || !objFn->_library->_mtlbData || !objFn->_name) {
            if (err && !*err) *err = phx_mtl_make_error(@"Mesh render pipeline: invalid objectFunction", 353);
            return nil;
        }
    }

    const bool useNullPs = (desc.fragmentFunction == nil);
    PhxMTLFunction *psFn = useNullPs ? nil : phx_resolve_gl_function(device, desc.fragmentFunction, err);
    if (!useNullPs && (!psFn || !psFn->_library || !psFn->_library->_mtlbData || !psFn->_name)) {
        if (err && !*err) *err = phx_mtl_make_error(@"Mesh render pipeline: invalid fragmentFunction", 354);
        return nil;
    }

    MTLPixelFormat colorFormats[8] = {};
    gfx11_blend_state_t blends[8] = {};
    uint32_t mrtColFmts[8] = {};
    uint32_t numColorAttachments = 0u;
    bool dualSrcBlend = false;

    for (NSUInteger i = 0u; i < 8u; ++i) {
        colorFormats[i] = MTLPixelFormatInvalid;
        blends[i].write_mask = 0xFu;
        mrtColFmts[i] = 0u;

        MTLRenderPipelineColorAttachmentDescriptor *att = desc.colorAttachments[i];
        if (!att) continue;
        const MTLPixelFormat fmt = att.pixelFormat;
        colorFormats[i] = fmt;

        const MTLColorWriteMask wm = att.writeMask;
        if (wm == MTLColorWriteMaskAll || (wm & 0x10u) != 0u) {
            blends[i].write_mask = 0xFu;
        } else {
            blends[i].write_mask =
                static_cast<uint8_t>(((wm & MTLColorWriteMaskRed)   ? 0x1u : 0u) |
                                     ((wm & MTLColorWriteMaskGreen) ? 0x2u : 0u) |
                                     ((wm & MTLColorWriteMaskBlue)  ? 0x4u : 0u) |
                                     ((wm & MTLColorWriteMaskAlpha) ? 0x8u : 0u));
        }
        blends[i].enable = att.blendingEnabled ? true : false;
        if (blends[i].enable) {
            if (i == 0u &&
                (phx_blend_factor_is_src1(att.sourceRGBBlendFactor) ||
                 phx_blend_factor_is_src1(att.destinationRGBBlendFactor) ||
                 phx_blend_factor_is_src1(att.sourceAlphaBlendFactor) ||
                 phx_blend_factor_is_src1(att.destinationAlphaBlendFactor))) {
                dualSrcBlend = true;
            }
            if (!phx_map_blend_factor(att.sourceRGBBlendFactor, &blends[i].src_rgb) ||
                !phx_map_blend_factor(att.destinationRGBBlendFactor, &blends[i].dst_rgb) ||
                !phx_map_blend_op(att.rgbBlendOperation, &blends[i].op_rgb) ||
                !phx_map_blend_factor(att.sourceAlphaBlendFactor, &blends[i].src_a) ||
                !phx_map_blend_factor(att.destinationAlphaBlendFactor, &blends[i].dst_a) ||
                !phx_map_blend_op(att.alphaBlendOperation, &blends[i].op_a)) {
                if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: unsupported blend state", 355);
                return nil;
            }
        }
        if (fmt != MTLPixelFormatInvalid) {
            bool rend = false;
            if (!phx_mtl_format_info(fmt, nullptr, nullptr, nullptr, &rend) || !rend) {
                if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: unsupported color attachment format", 356);
                return nil;
            }
            mrtColFmts[i] = phx_spi_col_fmt_for_pixel_format(fmt);
            numColorAttachments = static_cast<uint32_t>(i + 1u);
        }
    }
    if (dualSrcBlend && numColorAttachments >= 1u) {
        mrtColFmts[1] = mrtColFmts[0];
    }

    if (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid) {
        phx_ds_format_t dFmt = PHX_DS_FMT_INVALID;
        if (!phx_mtl_is_depth_stencil_format(desc.depthAttachmentPixelFormat, &dFmt) ||
            dFmt == PHX_DS_FMT_S8_UINT) {
            if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: unsupported depthAttachmentPixelFormat", 357);
            return nil;
        }
    }
    if (desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) {
        phx_ds_format_t sFmt = PHX_DS_FMT_INVALID;
        if (!phx_mtl_is_depth_stencil_format(desc.stencilAttachmentPixelFormat, &sFmt) ||
            (sFmt != PHX_DS_FMT_S8_UINT && sFmt != PHX_DS_FMT_D32_FLOAT_S8_UINT &&
             sFmt != PHX_DS_FMT_D24_UNORM_S8_UINT)) {
            if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: unsupported stencilAttachmentPixelFormat", 358);
            return nil;
        }
    }

    _device = device;
    _label = [desc.label copy];
    _isMeshPipeline = YES;
    _numColorAttachments = numColorAttachments;
    for (NSUInteger i = 0u; i < 8u; ++i) {
        _colorFormats[i] = colorFormats[i];
        _blends[i] = blends[i];
    }
    _colorFormat0 = _colorFormats[0];
    _blend0 = _blends[0];
    _rasterSampleCount = static_cast<uint32_t>(rawSamples);
    _depthFormat = desc.depthAttachmentPixelFormat;
    _stencilFormat = desc.stencilAttachmentPixelFormat;
    _objFn = objFn;
    _meshFn = meshFn;
    _vsFn = meshFn;
    _psFn = psFn;
    _fsName = (psFn && psFn->_name) ? [psFn->_name copy] : @"<null>";
    _rasterizationEnabled = desc.isRasterizationEnabled ? YES : NO;
    _alphaToCoverageEnabled = desc.isAlphaToCoverageEnabled ? YES : NO;
    _dualSrcBlend = dualSrcBlend ? YES : NO;
    _maxTotalThreadsPerObjTG = desc.maxTotalThreadsPerObjectThreadgroup
                                   ? std::min<NSUInteger>(desc.maxTotalThreadsPerObjectThreadgroup, 1024u)
                                   : 1024u;
    _maxTotalThreadsPerMeshTG = desc.maxTotalThreadsPerMeshThreadgroup
                                    ? std::min<NSUInteger>(desc.maxTotalThreadsPerMeshThreadgroup, 256u)
                                    : 256u;
    _maxTotalThreadgroupsPerMeshGrid = desc.maxTotalThreadgroupsPerMeshGrid
                                           ? std::min<NSUInteger>(desc.maxTotalThreadgroupsPerMeshGrid, 65535u)
                                           : 65535u;
    _objWgVariants = [NSMutableDictionary dictionary];
    _meshWgVariants = [NSMutableDictionary dictionary];
    _vsVariants = [NSMutableDictionary dictionary];

    /* Extract optional linked functions / preloaded libraries if present on macOS 14+ SDK. */
    if ([desc respondsToSelector:@selector(objectLinkedFunctions)]) {
        id lf = [desc performSelector:@selector(objectLinkedFunctions)];
        _objLinkedFns = phx_extract_linked_fns(static_cast<MTLLinkedFunctions *>(lf));
    }
    if ([desc respondsToSelector:@selector(meshLinkedFunctions)]) {
        id lf = [desc performSelector:@selector(meshLinkedFunctions)];
        _vsLinkedFns = phx_extract_linked_fns(static_cast<MTLLinkedFunctions *>(lf));
    }
    NSArray<PhxMTLFunction *> *psLinkedFns = nil;
    if ([desc respondsToSelector:@selector(fragmentLinkedFunctions)]) {
        id lf = [desc performSelector:@selector(fragmentLinkedFunctions)];
        psLinkedFns = phx_extract_linked_fns(static_cast<MTLLinkedFunctions *>(lf));
    }

    /* 1. Compile optional Object shader (primary WG = 32x1x1). */
    if (_objFn) {
        _objPrimaryWG[0] = 32u;
        _objPrimaryWG[1] = 1u;
        _objPrimaryWG[2] = 1u;
        if (!phx_compile_object_variant(device, _objFn, _objLinkedFns, _objExtraMtlbs,
                                        _objPrimaryWG[0], _objPrimaryWG[1], _objPrimaryWG[2],
                                        &_obj, &_objAlloc, &_objTimeoutGen, err)) {
            return nil;
        }
    }

    /* 2. Compile Mesh shader (primary WG = 32x1x1 or maxTotalThreadsPerMeshThreadgroup if < 32). */
    const uint32_t initMeshWgX = static_cast<uint32_t>(
        std::min<NSUInteger>(32u, std::max<NSUInteger>(1u, _maxTotalThreadsPerMeshTG)));
    _meshPrimaryWG[0] = initMeshWgX;
    _meshPrimaryWG[1] = 1u;
    _meshPrimaryWG[2] = 1u;

    const uint8_t *msBytes = static_cast<const uint8_t *>(meshFn->_library->_mtlbData.bytes);
    const size_t msLen = meshFn->_library->_mtlbData.length;
    const char *msName = meshFn->_name.UTF8String;
    if (!msBytes || msLen == 0u || !msName) {
        if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: invalid mesh library payload", 359);
        return nil;
    }

    std::vector<phx_func_const_t> msConsts;
    phx_collect_func_consts(meshFn, msConsts);
    PhxLinkedFuncPack msLinkPack;
    msLinkPack.populate(_vsLinkedFns);

    phx_mesh_compile_opts_t msOpts{};
    msOpts.workgroup_size[0] = _meshPrimaryWG[0];
    msOpts.workgroup_size[1] = _meshPrimaryWG[1];
    msOpts.workgroup_size[2] = _meshPrimaryWG[2];
    msOpts.func_consts = msConsts.empty() ? nullptr : msConsts.data();
    msOpts.num_func_consts = static_cast<uint32_t>(msConsts.size());
    msOpts.linked_funcs = msLinkPack.ptrs.empty() ? nullptr : msLinkPack.ptrs.data();
    msOpts.num_linked_funcs = static_cast<uint32_t>(msLinkPack.ptrs.size());
    msOpts.capture_disasm = false;

    int rc = phx_compile_metallib_mesh(msBytes, msLen, msName, &msOpts, &_vs);
    if (rc != 0 || !_vs.code || _vs.code_dw == 0u) {
        if (err) {
            NSString *msg = (_vs.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_vs.error_msg]
                                : [NSString stringWithFormat:@"Mesh shader compile failed (rc=%d)", rc];
            *err = phx_mtl_make_error(msg, 360);
        }
        return nil;
    }

    /* Payload size: descriptor override > max(object payload_size, mesh payload_size). */
    const NSUInteger inferredPayload = std::max<NSUInteger>(_obj.payload_size, _vs.payload_size);
    const NSUInteger reqPayload = desc.payloadMemoryLength ? desc.payloadMemoryLength : inferredPayload;
    if (reqPayload > 32768u) {
        if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: payloadMemoryLength exceeds 32 KiB limit", 360);
        return nil;
    }
    _payloadMemoryLength = reqPayload;

    /* 3. Compile Fragment shader (passing vs_param_prim_mask for GFX11 PRIM_ATTR=1). */
    if (useNullPs) {
        rc = phx_compile_builtin_null_ps(false, &_ps);
    } else {
        const uint8_t *psBytes = static_cast<const uint8_t *>(psFn->_library->_mtlbData.bytes);
        const size_t psLen = psFn->_library->_mtlbData.length;
        const char *psName = psFn->_name.UTF8String;
        if (!psBytes || psLen == 0u || !psName) {
            if (err) *err = phx_mtl_make_error(@"Mesh render pipeline: invalid PS library payload", 361);
            return nil;
        }
        std::vector<phx_func_const_t> psConsts;
        phx_collect_func_consts(psFn, psConsts);
        PhxLinkedFuncPack psLinkPack;
        psLinkPack.populate(psLinkedFns);

        phx_ps_compile_opts_t psOpts{};
        psOpts.vs_param_slots = _vs.param_slots;
        psOpts.vs_param_names = _vs.param_names;
        psOpts.num_vs_params = _vs.num_param_exports;
        psOpts.vs_param_prim_mask = _vs.param_prim_mask;
        psOpts.func_consts = psConsts.empty() ? nullptr : psConsts.data();
        psOpts.num_func_consts = static_cast<uint32_t>(psConsts.size());
        psOpts.mrt_col_fmts = mrtColFmts;
        psOpts.sample_count = _rasterSampleCount;
        psOpts.linked_funcs = psLinkPack.ptrs.empty() ? nullptr : psLinkPack.ptrs.data();
        psOpts.num_linked_funcs = static_cast<uint32_t>(psLinkPack.ptrs.size());
        psOpts.dual_src_blend = dualSrcBlend;
        psOpts.a8_mrt_mask = 0u;
        psOpts.capture_disasm = false;
        psOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;

        rc = phx_compile_metallib_fragment_v6(psBytes, psLen, psName, &psOpts, &_ps);
    }
    if (rc != 0 || !_ps.code || _ps.code_dw == 0u) {
        if (err) {
            NSString *msg = (_ps.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_ps.error_msg]
                                : [NSString stringWithFormat:@"Mesh pipeline PS compile failed (rc=%d)", rc];
            *err = phx_mtl_make_error(msg, 362);
        }
        return nil;
    }

    if (!phx_alloc_isa_for_device(device, _vs.code, _vs.code_dw,
                                  @"Mesh pipeline MS", 363, 364,
                                  &_vsAlloc, &_vsTimeoutGen, err)) {
        return nil;
    }
    if (!phx_alloc_isa_for_device(device, _ps.code, _ps.code_dw,
                                  @"Mesh pipeline PS", 363, 365,
                                  &_psAlloc, &_psTimeoutGen, err)) {
        return nil;
    }

    _gpuHandle = [_device phxRegisterGpuHandleForObject:self];
    return self;
}

- (BOOL)phxMeshVariantForWGX:(uint32_t)wgx
                           y:(uint32_t)wgy
                           z:(uint32_t)wgz
                       outMs:(const phx_compiled_vs_t **)outMs
                       outVa:(uint64_t *)outVa
                       error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    if (!outMs || !outVa || !_isMeshPipeline ||
        wgx == 0u || wgy == 0u || wgz == 0u ||
        wgx > 256u || wgy > 256u || wgz > 256u) {
        if (err) *err = phx_mtl_make_error(@"Invalid mesh threadgroup dimensions", 366);
        return NO;
    }
    const uint64_t prod = static_cast<uint64_t>(wgx) * wgy * wgz;
    if (prod == 0u || prod > 256u) {
        if (err) *err = phx_mtl_make_error(@"Mesh threadgroup size exceeds GFX11 limit (256)", 367);
        return NO;
    }
    if (wgx == _meshPrimaryWG[0] && wgy == _meshPrimaryWG[1] && wgz == _meshPrimaryWG[2]) {
        *outMs = &_vs;
        *outVa = _vsAlloc.gpu_va;
        return YES;
    }
    NSString *key = [NSString stringWithFormat:@"%u,%u,%u", wgx, wgy, wgz];
    @synchronized(self) {
        PhxVsTopologyVariant *hit = _meshWgVariants[key];
        if (hit) {
            *outMs = &hit->_vs;
            *outVa = hit->_vsAlloc.gpu_va;
            return YES;
        }
        if (!_device || !_device->_dev || !_meshFn || !_meshFn->_library ||
            !_meshFn->_library->_mtlbData || !_meshFn->_name) {
            if (err) *err = phx_mtl_make_error(@"Mesh variant: missing source function", 368);
            return NO;
        }
        PhxVsTopologyVariant *var = [[PhxVsTopologyVariant alloc] init];
        var->_device = _device;

        std::vector<phx_func_const_t> msConsts;
        phx_collect_func_consts(_meshFn, msConsts);
        PhxLinkedFuncPack msLinkPack;
        msLinkPack.populate(_vsLinkedFns);

        phx_mesh_compile_opts_t msOpts{};
        msOpts.workgroup_size[0] = wgx;
        msOpts.workgroup_size[1] = wgy;
        msOpts.workgroup_size[2] = wgz;
        msOpts.func_consts = msConsts.empty() ? nullptr : msConsts.data();
        msOpts.num_func_consts = static_cast<uint32_t>(msConsts.size());
        msOpts.linked_funcs = msLinkPack.ptrs.empty() ? nullptr : msLinkPack.ptrs.data();
        msOpts.num_linked_funcs = static_cast<uint32_t>(msLinkPack.ptrs.size());
        msOpts.capture_disasm = false;

        const uint8_t *msBytes = static_cast<const uint8_t *>(_meshFn->_library->_mtlbData.bytes);
        const size_t msLen = _meshFn->_library->_mtlbData.length;
        const int rc = phx_compile_metallib_mesh(msBytes, msLen, _meshFn->_name.UTF8String,
                                                 &msOpts, &var->_vs);
        if (rc != 0 || !var->_vs.code || var->_vs.code_dw == 0u) {
            if (err) {
                NSString *msg = (var->_vs.error_msg[0] != '\0')
                                    ? [NSString stringWithUTF8String:var->_vs.error_msg]
                                    : [NSString stringWithFormat:@"Mesh WG variant compile failed (rc=%d)", rc];
                *err = phx_mtl_make_error(msg, 369);
            }
            return NO;
        }
        const uint32_t nexp = _vs.num_param_exports;
        if (var->_vs.num_param_exports != nexp ||
            var->_vs.param_prim_mask != _vs.param_prim_mask ||
            nexp > PHX_GFX_MAX_VARYINGS ||
            (nexp > 0u &&
             memcmp(var->_vs.param_slots, _vs.param_slots,
                    static_cast<size_t>(nexp) * sizeof(uint32_t)) != 0)) {
            if (err) *err = phx_mtl_make_error(@"Mesh WG variant param_slots mismatch", 370);
            return NO;
        }
        if (!phx_alloc_isa_for_device(_device, var->_vs.code, var->_vs.code_dw,
                                      @"Mesh WG variant", 371, 372,
                                      &var->_vsAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }
        _meshWgVariants[key] = var;
        *outMs = &var->_vs;
        *outVa = var->_vsAlloc.gpu_va;
        return YES;
    }
}

- (BOOL)phxObjVariantForWGX:(uint32_t)wgx
                          y:(uint32_t)wgy
                          z:(uint32_t)wgz
                     outObj:(const phx_compiled_shader_t **)outObj
                      outVa:(uint64_t *)outVa
                      error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    if (!outObj || !outVa || !_objFn ||
        wgx == 0u || wgy == 0u || wgz == 0u ||
        wgx > 1024u || wgy > 1024u || wgz > 1024u ||
        static_cast<uint64_t>(wgx) * wgy * wgz > 1024u) {
        if (err) *err = phx_mtl_make_error(@"Invalid object threadgroup dimensions", 373);
        return NO;
    }
    if (wgx == _objPrimaryWG[0] && wgy == _objPrimaryWG[1] && wgz == _objPrimaryWG[2]) {
        *outObj = &_obj;
        *outVa = _objAlloc.gpu_va;
        return YES;
    }
    NSString *key = [NSString stringWithFormat:@"%u,%u,%u", wgx, wgy, wgz];
    @synchronized(self) {
        PhxComputeWGVariant *hit = _objWgVariants[key];
        if (hit) {
            *outObj = &hit->_compiled;
            *outVa = hit->_isaAlloc.gpu_va;
            return YES;
        }
        PhxComputeWGVariant *var = [[PhxComputeWGVariant alloc] init];
        var->_device = _device;
        if (!phx_compile_object_variant(_device, _objFn, _objLinkedFns, _objExtraMtlbs,
                                        wgx, wgy, wgz,
                                        &var->_compiled, &var->_isaAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }
        _objWgVariants[key] = var;
        *outObj = &var->_compiled;
        *outVa = var->_isaAlloc.gpu_va;
        return YES;
    }
}

- (void)dealloc
{
    if (_device && _gpuHandle != 0ull) {
        [_device phxUnregisterGpuHandle:_gpuHandle];
        _gpuHandle = 0ull;
    }
    [_vsVariants removeAllObjects];
    _vsVariants = nil;
    [_objWgVariants removeAllObjects];
    _objWgVariants = nil;
    [_meshWgVariants removeAllObjects];
    _meshWgVariants = nil;
    phx_free_isa_for_device(_device, &_objAlloc, _objTimeoutGen);
    phx_free_isa_for_device(_device, &_vsAlloc, _vsTimeoutGen);
    phx_free_isa_for_device(_device, &_psAlloc, _psTimeoutGen);
    phx_compiled_shader_free(&_obj);
    phx_compiled_vs_free(&_vs);
    phx_compiled_ps_free(&_ps);
}

- (id<MTLDevice>)device { return _device; }

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024u; }
- (NSUInteger)threadExecutionWidth { return 32u; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0u; }
- (BOOL)supportIndirectCommandBuffers { return YES; }

- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions
{
    (void)imageblockDimensions;
    return 0u;
}

- (NSUInteger)allocatedSize
{
    uint64_t total = _vsAlloc.size + _psAlloc.size + _objAlloc.size;
    @synchronized(self) {
        for (NSNumber *k in _vsVariants) {
            PhxVsTopologyVariant *v = _vsVariants[k];
            if (v) total += v->_vsAlloc.size;
        }
        for (NSString *k in _meshWgVariants) {
            PhxVsTopologyVariant *v = _meshWgVariants[k];
            if (v) total += v->_vsAlloc.size;
        }
        for (NSString *k in _objWgVariants) {
            PhxComputeWGVariant *v = _objWgVariants[k];
            if (v) total += v->_isaAlloc.size;
        }
    }
    return static_cast<NSUInteger>(total);
}

- (MTLRenderPipelineReflection *)reflection { return nil; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return _isMeshPipeline ? (_maxTotalThreadsPerObjTG ? _maxTotalThreadsPerObjTG : 1024u) : 0u; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return _isMeshPipeline ? (_maxTotalThreadsPerMeshTG ? _maxTotalThreadsPerMeshTG : 256u) : 0u; }
- (NSUInteger)objectThreadExecutionWidth { return _isMeshPipeline ? 32u : 0u; }
- (NSUInteger)meshThreadExecutionWidth { return _isMeshPipeline ? 32u : 0u; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return _isMeshPipeline ? (_maxTotalThreadgroupsPerMeshGrid ? _maxTotalThreadgroupsPerMeshGrid : 65535u) : 0u; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{ _gpuHandle }; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
- (MTLSize)requiredThreadsPerTileThreadgroup { return MTLSizeMake(0u, 0u, 0u); }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return MTLSizeMake(0u, 0u, 0u); }
- (MTLSize)requiredThreadsPerMeshThreadgroup { return MTLSizeMake(0u, 0u, 0u); }

- (nullable id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function
                                                       stage:(MTLRenderStages)stage
{
    (void)stage;
    if (!function) return nil;
    return [[PhxMTLFunctionHandle alloc] initWithDevice:_device
                                                   name:function.name
                                           functionType:function.functionType
                                                  index:0u];
}

- (nullable id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
                                                                                  stage:(MTLRenderStages)stage
{
    (void)stage;
    return [[PhxMTLIntersectionFunctionTable alloc] initWithDevice:_device descriptor:descriptor];
}

@end

#pragma clang diagnostic pop
