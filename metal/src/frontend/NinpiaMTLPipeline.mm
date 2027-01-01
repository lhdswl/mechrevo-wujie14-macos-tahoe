/*
 * NinpiaMTLPipeline.mm — NinpiaMTLLibrary, NinpiaMTLFunction, NinpiaMTLComputePipelineState,
 *                     and NinpiaMTLRenderPipelineState implementations.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO legacy_translator. ZERO legacy_llvm.
 */

#import "NinpiaMTLInternal.h"

#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"

extern void ninpia_resolve_entry_arg_fc_locations(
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

struct NinpiaFuncConstEntry {
    uint32_t index;
    uint32_t offset;
    uint32_t size;
};

MTLFunctionType ninpia_stage_from_air(nm::air::AirStage stage)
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

bool ninpia_stage_from_mtlb_type(uint8_t mtlb_type, MTLFunctionType &out_type)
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

bool ninpia_read_nsuinteger_ivar(id obj, Ivar iv, NSUInteger *outVal)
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

bool ninpia_read_ptr_ivar(id obj, Ivar iv, const void **outPtr)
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

bool ninpia_fc_probe_readable(const void *ptr, size_t len)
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

size_t ninpia_mtl_data_type_size(NSUInteger dt)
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

void ninpia_extract_named_fc_indices(NSData *mtlbData,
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

bool ninpia_map_blend_factor(MTLBlendFactor f, uint8_t *out)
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

bool ninpia_map_blend_op(MTLBlendOperation op, uint8_t *out)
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

bool ninpia_map_vertex_format(MTLVertexFormat fmt, ninpia_vertex_format_t *out)
{
    switch (fmt) {
    case MTLVertexFormatFloat:            *out = NINPIA_VTX_FMT_FLOAT; return true;
    case MTLVertexFormatFloat2:           *out = NINPIA_VTX_FMT_FLOAT2; return true;
    case MTLVertexFormatFloat3:           *out = NINPIA_VTX_FMT_FLOAT3; return true;
    case MTLVertexFormatFloat4:           *out = NINPIA_VTX_FMT_FLOAT4; return true;
    case MTLVertexFormatHalf:             *out = NINPIA_VTX_FMT_HALF; return true;
    case MTLVertexFormatHalf2:            *out = NINPIA_VTX_FMT_HALF2; return true;
    case MTLVertexFormatHalf3:            *out = NINPIA_VTX_FMT_HALF3; return true;
    case MTLVertexFormatHalf4:            *out = NINPIA_VTX_FMT_HALF4; return true;
    case MTLVertexFormatUInt:             *out = NINPIA_VTX_FMT_UINT; return true;
    case MTLVertexFormatUInt2:            *out = NINPIA_VTX_FMT_UINT2; return true;
    case MTLVertexFormatUInt3:            *out = NINPIA_VTX_FMT_UINT3; return true;
    case MTLVertexFormatUInt4:            *out = NINPIA_VTX_FMT_UINT4; return true;
    case MTLVertexFormatInt:              *out = NINPIA_VTX_FMT_INT; return true;
    case MTLVertexFormatInt2:             *out = NINPIA_VTX_FMT_INT2; return true;
    case MTLVertexFormatInt3:             *out = NINPIA_VTX_FMT_INT3; return true;
    case MTLVertexFormatInt4:             *out = NINPIA_VTX_FMT_INT4; return true;
    case MTLVertexFormatUChar:            *out = NINPIA_VTX_FMT_UCHAR; return true;
    case MTLVertexFormatUChar2:           *out = NINPIA_VTX_FMT_UCHAR2; return true;
    case MTLVertexFormatUChar3:           *out = NINPIA_VTX_FMT_UCHAR3; return true;
    case MTLVertexFormatUChar4:           *out = NINPIA_VTX_FMT_UCHAR4; return true;
    case MTLVertexFormatChar:             *out = NINPIA_VTX_FMT_CHAR; return true;
    case MTLVertexFormatChar2:            *out = NINPIA_VTX_FMT_CHAR2; return true;
    case MTLVertexFormatChar3:            *out = NINPIA_VTX_FMT_CHAR3; return true;
    case MTLVertexFormatChar4:            *out = NINPIA_VTX_FMT_CHAR4; return true;
    case MTLVertexFormatUCharNormalized:  *out = NINPIA_VTX_FMT_UCHAR_NORM; return true;
    case MTLVertexFormatUChar2Normalized: *out = NINPIA_VTX_FMT_UCHAR2_NORM; return true;
    case MTLVertexFormatUChar3Normalized: *out = NINPIA_VTX_FMT_UCHAR3_NORM; return true;
    case MTLVertexFormatUChar4Normalized: *out = NINPIA_VTX_FMT_UCHAR4_NORM; return true;
    case MTLVertexFormatCharNormalized:   *out = NINPIA_VTX_FMT_CHAR_NORM; return true;
    case MTLVertexFormatChar2Normalized:  *out = NINPIA_VTX_FMT_CHAR2_NORM; return true;
    case MTLVertexFormatChar3Normalized:  *out = NINPIA_VTX_FMT_CHAR3_NORM; return true;
    case MTLVertexFormatChar4Normalized:  *out = NINPIA_VTX_FMT_CHAR4_NORM; return true;
    case MTLVertexFormatUChar4Normalized_BGRA: *out = NINPIA_VTX_FMT_UCHAR4_NORM_BGRA; return true;
    case MTLVertexFormatUShort:           *out = NINPIA_VTX_FMT_USHORT; return true;
    case MTLVertexFormatUShort2:          *out = NINPIA_VTX_FMT_USHORT2; return true;
    case MTLVertexFormatUShort3:          *out = NINPIA_VTX_FMT_USHORT3; return true;
    case MTLVertexFormatUShort4:          *out = NINPIA_VTX_FMT_USHORT4; return true;
    case MTLVertexFormatShort:            *out = NINPIA_VTX_FMT_SHORT; return true;
    case MTLVertexFormatShort2:           *out = NINPIA_VTX_FMT_SHORT2; return true;
    case MTLVertexFormatShort3:           *out = NINPIA_VTX_FMT_SHORT3; return true;
    case MTLVertexFormatShort4:           *out = NINPIA_VTX_FMT_SHORT4; return true;
    case MTLVertexFormatUShortNormalized: *out = NINPIA_VTX_FMT_USHORT_NORM; return true;
    case MTLVertexFormatUShort2Normalized:*out = NINPIA_VTX_FMT_USHORT2_NORM; return true;
    case MTLVertexFormatUShort3Normalized:*out = NINPIA_VTX_FMT_USHORT3_NORM; return true;
    case MTLVertexFormatUShort4Normalized:*out = NINPIA_VTX_FMT_USHORT4_NORM; return true;
    case MTLVertexFormatShortNormalized:  *out = NINPIA_VTX_FMT_SHORT_NORM; return true;
    case MTLVertexFormatShort2Normalized: *out = NINPIA_VTX_FMT_SHORT2_NORM; return true;
    case MTLVertexFormatShort3Normalized: *out = NINPIA_VTX_FMT_SHORT3_NORM; return true;
    case MTLVertexFormatShort4Normalized: *out = NINPIA_VTX_FMT_SHORT4_NORM; return true;
    case MTLVertexFormatUInt1010102Normalized: *out = NINPIA_VTX_FMT_UINT1010102_NORM; return true;
    case MTLVertexFormatInt1010102Normalized:  *out = NINPIA_VTX_FMT_INT1010102_NORM; return true;
    default: return false;
    }
}

bool ninpia_build_vertex_input_desc(MTLVertexDescriptor *vd,
                                 ninpia_vertex_input_desc_t *outDesc,
                                 bool *outHasAny,
                                 NSError *__autoreleasing *err)
{
    memset(outDesc, 0, sizeof(*outDesc));
    *outHasAny = false;
    if (!vd) {
        return true;
    }
    for (NSUInteger loc = 0u; loc < NINPIA_GFX_MAX_VERTEX_ATTRS; ++loc) {
        MTLVertexAttributeDescriptor *attr = vd.attributes[loc];
        if (!attr || attr.format == MTLVertexFormatInvalid) {
            continue;
        }
        if (outDesc->num_attrs >= NINPIA_GFX_MAX_VERTEX_ATTRS) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: too many vertex attributes (>31)", 315);
            }
            return false;
        }
        ninpia_vertex_format_t vfmt = NINPIA_VTX_FMT_INVALID;
        if (!ninpia_map_vertex_format(attr.format, &vfmt)) {
            if (err) {
                *err = ninpia_mtl_make_error(
                    [NSString stringWithFormat:@"Render pipeline: unsupported MTLVertexFormat %lu",
                                               static_cast<unsigned long>(attr.format)], 316);
            }
            return false;
        }
        if (attr.bufferIndex >= NINPIA_GFX_MAX_BUF_SLOTS) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: vertex attribute bufferIndex >= 32", 317);
            }
            return false;
        }
        MTLVertexBufferLayoutDescriptor *lay = vd.layouts[attr.bufferIndex];
        if (!lay) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: vertex attribute missing buffer layout", 318);
            }
            return false;
        }
        ninpia_vertex_step_t step = NINPIA_VTX_STEP_PER_VERTEX;
        switch (lay.stepFunction) {
        case MTLVertexStepFunctionConstant:              step = NINPIA_VTX_STEP_CONSTANT; break;
        case MTLVertexStepFunctionPerVertex:             step = NINPIA_VTX_STEP_PER_VERTEX; break;
        case MTLVertexStepFunctionPerInstance:           step = NINPIA_VTX_STEP_PER_INSTANCE; break;
        case MTLVertexStepFunctionPerPatch:              step = NINPIA_VTX_STEP_PER_PATCH; break;
        case MTLVertexStepFunctionPerPatchControlPoint:  step = NINPIA_VTX_STEP_PER_PATCH_CONTROL_POINT; break;
        default:
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: unsupported MTLVertexStepFunction", 319);
            }
            return false;
        }
        const bool isDynStride = (lay.stride == MTLBufferLayoutStrideDynamic);
        if (attr.offset > UINT32_MAX || (!isDynStride && lay.stride > UINT32_MAX) || lay.stepRate > UINT32_MAX) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: vertex layout offset/stride/stepRate overflow", 320);
            }
            return false;
        }
        ninpia_vertex_attr_t &dst = outDesc->attrs[outDesc->num_attrs++];
        dst.location = static_cast<uint32_t>(loc);
        dst.buffer_index = static_cast<uint32_t>(attr.bufferIndex);
        dst.offset = static_cast<uint32_t>(attr.offset);
        dst.stride = isDynStride ? NINPIA_VTX_STRIDE_DYNAMIC : static_cast<uint32_t>(lay.stride);
        dst.step_rate = static_cast<uint32_t>(lay.stepRate);
        dst.format = vfmt;
        dst.step_func = step;
        *outHasAny = true;
    }
    return true;
}

static bool ninpia_map_attribute_format(MTLAttributeFormat fmt, ninpia_vertex_format_t *out)
{
    switch (fmt) {
    case MTLAttributeFormatUChar2:               *out = NINPIA_VTX_FMT_UCHAR2; return true;
    case MTLAttributeFormatUChar3:               *out = NINPIA_VTX_FMT_UCHAR3; return true;
    case MTLAttributeFormatUChar4:               *out = NINPIA_VTX_FMT_UCHAR4; return true;
    case MTLAttributeFormatChar2:                *out = NINPIA_VTX_FMT_CHAR2; return true;
    case MTLAttributeFormatChar3:                *out = NINPIA_VTX_FMT_CHAR3; return true;
    case MTLAttributeFormatChar4:                *out = NINPIA_VTX_FMT_CHAR4; return true;
    case MTLAttributeFormatUChar2Normalized:     *out = NINPIA_VTX_FMT_UCHAR2_NORM; return true;
    case MTLAttributeFormatUChar3Normalized:     *out = NINPIA_VTX_FMT_UCHAR3_NORM; return true;
    case MTLAttributeFormatUChar4Normalized:     *out = NINPIA_VTX_FMT_UCHAR4_NORM; return true;
    case MTLAttributeFormatChar2Normalized:      *out = NINPIA_VTX_FMT_CHAR2_NORM; return true;
    case MTLAttributeFormatChar3Normalized:      *out = NINPIA_VTX_FMT_CHAR3_NORM; return true;
    case MTLAttributeFormatChar4Normalized:      *out = NINPIA_VTX_FMT_CHAR4_NORM; return true;
    case MTLAttributeFormatUShort2:              *out = NINPIA_VTX_FMT_USHORT2; return true;
    case MTLAttributeFormatUShort3:              *out = NINPIA_VTX_FMT_USHORT3; return true;
    case MTLAttributeFormatUShort4:              *out = NINPIA_VTX_FMT_USHORT4; return true;
    case MTLAttributeFormatShort2:               *out = NINPIA_VTX_FMT_SHORT2; return true;
    case MTLAttributeFormatShort3:               *out = NINPIA_VTX_FMT_SHORT3; return true;
    case MTLAttributeFormatShort4:               *out = NINPIA_VTX_FMT_SHORT4; return true;
    case MTLAttributeFormatUShort2Normalized:    *out = NINPIA_VTX_FMT_USHORT2_NORM; return true;
    case MTLAttributeFormatUShort3Normalized:    *out = NINPIA_VTX_FMT_USHORT3_NORM; return true;
    case MTLAttributeFormatUShort4Normalized:    *out = NINPIA_VTX_FMT_USHORT4_NORM; return true;
    case MTLAttributeFormatShort2Normalized:     *out = NINPIA_VTX_FMT_SHORT2_NORM; return true;
    case MTLAttributeFormatShort3Normalized:     *out = NINPIA_VTX_FMT_SHORT3_NORM; return true;
    case MTLAttributeFormatShort4Normalized:     *out = NINPIA_VTX_FMT_SHORT4_NORM; return true;
    case MTLAttributeFormatHalf2:                *out = NINPIA_VTX_FMT_HALF2; return true;
    case MTLAttributeFormatHalf3:                *out = NINPIA_VTX_FMT_HALF3; return true;
    case MTLAttributeFormatHalf4:                *out = NINPIA_VTX_FMT_HALF4; return true;
    case MTLAttributeFormatFloat:                *out = NINPIA_VTX_FMT_FLOAT; return true;
    case MTLAttributeFormatFloat2:               *out = NINPIA_VTX_FMT_FLOAT2; return true;
    case MTLAttributeFormatFloat3:               *out = NINPIA_VTX_FMT_FLOAT3; return true;
    case MTLAttributeFormatFloat4:               *out = NINPIA_VTX_FMT_FLOAT4; return true;
    case MTLAttributeFormatInt:                  *out = NINPIA_VTX_FMT_INT; return true;
    case MTLAttributeFormatInt2:                 *out = NINPIA_VTX_FMT_INT2; return true;
    case MTLAttributeFormatInt3:                 *out = NINPIA_VTX_FMT_INT3; return true;
    case MTLAttributeFormatInt4:                 *out = NINPIA_VTX_FMT_INT4; return true;
    case MTLAttributeFormatUInt:                 *out = NINPIA_VTX_FMT_UINT; return true;
    case MTLAttributeFormatUInt2:                *out = NINPIA_VTX_FMT_UINT2; return true;
    case MTLAttributeFormatUInt3:                *out = NINPIA_VTX_FMT_UINT3; return true;
    case MTLAttributeFormatUInt4:                *out = NINPIA_VTX_FMT_UINT4; return true;
    case MTLAttributeFormatInt1010102Normalized: *out = NINPIA_VTX_FMT_INT1010102_NORM; return true;
    case MTLAttributeFormatUInt1010102Normalized:*out = NINPIA_VTX_FMT_UINT1010102_NORM; return true;
    case MTLAttributeFormatUChar4Normalized_BGRA:*out = NINPIA_VTX_FMT_UCHAR4_NORM_BGRA; return true;
    case MTLAttributeFormatUChar:                *out = NINPIA_VTX_FMT_UCHAR; return true;
    case MTLAttributeFormatChar:                 *out = NINPIA_VTX_FMT_CHAR; return true;
    case MTLAttributeFormatUCharNormalized:      *out = NINPIA_VTX_FMT_UCHAR_NORM; return true;
    case MTLAttributeFormatCharNormalized:       *out = NINPIA_VTX_FMT_CHAR_NORM; return true;
    case MTLAttributeFormatUShort:               *out = NINPIA_VTX_FMT_USHORT; return true;
    case MTLAttributeFormatShort:                *out = NINPIA_VTX_FMT_SHORT; return true;
    case MTLAttributeFormatUShortNormalized:     *out = NINPIA_VTX_FMT_USHORT_NORM; return true;
    case MTLAttributeFormatShortNormalized:      *out = NINPIA_VTX_FMT_SHORT_NORM; return true;
    case MTLAttributeFormatHalf:                 *out = NINPIA_VTX_FMT_HALF; return true;
    default: return false;
    }
}

static bool ninpia_build_compute_stage_in_desc(MTLStageInputOutputDescriptor *sid,
                                            ninpia_compute_stage_in_desc_t *outDesc,
                                            bool *outHasAny,
                                            NSError *__autoreleasing *err)
{
    memset(outDesc, 0, sizeof(*outDesc));
    *outHasAny = false;
    if (!sid) {
        return true;
    }
    outDesc->index_type = (sid.indexType == MTLIndexTypeUInt16) ? 1u : 2u;
    outDesc->index_buffer_index = static_cast<uint32_t>(sid.indexBufferIndex);
    for (NSUInteger loc = 0u; loc < NINPIA_MAX_STAGE_IN_ATTRS; ++loc) {
        MTLAttributeDescriptor *attr = sid.attributes[loc];
        if (!attr || attr.format == MTLAttributeFormatInvalid) {
            continue;
        }
        if (outDesc->num_attrs >= NINPIA_MAX_STAGE_IN_ATTRS) {
            if (err) *err = ninpia_mtl_make_error(@"Compute pipeline: too many stage_in attributes (>31)", 221);
            return false;
        }
        ninpia_vertex_format_t vfmt = NINPIA_VTX_FMT_INVALID;
        if (!ninpia_map_attribute_format(attr.format, &vfmt)) {
            if (err) {
                *err = ninpia_mtl_make_error(
                    [NSString stringWithFormat:@"Compute pipeline: unsupported MTLAttributeFormat %lu",
                                               static_cast<unsigned long>(attr.format)], 222);
            }
            return false;
        }
        if (attr.bufferIndex >= NINPIA_MAX_BUF_SLOTS) {
            if (err) *err = ninpia_mtl_make_error(@"Compute pipeline: stage_in attribute bufferIndex >= 32", 223);
            return false;
        }
        MTLBufferLayoutDescriptor *lay = sid.layouts[attr.bufferIndex];
        if (!lay) {
            if (err) *err = ninpia_mtl_make_error(@"Compute pipeline: stage_in attribute missing buffer layout", 224);
            return false;
        }
        ninpia_stage_in_step_t step = NINPIA_CS_STEP_GRID_X;
        switch (lay.stepFunction) {
        case MTLStepFunctionConstant:                    step = NINPIA_CS_STEP_CONSTANT; break;
        case MTLStepFunctionThreadPositionInGridX:       step = NINPIA_CS_STEP_GRID_X; break;
        case MTLStepFunctionThreadPositionInGridY:       step = NINPIA_CS_STEP_GRID_Y; break;
        case MTLStepFunctionThreadPositionInGridXIndexed:step = NINPIA_CS_STEP_GRID_X_INDEXED; break;
        case MTLStepFunctionThreadPositionInGridYIndexed:step = NINPIA_CS_STEP_GRID_Y_INDEXED; break;
        default:
            if (err) {
                *err = ninpia_mtl_make_error(
                    [NSString stringWithFormat:@"Compute pipeline: unsupported MTLStepFunction %lu",
                                               static_cast<unsigned long>(lay.stepFunction)], 225);
            }
            return false;
        }
        if (attr.offset > UINT32_MAX || lay.stride > UINT32_MAX || lay.stepRate > UINT32_MAX) {
            if (err) *err = ninpia_mtl_make_error(@"Compute pipeline: stage_in offset/stride/stepRate overflow", 226);
            return false;
        }
        ninpia_stage_in_attr_t &dst = outDesc->attrs[outDesc->num_attrs++];
        dst.location = static_cast<uint32_t>(loc);
        dst.buffer_index = static_cast<uint32_t>(attr.bufferIndex);
        dst.offset = static_cast<uint32_t>(attr.offset);
        dst.stride = static_cast<uint32_t>(lay.stride);
        dst.step_rate = static_cast<uint32_t>(lay.stepRate);
        dst.format = static_cast<uint32_t>(vfmt);
        dst.step_func = static_cast<uint32_t>(step);
        *outHasAny = true;
    }
    return true;
}

static bool ninpia_blend_factor_is_src1(MTLBlendFactor f)
{
    return (f == MTLBlendFactorSource1Color ||
            f == MTLBlendFactorOneMinusSource1Color ||
            f == MTLBlendFactorSource1Alpha ||
            f == MTLBlendFactorOneMinusSource1Alpha);
}

} /* namespace */

/* ==========================================================================
 * NinpiaMTLLibrary
 * ========================================================================== */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

@implementation NinpiaMTLLibrary

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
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
            *err = ninpia_mtl_make_error(@"NinpiaMTLLibrary: invalid device or empty metallib", 120);
        }
        return nil;
    }

    _device = device;
    _libraryType = MTLLibraryTypeExecutable;
    _installName = nil;

    NSMutableArray<NSString *> *names = [NSMutableArray array];
    NSMutableArray<NSString *> *extNames = [NSMutableArray array];
    NSMutableSet<NSString *> *extSet = [NSMutableSet set];
    NSMutableDictionary<NSString *, NSNumber *> *stages = [NSMutableDictionary dictionary];

    bool parseOk = false;
    std::string parseErr;
    size_t sliceOff = 0u;
    size_t sliceSize = 0u;

    try {
        nm::air::MtlbArchive archive;
        const uint8_t *bytes = static_cast<const uint8_t *>(data.bytes);
        const size_t len = data.length;

        if (!nm::air::parse_mtlb(bytes, len, /*verify_sha256=*/false, archive, parseErr)) {
            parseOk = false;
        } else {
            sliceOff = archive.slice_offset;
            sliceSize = archive.slice_size;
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
                                stages[nsEntry] = @(ninpia_stage_from_air(entry.stage));
                                addedAny = true;
                            }
                        }
                    }
                    if (addedAny) {
                        continue;
                    }
                }
                MTLFunctionType fnType = MTLFunctionTypeKernel;
                if (!ninpia_stage_from_mtlb_type(fn.type, fnType)) {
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
                                    stageMap[entry.func_name] = ninpia_stage_from_air(entry.stage);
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
            *err = ninpia_mtl_make_error(msg, 121);
        }
        return nil;
    }

    /* v62: Trim universal FAT32 metallibs (e.g. 160 MB QuartzCore/default.metallib carrying
     * 18 unused Apple Silicon AGX Mach-O slices) down to the AIR MTLB slice (1.62 MB).
     * Eliminates ~158 MB RAM bloat per process and avoids paging AGX slices from SSD. */
    const uint8_t *inBytes = static_cast<const uint8_t *>(data.bytes);
    const size_t inLen = data.length;
    if (inBytes && sliceSize > 0u && sliceSize < inLen &&
        sliceOff <= inLen && sliceSize <= inLen - sliceOff) {
        _mtlbData = [NSData dataWithBytes:inBytes + sliceOff length:sliceSize];
    } else {
        _mtlbData = [data copy];
    }

    _functionNames = [names copy];
    _externFunctionNames = [extNames copy];
    _externFunctionSet = [extSet copy];
    _stageByName = [stages copy];
    return self;
}

- (const uint8_t *)ninpiaMtlbSha256
{
    dispatch_once(&_mtlbShaOnce, ^{
        CC_SHA256_CTX ctx;
        CC_SHA256_Init(&ctx);
        const uint8_t *p = static_cast<const uint8_t *>(_mtlbData.bytes);
        size_t len = _mtlbData.length;
        size_t off = 0u;
        while (p && off < len) {
            const size_t chunk = std::min<size_t>(len - off, 1u << 30);
            CC_SHA256_Update(&ctx, p + off, static_cast<CC_LONG>(chunk));
            off += chunk;
        }
        CC_SHA256_Final(_mtlbSha256, &ctx);
    });
    return _mtlbSha256;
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
    id twin = [_device ninpiaAppleTwinOfLibrary:self];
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
    return [[NinpiaMTLFunction alloc] initWithLibrary:self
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
            *error = ninpia_mtl_make_error(@"newFunctionWithName: name is nil",
                                        MTLLibraryErrorFunctionNotFound);
        }
        return nil;
    }

    NSNumber *stageNum = _stageByName[name];
    if (!stageNum) {
        if (error) {
            *error = ninpia_mtl_make_error(
                [NSString stringWithFormat:@"Function '%@' not found in library", name],
                MTLLibraryErrorFunctionNotFound);
        }
        return nil;
    }

    NinpiaMTLFunction *fn =
        [[NinpiaMTLFunction alloc] initWithLibrary:self
                                           name:name
                                           type:static_cast<MTLFunctionType>(stageNum.unsignedIntegerValue)];
    if (!fn) {
        if (error) {
            *error = ninpia_mtl_make_error(@"Failed to allocate NinpiaMTLFunction",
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
            !ninpia_fc_probe_readable(dataPtr, byteSize)) {
            if (error) {
                *error = ninpia_mtl_make_error(@"Function constant payload invalid or unreadable",
                                            MTLLibraryErrorCompileFailure);
            }
            return false;
        }
        NinpiaFuncConstEntry entry{};
        entry.index = idx;
        entry.offset = static_cast<uint32_t>(payload.length);
        entry.size = static_cast<uint32_t>(byteSize);
        [payload appendBytes:dataPtr length:byteSize];
        NSValue *wrapped = [NSValue valueWithBytes:&entry objCType:@encode(NinpiaFuncConstEntry)];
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
            ninpia_extract_named_fc_indices(_mtlbData, name.UTF8String, nameToIdx);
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
                if (!ninpia_read_nsuinteger_ivar(item, ti, &dtype) ||
                    !ninpia_read_ptr_ivar(item, di, &dptr)) {
                    if (error) {
                        *error = ninpia_mtl_make_error(
                            @"Function constant SPI layout mismatch (named)",
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
                const size_t sz = ninpia_mtl_data_type_size(dtype);
                if (sz == 0u || !dptr) {
                    if (error) {
                        *error = ninpia_mtl_make_error(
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
                if (!ninpia_read_nsuinteger_ivar(item, ii, &idxVal) ||
                    !ninpia_read_nsuinteger_ivar(item, ti, &dtype) ||
                    !ninpia_read_ptr_ivar(item, di, &dptr)) {
                    if (error) {
                        *error = ninpia_mtl_make_error(
                            @"Function constant SPI layout mismatch (indexed)",
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
                const size_t sz = ninpia_mtl_data_type_size(dtype);
                if (sz == 0u || !dptr) {
                    if (error) {
                        *error = ninpia_mtl_make_error(
                            [NSString stringWithFormat:@"Unsupported function constant dataType=%lu",
                                                       static_cast<unsigned long>(dtype)],
                            MTLLibraryErrorUnsupported);
                    }
                    return nil;
                }
                if (idxVal > UINT32_MAX) {
                    if (error) {
                        *error = ninpia_mtl_make_error(@"Function constant index exceeds uint32_t",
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
            *error = ninpia_mtl_make_error(@"newFunctionWithDescriptor: missing descriptor or name",
                                        MTLLibraryErrorFunctionNotFound);
        }
        return nil;
    }
    NinpiaMTLFunction *fn = nil;
    if (descriptor.constantValues) {
        id<MTLFunction> raw = [self newFunctionWithName:descriptor.name
                                         constantValues:descriptor.constantValues
                                                  error:error];
        fn = [raw isKindOfClass:[NinpiaMTLFunction class]] ? static_cast<NinpiaMTLFunction *>(raw) : nil;
    } else {
        id<MTLFunction> raw = [self newFunctionWithName:descriptor.name];
        fn = [raw isKindOfClass:[NinpiaMTLFunction class]] ? static_cast<NinpiaMTLFunction *>(raw) : nil;
        if (!fn && error) {
            *error = ninpia_mtl_make_error(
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
 * NinpiaMTLDynamicLibrary
 * ========================================================================== */
@implementation NinpiaMTLDynamicLibrary

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                       library:(NinpiaMTLLibrary *)library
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
            *err = ninpia_mtl_make_error(@"NinpiaMTLDynamicLibrary: invalid device or library", 132);
        }
        return nil;
    }
    _device = device;
    _mtlbData = [library->_mtlbData copy];
    _airData = dispatch_data_create(_mtlbData.bytes, _mtlbData.length, NULL,
                                    DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if (!_airData) {
        if (err) {
            *err = ninpia_mtl_make_error(@"NinpiaMTLDynamicLibrary: failed to create airData", 132);
        }
        return nil;
    }
    _installName = [library.installName copy] ?: [library.label copy] ?: @"";
    return self;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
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
            *err = ninpia_mtl_make_error(@"NinpiaMTLDynamicLibrary: invalid device or url", 133);
        }
        return nil;
    }

    NSError *readErr = nil;
    NSData *d = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:&readErr];
    if (!d) {
        readErr = nil;
        d = [NSData dataWithContentsOfURL:url options:0 error:&readErr];
    }
    if (!d && url.path.length > 0u) {
        readErr = nil;
        d = [NSData dataWithContentsOfFile:url.path options:NSDataReadingMappedIfSafe error:&readErr];
        if (!d) {
            readErr = nil;
            d = [NSData dataWithContentsOfFile:url.path options:0 error:&readErr];
        }
    }
    if (!d || d.length < 4u) {
        if (err) {
            *err = readErr ?: ninpia_mtl_make_error(@"NinpiaMTLDynamicLibrary: failed to read metallib", 134);
        }
        return nil;
    }

    bool parseOk = false;
    std::string parseErr;
    size_t sliceOff = 0u;
    size_t sliceSize = 0u;
    try {
        nm::air::MtlbArchive archive;
        parseOk = nm::air::parse_mtlb(static_cast<const uint8_t *>(d.bytes),
                                      d.length,
                                      /*verify_sha256=*/false,
                                      archive,
                                      parseErr);
        if (parseOk) {
            sliceOff = archive.slice_offset;
            sliceSize = archive.slice_size;
        }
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
            *err = ninpia_mtl_make_error(msg, 134);
        }
        return nil;
    }

    _device = device;
    const uint8_t *inBytes = static_cast<const uint8_t *>(d.bytes);
    const size_t inLen = d.length;
    if (inBytes && sliceSize > 0u && sliceSize < inLen &&
        sliceOff <= inLen && sliceSize <= inLen - sliceOff) {
        _mtlbData = [NSData dataWithBytes:inBytes + sliceOff length:sliceSize];
    } else {
        _mtlbData = [d copy];
    }
    _airData = dispatch_data_create(_mtlbData.bytes, _mtlbData.length, NULL,
                                    DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if (!_airData) {
        if (err) {
            *err = ninpia_mtl_make_error(@"NinpiaMTLDynamicLibrary: failed to create airData", 134);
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
            *error = ninpia_mtl_make_error(@"NinpiaMTLDynamicLibrary serializeToURL: invalid url or empty data", 135);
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
static MTLDataType ninpia_mtl_datatype_from_air_name(const std::string &tn,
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

static MTLDataType ninpia_tex_data_type_from_air_name(const std::string &tn)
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

static MTLTextureType ninpia_mtl_tex_type_from_air(uint32_t texDim, bool texArray)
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

static MTLBindingAccess ninpia_mtl_access_from_air(uint32_t access)
{
    if ((access & 3u) == 3u) return MTLBindingAccessReadWrite;
    if ((access & 2u) != 0u) return MTLBindingAccessWriteOnly;
    return MTLBindingAccessReadOnly;
}

static const nm::air::AirMetadata *ninpia_get_md(const nm::air::AirModule &mod, uint32_t id)
{
    if (id == 0u || id >= mod.metadata.size()) {
        return nullptr;
    }
    return &mod.metadata[id];
}

static bool ninpia_md_str(const nm::air::AirModule &mod, uint32_t id, std::string &out)
{
    const nm::air::AirMetadata *m = ninpia_get_md(mod, id);
    if (!m || m->kind != nm::air::MdKind::String) {
        return false;
    }
    out = m->str;
    return true;
}

static bool ninpia_md_uint(const nm::air::AirModule &mod, uint32_t id, uint64_t &out)
{
    const nm::air::AirMetadata *m = ninpia_get_md(mod, id);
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

static void ninpia_parse_indirect_arg_md(const nm::air::AirModule &mod,
                                      uint32_t mdId,
                                      uint32_t &outLoc,
                                      bool &outHasLoc,
                                      uint32_t &outArrayLen,
                                      uint32_t &outAccess,
                                      uint32_t &outArgKind,
                                      uint32_t &outBufSize,
                                      std::string &outTypeName)
{
    /* outArgKind: 0=unknown/inline-constant-or-struct, 1=buffer, 2=texture, 3=sampler */
    outLoc = 0u;
    outHasLoc = false;
    outArrayLen = 1u;
    outAccess = 1u;
    outArgKind = 0u;
    outBufSize = 0u;
    outTypeName.clear();
    uint64_t scalarV = 0u;
    if (ninpia_md_uint(mod, mdId, scalarV)) {
        /* Apple AIR encodes inline nested-struct argument IDs as a direct scalar
         * integer after "air.indirect_argument" (e.g. ImageIO HDRPixelTransformIn i=3). */
        outLoc = static_cast<uint32_t>(scalarV);
        outHasLoc = true;
        return;
    }
    const nm::air::AirMetadata *m = ninpia_get_md(mod, mdId);
    if (!m || m->kind != nm::air::MdKind::Node) {
        return;
    }
    size_t i = 0u;
    uint64_t v = 0u;
    if (!m->operands.empty() && ninpia_md_uint(mod, m->operands[0], v)) {
        outLoc = static_cast<uint32_t>(v);
        outHasLoc = true;
        i = 1u;
    }
    while (i < m->operands.size()) {
        std::string key;
        if (!ninpia_md_str(mod, m->operands[i], key)) {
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
            if (i < m->operands.size() && ninpia_md_uint(mod, m->operands[i], v)) {
                outLoc = static_cast<uint32_t>(v);
                outHasLoc = true;
                ++i;
            }
            if (i < m->operands.size() && ninpia_md_uint(mod, m->operands[i], v)) {
                outArrayLen = (v > 0u) ? static_cast<uint32_t>(v) : 1u;
                ++i;
            }
        } else if (key == "air.buffer_size") {
            if (i < m->operands.size() && ninpia_md_uint(mod, m->operands[i], v)) {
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
            if (i < m->operands.size() && ninpia_md_str(mod, m->operands[i], s)) {
                outTypeName = s;
                ++i;
            }
        }
    }
}

static bool ninpia_is_struct_member_5tuple(const nm::air::AirModule &mod,
                                        const std::vector<uint32_t> &ops,
                                        size_t idx)
{
    uint64_t bo = 0u, bs = 0u, cnt = 0u;
    std::string tn, fn;
    return (idx + 4u < ops.size() &&
            ninpia_md_uint(mod, ops[idx], bo) &&
            ninpia_md_uint(mod, ops[idx + 1u], bs) &&
            ninpia_md_uint(mod, ops[idx + 2u], cnt) &&
            ninpia_md_str(mod, ops[idx + 3u], tn) &&
            ninpia_md_str(mod, ops[idx + 4u], fn));
}

static bool ninpia_is_prefix_type_info_for_next_member(const nm::air::AirModule &mod,
                                                    const std::vector<uint32_t> &ops,
                                                    size_t idx)
{
    size_t k = idx;
    bool sawAny = false;
    while (k + 1u < ops.size()) {
        std::string tag;
        if (!ninpia_md_str(mod, ops[k], tag)) {
            break;
        }
        if (tag == "air.struct_type_info" || tag == "air.array_type_info") {
            sawAny = true;
            k += 2u;
        } else {
            break;
        }
    }
    return sawAny && ninpia_is_struct_member_5tuple(mod, ops, k);
}

static NinpiaMTLStructType *ninpia_build_struct_type_from_md(const nm::air::AirModule &mod,
                                                       uint32_t mdId,
                                                       uint32_t *outEndBytes,
                                                       int depth);

static NinpiaMTLArrayType *ninpia_build_array_type_from_md(const nm::air::AirModule &mod,
                                                     uint32_t mdId,
                                                     MTLDataType fallbackElem,
                                                     NSUInteger fallbackLen,
                                                     NSUInteger fallbackStride,
                                                     int depth)
{
    NinpiaMTLArrayType *arr = [[NinpiaMTLArrayType alloc] init];
    arr->_dataType = MTLDataTypeArray;
    arr->_elem = fallbackElem;
    arr->_len = fallbackLen;
    arr->_stride = fallbackStride;
    arr->_argIndexStride = 1u;
    if (depth > 8) {
        return arr;
    }
    const nm::air::AirMetadata *m = ninpia_get_md(mod, mdId);
    if (!m || m->kind != nm::air::MdKind::Node) {
        return arr;
    }
    const auto &ops = m->operands;
    uint64_t a0 = 0u, a1 = 0u, a2 = 0u;
    std::string elemName;
    if (ops.size() >= 4u &&
        ninpia_md_uint(mod, ops[0], a0) &&
        ninpia_md_uint(mod, ops[1], a1) &&
        ninpia_md_uint(mod, ops[2], a2) &&
        ninpia_md_str(mod, ops[3], elemName)) {
        if (a1 > 0u) arr->_stride = static_cast<NSUInteger>(a1);
        if (a2 > 0u) arr->_len = static_cast<NSUInteger>(a2);
        arr->_elem = ninpia_mtl_datatype_from_air_name(elemName, fallbackElem);
        for (size_t j = 4u; j + 1u < ops.size(); ++j) {
            std::string tag;
            if (!ninpia_md_str(mod, ops[j], tag)) continue;
            if (tag == "air.struct_type_info") {
                arr->_elemStruct = ninpia_build_struct_type_from_md(mod, ops[j + 1u], nullptr, depth + 1);
                if (arr->_elemStruct) arr->_elem = MTLDataTypeStruct;
                ++j;
            } else if (tag == "air.array_type_info") {
                arr->_elemArray = ninpia_build_array_type_from_md(mod, ops[j + 1u], arr->_elem, 1u, arr->_stride, depth + 1);
                if (arr->_elemArray) arr->_elem = MTLDataTypeArray;
                ++j;
            }
        }
    }
    return arr;
}

static NinpiaMTLStructType *ninpia_build_struct_type_from_md(const nm::air::AirModule &mod,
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
    const nm::air::AirMetadata *sti = ninpia_get_md(mod, mdId);
    if (!sti || sti->kind != nm::air::MdKind::Node) {
        return nil;
    }
    NSMutableArray<NinpiaMTLStructMember *> *members = [NSMutableArray array];
    const auto &ops = sti->operands;
    uint32_t endMax = 0u;
    size_t j = 0u;
    uint32_t fallbackIdx = 0u;
    while (j < ops.size()) {
        uint32_t prefixStructMd = 0u;
        uint32_t prefixArrMd = 0u;
        while (j + 1u < ops.size()) {
            std::string ptag;
            if (!ninpia_md_str(mod, ops[j], ptag)) {
                break;
            }
            if (ptag == "air.struct_type_info") {
                prefixStructMd = ops[j + 1u];
                j += 2u;
            } else if (ptag == "air.array_type_info") {
                prefixArrMd = ops[j + 1u];
                j += 2u;
            } else {
                break;
            }
        }
        uint64_t bo = 0u, bs = 0u, cnt = 0u;
        std::string tn, fn;
        if (j + 4u < ops.size() &&
            ninpia_md_uint(mod, ops[j], bo) &&
            ninpia_md_uint(mod, ops[j + 1u], bs) &&
            ninpia_md_uint(mod, ops[j + 2u], cnt) &&
            ninpia_md_str(mod, ops[j + 3u], tn) &&
            ninpia_md_str(mod, ops[j + 4u], fn)) {
            j += 5u;
            NinpiaMTLStructMember *mem = [[NinpiaMTLStructMember alloc] init];
            mem->_offset = static_cast<NSUInteger>(bo);
            mem->_byteSize = static_cast<NSUInteger>(bs);
            NSString *fallbackName = [NSString stringWithFormat:@"field%u", fallbackIdx];
            mem->_name = (!fn.empty() ? [NSString stringWithUTF8String:fn.c_str()] : nil) ?: fallbackName;
            mem->_argIndex = fallbackIdx++;
            mem->_dataType = ninpia_mtl_datatype_from_air_name(tn, MTLDataTypeStruct);
            bool hasIndirect = false;
            bool indHasLoc = false;
            uint32_t indLoc = 0u, indArrayLen = 1u, indAccess = 1u, indKind = 0u, indBufSize = 0u;
            std::string indTypeName;
            NinpiaMTLStructType *nestedStruct = prefixStructMd
                ? ninpia_build_struct_type_from_md(mod, prefixStructMd, nullptr, depth + 1)
                : nil;
            NinpiaMTLArrayType *nestedArr = prefixArrMd
                ? ninpia_build_array_type_from_md(
                      mod, prefixArrMd, mem->_dataType,
                      cnt > 0u ? static_cast<NSUInteger>(cnt) : 1u,
                      static_cast<NSUInteger>(bs), depth + 1)
                : nil;

            while (j < ops.size()) {
                std::string tag;
                if (!ninpia_md_str(mod, ops[j], tag)) {
                    break;
                }
                if (tag == "air.indirect_argument" && j + 1u < ops.size()) {
                    ninpia_parse_indirect_arg_md(mod, ops[j + 1u], indLoc, indHasLoc, indArrayLen,
                                              indAccess, indKind, indBufSize, indTypeName);
                    hasIndirect = true;
                    j += 2u;
                } else if (tag == "air.struct_type_info" && j + 1u < ops.size()) {
                    if (ninpia_is_prefix_type_info_for_next_member(mod, ops, j)) {
                        break;
                    }
                    nestedStruct = ninpia_build_struct_type_from_md(mod, ops[j + 1u], nullptr, depth + 1);
                    j += 2u;
                } else if (tag == "air.array_type_info" && j + 1u < ops.size()) {
                    if (ninpia_is_prefix_type_info_for_next_member(mod, ops, j)) {
                        break;
                    }
                    nestedArr = ninpia_build_array_type_from_md(
                        mod, ops[j + 1u], mem->_dataType,
                        cnt > 0u ? static_cast<NSUInteger>(cnt) : 1u,
                        static_cast<NSUInteger>(bs), depth + 1);
                    j += 2u;
                } else {
                    ++j;
                }
            }

            if (hasIndirect) {
                if (indHasLoc) {
                    mem->_argIndex = indLoc;
                }
                const std::string &effTn = indTypeName.empty() ? tn : indTypeName;
                const NSUInteger effArrLen = (indArrayLen > 1u)
                                                 ? static_cast<NSUInteger>(indArrayLen)
                                                 : ((nestedArr && nestedArr->_len > 1u)
                                                        ? nestedArr->_len
                                                        : ((cnt > 1u) ? static_cast<NSUInteger>(cnt) : 1u));
                if (indKind == 2u) {
                    NinpiaMTLTextureReferenceType *tr = [[NinpiaMTLTextureReferenceType alloc] init];
                    tr->_dataType = MTLDataTypeTexture;
                    tr->_texDataType = ninpia_tex_data_type_from_air_name(effTn);
                    uint32_t td = 2u;
                    if (effTn.find("texture_buffer") != std::string::npos) td = 5u;
                    else if (effTn.find("2d_ms") != std::string::npos) td = 6u;
                    else if (effTn.find("cube") != std::string::npos) td = 4u;
                    else if (effTn.find("3d") != std::string::npos) td = 3u;
                    else if (effTn.find("1d") != std::string::npos) td = 1u;
                    const bool isArr = (effTn.find("_array") != std::string::npos);
                    tr->_texType = ninpia_mtl_tex_type_from_air(td, isArr);
                    tr->_access = ninpia_mtl_access_from_air(indAccess);
                    tr->_depth = (effTn.find("depth") != std::string::npos);
                    if (effArrLen > 1u) {
                        NinpiaMTLArrayType *arr = [[NinpiaMTLArrayType alloc] init];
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
                        NinpiaMTLArrayType *arr = [[NinpiaMTLArrayType alloc] init];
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
                    NinpiaMTLPointerType *pt = [[NinpiaMTLPointerType alloc] init];
                    pt->_dataType = MTLDataTypePointer;
                    pt->_elem = nestedStruct ? MTLDataTypeStruct
                                             : ninpia_mtl_datatype_from_air_name(effTn, MTLDataTypeStruct);
                    pt->_access = ninpia_mtl_access_from_air(indAccess);
                    pt->_align = 16u;
                    pt->_size = indBufSize;
                    pt->_isArgBuf = (nestedStruct != nil);
                    pt->_elemStruct = nestedStruct;
                    if (effArrLen > 1u) {
                        NinpiaMTLArrayType *arr = [[NinpiaMTLArrayType alloc] init];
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
                NinpiaMTLArrayType *arr = [[NinpiaMTLArrayType alloc] init];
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
    [members sortUsingComparator:^NSComparisonResult(NinpiaMTLStructMember *a, NinpiaMTLStructMember *b) {
        if (a->_offset != b->_offset) {
            return (a->_offset < b->_offset) ? NSOrderedAscending : NSOrderedDescending;
        }
        return (a->_argIndex < b->_argIndex) ? NSOrderedAscending
             : (a->_argIndex > b->_argIndex) ? NSOrderedDescending : NSOrderedSame;
    }];
    NinpiaMTLStructType *st = [[NinpiaMTLStructType alloc] init];
    st->_dataType = MTLDataTypeStruct;
    st->_members = [members copy];
    if (outEndBytes) {
        *outEndBytes = endMax;
    }
    return st;
}

@implementation NinpiaMTLType
- (MTLDataType)dataType { return _dataType; }
- (NSString *)typeName { return _typeName ?: @""; }
@end

@implementation NinpiaMTLVertexAttribute
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)attributeIndex { return _index; }
- (MTLDataType)attributeType { return _dataType; }
- (BOOL)isActive { return _active; }
- (BOOL)isPatchData { return NO; }
- (BOOL)isPatchControlPointData { return NO; }
@end

@implementation NinpiaMTLTextureReferenceType
- (MTLDataType)textureDataType { return _texDataType; }
- (MTLTextureType)textureType { return _texType; }
- (MTLBindingAccess)access { return _access; }
- (BOOL)isDepthTexture { return _depth; }
@end

@implementation NinpiaMTLStructType
- (NSArray *)members { return _members ?: @[]; }
- (id)memberByName:(NSString *)name
{
    if (!name) return nil;
    for (NinpiaMTLStructMember *m in _members) {
        if (m && [m->_name isEqualToString:name]) {
            return m;
        }
    }
    return nil;
}
@end

@implementation NinpiaMTLArrayType
- (MTLDataType)elementType { return _elem; }
- (NSUInteger)arrayLength { return _len; }
- (NSUInteger)stride { return _stride; }
- (NSUInteger)argumentIndexStride { return _argIndexStride; }
- (id)elementStructType { return _elemStruct; }
- (id)elementArrayType { return _elemArray; }
- (id)elementTextureReferenceType { return _elemTexRef; }
- (id)elementPointerType { return _elemPtr; }
@end

@implementation NinpiaMTLPointerType
- (MTLDataType)elementType { return _elem; }
- (MTLBindingAccess)access { return _access; }
- (NSUInteger)alignment { return _align ? _align : 16u; }
- (NSUInteger)dataSize { return _size; }
- (BOOL)elementIsArgumentBuffer { return _isArgBuf; }
- (id)elementStructType { return _elemStruct; }
- (id)elementArrayType { return _elemArray; }
@end

@implementation NinpiaMTLStructMember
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
    return [NSString stringWithFormat:@"<NinpiaMTLStructMember %@ id=%lu off=%lu type=%lu>",
                                      self.name,
                                      static_cast<unsigned long>(_argIndex),
                                      static_cast<unsigned long>(_offset),
                                      static_cast<unsigned long>(_dataType)];
}
@end

@implementation NinpiaMTLArgument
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
    NinpiaMTLType *t = [[NinpiaMTLType alloc] init];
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
    return [NSString stringWithFormat:@"<NinpiaMTLArgument %@ type=%lu idx=%lu size=%lu>",
                                      self.name,
                                      static_cast<unsigned long>(_type),
                                      static_cast<unsigned long>(_index),
                                      static_cast<unsigned long>(_bufSize)];
}
@end

@implementation NinpiaMTLBufferArgument
@dynamic access, argument, bufferAlignment, bufferDataSize, bufferDataType,
         bufferPointerType, bufferStructType, index, name, type, used;
@end

@implementation NinpiaMTLTextureArgument
@dynamic access, argument, arrayLength, depthTexture, index, name,
         textureDataType, textureType, type, used;
@end

@implementation NinpiaMTLStageInArgument
- (BOOL)isArgument { return NO; }
@end

@implementation NinpiaMTLFunctionConstant
- (NSString *)name { return _name ?: @""; }
- (MTLDataType)type { return _type; }
- (NSUInteger)index { return _index; }
- (BOOL)required { return _required; }
@end

@implementation NinpiaMTLRenderPipelineReflection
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

@implementation NinpiaMTLComputePipelineReflection
- (NSArray *)arguments { return _arguments ?: @[]; }
- (NSArray *)bindings { return _arguments ?: @[]; }
- (NSArray *)builtInArguments { return @[]; }
- (NSData *)pluginReturnData { return _pluginReturnData; }
- (NSDictionary *)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0ull; }
- (uint32_t)traceBufferIndex { return 0u; }
@end

id ninpia_build_compute_reflection(NinpiaMTLFunction *fn)
{
    NinpiaMTLComputePipelineReflection *r = [[NinpiaMTLComputePipelineReflection alloc] init];
    r->_arguments = fn ? [fn ninpiaArguments] : @[];
    r->_pluginReturnData = fn ? fn->_pluginReturnData : nil;
    return r;
}

id ninpia_build_render_reflection_with_fns(MTLRenderPipelineDescriptor *desc,
                                        NinpiaMTLFunction *vsFn,
                                        NinpiaMTLFunction *fsFn)
{
    NinpiaMTLRenderPipelineReflection *r = [[NinpiaMTLRenderPipelineReflection alloc] init];
    if (!vsFn && desc && [(id)desc.vertexFunction isKindOfClass:[NinpiaMTLFunction class]]) {
        vsFn = static_cast<NinpiaMTLFunction *>(desc.vertexFunction);
    }
    if (!fsFn && desc && [(id)desc.fragmentFunction isKindOfClass:[NinpiaMTLFunction class]]) {
        fsFn = static_cast<NinpiaMTLFunction *>(desc.fragmentFunction);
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
            NinpiaMTLStageInArgument *a = [[NinpiaMTLStageInArgument alloc] init];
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
        [vArgs addObjectsFromArray:[vsFn ninpiaArguments]];
    }
    r->_vertexArguments = [vArgs copy];
    r->_fragmentArguments = fsFn ? [fsFn ninpiaArguments] : @[];
    r->_tileArguments = @[];
    r->_objectBindings = @[];
    r->_meshBindings = @[];
    r->_vertexPluginReturnData = vsFn ? vsFn->_pluginReturnData : nil;
    r->_fragmentPluginReturnData = fsFn ? fsFn->_pluginReturnData : nil;
    return r;
}

id ninpia_build_render_reflection(MTLRenderPipelineDescriptor *desc)
{
    return ninpia_build_render_reflection_with_fns(desc, nil, nil);
}

/* ==========================================================================
 * Lazy in-process OpenGL GLCoreIR -> AIR lowering bridge
 * (strictly lazy dlopen of Apple's libGLDPlugin32023 + GPUCompiler legacy_llvm
 *  ONLY when an OpenGL-over-Metal app submits GLCoreIR / pluginData;
 *  ZERO link-time dependency on LLVM, Vulkan, or NinpiaMTL.)
 * ========================================================================== */
namespace {

struct NinpiaGlApi {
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

static NinpiaGlApi gPhxGlApi{};
static dispatch_once_t gPhxGlInitOnce = 0;
static pthread_mutex_t gPhxGlLowerLock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSArray<NSData *> *> *gPhxGlCache = nil;
static NSMutableArray<NSString *> *gPhxGlCacheOrder = nil;
static constexpr NSUInteger kNinpiaGlCacheMaxEntries = 512u;

static bool ninpia_gl_ensure_loaded(void)
{
    dispatch_once(&gPhxGlInitOnce, ^{
        void *llvmH = dlopen(
            "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib",
            RTLD_LAZY | RTLD_LOCAL);
        void *gldH = dlopen(
            "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib",
            RTLD_LAZY | RTLD_LOCAL);
        if (!llvmH || !gldH) {
            if (ninpia_diag_level() >= 1) {
                ninpia_diag_log("gl_lower: dlopen failed llvm=%p gld=%p err=%s",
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

static NSString *ninpia_gl_cache_key(NSData *glir, NSData *pluginData)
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

static NSData *ninpia_gl_lower_ir(NSData *glirData,
                               NSData *pluginData,
                               NSData *__autoreleasing *outPluginReturnData,
                               NSError *__autoreleasing *err)
{
    if (outPluginReturnData) *outPluginReturnData = nil;
    if (err) *err = nil;
    if (!glirData || glirData.length == 0u) {
        if (err) *err = ninpia_mtl_make_error(@"GLIR lower: empty input bitcode", 340);
        return nil;
    }
    if (!ninpia_gl_ensure_loaded()) {
        if (err) *err = ninpia_mtl_make_error(@"GLIR lower: libGLDPlugin32023 unavailable", 341);
        return nil;
    }

    NSString *key = ninpia_gl_cache_key(glirData, pluginData);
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
        if (err) *err = ninpia_mtl_make_error(@"GLIR lower: LLVMContextCreate failed", 342);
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
        if (gPhxGlCacheOrder.count >= kNinpiaGlCacheMaxEntries) {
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
            *err = ninpia_mtl_make_error(@"GLIR lower: oglCodeGenService returned empty AIR module", 343);
        }
        return nil;
    }
    if (outPluginReturnData) *outPluginReturnData = retData;
    return airData;
}

static NSData *ninpia_flatten_nsdata_obj(id obj)
{
    if (!obj) return nil;
    if ([obj isKindOfClass:[NSData class]]) {
        NSData *d = static_cast<NSData *>(obj);
        return (d.length > 0u) ? [NSData dataWithBytes:d.bytes length:d.length] : nil;
    }
    return nil;
}

} /* anonymous namespace */

NinpiaMTLFunction *ninpia_resolve_gl_function(NinpiaMTLDevice *device,
                                        id<MTLFunction> fn,
                                        NSError *__autoreleasing *err)
{
    if (err) *err = nil;
    if (!device || !fn) return nil;
    if ([(id)fn isKindOfClass:[NinpiaMTLFunction class]]) {
        return static_cast<NinpiaMTLFunction *>(fn);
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
    NSData *bcData = ninpia_flatten_nsdata_obj(rawBc);
    if (!bcData || bcData.length < 4u) {
        return nil;
    }

    id rawPd = [(id)fn respondsToSelector:pdSel]
                   ? ((id (*)(id, SEL))objc_msgSend)(fn, pdSel)
                   : nil;
    NSData *pluginData = ninpia_flatten_nsdata_obj(rawPd);
    const uint8_t bt = [(id)fn respondsToSelector:btSel]
                           ? ((uint8_t (*)(id, SEL))objc_msgSend)(fn, btSel)
                           : 0u;

    const uint8_t *b = static_cast<const uint8_t *>(bcData.bytes);
    const bool isMtlb = (bcData.length >= 4u && b[0] == 'M' && b[1] == 'T' && b[2] == 'L' && b[3] == 'B');

    NSData *airData = bcData;
    NSData *pluginRet = nil;
    if (!isMtlb && (bt != 0u || (pluginData && pluginData.length > 0u))) {
        airData = ninpia_gl_lower_ir(bcData, pluginData, &pluginRet, err);
        if (!airData) {
            return nil;
        }
    }

    NinpiaMTLLibrary *lib = [[NinpiaMTLLibrary alloc] initWithDevice:device mtlbData:airData error:err];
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

    NinpiaMTLFunction *outFn = [[NinpiaMTLFunction alloc] initWithLibrary:lib name:fnName type:fnType];
    if (outFn) {
        outFn->_pluginReturnData = pluginRet;
    }
    return outFn;
}

/* ==========================================================================
 * NinpiaMTLFunction
 * ========================================================================== */
@implementation NinpiaMTLFunction

- (instancetype)initWithLibrary:(NinpiaMTLLibrary *)lib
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

static MTLDataType ninpia_stitch_scalar_datatype(const std::string &tag)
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

static MTLDataType ninpia_stitch_vector_datatype(MTLDataType base, uint64_t count)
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

static MTLDataType ninpia_stitch_matrix_datatype(MTLDataType base, uint64_t cols, uint64_t rows)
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

static NinpiaMTLType *ninpia_parse_stitch_type_node(const nm::air::AirModule &mod,
                                              uint32_t typeMdId,
                                              int depth)
{
    if (depth > 12) {
        return nil;
    }
    const nm::air::AirMetadata *node = ninpia_get_md(mod, typeMdId);
    if (!node || node->kind != nm::air::MdKind::Node || node->operands.empty()) {
        return nil;
    }
    std::string tag;
    if (!ninpia_md_str(mod, node->operands[0], tag)) {
        return nil;
    }
    if (tag == "air.stitching_type") {
        return (node->operands.size() >= 2u)
                   ? ninpia_parse_stitch_type_node(mod, node->operands[1], depth + 1)
                   : nil;
    }

    const MTLDataType scalarDt = ninpia_stitch_scalar_datatype(tag);
    if (scalarDt != MTLDataTypeNone) {
        NinpiaMTLType *t = [[NinpiaMTLType alloc] init];
        t->_dataType = scalarDt;
        return t;
    }

    if (tag == "air.void_type") {
        NinpiaMTLType *t = [[NinpiaMTLType alloc] init];
        t->_dataType = MTLDataTypeNone;
        return t;
    }

    if (tag == "air.vector_type" && node->operands.size() >= 6u) {
        NinpiaMTLType *elem = ninpia_parse_stitch_type_node(mod, node->operands[4], depth + 1);
        uint64_t count = 0u;
        if (elem && ninpia_md_uint(mod, node->operands[5], count)) {
            NinpiaMTLType *t = [[NinpiaMTLType alloc] init];
            t->_dataType = ninpia_stitch_vector_datatype(elem->_dataType, count);
            return t;
        }
        return nil;
    }

    if (tag == "air.matrix_type" && node->operands.size() >= 7u) {
        NinpiaMTLType *elem = ninpia_parse_stitch_type_node(mod, node->operands[4], depth + 1);
        uint64_t cols = 0u, rows = 0u;
        if (elem && ninpia_md_uint(mod, node->operands[5], cols) &&
            ninpia_md_uint(mod, node->operands[6], rows)) {
            NinpiaMTLType *t = [[NinpiaMTLType alloc] init];
            t->_dataType = ninpia_stitch_matrix_datatype(elem->_dataType, cols, rows);
            return t;
        }
        return nil;
    }

    if (tag == "air.struct_type") {
        NinpiaMTLStructType *st = [[NinpiaMTLStructType alloc] init];
        st->_dataType = MTLDataTypeStruct;
        std::string sname;
        if (node->operands.size() >= 5u && ninpia_md_str(mod, node->operands[4], sname)) {
            st->_typeName = [NSString stringWithUTF8String:sname.c_str()];
        }
        NSMutableArray<NinpiaMTLStructMember *> *members = [NSMutableArray array];
        if (node->operands.size() >= 6u) {
            const nm::air::AirMetadata *fieldsMd = ninpia_get_md(mod, node->operands[5]);
            if (fieldsMd && fieldsMd->kind == nm::air::MdKind::Node) {
                for (uint32_t fId : fieldsMd->operands) {
                    const nm::air::AirMetadata *fmd = ninpia_get_md(mod, fId);
                    if (!fmd || fmd->kind != nm::air::MdKind::Node || fmd->operands.size() < 5u) {
                        continue;
                    }
                    std::string ftag;
                    if (!ninpia_md_str(mod, fmd->operands[0], ftag) || ftag != "air.record_field") {
                        continue;
                    }
                    uint64_t foff = 0u;
                    (void)ninpia_md_uint(mod, fmd->operands[1], foff);
                    NinpiaMTLType *ft = ninpia_parse_stitch_type_node(mod, fmd->operands[3], depth + 1);
                    std::string fname;
                    (void)ninpia_md_str(mod, fmd->operands[4], fname);

                    NinpiaMTLStructMember *mem = [[NinpiaMTLStructMember alloc] init];
                    mem->_name = (!fname.empty() ? [NSString stringWithUTF8String:fname.c_str()] : nil) ?: @"";
                    mem->_offset = static_cast<NSUInteger>(foff);
                    mem->_dataType = ft ? ft->_dataType : MTLDataTypeNone;
                    if ([ft isKindOfClass:[NinpiaMTLStructType class]]) {
                        mem->_structType = static_cast<NinpiaMTLStructType *>(ft);
                    } else if ([ft isKindOfClass:[NinpiaMTLArrayType class]]) {
                        mem->_arrayType = static_cast<NinpiaMTLArrayType *>(ft);
                    } else if ([ft isKindOfClass:[NinpiaMTLTextureReferenceType class]]) {
                        mem->_texRefType = static_cast<NinpiaMTLTextureReferenceType *>(ft);
                    } else if ([ft isKindOfClass:[NinpiaMTLPointerType class]]) {
                        mem->_ptrType = static_cast<NinpiaMTLPointerType *>(ft);
                    }
                    [members addObject:mem];
                }
            }
        }
        st->_members = [members copy];
        return st;
    }

    if ((tag == "air.array_of_type" || tag == "air.array_type") && node->operands.size() >= 6u) {
        NinpiaMTLType *elem = ninpia_parse_stitch_type_node(mod, node->operands[4], depth + 1);
        uint64_t totalSz = 0u, count = 0u;
        (void)ninpia_md_uint(mod, node->operands[1], totalSz);
        (void)ninpia_md_uint(mod, node->operands[5], count);
        NinpiaMTLArrayType *arr = [[NinpiaMTLArrayType alloc] init];
        arr->_dataType = MTLDataTypeArray;
        arr->_elem = elem ? elem->_dataType : MTLDataTypeNone;
        arr->_len = static_cast<NSUInteger>(count);
        arr->_stride = (count > 0u) ? static_cast<NSUInteger>(totalSz / count) : 0u;
        if ([elem isKindOfClass:[NinpiaMTLStructType class]]) {
            arr->_elemStruct = static_cast<NinpiaMTLStructType *>(elem);
        } else if ([elem isKindOfClass:[NinpiaMTLArrayType class]]) {
            arr->_elemArray = static_cast<NinpiaMTLArrayType *>(elem);
        } else if ([elem isKindOfClass:[NinpiaMTLTextureReferenceType class]]) {
            arr->_elemTexRef = static_cast<NinpiaMTLTextureReferenceType *>(elem);
        } else if ([elem isKindOfClass:[NinpiaMTLPointerType class]]) {
            arr->_elemPtr = elem;
        }
        return arr;
    }

    if (tag.rfind("air.texture_", 0) == 0 || tag.rfind("air.depth_", 0) == 0) {
        NinpiaMTLTextureReferenceType *tr = [[NinpiaMTLTextureReferenceType alloc] init];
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
        NinpiaMTLType *elem = (node->operands.size() >= 5u)
                               ? ninpia_parse_stitch_type_node(mod, node->operands[4], depth + 1)
                               : nil;
        tr->_texDataType = elem ? elem->_dataType : MTLDataTypeFloat;
        std::string accStr;
        if (node->operands.size() >= 6u && ninpia_md_str(mod, node->operands[5], accStr)) {
            if (accStr == "write") tr->_access = MTLBindingAccessWriteOnly;
            else if (accStr == "read_write") tr->_access = MTLBindingAccessReadWrite;
            else tr->_access = MTLBindingAccessReadOnly;
        } else {
            tr->_access = MTLBindingAccessReadOnly;
        }
        return tr;
    }

    if (tag == "air.sampler_type") {
        NinpiaMTLType *t = [[NinpiaMTLType alloc] init];
        t->_dataType = MTLDataTypeSampler;
        return t;
    }

    if (tag == "air.pointer_type" ||
        tag == "air.lvalue_reference_type" ||
        tag == "air.rvalue_reference_type") {
        NinpiaMTLType *ptee = (node->operands.size() >= 5u)
                               ? ninpia_parse_stitch_type_node(mod, node->operands[4], depth + 1)
                               : nil;
        NinpiaMTLPointerType *pt = [[NinpiaMTLPointerType alloc] init];
        pt->_dataType = MTLDataTypePointer;
        pt->_elem = ptee ? ptee->_dataType : MTLDataTypeNone;
        pt->_access = MTLBindingAccessReadOnly;
        if ([ptee isKindOfClass:[NinpiaMTLStructType class]]) {
            pt->_elemStruct = static_cast<NinpiaMTLStructType *>(ptee);
        } else if ([ptee isKindOfClass:[NinpiaMTLArrayType class]]) {
            pt->_elemArray = static_cast<NinpiaMTLArrayType *>(ptee);
        }
        return pt;
    }

    return nil;
}

static bool ninpia_parse_stitching_reflection(const nm::air::AirModule &mod,
                                           const std::string &fnName,
                                           const std::string &fnBase,
                                           NinpiaMTLType *__strong *outReturnType,
                                           NSMutableArray<NinpiaMTLArgument *> *outArgs)
{
    auto it = mod.named_metadata.find("air.visible");
    if (it == mod.named_metadata.end() || it->second.empty()) {
        return false;
    }

    const nm::air::AirMetadata *matchedVis = nullptr;
    for (uint32_t nid : it->second) {
        const nm::air::AirMetadata *vis = ninpia_get_md(mod, nid);
        if (!vis || vis->kind != nm::air::MdKind::Node || vis->operands.empty()) {
            continue;
        }
        const nm::air::AirMetadata *fnMd = ninpia_get_md(mod, vis->operands[0]);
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
        matchedVis = ninpia_get_md(mod, it->second[0]);
    }
    if (!matchedVis || matchedVis->kind != nm::air::MdKind::Node) {
        return false;
    }

    const nm::air::AirMetadata *si = nullptr;
    for (size_t opi = 1u; opi < matchedVis->operands.size(); ++opi) {
        const nm::air::AirMetadata *cand = ninpia_get_md(mod, matchedVis->operands[opi]);
        std::string tag;
        if (cand && cand->kind == nm::air::MdKind::Node && !cand->operands.empty() &&
            ninpia_md_str(mod, cand->operands[0], tag) && tag == "air.stitching_info") {
            si = cand;
            break;
        }
    }

    bool parsedAny = false;
    if (si && si->operands.size() >= 2u) {
        NinpiaMTLType *retType = ninpia_parse_stitch_type_node(mod, si->operands[1], 0);
        if (retType && outReturnType) {
            *outReturnType = retType;
            parsedAny = true;
        }
        uint32_t argIdx = 0u;
        for (size_t k = 2u; k < si->operands.size(); ++k) {
            const nm::air::AirMetadata *argMd = ninpia_get_md(mod, si->operands[k]);
            if (!argMd || argMd->kind != nm::air::MdKind::Node || argMd->operands.size() < 2u) {
                continue;
            }
            std::string atag;
            if (!ninpia_md_str(mod, argMd->operands[0], atag) || atag != "air.stitching_argument") {
                continue;
            }
            NinpiaMTLType *dtDesc = ninpia_parse_stitch_type_node(mod, argMd->operands[1], 0);
            std::string aname;
            if (argMd->operands.size() >= 3u) {
                (void)ninpia_md_str(mod, argMd->operands[2], aname);
            }
            NinpiaMTLArgument *a = [[NinpiaMTLArgument alloc] init];
            NSString *fb = [NSString stringWithFormat:@"arg%u", argIdx];
            a->_name = (!aname.empty() ? [NSString stringWithUTF8String:aname.c_str()] : nil) ?: fb;
            a->_index = argIdx++;
            a->_type = (dtDesc && dtDesc->_dataType == MTLDataTypeStruct) ? 29u : 18u;
            a->_access = MTLBindingAccessReadOnly;
            a->_active = NO;
            a->_arrayLength = 1u;
            a->_dataTypeDescription = dtDesc;
            a->_bufDataType = dtDesc ? dtDesc->_dataType : MTLDataTypeNone;
            if ([dtDesc isKindOfClass:[NinpiaMTLStructType class]]) {
                a->_bufStruct = static_cast<NinpiaMTLStructType *>(dtDesc);
            }
            if (outArgs) {
                [outArgs addObject:a];
            }
            parsedAny = true;
        }
    }

    /* Fallback return type from air.visible outputs if stitching_info had none. */
    if (outReturnType && !(*outReturnType) && matchedVis->operands.size() >= 2u) {
        const nm::air::AirMetadata *outs = ninpia_get_md(mod, matchedVis->operands[1]);
        if (outs && outs->kind == nm::air::MdKind::Node) {
            for (uint32_t oid : outs->operands) {
                const nm::air::AirMetadata *omd = ninpia_get_md(mod, oid);
                if (!omd || omd->kind != nm::air::MdKind::Node) continue;
                for (size_t j = 0u; j + 1u < omd->operands.size(); ++j) {
                    std::string k, tn;
                    if (ninpia_md_str(mod, omd->operands[j], k) && k == "air.arg_type_name" &&
                        ninpia_md_str(mod, omd->operands[j + 1u], tn)) {
                        MTLDataType dt = ninpia_mtl_datatype_from_air_name(tn, MTLDataTypeNone);
                        if (dt != MTLDataTypeNone) {
                            NinpiaMTLType *rt = [[NinpiaMTLType alloc] init];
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

- (void)ninpiaEnsureReflectionParsed
{
    if (_reflParsedAtomic.load(std::memory_order_acquire)) {
        return;
    }
    @synchronized(self) {
        if (_reflParsed) {
            return;
        }
        struct PublishGuard {
            std::atomic<bool> &flag;
            ~PublishGuard() { flag.store(true, std::memory_order_release); }
        } publishGuard{ _reflParsedAtomic };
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
                _bitCodeHashAtomic.store(true, std::memory_order_release);
            }

            nm::air::AirModule mod;
            if (!nm::air::parse_air_bitcode(matchedFn->bitcode_ptr,
                                            matchedFn->bitcode_size, mod, err) ||
                !nm::air::parse_air_metadata(mod, err)) {
                return;
            }

            NSMutableDictionary<NSString *, NinpiaMTLFunctionConstant *> *fcDict = [NSMutableDictionary dictionary];
            for (const auto &fc : mod.func_constants) {
                const std::string &nmStr = !fc.user_name.empty() ? fc.user_name : fc.global_name;
                if (nmStr.empty()) continue;
                NSString *key = [NSString stringWithUTF8String:nmStr.c_str()];
                if (!key) continue;
                NinpiaMTLFunctionConstant *obj = [[NinpiaMTLFunctionConstant alloc] init];
                obj->_name = key;
                obj->_type = ninpia_mtl_datatype_from_air_name(fc.type_name, MTLDataTypeNone);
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
                        NinpiaFuncConstEntry fe{};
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
                ninpia_resolve_entry_arg_fc_locations(mod, epResolved, fcMap);
            }

            NSMutableArray<NinpiaMTLVertexAttribute *> *vAttrs = [NSMutableArray array];
            NSMutableArray<NinpiaMTLArgument *> *args = [NSMutableArray array];
            NSMutableDictionary<NSNumber *, NSNumber *> *seenKeyToIdx = [NSMutableDictionary dictionary];
            uint32_t nextVtxLoc = 0u;
            auto recordArgDedup = [&](uint64_t dedupKey, NinpiaMTLArgument *a) {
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
                    NinpiaMTLVertexAttribute *va = [[NinpiaMTLVertexAttribute alloc] init];
                    va->_index = loc;
                    NSString *fb = [NSString stringWithFormat:@"attribute%u", loc];
                    va->_name = (!inArg.arg_name.empty()
                                     ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                     : nil) ?: fb;
                    va->_dataType = ninpia_mtl_datatype_from_air_name(inArg.type_name, MTLDataTypeFloat4);
                    va->_active = inArg.unused ? NO : YES;
                    [vAttrs addObject:va];
                    continue;
                }

                if (inArg.kind == nm::air::AirArgKind::Buffer ||
                    inArg.kind == nm::air::AirArgKind::ArgumentBuffer) {
                    if (inArg.address_space == 3u) {
                        const uint64_t dedup = (static_cast<uint64_t>(MTLBindingTypeThreadgroupMemory) << 32) |
                                               inArg.location_index;
                        NinpiaMTLArgument *a = [[NinpiaMTLArgument alloc] init];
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

                    NinpiaMTLBufferArgument *a = [[NinpiaMTLBufferArgument alloc] init];
                    a->_type = MTLBindingTypeBuffer;
                    a->_index = inArg.location_index;
                    NSString *fb = [NSString stringWithFormat:@"buffer%u", inArg.location_index];
                    a->_name = (!inArg.arg_name.empty()
                                    ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                    : nil) ?: fb;
                    a->_access = ninpia_mtl_access_from_air(inArg.access);
                    a->_active = inArg.unused ? NO : YES;
                    a->_arrayLength = inArg.array_length ? inArg.array_length : 1u;
                    a->_bufAlign = inArg.type_align ? inArg.type_align : 16u;
                    a->_bufSize = inArg.buffer_size ? inArg.buffer_size : inArg.type_size;

                    uint32_t stiEnd = 0u;
                    NinpiaMTLStructType *st = (inArg.struct_type_info_md_id != 0u)
                                               ? ninpia_build_struct_type_from_md(mod, inArg.struct_type_info_md_id, &stiEnd, 0)
                                               : nil;
                    if (st) {
                        a->_bufStruct = st;
                        a->_bufDataType = MTLDataTypeStruct;
                        if (a->_bufSize == 0u) {
                            a->_bufSize = stiEnd;
                        }
                    } else {
                        MTLDataType dt = ninpia_mtl_datatype_from_air_name(inArg.type_name, MTLDataTypeStruct);
                        if (dt == MTLDataTypeTexture || dt == MTLDataTypeSampler) {
                            dt = MTLDataTypeStruct;
                        }
                        a->_bufDataType = dt;
                    }
                    NinpiaMTLPointerType *pt = [[NinpiaMTLPointerType alloc] init];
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

                    NinpiaMTLTextureArgument *a = [[NinpiaMTLTextureArgument alloc] init];
                    a->_type = MTLBindingTypeTexture;
                    a->_index = inArg.location_index;
                    NSString *fb = [NSString stringWithFormat:@"texture%u", inArg.location_index];
                    a->_name = (!inArg.arg_name.empty()
                                    ? [NSString stringWithUTF8String:inArg.arg_name.c_str()]
                                    : nil) ?: fb;
                    a->_access = ninpia_mtl_access_from_air(inArg.access);
                    a->_active = inArg.unused ? NO : YES;
                    a->_arrayLength = inArg.array_length ? inArg.array_length : 1u;
                    a->_texType = ninpia_mtl_tex_type_from_air(inArg.tex_dim, inArg.tex_array);
                    a->_texDataType = ninpia_tex_data_type_from_air_name(inArg.type_name);
                    a->_depth = inArg.tex_depth ? YES : NO;
                    recordArgDedup(dedup, a);
                } else if (inArg.kind == nm::air::AirArgKind::Sampler) {
                    const uint64_t dedup = (static_cast<uint64_t>(MTLBindingTypeSampler) << 32) |
                                           inArg.location_index;

                    NinpiaMTLArgument *a = [[NinpiaMTLArgument alloc] init];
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

            [vAttrs sortUsingComparator:^NSComparisonResult(NinpiaMTLVertexAttribute *a, NinpiaMTLVertexAttribute *b) {
                return (a->_index < b->_index) ? NSOrderedAscending
                     : (a->_index > b->_index) ? NSOrderedDescending : NSOrderedSame;
            }];
            [args sortUsingComparator:^NSComparisonResult(NinpiaMTLArgument *a, NinpiaMTLArgument *b) {
                if (a->_type != b->_type) {
                    return (a->_type < b->_type) ? NSOrderedAscending : NSOrderedDescending;
                }
                return (a->_index < b->_index) ? NSOrderedAscending
                     : (a->_index > b->_index) ? NSOrderedDescending : NSOrderedSame;
            }];

            if (_functionType == MTLFunctionTypeVisible || epResolved.stage == nm::air::AirStage::Visible) {
                NinpiaMTLType *stitchRet = nil;
                NSMutableArray<NinpiaMTLArgument *> *stitchArgs = [NSMutableArray array];
                if (ninpia_parse_stitching_reflection(mod, matchedFn->name, targetBase,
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
        _reflParsedAtomic.store(true, std::memory_order_release);
    }
}

- (NSArray<NinpiaMTLArgument *> *)ninpiaArguments
{
    [self ninpiaEnsureReflectionParsed];
    return _arguments ?: @[];
}

- (id)returnType
{
    [self ninpiaEnsureReflectionParsed];
    return _returnType;
}

- (NSArray *)arguments
{
    [self ninpiaEnsureReflectionParsed];
    return _arguments ?: @[];
}

- (const NinpiaMTLBitCodeHash *)bitCodeHash
{
    if (_bitCodeHashAtomic.load(std::memory_order_acquire)) {
        return &_bitCodeHash;
    }
    [self ninpiaEnsureReflectionParsed];
    if (_bitCodeHashAtomic.load(std::memory_order_acquire)) {
        return &_bitCodeHash;
    }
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
                CC_SHA256_Update(&sha, [_library ninpiaMtlbSha256], CC_SHA256_DIGEST_LENGTH);
            }
            if (_funcConstPayload && _funcConstPayload.length > 0u) {
                CC_SHA256_Update(&sha, _funcConstPayload.bytes,
                                 static_cast<CC_LONG>(_funcConstPayload.length));
            }
            CC_SHA256_Final(_bitCodeHash.key, &sha);
            _bitCodeHashValid = YES;
            _bitCodeHashAtomic.store(true, std::memory_order_release);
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
    [self ninpiaEnsureReflectionParsed];
    return (NSArray<MTLVertexAttribute *> *)(_vertexAttributes ?: @[]);
}
- (NSArray<MTLAttribute *> *)stageInputAttributes
{
    [self ninpiaEnsureReflectionParsed];
    return (NSArray<MTLAttribute *> *)(_vertexAttributes ?: @[]);
}
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary
{
    [self ninpiaEnsureReflectionParsed];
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
    NSData *airData = ninpia_gl_lower_ir(rawBc, pluginData, &pluginRet, &lerr);
    if (!airData) {
        return nil;
    }
    NinpiaMTLLibrary *newLib = [[NinpiaMTLLibrary alloc] initWithDevice:_library->_device
                                                         mtlbData:airData
                                                            error:&lerr];
    if (!newLib) {
        return nil;
    }
    NSString *newName = (_name && newLib->_stageByName[_name] != nil)
                            ? _name
                            : (newLib->_functionNames.firstObject ?: (_name ?: @"*"));
    NinpiaMTLFunction *res = [[NinpiaMTLFunction alloc] initWithLibrary:newLib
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
    return ninpia_build_compute_reflection(self);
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
    NSArray<NinpiaMTLArgument *> *args = [self ninpiaArguments];
    NinpiaMTLArgument *match = nil;
    for (NinpiaMTLArgument *a in args) {
        if (a->_type == MTLBindingTypeBuffer && a->_index == bufferIndex) {
            match = a;
            break;
        }
    }
    if (!match) {
        return nil;
    }
    NinpiaMTLStructType *st = match->_bufStruct ?: (match->_bufPtr ? match->_bufPtr->_elemStruct : nil);
    if (!st) {
        return nil;
    }
    if (reflection) {
        *reflection = (MTLArgument *)match;
    }
    return [[NinpiaMTLArgumentEncoder alloc] initWithDevice:_library->_device
                                              structType:st
                                           encodedLength:match->_bufSize
                                               alignment:match->_bufAlign];
}
#pragma clang diagnostic pop

@end

/* ==========================================================================
 * NinpiaMTLArgumentEncoder (M8C — Tier 1 & Tier 2 GPU-Resident Argument Buffers)
 * ========================================================================== */
struct NinpiaArgEncSlot {
    NSUInteger offset = 0u;
    NSUInteger size = 0u;
    MTLDataType dataType = MTLDataTypeNone;
    __strong NinpiaMTLStructType *nestedStruct = nil;
    NSUInteger nestedSize = 0u;
    NSUInteger nestedAlign = 8u;
};

static void ninpia_mtl_datatype_layout(MTLDataType dt, NSUInteger &outSize, NSUInteger &outAlign)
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

static void ninpia_argenc_collect_struct(NinpiaMTLStructType *st,
                                      NSUInteger baseOff,
                                      NSUInteger baseArgIdx,
                                      bool addBaseIdx,
                                      std::unordered_map<NSUInteger, NinpiaArgEncSlot> &slots,
                                      NSUInteger &maxEnd,
                                      NSUInteger &maxAlign,
                                      int depth);

static void ninpia_argenc_collect_array(NinpiaMTLArrayType *arr,
                                     NSUInteger baseOff,
                                     NSUInteger baseArgIdx,
                                     std::unordered_map<NSUInteger, NinpiaArgEncSlot> &slots,
                                     NSUInteger &maxEnd,
                                     NSUInteger &maxAlign,
                                     int depth)
{
    if (!arr || depth > 8) return;
    const NSUInteger len = arr->_len ? arr->_len : 1u;
    NSUInteger elemSz = 0u, elemAl = 1u;
    ninpia_mtl_datatype_layout(arr->_elem, elemSz, elemAl);
    const NSUInteger stride = arr->_stride ? arr->_stride : elemSz;
    const NSUInteger idxStride = arr->_argIndexStride ? arr->_argIndexStride : 1u;
    if (elemAl > maxAlign) maxAlign = elemAl;

    NinpiaMTLPointerType *elemPtr = [arr->_elemPtr isKindOfClass:[NinpiaMTLPointerType class]]
                                     ? static_cast<NinpiaMTLPointerType *>(arr->_elemPtr)
                                     : nil;
    for (NSUInteger k = 0u; k < len; ++k) {
        const NSUInteger eOff = baseOff + k * stride;
        const NSUInteger eIdx = baseArgIdx + k * idxStride;
        if (arr->_elem == MTLDataTypeStruct && arr->_elemStruct) {
            NSUInteger subEnd = eOff;
            ninpia_argenc_collect_struct(arr->_elemStruct, eOff, eIdx, /*addBaseIdx=*/true,
                                      slots, subEnd, maxAlign, depth + 1);
            const NSUInteger stSpan = (subEnd > eOff) ? (subEnd - eOff) : 0u;
            const NSUInteger stSz = std::max<NSUInteger>(stride, stSpan);
            auto it = slots.find(eIdx);
            if (it == slots.end()) {
                NinpiaArgEncSlot s{};
                s.offset = eOff;
                s.size = stSz;
                s.dataType = MTLDataTypeStruct;
                slots[eIdx] = s;
            } else if (it->second.offset == eOff && stSz > it->second.size) {
                it->second.size = stSz;
            }
            if (subEnd > maxEnd) maxEnd = subEnd;
            if (eOff + stSz > maxEnd) maxEnd = eOff + stSz;
        } else if (arr->_elem == MTLDataTypeArray && arr->_elemArray) {
            ninpia_argenc_collect_array(arr->_elemArray, eOff, eIdx,
                                     slots, maxEnd, maxAlign, depth + 1);
        } else {
            NinpiaArgEncSlot s{};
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

static void ninpia_argenc_collect_struct(NinpiaMTLStructType *st,
                                      NSUInteger baseOff,
                                      NSUInteger baseArgIdx,
                                      bool addBaseIdx,
                                      std::unordered_map<NSUInteger, NinpiaArgEncSlot> &slots,
                                      NSUInteger &maxEnd,
                                      NSUInteger &maxAlign,
                                      int depth)
{
    if (!st || depth > 8) return;
    for (NinpiaMTLStructMember *m in st->_members) {
        if (!m) continue;
        const NSUInteger mOff = baseOff + m->_offset;
        const NSUInteger mIdx = addBaseIdx ? (baseArgIdx + m->_argIndex) : m->_argIndex;
        if (m->_dataType == MTLDataTypeArray && m->_arrayType) {
            ninpia_argenc_collect_array(m->_arrayType, mOff, mIdx,
                                     slots, maxEnd, maxAlign, depth + 1);
        } else if (m->_dataType == MTLDataTypeStruct) {
            /* v70: Inline nested structs in Metal Argument Buffers (e.g. ImageIO
             * HDRImageConverter_Metal HDRPixelTransformIn [[id(3)]]) MUST expose
             * constantDataAtIndex:mIdx covering the full struct byte size while also
             * populating relative sub-member IDs (mIdx + sub->_argIndex). */
            NSUInteger subMaxEnd = mOff;
            if (m->_structType) {
                ninpia_argenc_collect_struct(m->_structType, mOff, mIdx, /*addBaseIdx=*/true,
                                          slots, subMaxEnd, maxAlign, depth + 1);
            }
            const NSUInteger stSpan = (subMaxEnd > mOff) ? (subMaxEnd - mOff) : 0u;
            const NSUInteger stSz = std::max<NSUInteger>(m->_byteSize, stSpan);
            auto it = slots.find(mIdx);
            if (it == slots.end()) {
                NinpiaArgEncSlot s{};
                s.offset = mOff;
                s.size = stSz;
                s.dataType = MTLDataTypeStruct;
                slots[mIdx] = s;
            } else if (it->second.offset == mOff && stSz > it->second.size) {
                it->second.size = stSz;
            }
            if (subMaxEnd > maxEnd) maxEnd = subMaxEnd;
            if (mOff + stSz > maxEnd) maxEnd = mOff + stSz;
        } else {
            NSUInteger sz = 0u, al = 1u;
            ninpia_mtl_datatype_layout(m->_dataType, sz, al);
            if (m->_byteSize > sz) sz = m->_byteSize;
            if (al > maxAlign) maxAlign = al;
            NinpiaArgEncSlot s{};
            s.offset = mOff;
            s.size = sz;
            s.dataType = m->_dataType;
            if (m->_ptrType && m->_ptrType->_elemStruct) {
                s.nestedStruct = m->_ptrType->_elemStruct;
                s.nestedSize = m->_ptrType->_size;
                s.nestedAlign = m->_ptrType->_align ? m->_ptrType->_align : 8u;
            }
            auto it = slots.find(mIdx);
            if (it == slots.end() || it->second.offset != mOff || sz >= it->second.size) {
                slots[mIdx] = s;
            }
            if (mOff + sz > maxEnd) maxEnd = mOff + sz;
        }
    }
}

@implementation NinpiaMTLArgumentEncoder {
    NinpiaMTLDevice *_device;
    NSString *_label;
    NSUInteger _encodedLength;
    NSUInteger _alignment;
    std::unordered_map<NSUInteger, NinpiaArgEncSlot> _slots;
    NinpiaMTLBuffer *_argBuf;
    NSUInteger _argBufOffset;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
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
        ninpia_mtl_datatype_layout(d.dataType, sz, al);
        if (d.constantBlockAlignment > al && (d.constantBlockAlignment & (d.constantBlockAlignment - 1u)) == 0u) {
            al = d.constantBlockAlignment;
        }
        if (al < 1u) al = 1u;
        if (al > maxAlign) maxAlign = al;
        curOff = (curOff + al - 1u) & ~(al - 1u);

        const NSUInteger count = (d.arrayLength > 0u) ? d.arrayLength : 1u;
        for (NSUInteger k = 0u; k < count; ++k) {
            NinpiaArgEncSlot s{};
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

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    structType:(NinpiaMTLStructType *)structType
                 encodedLength:(NSUInteger)encodedLength
                     alignment:(NSUInteger)alignment
{
    self = [super init];
    if (!self) return nil;
    if (!device || !structType) return nil;
    _device = device;

    NSUInteger maxEnd = 0u;
    NSUInteger maxAlign = (alignment >= 8u && (alignment & (alignment - 1u)) == 0u) ? alignment : 8u;
    ninpia_argenc_collect_struct(structType, 0u, 0u, /*addBaseIdx=*/false, _slots, maxEnd, maxAlign, 0);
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
    if ([argumentBuffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        _argBuf = static_cast<NinpiaMTLBuffer *>(argumentBuffer);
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

- (void)ninpiaWriteU64:(uint64_t)val atIndex:(NSUInteger)index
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
    if ([buffer isKindOfClass:[NinpiaMTLBuffer class]]) {
        NinpiaMTLBuffer *b = static_cast<NinpiaMTLBuffer *>(buffer);
        if (b->_bo && offset <= b->_length) {
            va = ninpia_va_canonical(b->_bo->gpu_va + b->_boOffset + offset);
        }
    }
    [self ninpiaWriteU64:va atIndex:index];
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
    [self ninpiaWriteU64:rid atIndex:index];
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
    [self ninpiaWriteU64:rid atIndex:index];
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
    [self ninpiaWriteU64:(pipeline ? [pipeline gpuResourceID]._impl : 0ull) atIndex:index];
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
    [self ninpiaWriteU64:(pipeline ? [pipeline gpuResourceID]._impl : 0ull) atIndex:index];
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
    [self ninpiaWriteU64:rid atIndex:index];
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
    [self ninpiaWriteU64:rid atIndex:index];
}

- (nullable id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
    auto it = _slots.find(index);
    if (it == _slots.end() || !it->second.nestedStruct) {
        return nil;
    }
    return [[NinpiaMTLArgumentEncoder alloc] initWithDevice:_device
                                              structType:it->second.nestedStruct
                                           encodedLength:it->second.nestedSize
                                               alignment:it->second.nestedAlign];
}

- (void)setVisibleFunctionTable:(nullable id<MTLVisibleFunctionTable>)visibleFunctionTable
                        atIndex:(NSUInteger)index
{
    uint64_t rid = 0ull;
    if (visibleFunctionTable) {
        rid = [visibleFunctionTable gpuResourceID]._impl;
    }
    [self ninpiaWriteU64:rid atIndex:index];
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
    [self ninpiaWriteU64:rid atIndex:index];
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
    [self ninpiaWriteU64:0ull atIndex:index];
}

- (void)setDepthStencilStates:(const id<MTLDepthStencilState> __nullable [__nonnull])depthStencilStates
                    withRange:(NSRange)range
{
    if (!depthStencilStates) return;
    for (NSUInteger i = 0u; i < range.length; ++i) {
        (void)depthStencilStates[i];
        [self ninpiaWriteU64:0ull atIndex:(range.location + i)];
    }
}

@end

static void ninpia_free_isa_for_device(NinpiaMTLDevice *device,
                                    ninpia_slab_alloc_t *alloc,
                                    uint64_t allocTimeoutGen)
{
    if (!alloc) {
        return;
    }
    const bool timedOut =
        (device && allocTimeoutGen != device->_gpuTimeoutGen.load(std::memory_order_acquire));
    if (alloc->pool != nullptr) {
        ninpia_slab_free(alloc, timedOut);
    } else if (alloc->bo != nullptr) {
        if (timedOut && device) {
            [device ninpiaQuarantineBo:alloc->bo];
        } else {
            ninpia_bo_free(device ? device->_dev : nullptr, alloc->bo);
        }
        memset(alloc, 0, sizeof(*alloc));
    }
}

static BOOL ninpia_alloc_isa_for_device(NinpiaMTLDevice *device,
                                     const uint32_t *code,
                                     uint32_t codeDw,
                                     NSString *label,
                                     NSInteger errCodeLen,
                                     NSInteger errCodeAlloc,
                                     ninpia_slab_alloc_t *outAlloc,
                                     uint64_t *outTimeoutGen,
                                     NSError *__autoreleasing *err)
{
    constexpr uint64_t kNinpiaIsaPrefetchPad = 512ull;
    if (outAlloc) {
        memset(outAlloc, 0, sizeof(*outAlloc));
    }
    if (outTimeoutGen) {
        *outTimeoutGen = 0ull;
    }
    const uint64_t codeBytes = static_cast<uint64_t>(codeDw) * 4ull;
    if (!device || !device->_dev || !code || !outAlloc ||
        codeBytes == 0ull || codeBytes > UINT64_MAX - (kNinpiaIsaPrefetchPad + 4095ull)) {
        if (err) {
            *err = ninpia_mtl_make_error(
                [NSString stringWithFormat:@"%@: invalid ISA byte length", label ?: @"Shader"],
                errCodeLen);
        }
        return NO;
    }

    const uint64_t tgen = device->_gpuTimeoutGen.load(std::memory_order_acquire);
    const uint64_t subSize = (codeBytes + kNinpiaIsaPrefetchPad + 255ull) & ~255ull;
    if (device->_slabPoolsInit && subSize <= kNinpiaSlabMaxAlloc) {
        ninpia_slab_alloc_t sa{};
        if (ninpia_slab_alloc(&device->_isaSlabPool, subSize, 256ull, &sa) == 0) {
            if (sa.cpu_ptr != nullptr &&
                sa.size >= codeBytes + kNinpiaIsaPrefetchPad &&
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
            ninpia_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (codeBytes + kNinpiaIsaPrefetchPad + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    int rc = ninpia_bo_alloc(device->_dev,
                          boSize,
                          4096ull,
                          NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | NINPIA_BO_LOW_VA,
                          0u,
                          &bo);
    if (rc == ENOMEM || rc == ENOSPC) {
        [device ninpiaDrainCachesForBoPressure];
        rc = ninpia_bo_alloc(device->_dev,
                          boSize,
                          4096ull,
                          NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | NINPIA_BO_LOW_VA,
                          0u,
                          &bo);
    }
    if (rc != 0 || !bo || !bo->cpu_ptr ||
        bo->size < codeBytes + kNinpiaIsaPrefetchPad ||
        (bo->gpu_va & 0xFFull) != 0ull ||
        (bo->gpu_va >> 32) != 0ull ||
        ((bo->gpu_va + bo->size - 1ull) >> 32) != 0ull) {
        if (bo) {
            ninpia_bo_free(device->_dev, bo);
        }
        if (err) {
            *err = ninpia_mtl_make_error(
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
    outAlloc->gpu_va = ninpia_va_canonical(bo->gpu_va);
    outAlloc->cpu_ptr = bo->cpu_ptr;
    outAlloc->slab_id = 0ull;
    if (outTimeoutGen) {
        *outTimeoutGen = tgen;
    }
    return YES;
}

@interface NinpiaComputeWGVariant : NSObject {
  @public
    NinpiaMTLDevice *_device;
    ninpia_compiled_shader_t _compiled;
    ninpia_slab_alloc_t _isaAlloc;
    uint64_t _isaTimeoutGen;
}
@end

@implementation NinpiaComputeWGVariant
- (void)dealloc
{
    ninpia_free_isa_for_device(_device, &_isaAlloc, _isaTimeoutGen);
    ninpia_compiled_shader_free(&_compiled);
}
@end

static void ninpia_collect_func_consts(NinpiaMTLFunction *fn,
                                    std::vector<ninpia_func_const_t> &outConsts)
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
        NinpiaFuncConstEntry entry{};
        [val getValue:&entry size:sizeof(entry)];
        if (entry.size > 0u &&
            entry.offset <= payloadLen &&
            entry.size <= payloadLen - entry.offset) {
            ninpia_func_const_t fc{};
            fc.index = entry.index;
            fc.size = entry.size;
            fc.data = payloadBase + entry.offset;
            outConsts.push_back(fc);
        }
    }
}

static bool ninpia_extract_reqd_workgroup_size(NinpiaMTLFunction *fn, uint32_t outWg[3])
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

static void ninpia_collect_extra_mtlbs(NSArray<NSData *> *extraMtlbs,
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

static NSArray<NinpiaMTLFunction *> *ninpia_extract_linked_fns(MTLLinkedFunctions *lf)
{
    if (!lf) return nil;
    NSMutableArray<NinpiaMTLFunction *> *out = [NSMutableArray array];
    auto addArr = [&](NSArray *arr) {
        if (!arr) return;
        for (id f in arr) {
            if ([f isKindOfClass:[NinpiaMTLFunction class]]) {
                [out addObject:static_cast<NinpiaMTLFunction *>(f)];
            }
        }
    };
    addArr(lf.functions);
    addArr(lf.privateFunctions);
    addArr(lf.binaryFunctions);
    return out.count > 0u ? [out copy] : nil;
}

struct NinpiaLinkedFuncPack {
    std::vector<std::string> linkNames;
    std::vector<std::string> entryNames;
    std::vector<std::vector<ninpia_func_const_t>> fcs;
    std::vector<ninpia_linked_func_t> ptrs;

    void populate(NSArray<NinpiaMTLFunction *> *linkedFns) {
        if (!linkedFns || linkedFns.count == 0u) return;
        std::vector<NinpiaMTLFunction *> valid;
        linkNames.reserve(linkedFns.count);
        entryNames.reserve(linkedFns.count);
        fcs.reserve(linkedFns.count);
        valid.reserve(linkedFns.count);
        for (NinpiaMTLFunction *lf in linkedFns) {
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
            std::vector<ninpia_func_const_t> fc;
            ninpia_collect_func_consts(lf, fc);
            fcs.push_back(std::move(fc));
            valid.push_back(lf);
        }
        ptrs.reserve(valid.size());
        for (size_t i = 0u; i < valid.size(); ++i) {
            ninpia_linked_func_t e{};
            e.link_name = linkNames[i].c_str();
            e.entry_name = entryNames[i].c_str();
            e.mtlb = static_cast<const uint8_t *>(valid[i]->_library->_mtlbData.bytes);
            e.mtlb_size = valid[i]->_library->_mtlbData.length;
            e.func_consts = fcs[i].empty() ? nullptr : fcs[i].data();
            e.num_func_consts = fcs[i].size();
            e.mtlb_sha256 = [valid[i]->_library ninpiaMtlbSha256];
            ptrs.push_back(e);
        }
    }
};

static NSArray<NSData *> *ninpia_collect_dynlib_mtlbs(NSArray<id<MTLDynamicLibrary>> *libs)
{
    if (!libs || libs.count == 0u) {
        return nil;
    }
    NSMutableArray<NSData *> *out = nil;
    for (id<MTLDynamicLibrary> dl in libs) {
        if (![(id)dl isKindOfClass:[NinpiaMTLDynamicLibrary class]]) {
            continue;
        }
        NSData *d = static_cast<NinpiaMTLDynamicLibrary *>(dl)->_mtlbData;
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

static uint32_t ninpia_spi_col_fmt_for_pixel_format(MTLPixelFormat fmt)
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

static NSArray<NinpiaMTLBinaryArchive *> *ninpia_filter_binary_archives(NSArray<id<MTLBinaryArchive>> *archives)
{
    if (!archives || archives.count == 0u) {
        return nil;
    }
    NSMutableArray<NinpiaMTLBinaryArchive *> *out = nil;
    for (id<MTLBinaryArchive> a in archives) {
        if (![(id)a isKindOfClass:[NinpiaMTLBinaryArchive class]]) {
            continue;
        }
        if (!out) {
            out = [NSMutableArray array];
        }
        [out addObject:static_cast<NinpiaMTLBinaryArchive *>(a)];
    }
    return out ? [out copy] : nil;
}

static bool ninpia_archive_lookup_cb(void *ctx,
                                  const char key_hex[65],
                                  uint8_t **out_blob,
                                  size_t *out_len)
{
    if (!ctx || !key_hex || !out_blob || !out_len) {
        return false;
    }
    NSArray<NinpiaMTLBinaryArchive *> *arr = (__bridge NSArray<NinpiaMTLBinaryArchive *> *)ctx;
    for (NinpiaMTLBinaryArchive *a in arr) {
        if ([a ninpiaLookupKey:key_hex outBlob:out_blob outLen:out_len]) {
            return true;
        }
    }
    return false;
}

static void ninpia_archive_store_cb(void *ctx,
                                 const char key_hex[65],
                                 const uint8_t *blob,
                                 size_t len)
{
    if (!ctx || !key_hex || !blob || len == 0u) {
        return;
    }
    NinpiaMTLBinaryArchive *a = (__bridge NinpiaMTLBinaryArchive *)ctx;
    [a ninpiaStoreKey:key_hex blob:blob len:len];
}

static BOOL ninpia_compile_compute_variant(NinpiaMTLDevice *device,
                                        NinpiaMTLFunction *fn,
                                        NSArray<NinpiaMTLFunction *> *linkedFns,
                                        NSArray<NSData *> *extraMtlbs,
                                        NSArray<NinpiaMTLBinaryArchive *> *binaryArchives,
                                        NinpiaMTLBinaryArchive *storeArchive,
                                        BOOL failOnArchiveMiss,
                                        const ninpia_compute_stage_in_desc_t *stageInDesc,
                                        uint32_t wgx,
                                        uint32_t wgy,
                                        uint32_t wgz,
                                        BOOL partialTg,
                                        ninpia_compiled_shader_t *outCompiled,
                                        ninpia_slab_alloc_t *outIsaAlloc,
                                        uint64_t *outTimeoutGen,
                                        NSError *__autoreleasing *err)
{
    std::vector<ninpia_func_const_t> funcConsts;
    ninpia_collect_func_consts(fn, funcConsts);

    std::vector<std::string> linkNames;
    std::vector<std::string> entryNames;
    std::vector<std::vector<ninpia_func_const_t>> linkedFCs;
    std::vector<NinpiaMTLFunction *> validLinked;
    if (linkedFns && linkedFns.count > 0u) {
        linkNames.reserve(linkedFns.count);
        entryNames.reserve(linkedFns.count);
        linkedFCs.reserve(linkedFns.count);
        validLinked.reserve(linkedFns.count);
        for (NinpiaMTLFunction *lf in linkedFns) {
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
            std::vector<ninpia_func_const_t> fcs;
            ninpia_collect_func_consts(lf, fcs);
            linkedFCs.push_back(std::move(fcs));
            validLinked.push_back(lf);
        }
    }
    /* Populate pointer table AFTER all backing vectors are completely built (no reallocation). */
    std::vector<ninpia_linked_func_t> linkedArr(validLinked.size());
    for (size_t i = 0u; i < validLinked.size(); ++i) {
        NinpiaMTLFunction *lf = validLinked[i];
        linkedArr[i].link_name = linkNames[i].c_str();
        linkedArr[i].entry_name = entryNames[i].c_str();
        linkedArr[i].mtlb = static_cast<const uint8_t *>(lf->_library->_mtlbData.bytes);
        linkedArr[i].mtlb_size = lf->_library->_mtlbData.length;
        linkedArr[i].func_consts = linkedFCs[i].empty() ? nullptr : linkedFCs[i].data();
        linkedArr[i].num_func_consts = linkedFCs[i].size();
    }

    ninpia_compile_opts_t opts{};
    opts.allow_fp16 = true;
    opts.capture_disasm = false;
    opts.capture_nir = false;
    opts.bypass_cache = false;
    opts.partial_tg = partialTg ? true : false;
    opts.workgroup_size[0] = wgx;
    opts.workgroup_size[1] = wgy;
    opts.workgroup_size[2] = wgz;
    opts.func_consts = funcConsts.empty() ? nullptr : funcConsts.data();
    opts.num_func_consts = funcConsts.size();
    opts.linked_funcs = linkedArr.empty() ? nullptr : linkedArr.data();
    opts.num_linked_funcs = linkedArr.size();
    if (binaryArchives && binaryArchives.count > 0u) {
        opts.archive_lookup = ninpia_archive_lookup_cb;
        opts.archive_lookup_ctx = (__bridge void *)binaryArchives;
    }
    if (storeArchive) {
        opts.archive_store = ninpia_archive_store_cb;
        opts.archive_store_ctx = (__bridge void *)storeArchive;
    }
    opts.fail_on_archive_miss = failOnArchiveMiss ? true : false;
    opts.stage_in_desc = (stageInDesc && stageInDesc->num_attrs > 0u) ? stageInDesc : nullptr;

    const uint8_t *mtlbBytes = static_cast<const uint8_t *>(fn->_library->_mtlbData.bytes);
    const size_t mtlbLen = fn->_library->_mtlbData.length;
    const char *fnUtf8 = fn->_name.UTF8String;
    if (!mtlbBytes || mtlbLen == 0u || !fnUtf8) {
        if (err) {
            *err = ninpia_mtl_make_error(@"Compute pipeline: invalid library payload", 212);
        }
        return NO;
    }

    std::vector<const uint8_t *> extraPtrs;
    std::vector<size_t> extraLens;
    ninpia_collect_extra_mtlbs(extraMtlbs, extraPtrs, extraLens);

    const int rc = ninpia_compile_metallib_compute_v2(device->_compiler,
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
            *err = ninpia_mtl_make_error(msg, 213);
        }
        ninpia_compiled_shader_free(outCompiled);
        return NO;
    }

    /* GFX11 SQ prefetches ahead of PC across 64 B cache lines (Mesa ac_align_shader_binary_for_prefetch).
     * Reserve +512 B zero-filled tail padding via ninpia_alloc_isa_for_device so SQ prefetch
     * never crosses into an unmapped page (e.g. 24,532 B shaders sitting 44 B shy of 24 KiB). */
    if (outIsaAlloc && outTimeoutGen) {
        if (!ninpia_alloc_isa_for_device(device,
                                      outCompiled->code,
                                      outCompiled->code_dw,
                                      @"Compute pipeline",
                                      214,
                                      215,
                                      outIsaAlloc,
                                      outTimeoutGen,
                                      err)) {
            ninpia_compiled_shader_free(outCompiled);
            return NO;
        }
    }
    return YES;
}

/* ==========================================================================
 * NinpiaMTLComputePipelineState
 * ========================================================================== */
@implementation NinpiaMTLComputePipelineState

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                binaryArchives:(NSArray<id<MTLBinaryArchive>> *)binaryArchives
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
          stageInputDescriptor:(MTLStageInputOutputDescriptor *)stageInputDesc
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
            *err = ninpia_mtl_make_error(@"Compute pipeline: invalid device or function", 210);
        }
        return nil;
    }
    if (fn->_functionType != MTLFunctionTypeKernel) {
        if (err) {
            *err = ninpia_mtl_make_error(
                [NSString stringWithFormat:@"Function '%@' is not a compute kernel", fn->_name],
                211);
        }
        return nil;
    }

    bool hasStageIn = false;
    if (!ninpia_build_compute_stage_in_desc(stageInputDesc, &_stageInDesc, &hasStageIn, err)) {
        return nil;
    }
    _hasStageInDesc = hasStageIn ? YES : NO;

    _device = device;
    _function = fn;
    _linkedFunctions = [linkedFns copy];
    _extraMtlbs = [extraMtlbs copy];
    _binaryArchives = ninpia_filter_binary_archives(binaryArchives);
    _wgVariants = [NSMutableDictionary dictionary];
    _maxTotalThreadsPerTG = 1024u;

    uint32_t preX = 32u, preY = 1u, preZ = 1u;
    uint32_t reqd[3] = {};
    if (ninpia_extract_reqd_workgroup_size(fn, reqd)) {
        preX = reqd[0];
        preY = reqd[1];
        preZ = reqd[2];
    }
    if (!ninpia_compile_compute_variant(device, fn, _linkedFunctions, _extraMtlbs,
                                     _binaryArchives, nil, failOnArchiveMiss,
                                     _hasStageInDesc ? &_stageInDesc : nullptr,
                                     preX, preY, preZ, NO,
                                     &_compiled, &_isaAlloc, &_isaTimeoutGen, err)) {
        return nil;
    }
    _primaryWG[0] = preX;
    _primaryWG[1] = preY;
    _primaryWG[2] = preZ;
    _gpuHandle = [_device ninpiaRegisterGpuHandleForObject:self];
    return self;
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                binaryArchives:(NSArray<id<MTLBinaryArchive>> *)binaryArchives
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device
                       function:fn
                linkedFunctions:linkedFns
                     extraMtlbs:extraMtlbs
                 binaryArchives:binaryArchives
              failOnArchiveMiss:failOnArchiveMiss
           stageInputDescriptor:nil
                          error:err];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                    extraMtlbs:(NSArray<NSData *> *)extraMtlbs
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device
                       function:fn
                linkedFunctions:linkedFns
                     extraMtlbs:extraMtlbs
                 binaryArchives:nil
              failOnArchiveMiss:NO
                          error:err];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
               linkedFunctions:(NSArray<NinpiaMTLFunction *> *)linkedFns
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device
                       function:fn
                linkedFunctions:linkedFns
                     extraMtlbs:nil
                          error:err];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                      function:(NinpiaMTLFunction *)fn
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device
                       function:fn
                linkedFunctions:nil
                     extraMtlbs:nil
                          error:err];
}

- (BOOL)ninpiaVariantForWGX:(uint32_t)wgx
                       y:(uint32_t)wgy
                       z:(uint32_t)wgz
               outShader:(const ninpia_compiled_shader_t **)outSh
                outIsaVa:(uint64_t *)outIsaVa
                   error:(NSError *__autoreleasing *)err
{
    return [self ninpiaVariantForWGX:wgx y:wgy z:wgz partialTg:NO
                        outShader:outSh outIsaVa:outIsaVa error:err];
}

- (BOOL)ninpiaVariantForWGX:(uint32_t)wgx
                       y:(uint32_t)wgy
                       z:(uint32_t)wgz
               partialTg:(BOOL)partialTg
               outShader:(const ninpia_compiled_shader_t **)outSh
                outIsaVa:(uint64_t *)outIsaVa
                   error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    if (!outSh || !outIsaVa || wgx == 0u || wgy == 0u || wgz == 0u) {
        if (err) {
            *err = ninpia_mtl_make_error(@"Invalid workgroup dimensions for compute variant", 216);
        }
        return NO;
    }
    if (!partialTg && wgx == _primaryWG[0] && wgy == _primaryWG[1] && wgz == _primaryWG[2]) {
        *outSh = &_compiled;
        *outIsaVa = _isaAlloc.gpu_va;
        return YES;
    }
    const uint64_t packKey =
        (wgx <= 0xFFFFu && wgy <= 0xFFFFu && wgz <= 0xFFFFu)
            ? (static_cast<uint64_t>(wgx) |
               (static_cast<uint64_t>(wgy) << 16) |
               (static_cast<uint64_t>(wgz) << 32) |
               (partialTg ? (1ull << 48) : 0ull))
            : 0ull;
    if (packKey != 0ull) {
        for (uint32_t ci = 0u; ci < 4u; ++ci) {
            if (_wgCacheKey[ci].load(std::memory_order_acquire) == packKey) {
                *outSh = _wgCacheSh[ci];
                *outIsaVa = _wgCacheVa[ci];
                return YES;
            }
        }
    }
    NSString *key = [NSString stringWithFormat:@"%u,%u,%u,%u", wgx, wgy, wgz, partialTg ? 1u : 0u];
    @synchronized(self) {
        NinpiaComputeWGVariant *hit = _wgVariants[key];
        if (hit) {
            if (packKey != 0ull) {
                for (uint32_t ci = 0u; ci < 4u; ++ci) {
                    const uint64_t cur = _wgCacheKey[ci].load(std::memory_order_relaxed);
                    if (cur == packKey) break;
                    if (cur == 0ull) {
                        _wgCacheSh[ci] = &hit->_compiled;
                        _wgCacheVa[ci] = hit->_isaAlloc.gpu_va;
                        _wgCacheKey[ci].store(packKey, std::memory_order_release);
                        break;
                    }
                }
            }
            *outSh = &hit->_compiled;
            *outIsaVa = hit->_isaAlloc.gpu_va;
            return YES;
        }
        NinpiaComputeWGVariant *var = [[NinpiaComputeWGVariant alloc] init];
        var->_device = _device;
        if (!ninpia_compile_compute_variant(_device, _function, _linkedFunctions, _extraMtlbs,
                                         _binaryArchives, nil, NO,
                                         _hasStageInDesc ? &_stageInDesc : nullptr,
                                         wgx, wgy, wgz, partialTg,
                                         &var->_compiled, &var->_isaAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }
        _wgVariants[key] = var;
        if (packKey != 0ull) {
            for (uint32_t ci = 0u; ci < 4u; ++ci) {
                if (_wgCacheKey[ci].load(std::memory_order_relaxed) == 0ull) {
                    _wgCacheSh[ci] = &var->_compiled;
                    _wgCacheVa[ci] = var->_isaAlloc.gpu_va;
                    _wgCacheKey[ci].store(packKey, std::memory_order_release);
                    break;
                }
            }
        }
        *outSh = &var->_compiled;
        *outIsaVa = var->_isaAlloc.gpu_va;
        return YES;
    }
}

- (void)dealloc
{
    if (_device && _gpuHandle != 0ull) {
        [_device ninpiaUnregisterGpuHandle:_gpuHandle];
        _gpuHandle = 0ull;
    }
    [_wgVariants removeAllObjects];
    _wgVariants = nil;
    ninpia_free_isa_for_device(_device, &_isaAlloc, _isaTimeoutGen);
    ninpia_compiled_shader_free(&_compiled);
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
    /* Match NinpiaMTL threadExecutionWidth=32 so Metal apps sizing threadgroup arrays never break. */
    return 32u;
}

- (NSUInteger)staticThreadgroupMemoryLength
{
    return static_cast<NSUInteger>(_compiled.lds_bytes);
}

- (BOOL)supportIndirectCommandBuffers { return _supportIndirectCommandBuffers; }

- (NSUInteger)allocatedSize
{
    NSUInteger total = static_cast<NSUInteger>(_isaAlloc.size);
    @synchronized(self) {
        for (NSString *k in _wgVariants) {
            NinpiaComputeWGVariant *v = _wgVariants[k];
            if (v) {
                total += static_cast<NSUInteger>(v->_isaAlloc.size);
            }
        }
    }
    return total;
}

- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions
{
    const uint64_t stride = static_cast<uint64_t>(_compiled.imageblock_stride);
    const uint64_t w = static_cast<uint64_t>(imageblockDimensions.width);
    const uint64_t h = static_cast<uint64_t>(imageblockDimensions.height);
    if (stride == 0ull || w == 0ull || h == 0ull) return 0u;
    if (w > UINT64_MAX / h) return 0u;
    const uint64_t pixels = w * h;
    if (pixels > (UINT64_MAX - 15ull) / stride) return 0u;
    return static_cast<NSUInteger>(((pixels * stride) + 15ull) & ~15ull);
}

- (MTLComputePipelineReflection *)reflection { return nil; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{ _gpuHandle }; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
- (MTLSize)requiredThreadsPerThreadgroup { return MTLSizeMake(0u, 0u, 0u); }

- (nullable id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function
{
    if (!function) return nil;
    NSString *nm = function.name;
    const uint32_t fid = ninpia_rt_fn_name_id(nm ? nm.UTF8String : nullptr);
    return [[NinpiaMTLFunctionHandle alloc] initWithDevice:_device
                                                   name:nm
                                           functionType:function.functionType
                                                  index:fid];
}

- (nullable id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
{
    return [[NinpiaMTLIntersectionFunctionTable alloc] initWithDevice:_device descriptor:descriptor];
}

- (nullable id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor
{
    return [[NinpiaMTLVisibleFunctionTable alloc] initWithDevice:_device descriptor:descriptor];
}

@end

/* M9D: Compile an Apple AIR [[object]] shader variant for a given workgroup size. */
static BOOL ninpia_compile_object_variant(NinpiaMTLDevice *device,
                                       NinpiaMTLFunction *fn,
                                       NSArray<NinpiaMTLFunction *> *linkedFns,
                                       NSArray<NSData *> *extraMtlbs,
                                       NSArray<NinpiaMTLBinaryArchive *> *binaryArchives,
                                       NinpiaMTLBinaryArchive *storeArchive,
                                       BOOL failOnArchiveMiss,
                                       uint32_t wgx,
                                       uint32_t wgy,
                                       uint32_t wgz,
                                       ninpia_compiled_shader_t *outCompiled,
                                       ninpia_slab_alloc_t *outIsaAlloc,
                                       uint64_t *outTimeoutGen,
                                       NSError *__autoreleasing *err)
{
    if (!device || !device->_dev || !device->_compiler || !fn ||
        !fn->_library || !fn->_library->_mtlbData || !fn->_name) {
        if (err) *err = ninpia_mtl_make_error(@"Object shader: invalid device or function", 340);
        return NO;
    }
    std::vector<ninpia_func_const_t> funcConsts;
    ninpia_collect_func_consts(fn, funcConsts);
    NinpiaLinkedFuncPack linkPack;
    linkPack.populate(linkedFns);
    std::vector<const uint8_t *> extraPtrs;
    std::vector<size_t> extraLens;
    ninpia_collect_extra_mtlbs(extraMtlbs, extraPtrs, extraLens);

    ninpia_compile_opts_t opts{};
    opts.allow_fp16 = true;
    opts.capture_disasm = false;
    opts.capture_nir = false;
    opts.bypass_cache = false;
    opts.partial_tg = true;
    opts.workgroup_size[0] = wgx;
    opts.workgroup_size[1] = wgy;
    opts.workgroup_size[2] = wgz;
    opts.func_consts = funcConsts.empty() ? nullptr : funcConsts.data();
    opts.num_func_consts = funcConsts.size();
    opts.linked_funcs = linkPack.ptrs.empty() ? nullptr : linkPack.ptrs.data();
    opts.num_linked_funcs = linkPack.ptrs.size();
    if (binaryArchives && binaryArchives.count > 0u) {
        opts.archive_lookup = ninpia_archive_lookup_cb;
        opts.archive_lookup_ctx = (__bridge void *)binaryArchives;
    }
    if (storeArchive) {
        opts.archive_store = ninpia_archive_store_cb;
        opts.archive_store_ctx = (__bridge void *)storeArchive;
    }
    opts.fail_on_archive_miss = failOnArchiveMiss ? true : false;

    const uint8_t *mtlbBytes = static_cast<const uint8_t *>(fn->_library->_mtlbData.bytes);
    const size_t mtlbLen = fn->_library->_mtlbData.length;
    const char *fnUtf8 = fn->_name.UTF8String;
    if (!mtlbBytes || mtlbLen == 0u || !fnUtf8) {
        if (err) *err = ninpia_mtl_make_error(@"Object shader: invalid library payload", 341);
        return NO;
    }
    const int rc = ninpia_compile_metallib_object(device->_compiler,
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
            *err = ninpia_mtl_make_error(msg, 342);
        }
        ninpia_compiled_shader_free(outCompiled);
        return NO;
    }
    if (outIsaAlloc && outTimeoutGen) {
        if (!ninpia_alloc_isa_for_device(device, outCompiled->code, outCompiled->code_dw,
                                      @"Mesh pipeline Object", 343, 344,
                                      outIsaAlloc, outTimeoutGen, err)) {
            ninpia_compiled_shader_free(outCompiled);
            return NO;
        }
    }
    return YES;
}

/* ==========================================================================
 * NinpiaVsTopologyVariant
 * ========================================================================== */
@interface NinpiaVsTopologyVariant : NSObject {
  @public
    NinpiaMTLDevice *_device;
    ninpia_compiled_vs_t _vs;
    ninpia_slab_alloc_t _vsAlloc;
    uint64_t _isaTimeoutGen;
}
@end

@implementation NinpiaVsTopologyVariant
- (void)dealloc
{
    ninpia_free_isa_for_device(_device, &_vsAlloc, _isaTimeoutGen);
    ninpia_compiled_vs_free(&_vs);
}
@end

/* ==========================================================================
 * NinpiaMTLRenderPipelineState
 * ========================================================================== */
@implementation NinpiaMTLRenderPipelineState

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)desc
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device descriptor:desc failOnArchiveMiss:NO error:err];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)desc
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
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
            *err = ninpia_mtl_make_error(@"Render pipeline: invalid device or descriptor", 300);
        }
        return nil;
    }
    desc = [desc copy];

    const NSUInteger rawSamples = desc.rasterSampleCount ? desc.rasterSampleCount : 1u;
    if (rawSamples != 1u && rawSamples != 2u && rawSamples != 4u && rawSamples != 8u) {
        if (err) {
            *err = ninpia_mtl_make_error(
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
            *err = ninpia_mtl_make_error(
                [NSString stringWithFormat:@"Render pipeline: unsupported inputPrimitiveTopology=%lu",
                                           static_cast<unsigned long>(desc.inputPrimitiveTopology)],
                324);
        }
        return nil;
    }

    if (!desc.vertexFunction) {
        if (err) {
            *err = ninpia_mtl_make_error(@"Render pipeline: invalid or missing vertexFunction", 301);
        }
        return nil;
    }
    NinpiaMTLFunction *vsFn = ninpia_resolve_gl_function(device, desc.vertexFunction, err);
    if (!vsFn) {
        if (err && !*err) {
            *err = ninpia_mtl_make_error(@"Render pipeline: invalid or missing vertexFunction", 301);
        }
        return nil;
    }
    const bool useNullPs = (desc.fragmentFunction == nil);
    NinpiaMTLFunction *psFn = useNullPs ? nil : ninpia_resolve_gl_function(device, desc.fragmentFunction, err);
    if (!useNullPs && !psFn) {
        if (err && !*err) {
            *err = ninpia_mtl_make_error(@"Render pipeline: invalid fragmentFunction", 302);
        }
        return nil;
    }
    if (!vsFn->_library || !vsFn->_library->_mtlbData || !vsFn->_name ||
        (!useNullPs && (!psFn->_library || !psFn->_library->_mtlbData || !psFn->_name))) {
        if (err) {
            *err = ninpia_mtl_make_error(@"Render pipeline: shader function missing library data", 303);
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
                (ninpia_blend_factor_is_src1(att.sourceRGBBlendFactor) ||
                 ninpia_blend_factor_is_src1(att.destinationRGBBlendFactor) ||
                 ninpia_blend_factor_is_src1(att.sourceAlphaBlendFactor) ||
                 ninpia_blend_factor_is_src1(att.destinationAlphaBlendFactor))) {
                dualSrcBlend = true;
            }
            if (!ninpia_map_blend_factor(att.sourceRGBBlendFactor, &blends[i].src_rgb) ||
                !ninpia_map_blend_factor(att.destinationRGBBlendFactor, &blends[i].dst_rgb) ||
                !ninpia_map_blend_op(att.rgbBlendOperation, &blends[i].op_rgb) ||
                !ninpia_map_blend_factor(att.sourceAlphaBlendFactor, &blends[i].src_a) ||
                !ninpia_map_blend_factor(att.destinationAlphaBlendFactor, &blends[i].dst_a) ||
                !ninpia_map_blend_op(att.alphaBlendOperation, &blends[i].op_a)) {
                if (err) {
                    *err = ninpia_mtl_make_error(
                        [NSString stringWithFormat:@"Render pipeline: unsupported blend factor or operation at attachment %lu",
                                                   static_cast<unsigned long>(i)],
                        312);
                }
                return nil;
            }
        }
        if (fmt != MTLPixelFormatInvalid) {
            bool rend = false;
            if (!ninpia_mtl_format_info(fmt, nullptr, nullptr, nullptr, &rend) || !rend) {
                if (err) {
                    *err = ninpia_mtl_make_error(
                        [NSString stringWithFormat:@"Render pipeline: unsupported or non-renderable colorAttachments[%lu].pixelFormat",
                                                   static_cast<unsigned long>(i)],
                        314);
                }
                return nil;
            }
            mrtColFmts[i] = ninpia_spi_col_fmt_for_pixel_format(fmt);
            numColorAttachments = static_cast<uint32_t>(i + 1u);
        }
    }
    if (dualSrcBlend && numColorAttachments >= 1u) {
        mrtColFmts[1] = mrtColFmts[0];
    }

    if (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid) {
        ninpia_ds_format_t dFmt = NINPIA_DS_FMT_INVALID;
        if (!ninpia_mtl_is_depth_stencil_format(desc.depthAttachmentPixelFormat, &dFmt) ||
            dFmt == NINPIA_DS_FMT_S8_UINT) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: unsupported depthAttachmentPixelFormat", 321);
            }
            return nil;
        }
    }
    if (desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) {
        ninpia_ds_format_t sFmt = NINPIA_DS_FMT_INVALID;
        if (!ninpia_mtl_is_depth_stencil_format(desc.stencilAttachmentPixelFormat, &sFmt) ||
            (sFmt != NINPIA_DS_FMT_S8_UINT && sFmt != NINPIA_DS_FMT_D32_FLOAT_S8_UINT &&
             sFmt != NINPIA_DS_FMT_D24_UNORM_S8_UINT)) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: unsupported stencilAttachmentPixelFormat", 322);
            }
            return nil;
        }
    }

    ninpia_vertex_input_desc_t vtxDesc{};
    bool hasVtxDesc = false;
    if (!ninpia_build_vertex_input_desc(desc.vertexDescriptor, &vtxDesc, &hasVtxDesc, err)) {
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
    _supportIndirectCommandBuffers = desc.supportIndirectCommandBuffers ? YES : NO;
    _tessPartitionMode = desc.tessellationPartitionMode;
    _maxTessellationFactor = desc.maxTessellationFactor ? desc.maxTessellationFactor : 16u;
    if (_maxTessellationFactor > 64u) _maxTessellationFactor = 64u;
    _tessFactorScaleEnabled = desc.isTessellationFactorScaleEnabled ? YES : NO;
    _tessFactorFormat = desc.tessellationFactorFormat;
    _tessControlPointIndexType = desc.tessellationControlPointIndexType;
    _tessFactorStepFunction = desc.tessellationFactorStepFunction;
    _tessOutputWindingOrder = desc.tessellationOutputWindingOrder;
    _vsExtraMtlbs = ninpia_collect_dynlib_mtlbs(desc.vertexPreloadedLibraries);
    _vsLinkedFns = ninpia_extract_linked_fns(desc.vertexLinkedFunctions);
    _binaryArchives = ninpia_filter_binary_archives(desc.binaryArchives);
    NSArray<NSData *> *psExtraMtlbs = ninpia_collect_dynlib_mtlbs(desc.fragmentPreloadedLibraries);
    NSArray<NinpiaMTLFunction *> *psLinkedFns = ninpia_extract_linked_fns(desc.fragmentLinkedFunctions);
    _vsVariants = [NSMutableDictionary dictionary];

    const uint8_t *vsBytes = static_cast<const uint8_t *>(vsFn->_library->_mtlbData.bytes);
    const size_t vsLen = vsFn->_library->_mtlbData.length;
    const char *vsName = vsFn->_name.UTF8String;
    if (!vsBytes || vsLen == 0u || !vsName) {
        if (err) {
            *err = ninpia_mtl_make_error(@"Render pipeline: invalid VS library payload", 304);
        }
        return nil;
    }

    std::vector<ninpia_func_const_t> vsConsts;
    ninpia_collect_func_consts(vsFn, vsConsts);
    std::vector<const uint8_t *> vsExtraPtrs;
    std::vector<size_t> vsExtraLens;
    ninpia_collect_extra_mtlbs(_vsExtraMtlbs, vsExtraPtrs, vsExtraLens);
    NinpiaLinkedFuncPack vsLinkPack;
    vsLinkPack.populate(_vsLinkedFns);

    ninpia_vs_compile_opts_t vsOpts{};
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
    if (_binaryArchives && _binaryArchives.count > 0u) {
        vsOpts.archive_lookup = ninpia_archive_lookup_cb;
        vsOpts.archive_lookup_ctx = (__bridge void *)_binaryArchives;
    }
    vsOpts.fail_on_archive_miss = failOnArchiveMiss ? true : false;
    vsOpts.mtlb_sha256 = [vsFn->_library ninpiaMtlbSha256];

    int rc = ninpia_compile_metallib_vertex_v5(vsBytes, vsLen, vsName, &vsOpts, &_vs);
    if (rc != 0 || !_vs.code || _vs.code_dw == 0u) {
        if (err) {
            NSString *msg = (_vs.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_vs.error_msg]
                                : [NSString stringWithFormat:@"Vertex shader compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 305);
        }
        return nil;
    }
    if (_vs.num_verts_per_prim == 0u) {
        _vs.num_verts_per_prim = primaryNumVerts;
    }

    if (useNullPs) {
        rc = ninpia_compile_builtin_null_ps(false, &_ps);
    } else {
        const uint8_t *psBytes = static_cast<const uint8_t *>(psFn->_library->_mtlbData.bytes);
        const size_t psLen = psFn->_library->_mtlbData.length;
        const char *psName = psFn->_name.UTF8String;
        if (!psBytes || psLen == 0u || !psName) {
            if (err) {
                *err = ninpia_mtl_make_error(@"Render pipeline: invalid PS library payload", 306);
            }
            return nil;
        }
        std::vector<ninpia_func_const_t> psConsts;
        ninpia_collect_func_consts(psFn, psConsts);
        std::vector<const uint8_t *> psExtraPtrs;
        std::vector<size_t> psExtraLens;
        ninpia_collect_extra_mtlbs(psExtraMtlbs, psExtraPtrs, psExtraLens);
        NinpiaLinkedFuncPack psLinkPack;
        psLinkPack.populate(psLinkedFns);

        ninpia_ps_compile_opts_t psOpts{};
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
        if (_binaryArchives && _binaryArchives.count > 0u) {
            psOpts.archive_lookup = ninpia_archive_lookup_cb;
            psOpts.archive_lookup_ctx = (__bridge void *)_binaryArchives;
        }
        psOpts.fail_on_archive_miss = failOnArchiveMiss ? true : false;
        psOpts.mtlb_sha256 = [psFn->_library ninpiaMtlbSha256];

        rc = ninpia_compile_metallib_fragment_v6(psBytes, psLen, psName, &psOpts, &_ps);
    }
    if (rc != 0 || !_ps.code || _ps.code_dw == 0u) {
        if (err) {
            NSString *msg = (_ps.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_ps.error_msg]
                                : [NSString stringWithFormat:@"Fragment shader compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 307);
        }
        return nil;
    }

    if (!ninpia_alloc_isa_for_device(device, _vs.code, _vs.code_dw,
                                  @"Render pipeline VS", 308, 309,
                                  &_vsAlloc, &_vsTimeoutGen, err)) {
        return nil;
    }
    if (!ninpia_alloc_isa_for_device(device, _ps.code, _ps.code_dw,
                                  @"Render pipeline PS", 308, 310,
                                  &_psAlloc, &_psTimeoutGen, err)) {
        return nil;
    }

    _gpuHandle = [_device ninpiaRegisterGpuHandleForObject:self];
    return self;
}

- (BOOL)ninpiaVsVariantForNumVerts:(uint32_t)numVerts
                          outVs:(const ninpia_compiled_vs_t **)outVs
                          outVa:(uint64_t *)outVa
                          error:(NSError *__autoreleasing *)err
{
    if (err) {
        *err = nil;
    }
    if (!outVs || !outVa || numVerts < 1u || numVerts > 3u) {
        if (err) {
            *err = ninpia_mtl_make_error(@"Invalid primitive vertex count for VS variant", 325);
        }
        return NO;
    }
    const uint32_t primN = _vs.num_verts_per_prim ? _vs.num_verts_per_prim : 3u;
    if (numVerts == primN) {
        *outVs = &_vs;
        *outVa = _vsAlloc.gpu_va;
        return YES;
    }
    if (_vsTopoCacheReady[numVerts].load(std::memory_order_acquire) != 0u) {
        *outVs = _vsTopoCacheVs[numVerts];
        *outVa = _vsTopoCacheVa[numVerts];
        return YES;
    }
    NSNumber *key = @(numVerts);
    @synchronized(self) {
        NinpiaVsTopologyVariant *hit = _vsVariants[key];
        if (hit) {
            _vsTopoCacheVs[numVerts] = &hit->_vs;
            _vsTopoCacheVa[numVerts] = hit->_vsAlloc.gpu_va;
            _vsTopoCacheReady[numVerts].store(1u, std::memory_order_release);
            *outVs = &hit->_vs;
            *outVa = hit->_vsAlloc.gpu_va;
            return YES;
        }
        if (!_device || !_device->_dev || !_vsFn || !_vsFn->_library ||
            !_vsFn->_library->_mtlbData || !_vsFn->_name) {
            if (err) {
                *err = ninpia_mtl_make_error(@"VS variant: missing source function state", 326);
            }
            return NO;
        }
        const uint8_t *vsBytes = static_cast<const uint8_t *>(_vsFn->_library->_mtlbData.bytes);
        const size_t vsLen = _vsFn->_library->_mtlbData.length;
        const char *vsName = _vsFn->_name.UTF8String;
        if (!vsBytes || vsLen == 0u || !vsName) {
            if (err) {
                *err = ninpia_mtl_make_error(@"VS variant: invalid VS library payload", 327);
            }
            return NO;
        }

        NinpiaVsTopologyVariant *var = [[NinpiaVsTopologyVariant alloc] init];
        var->_device = _device;

        std::vector<ninpia_func_const_t> vsConsts;
        ninpia_collect_func_consts(_vsFn, vsConsts);
        std::vector<const uint8_t *> vsExtraPtrs;
        std::vector<size_t> vsExtraLens;
        ninpia_collect_extra_mtlbs(_vsExtraMtlbs, vsExtraPtrs, vsExtraLens);
        NinpiaLinkedFuncPack vsLinkPack;
        vsLinkPack.populate(_vsLinkedFns);

        ninpia_vs_compile_opts_t vsOpts{};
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
        if (_binaryArchives && _binaryArchives.count > 0u) {
            vsOpts.archive_lookup = ninpia_archive_lookup_cb;
            vsOpts.archive_lookup_ctx = (__bridge void *)_binaryArchives;
        }
        vsOpts.mtlb_sha256 = [_vsFn->_library ninpiaMtlbSha256];

        const int rc = ninpia_compile_metallib_vertex_v5(vsBytes, vsLen, vsName, &vsOpts, &var->_vs);
        if (rc != 0 || !var->_vs.code || var->_vs.code_dw == 0u) {
            if (err) {
                NSString *msg = (var->_vs.error_msg[0] != '\0')
                                    ? [NSString stringWithUTF8String:var->_vs.error_msg]
                                    : [NSString stringWithFormat:@"VS topology variant compile failed (rc=%d)", rc];
                *err = ninpia_mtl_make_error(msg, 328);
            }
            return NO;
        }
        if (var->_vs.num_verts_per_prim == 0u) {
            var->_vs.num_verts_per_prim = numVerts;
        }
        const uint32_t nexp = _vs.num_param_exports;
        if (var->_vs.num_param_exports != nexp ||
            nexp > NINPIA_GFX_MAX_VARYINGS ||
            (nexp > 0u &&
             memcmp(var->_vs.param_slots, _vs.param_slots,
                    static_cast<size_t>(nexp) * sizeof(uint32_t)) != 0)) {
            if (err) {
                *err = ninpia_mtl_make_error(@"VS topology variant param_slots mismatch with primary VS", 329);
            }
            return NO;
        }

        if (!ninpia_alloc_isa_for_device(_device, var->_vs.code, var->_vs.code_dw,
                                      @"VS variant", 330, 331,
                                      &var->_vsAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }

        _vsVariants[key] = var;
        _vsTopoCacheVs[numVerts] = &var->_vs;
        _vsTopoCacheVa[numVerts] = var->_vsAlloc.gpu_va;
        _vsTopoCacheReady[numVerts].store(1u, std::memory_order_release);
        *outVs = &var->_vs;
        *outVa = var->_vsAlloc.gpu_va;
        return YES;
    }
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                meshDescriptor:(MTLMeshRenderPipelineDescriptor *)desc
                         error:(NSError *__autoreleasing *)err
{
    return [self initWithDevice:device meshDescriptor:desc failOnArchiveMiss:NO error:err];
}

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                meshDescriptor:(MTLMeshRenderPipelineDescriptor *)desc
             failOnArchiveMiss:(BOOL)failOnArchiveMiss
                         error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    self = [super init];
    if (!self) return nil;

    if (!device || !device->_dev || !desc) {
        if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: invalid device or descriptor", 350);
        return nil;
    }
    desc = [desc copy];

    const NSUInteger rawSamples = desc.rasterSampleCount ? desc.rasterSampleCount : 1u;
    if (rawSamples != 1u && rawSamples != 2u && rawSamples != 4u && rawSamples != 8u) {
        if (err) {
            *err = ninpia_mtl_make_error(
                [NSString stringWithFormat:@"Mesh render pipeline: unsupported rasterSampleCount=%lu",
                                           static_cast<unsigned long>(rawSamples)],
                351);
        }
        return nil;
    }

    if (!desc.meshFunction) {
        if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: missing meshFunction", 352);
        return nil;
    }
    NinpiaMTLFunction *meshFn = ninpia_resolve_gl_function(device, desc.meshFunction, err);
    if (!meshFn || !meshFn->_library || !meshFn->_library->_mtlbData || !meshFn->_name) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: invalid meshFunction", 352);
        return nil;
    }

    NinpiaMTLFunction *objFn = nil;
    if (desc.objectFunction) {
        objFn = ninpia_resolve_gl_function(device, desc.objectFunction, err);
        if (!objFn || !objFn->_library || !objFn->_library->_mtlbData || !objFn->_name) {
            if (err && !*err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: invalid objectFunction", 353);
            return nil;
        }
    }

    const bool useNullPs = (desc.fragmentFunction == nil);
    NinpiaMTLFunction *psFn = useNullPs ? nil : ninpia_resolve_gl_function(device, desc.fragmentFunction, err);
    if (!useNullPs && (!psFn || !psFn->_library || !psFn->_library->_mtlbData || !psFn->_name)) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: invalid fragmentFunction", 354);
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
                (ninpia_blend_factor_is_src1(att.sourceRGBBlendFactor) ||
                 ninpia_blend_factor_is_src1(att.destinationRGBBlendFactor) ||
                 ninpia_blend_factor_is_src1(att.sourceAlphaBlendFactor) ||
                 ninpia_blend_factor_is_src1(att.destinationAlphaBlendFactor))) {
                dualSrcBlend = true;
            }
            if (!ninpia_map_blend_factor(att.sourceRGBBlendFactor, &blends[i].src_rgb) ||
                !ninpia_map_blend_factor(att.destinationRGBBlendFactor, &blends[i].dst_rgb) ||
                !ninpia_map_blend_op(att.rgbBlendOperation, &blends[i].op_rgb) ||
                !ninpia_map_blend_factor(att.sourceAlphaBlendFactor, &blends[i].src_a) ||
                !ninpia_map_blend_factor(att.destinationAlphaBlendFactor, &blends[i].dst_a) ||
                !ninpia_map_blend_op(att.alphaBlendOperation, &blends[i].op_a)) {
                if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: unsupported blend state", 355);
                return nil;
            }
        }
        if (fmt != MTLPixelFormatInvalid) {
            bool rend = false;
            if (!ninpia_mtl_format_info(fmt, nullptr, nullptr, nullptr, &rend) || !rend) {
                if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: unsupported color attachment format", 356);
                return nil;
            }
            mrtColFmts[i] = ninpia_spi_col_fmt_for_pixel_format(fmt);
            numColorAttachments = static_cast<uint32_t>(i + 1u);
        }
    }
    if (dualSrcBlend && numColorAttachments >= 1u) {
        mrtColFmts[1] = mrtColFmts[0];
    }

    if (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid) {
        ninpia_ds_format_t dFmt = NINPIA_DS_FMT_INVALID;
        if (!ninpia_mtl_is_depth_stencil_format(desc.depthAttachmentPixelFormat, &dFmt) ||
            dFmt == NINPIA_DS_FMT_S8_UINT) {
            if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: unsupported depthAttachmentPixelFormat", 357);
            return nil;
        }
    }
    if (desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) {
        ninpia_ds_format_t sFmt = NINPIA_DS_FMT_INVALID;
        if (!ninpia_mtl_is_depth_stencil_format(desc.stencilAttachmentPixelFormat, &sFmt) ||
            (sFmt != NINPIA_DS_FMT_S8_UINT && sFmt != NINPIA_DS_FMT_D32_FLOAT_S8_UINT &&
             sFmt != NINPIA_DS_FMT_D24_UNORM_S8_UINT)) {
            if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: unsupported stencilAttachmentPixelFormat", 358);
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
    if (@available(macOS 14.0, *)) {
        if ([desc respondsToSelector:@selector(supportIndirectCommandBuffers)]) {
            _supportIndirectCommandBuffers = desc.supportIndirectCommandBuffers ? YES : NO;
        }
    }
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
    if ([desc respondsToSelector:@selector(binaryArchives)]) {
        _binaryArchives = ninpia_filter_binary_archives(desc.binaryArchives);
    }

    /* Extract optional linked functions / preloaded libraries if present on macOS 14+ SDK. */
    if ([desc respondsToSelector:@selector(objectLinkedFunctions)]) {
        id lf = [desc performSelector:@selector(objectLinkedFunctions)];
        _objLinkedFns = ninpia_extract_linked_fns(static_cast<MTLLinkedFunctions *>(lf));
    }
    if ([desc respondsToSelector:@selector(meshLinkedFunctions)]) {
        id lf = [desc performSelector:@selector(meshLinkedFunctions)];
        _vsLinkedFns = ninpia_extract_linked_fns(static_cast<MTLLinkedFunctions *>(lf));
    }
    NSArray<NinpiaMTLFunction *> *psLinkedFns = nil;
    if ([desc respondsToSelector:@selector(fragmentLinkedFunctions)]) {
        id lf = [desc performSelector:@selector(fragmentLinkedFunctions)];
        psLinkedFns = ninpia_extract_linked_fns(static_cast<MTLLinkedFunctions *>(lf));
    }

    /* 1. Compile optional Object shader (primary WG = 32x1x1). */
    if (_objFn) {
        _objPrimaryWG[0] = 32u;
        _objPrimaryWG[1] = 1u;
        _objPrimaryWG[2] = 1u;
        if (!ninpia_compile_object_variant(device, _objFn, _objLinkedFns, _objExtraMtlbs,
                                        _binaryArchives, nil, failOnArchiveMiss,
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
        if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: invalid mesh library payload", 359);
        return nil;
    }

    std::vector<ninpia_func_const_t> msConsts;
    ninpia_collect_func_consts(meshFn, msConsts);
    NinpiaLinkedFuncPack msLinkPack;
    msLinkPack.populate(_vsLinkedFns);

    ninpia_mesh_compile_opts_t msOpts{};
    msOpts.workgroup_size[0] = _meshPrimaryWG[0];
    msOpts.workgroup_size[1] = _meshPrimaryWG[1];
    msOpts.workgroup_size[2] = _meshPrimaryWG[2];
    msOpts.func_consts = msConsts.empty() ? nullptr : msConsts.data();
    msOpts.num_func_consts = static_cast<uint32_t>(msConsts.size());
    msOpts.linked_funcs = msLinkPack.ptrs.empty() ? nullptr : msLinkPack.ptrs.data();
    msOpts.num_linked_funcs = static_cast<uint32_t>(msLinkPack.ptrs.size());
    msOpts.capture_disasm = false;
    msOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
    if (_binaryArchives && _binaryArchives.count > 0u) {
        msOpts.archive_lookup = ninpia_archive_lookup_cb;
        msOpts.archive_lookup_ctx = (__bridge void *)_binaryArchives;
    }
    msOpts.fail_on_archive_miss = failOnArchiveMiss ? true : false;
    msOpts.mtlb_sha256 = [meshFn->_library ninpiaMtlbSha256];

    int rc = ninpia_compile_metallib_mesh(msBytes, msLen, msName, &msOpts, &_vs);
    if (rc != 0 || !_vs.code || _vs.code_dw == 0u) {
        if (err) {
            NSString *msg = (_vs.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_vs.error_msg]
                                : [NSString stringWithFormat:@"Mesh shader compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 360);
        }
        return nil;
    }

    /* Payload size: descriptor override > max(object payload_size, mesh payload_size). */
    const NSUInteger inferredPayload = std::max<NSUInteger>(_obj.payload_size, _vs.payload_size);
    const NSUInteger reqPayload = desc.payloadMemoryLength ? desc.payloadMemoryLength : inferredPayload;
    if (reqPayload > 32768u) {
        if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: payloadMemoryLength exceeds 32 KiB limit", 360);
        return nil;
    }
    _payloadMemoryLength = reqPayload;

    /* 3. Compile Fragment shader (passing vs_param_prim_mask for GFX11 PRIM_ATTR=1). */
    if (useNullPs) {
        rc = ninpia_compile_builtin_null_ps(false, &_ps);
    } else {
        const uint8_t *psBytes = static_cast<const uint8_t *>(psFn->_library->_mtlbData.bytes);
        const size_t psLen = psFn->_library->_mtlbData.length;
        const char *psName = psFn->_name.UTF8String;
        if (!psBytes || psLen == 0u || !psName) {
            if (err) *err = ninpia_mtl_make_error(@"Mesh render pipeline: invalid PS library payload", 361);
            return nil;
        }
        std::vector<ninpia_func_const_t> psConsts;
        ninpia_collect_func_consts(psFn, psConsts);
        NinpiaLinkedFuncPack psLinkPack;
        psLinkPack.populate(psLinkedFns);

        ninpia_ps_compile_opts_t psOpts{};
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
        if (_binaryArchives && _binaryArchives.count > 0u) {
            psOpts.archive_lookup = ninpia_archive_lookup_cb;
            psOpts.archive_lookup_ctx = (__bridge void *)_binaryArchives;
        }
        psOpts.fail_on_archive_miss = failOnArchiveMiss ? true : false;
        psOpts.mtlb_sha256 = [psFn->_library ninpiaMtlbSha256];

        rc = ninpia_compile_metallib_fragment_v6(psBytes, psLen, psName, &psOpts, &_ps);
    }
    if (rc != 0 || !_ps.code || _ps.code_dw == 0u) {
        if (err) {
            NSString *msg = (_ps.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:_ps.error_msg]
                                : [NSString stringWithFormat:@"Mesh pipeline PS compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 362);
        }
        return nil;
    }

    if (!ninpia_alloc_isa_for_device(device, _vs.code, _vs.code_dw,
                                  @"Mesh pipeline MS", 363, 364,
                                  &_vsAlloc, &_vsTimeoutGen, err)) {
        return nil;
    }
    if (!ninpia_alloc_isa_for_device(device, _ps.code, _ps.code_dw,
                                  @"Mesh pipeline PS", 363, 365,
                                  &_psAlloc, &_psTimeoutGen, err)) {
        return nil;
    }

    _gpuHandle = [_device ninpiaRegisterGpuHandleForObject:self];
    return self;
}

- (BOOL)ninpiaMeshVariantForWGX:(uint32_t)wgx
                           y:(uint32_t)wgy
                           z:(uint32_t)wgz
                       outMs:(const ninpia_compiled_vs_t **)outMs
                       outVa:(uint64_t *)outVa
                       error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    if (!outMs || !outVa || !_isMeshPipeline ||
        wgx == 0u || wgy == 0u || wgz == 0u ||
        wgx > 256u || wgy > 256u || wgz > 256u) {
        if (err) *err = ninpia_mtl_make_error(@"Invalid mesh threadgroup dimensions", 366);
        return NO;
    }
    const uint64_t prod = static_cast<uint64_t>(wgx) * wgy * wgz;
    if (prod == 0u || prod > 256u) {
        if (err) *err = ninpia_mtl_make_error(@"Mesh threadgroup size exceeds GFX11 limit (256)", 367);
        return NO;
    }
    if (wgx == _meshPrimaryWG[0] && wgy == _meshPrimaryWG[1] && wgz == _meshPrimaryWG[2]) {
        *outMs = &_vs;
        *outVa = _vsAlloc.gpu_va;
        return YES;
    }
    const uint64_t wgKey =
        (static_cast<uint64_t>(wgx) << 32) | (static_cast<uint64_t>(wgy) << 16) | static_cast<uint64_t>(wgz);
    for (uint32_t ci = 0u; ci < 4u; ++ci) {
        if (_meshWgCacheKey[ci].load(std::memory_order_acquire) == wgKey) {
            *outMs = _meshWgCacheMs[ci];
            *outVa = _meshWgCacheVa[ci];
            return YES;
        }
    }
    NSString *key = [NSString stringWithFormat:@"%u,%u,%u", wgx, wgy, wgz];
    @synchronized(self) {
        NinpiaVsTopologyVariant *hit = _meshWgVariants[key];
        if (hit) {
            *outMs = &hit->_vs;
            *outVa = hit->_vsAlloc.gpu_va;
            return YES;
        }
        if (!_device || !_device->_dev || !_meshFn || !_meshFn->_library ||
            !_meshFn->_library->_mtlbData || !_meshFn->_name) {
            if (err) *err = ninpia_mtl_make_error(@"Mesh variant: missing source function", 368);
            return NO;
        }
        NinpiaVsTopologyVariant *var = [[NinpiaVsTopologyVariant alloc] init];
        var->_device = _device;

        std::vector<ninpia_func_const_t> msConsts;
        ninpia_collect_func_consts(_meshFn, msConsts);
        NinpiaLinkedFuncPack msLinkPack;
        msLinkPack.populate(_vsLinkedFns);

        ninpia_mesh_compile_opts_t msOpts{};
        msOpts.workgroup_size[0] = wgx;
        msOpts.workgroup_size[1] = wgy;
        msOpts.workgroup_size[2] = wgz;
        msOpts.func_consts = msConsts.empty() ? nullptr : msConsts.data();
        msOpts.num_func_consts = static_cast<uint32_t>(msConsts.size());
        msOpts.linked_funcs = msLinkPack.ptrs.empty() ? nullptr : msLinkPack.ptrs.data();
        msOpts.num_linked_funcs = static_cast<uint32_t>(msLinkPack.ptrs.size());
        msOpts.capture_disasm = false;
        msOpts.cache_dir = _device->_cacheDir ? _device->_cacheDir.UTF8String : nullptr;
        if (_binaryArchives && _binaryArchives.count > 0u) {
            msOpts.archive_lookup = ninpia_archive_lookup_cb;
            msOpts.archive_lookup_ctx = (__bridge void *)_binaryArchives;
        }
        msOpts.mtlb_sha256 = [_meshFn->_library ninpiaMtlbSha256];

        const uint8_t *msBytes = static_cast<const uint8_t *>(_meshFn->_library->_mtlbData.bytes);
        const size_t msLen = _meshFn->_library->_mtlbData.length;
        const int rc = ninpia_compile_metallib_mesh(msBytes, msLen, _meshFn->_name.UTF8String,
                                                 &msOpts, &var->_vs);
        if (rc != 0 || !var->_vs.code || var->_vs.code_dw == 0u) {
            if (err) {
                NSString *msg = (var->_vs.error_msg[0] != '\0')
                                    ? [NSString stringWithUTF8String:var->_vs.error_msg]
                                    : [NSString stringWithFormat:@"Mesh WG variant compile failed (rc=%d)", rc];
                *err = ninpia_mtl_make_error(msg, 369);
            }
            return NO;
        }
        const uint32_t nexp = _vs.num_param_exports;
        if (var->_vs.num_param_exports != nexp ||
            var->_vs.param_prim_mask != _vs.param_prim_mask ||
            nexp > NINPIA_GFX_MAX_VARYINGS ||
            (nexp > 0u &&
             memcmp(var->_vs.param_slots, _vs.param_slots,
                    static_cast<size_t>(nexp) * sizeof(uint32_t)) != 0)) {
            if (err) *err = ninpia_mtl_make_error(@"Mesh WG variant param_slots mismatch", 370);
            return NO;
        }
        if (!ninpia_alloc_isa_for_device(_device, var->_vs.code, var->_vs.code_dw,
                                      @"Mesh WG variant", 371, 372,
                                      &var->_vsAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }
        _meshWgVariants[key] = var;
        for (uint32_t ci = 0u; ci < 4u; ++ci) {
            if (_meshWgCacheKey[ci].load(std::memory_order_relaxed) == 0ull) {
                _meshWgCacheMs[ci] = &var->_vs;
                _meshWgCacheVa[ci] = var->_vsAlloc.gpu_va;
                _meshWgCacheKey[ci].store(wgKey, std::memory_order_release);
                break;
            }
        }
        *outMs = &var->_vs;
        *outVa = var->_vsAlloc.gpu_va;
        return YES;
    }
}

- (BOOL)ninpiaObjVariantForWGX:(uint32_t)wgx
                          y:(uint32_t)wgy
                          z:(uint32_t)wgz
                     outObj:(const ninpia_compiled_shader_t **)outObj
                      outVa:(uint64_t *)outVa
                      error:(NSError *__autoreleasing *)err
{
    if (err) *err = nil;
    if (!outObj || !outVa || !_objFn ||
        wgx == 0u || wgy == 0u || wgz == 0u ||
        wgx > 1024u || wgy > 1024u || wgz > 1024u ||
        static_cast<uint64_t>(wgx) * wgy * wgz > 1024u) {
        if (err) *err = ninpia_mtl_make_error(@"Invalid object threadgroup dimensions", 373);
        return NO;
    }
    if (wgx == _objPrimaryWG[0] && wgy == _objPrimaryWG[1] && wgz == _objPrimaryWG[2]) {
        *outObj = &_obj;
        *outVa = _objAlloc.gpu_va;
        return YES;
    }
    const uint64_t wgKey =
        (static_cast<uint64_t>(wgx) << 32) | (static_cast<uint64_t>(wgy) << 16) | static_cast<uint64_t>(wgz);
    for (uint32_t ci = 0u; ci < 4u; ++ci) {
        if (_objWgCacheKey[ci].load(std::memory_order_acquire) == wgKey) {
            *outObj = _objWgCacheSh[ci];
            *outVa = _objWgCacheVa[ci];
            return YES;
        }
    }
    NSString *key = [NSString stringWithFormat:@"%u,%u,%u", wgx, wgy, wgz];
    @synchronized(self) {
        NinpiaComputeWGVariant *hit = _objWgVariants[key];
        if (hit) {
            *outObj = &hit->_compiled;
            *outVa = hit->_isaAlloc.gpu_va;
            return YES;
        }
        NinpiaComputeWGVariant *var = [[NinpiaComputeWGVariant alloc] init];
        var->_device = _device;
        if (!ninpia_compile_object_variant(_device, _objFn, _objLinkedFns, _objExtraMtlbs,
                                        _binaryArchives, nil, NO,
                                        wgx, wgy, wgz,
                                        &var->_compiled, &var->_isaAlloc, &var->_isaTimeoutGen, err)) {
            return NO;
        }
        _objWgVariants[key] = var;
        for (uint32_t ci = 0u; ci < 4u; ++ci) {
            if (_objWgCacheKey[ci].load(std::memory_order_relaxed) == 0ull) {
                _objWgCacheSh[ci] = &var->_compiled;
                _objWgCacheVa[ci] = var->_isaAlloc.gpu_va;
                _objWgCacheKey[ci].store(wgKey, std::memory_order_release);
                break;
            }
        }
        *outObj = &var->_compiled;
        *outVa = var->_isaAlloc.gpu_va;
        return YES;
    }
}

- (void)dealloc
{
    if (_device && _gpuHandle != 0ull) {
        [_device ninpiaUnregisterGpuHandle:_gpuHandle];
        _gpuHandle = 0ull;
    }
    [_vsVariants removeAllObjects];
    _vsVariants = nil;
    [_objWgVariants removeAllObjects];
    _objWgVariants = nil;
    [_meshWgVariants removeAllObjects];
    _meshWgVariants = nil;
    ninpia_free_isa_for_device(_device, &_objAlloc, _objTimeoutGen);
    ninpia_free_isa_for_device(_device, &_vsAlloc, _vsTimeoutGen);
    ninpia_free_isa_for_device(_device, &_psAlloc, _psTimeoutGen);
    ninpia_compiled_shader_free(&_obj);
    ninpia_compiled_vs_free(&_vs);
    ninpia_compiled_ps_free(&_ps);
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
- (BOOL)supportIndirectCommandBuffers { return _supportIndirectCommandBuffers; }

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
            NinpiaVsTopologyVariant *v = _vsVariants[k];
            if (v) total += v->_vsAlloc.size;
        }
        for (NSString *k in _meshWgVariants) {
            NinpiaVsTopologyVariant *v = _meshWgVariants[k];
            if (v) total += v->_vsAlloc.size;
        }
        for (NSString *k in _objWgVariants) {
            NinpiaComputeWGVariant *v = _objWgVariants[k];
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
    NSString *nm = function.name;
    const uint32_t fid = ninpia_rt_fn_name_id(nm ? nm.UTF8String : nullptr);
    return [[NinpiaMTLFunctionHandle alloc] initWithDevice:_device
                                                   name:nm
                                           functionType:function.functionType
                                                  index:fid];
}

- (nullable id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
                                                                                  stage:(MTLRenderStages)stage
{
    (void)stage;
    return [[NinpiaMTLIntersectionFunctionTable alloc] initWithDevice:_device descriptor:descriptor];
}

- (nullable id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor
                                                                        stage:(MTLRenderStages)stage
{
    (void)stage;
    return [[NinpiaMTLVisibleFunctionTable alloc] initWithDevice:_device descriptor:descriptor];
}

@end

/* ==========================================================================
 * M10B: NinpiaMTLBinaryArchive pipeline/function compilation helpers
 * ========================================================================== */
BOOL ninpia_archive_add_compute_pipeline(NinpiaMTLDevice *device,
                                      MTLComputePipelineDescriptor *desc,
                                      NinpiaMTLBinaryArchive *target,
                                      NSError *__autoreleasing *err)
{
    if (err) *err = nil;
    if (!device || !device->_dev || !device->_compiler || !desc || !desc.computeFunction || !target) {
        if (err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"addComputePipelineFunctions: invalid descriptor"}];
        }
        return NO;
    }
    desc = [desc copy];
    NinpiaMTLFunction *resolvedFn = ninpia_resolve_gl_function(device, desc.computeFunction, err);
    if (!resolvedFn || !resolvedFn->_library || !resolvedFn->_library->_mtlbData || !resolvedFn->_name) {
        if (err && !*err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"addComputePipelineFunctions: invalid computeFunction"}];
        }
        return NO;
    }
    NSArray<NinpiaMTLFunction *> *linkedFns = ninpia_extract_linked_fns(desc.linkedFunctions);
    NSMutableArray<NSData *> *extraMtlbs = nil;
    NSArray<NSData *> *preloaded = ninpia_collect_dynlib_mtlbs(desc.preloadedLibraries);
    if (preloaded.count > 0u) extraMtlbs = [preloaded mutableCopy];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSArray<NSData *> *inserted = ninpia_collect_dynlib_mtlbs(desc.insertLibraries);
#pragma clang diagnostic pop
    if (inserted.count > 0u) {
        if (!extraMtlbs) extraMtlbs = [NSMutableArray array];
        for (NSData *d in inserted) {
            bool dup = false;
            for (NSData *ex in extraMtlbs) {
                if (ex == d || (ex.length == d.length && [ex isEqualToData:d])) { dup = true; break; }
            }
            if (!dup) [extraMtlbs addObject:d];
        }
    }
    NSArray<NinpiaMTLBinaryArchive *> *lookupArchives = ninpia_filter_binary_archives(desc.binaryArchives);

    uint32_t preX = 32u, preY = 1u, preZ = 1u;
    uint32_t reqd[3] = {};
    if (ninpia_extract_reqd_workgroup_size(resolvedFn, reqd)) {
        preX = reqd[0]; preY = reqd[1]; preZ = reqd[2];
    }
    ninpia_compute_stage_in_desc_t stageInDesc{};
    bool hasStageIn = false;
    if (!ninpia_build_compute_stage_in_desc(desc.stageInputDescriptor, &stageInDesc, &hasStageIn, err)) {
        return NO;
    }
    ninpia_compiled_shader_t compiled{};
    BOOL ok = ninpia_compile_compute_variant(device, resolvedFn, linkedFns, extraMtlbs,
                                          lookupArchives, target, NO,
                                          hasStageIn ? &stageInDesc : nullptr,
                                          preX, preY, preZ, NO,
                                          &compiled, nullptr, nullptr, err);
    ninpia_compiled_shader_free(&compiled);
    return ok;
}

BOOL ninpia_archive_add_render_pipeline(NinpiaMTLDevice *device,
                                     MTLRenderPipelineDescriptor *desc,
                                     NinpiaMTLBinaryArchive *target,
                                     NSError *__autoreleasing *err)
{
    if (err) *err = nil;
    if (!device || !device->_dev || !desc || !desc.vertexFunction || !target) {
        if (err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"addRenderPipelineFunctions: invalid descriptor"}];
        }
        return NO;
    }
    desc = [desc copy];
    const NSUInteger rawSamples = desc.rasterSampleCount ? desc.rasterSampleCount : 1u;
    if (rawSamples != 1u && rawSamples != 2u && rawSamples != 4u && rawSamples != 8u) {
        if (err) *err = ninpia_mtl_make_error(@"addRenderPipelineFunctions: unsupported rasterSampleCount", 323);
        return NO;
    }
    uint32_t primaryNumVerts = 3u;
    switch (desc.inputPrimitiveTopology) {
    case MTLPrimitiveTopologyClassPoint: primaryNumVerts = 1u; break;
    case MTLPrimitiveTopologyClassLine: primaryNumVerts = 2u; break;
    case MTLPrimitiveTopologyClassTriangle:
    case MTLPrimitiveTopologyClassUnspecified: primaryNumVerts = 3u; break;
    default:
        if (err) *err = ninpia_mtl_make_error(@"addRenderPipelineFunctions: unsupported topology", 324);
        return NO;
    }
    NinpiaMTLFunction *vsFn = ninpia_resolve_gl_function(device, desc.vertexFunction, err);
    if (!vsFn || !vsFn->_library || !vsFn->_library->_mtlbData || !vsFn->_name) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"addRenderPipelineFunctions: invalid vertexFunction", 301);
        return NO;
    }
    const bool useNullPs = (desc.fragmentFunction == nil);
    NinpiaMTLFunction *psFn = useNullPs ? nil : ninpia_resolve_gl_function(device, desc.fragmentFunction, err);
    if (!useNullPs && (!psFn || !psFn->_library || !psFn->_library->_mtlbData || !psFn->_name)) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"addRenderPipelineFunctions: invalid fragmentFunction", 302);
        return NO;
    }

    uint32_t mrtColFmts[8] = {};
    uint32_t numColorAttachments = 0u;
    bool dualSrcBlend = false;
    for (NSUInteger i = 0u; i < 8u; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *att = desc.colorAttachments[i];
        if (!att) continue;
        if (att.blendingEnabled && i == 0u &&
            (ninpia_blend_factor_is_src1(att.sourceRGBBlendFactor) ||
             ninpia_blend_factor_is_src1(att.destinationRGBBlendFactor) ||
             ninpia_blend_factor_is_src1(att.sourceAlphaBlendFactor) ||
             ninpia_blend_factor_is_src1(att.destinationAlphaBlendFactor))) {
            dualSrcBlend = true;
        }
        if (att.pixelFormat != MTLPixelFormatInvalid) {
            mrtColFmts[i] = ninpia_spi_col_fmt_for_pixel_format(att.pixelFormat);
            numColorAttachments = static_cast<uint32_t>(i + 1u);
        }
    }
    if (dualSrcBlend && numColorAttachments >= 1u) {
        mrtColFmts[1] = mrtColFmts[0];
    }

    ninpia_vertex_input_desc_t vtxDesc{};
    bool hasVtxDesc = false;
    if (!ninpia_build_vertex_input_desc(desc.vertexDescriptor, &vtxDesc, &hasVtxDesc, err)) {
        return NO;
    }

    NSArray<NinpiaMTLBinaryArchive *> *lookupArchives = ninpia_filter_binary_archives(desc.binaryArchives);
    NSArray<NSData *> *vsExtraMtlbs = ninpia_collect_dynlib_mtlbs(desc.vertexPreloadedLibraries);
    NSArray<NinpiaMTLFunction *> *vsLinkedFns = ninpia_extract_linked_fns(desc.vertexLinkedFunctions);
    std::vector<ninpia_func_const_t> vsConsts;
    ninpia_collect_func_consts(vsFn, vsConsts);
    std::vector<const uint8_t *> vsExtraPtrs;
    std::vector<size_t> vsExtraLens;
    ninpia_collect_extra_mtlbs(vsExtraMtlbs, vsExtraPtrs, vsExtraLens);
    NinpiaLinkedFuncPack vsLinkPack;
    vsLinkPack.populate(vsLinkedFns);

    ninpia_vs_compile_opts_t vsOpts{};
    vsOpts.vtx_desc = hasVtxDesc ? &vtxDesc : nullptr;
    vsOpts.func_consts = vsConsts.empty() ? nullptr : vsConsts.data();
    vsOpts.num_func_consts = static_cast<uint32_t>(vsConsts.size());
    vsOpts.num_verts_per_prim = primaryNumVerts;
    vsOpts.extra_mtlbs = vsExtraPtrs.empty() ? nullptr : vsExtraPtrs.data();
    vsOpts.extra_mtlb_lens = vsExtraLens.empty() ? nullptr : vsExtraLens.data();
    vsOpts.num_extra_mtlbs = static_cast<uint32_t>(vsExtraPtrs.size());
    vsOpts.linked_funcs = vsLinkPack.ptrs.empty() ? nullptr : vsLinkPack.ptrs.data();
    vsOpts.num_linked_funcs = static_cast<uint32_t>(vsLinkPack.ptrs.size());
    vsOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
    if (lookupArchives && lookupArchives.count > 0u) {
        vsOpts.archive_lookup = ninpia_archive_lookup_cb;
        vsOpts.archive_lookup_ctx = (__bridge void *)lookupArchives;
    }
    vsOpts.archive_store = ninpia_archive_store_cb;
    vsOpts.archive_store_ctx = (__bridge void *)target;
    vsOpts.mtlb_sha256 = [vsFn->_library ninpiaMtlbSha256];

    ninpia_compiled_vs_t vs{};
    int rc = ninpia_compile_metallib_vertex_v5(
        static_cast<const uint8_t *>(vsFn->_library->_mtlbData.bytes),
        vsFn->_library->_mtlbData.length, vsFn->_name.UTF8String, &vsOpts, &vs);
    if (rc != 0 || !vs.code || vs.code_dw == 0u) {
        if (err) {
            NSString *msg = (vs.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:vs.error_msg]
                                : [NSString stringWithFormat:@"Vertex shader compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 305);
        }
        ninpia_compiled_vs_free(&vs);
        return NO;
    }

    if (!useNullPs) {
        NSArray<NSData *> *psExtraMtlbs = ninpia_collect_dynlib_mtlbs(desc.fragmentPreloadedLibraries);
        NSArray<NinpiaMTLFunction *> *psLinkedFns = ninpia_extract_linked_fns(desc.fragmentLinkedFunctions);
        std::vector<ninpia_func_const_t> psConsts;
        ninpia_collect_func_consts(psFn, psConsts);
        std::vector<const uint8_t *> psExtraPtrs;
        std::vector<size_t> psExtraLens;
        ninpia_collect_extra_mtlbs(psExtraMtlbs, psExtraPtrs, psExtraLens);
        NinpiaLinkedFuncPack psLinkPack;
        psLinkPack.populate(psLinkedFns);

        ninpia_ps_compile_opts_t psOpts{};
        psOpts.vs_param_slots = vs.param_slots;
        psOpts.vs_param_names = vs.param_names;
        psOpts.num_vs_params = vs.num_param_exports;
        psOpts.func_consts = psConsts.empty() ? nullptr : psConsts.data();
        psOpts.num_func_consts = static_cast<uint32_t>(psConsts.size());
        psOpts.mrt_col_fmts = mrtColFmts;
        psOpts.sample_count = static_cast<uint32_t>(rawSamples);
        psOpts.extra_mtlbs = psExtraPtrs.empty() ? nullptr : psExtraPtrs.data();
        psOpts.extra_mtlb_lens = psExtraLens.empty() ? nullptr : psExtraLens.data();
        psOpts.num_extra_mtlbs = static_cast<uint32_t>(psExtraPtrs.size());
        psOpts.linked_funcs = psLinkPack.ptrs.empty() ? nullptr : psLinkPack.ptrs.data();
        psOpts.num_linked_funcs = static_cast<uint32_t>(psLinkPack.ptrs.size());
        psOpts.dual_src_blend = dualSrcBlend;
        psOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
        if (lookupArchives && lookupArchives.count > 0u) {
            psOpts.archive_lookup = ninpia_archive_lookup_cb;
            psOpts.archive_lookup_ctx = (__bridge void *)lookupArchives;
        }
        psOpts.archive_store = ninpia_archive_store_cb;
        psOpts.archive_store_ctx = (__bridge void *)target;
        psOpts.mtlb_sha256 = [psFn->_library ninpiaMtlbSha256];

        ninpia_compiled_ps_t ps{};
        rc = ninpia_compile_metallib_fragment_v6(
            static_cast<const uint8_t *>(psFn->_library->_mtlbData.bytes),
            psFn->_library->_mtlbData.length, psFn->_name.UTF8String, &psOpts, &ps);
        const BOOL psOk = (rc == 0 && ps.code && ps.code_dw > 0u);
        if (!psOk && err) {
            NSString *msg = (ps.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:ps.error_msg]
                                : [NSString stringWithFormat:@"Fragment shader compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 307);
        }
        ninpia_compiled_ps_free(&ps);
        ninpia_compiled_vs_free(&vs);
        return psOk;
    }

    ninpia_compiled_vs_free(&vs);
    return YES;
}

BOOL ninpia_archive_add_mesh_pipeline(NinpiaMTLDevice *device,
                                   MTLMeshRenderPipelineDescriptor *desc,
                                   NinpiaMTLBinaryArchive *target,
                                   NSError *__autoreleasing *err)
{
    if (err) *err = nil;
    if (!device || !device->_dev || !desc || !desc.meshFunction || !target) {
        if (err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"addMeshRenderPipelineFunctions: invalid descriptor"}];
        }
        return NO;
    }
    desc = [desc copy];
    const NSUInteger rawSamples = desc.rasterSampleCount ? desc.rasterSampleCount : 1u;
    NinpiaMTLFunction *meshFn = ninpia_resolve_gl_function(device, desc.meshFunction, err);
    if (!meshFn || !meshFn->_library || !meshFn->_library->_mtlbData || !meshFn->_name) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"addMeshRenderPipelineFunctions: invalid meshFunction", 352);
        return NO;
    }
    NinpiaMTLFunction *objFn = desc.objectFunction ? ninpia_resolve_gl_function(device, desc.objectFunction, err) : nil;
    if (desc.objectFunction && (!objFn || !objFn->_library || !objFn->_library->_mtlbData || !objFn->_name)) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"addMeshRenderPipelineFunctions: invalid objectFunction", 353);
        return NO;
    }
    const bool useNullPs = (desc.fragmentFunction == nil);
    NinpiaMTLFunction *psFn = useNullPs ? nil : ninpia_resolve_gl_function(device, desc.fragmentFunction, err);
    if (!useNullPs && (!psFn || !psFn->_library || !psFn->_library->_mtlbData || !psFn->_name)) {
        if (err && !*err) *err = ninpia_mtl_make_error(@"addMeshRenderPipelineFunctions: invalid fragmentFunction", 354);
        return NO;
    }

    uint32_t mrtColFmts[8] = {};
    uint32_t numColorAttachments = 0u;
    bool dualSrcBlend = false;
    for (NSUInteger i = 0u; i < 8u; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *att = desc.colorAttachments[i];
        if (!att) continue;
        if (att.blendingEnabled && i == 0u &&
            (ninpia_blend_factor_is_src1(att.sourceRGBBlendFactor) ||
             ninpia_blend_factor_is_src1(att.destinationRGBBlendFactor) ||
             ninpia_blend_factor_is_src1(att.sourceAlphaBlendFactor) ||
             ninpia_blend_factor_is_src1(att.destinationAlphaBlendFactor))) {
            dualSrcBlend = true;
        }
        if (att.pixelFormat != MTLPixelFormatInvalid) {
            mrtColFmts[i] = ninpia_spi_col_fmt_for_pixel_format(att.pixelFormat);
            numColorAttachments = static_cast<uint32_t>(i + 1u);
        }
    }
    if (dualSrcBlend && numColorAttachments >= 1u) {
        mrtColFmts[1] = mrtColFmts[0];
    }

    NSArray<NinpiaMTLBinaryArchive *> *lookupArchives = nil;
    if ([desc respondsToSelector:@selector(binaryArchives)]) {
        lookupArchives = ninpia_filter_binary_archives(desc.binaryArchives);
    }
    NSArray<NinpiaMTLFunction *> *objLinked = nil;
    NSArray<NinpiaMTLFunction *> *msLinked = nil;
    NSArray<NinpiaMTLFunction *> *psLinked = nil;
    if ([desc respondsToSelector:@selector(objectLinkedFunctions)]) {
        objLinked = ninpia_extract_linked_fns(static_cast<MTLLinkedFunctions *>([desc performSelector:@selector(objectLinkedFunctions)]));
    }
    if ([desc respondsToSelector:@selector(meshLinkedFunctions)]) {
        msLinked = ninpia_extract_linked_fns(static_cast<MTLLinkedFunctions *>([desc performSelector:@selector(meshLinkedFunctions)]));
    }
    if ([desc respondsToSelector:@selector(fragmentLinkedFunctions)]) {
        psLinked = ninpia_extract_linked_fns(static_cast<MTLLinkedFunctions *>([desc performSelector:@selector(fragmentLinkedFunctions)]));
    }

    if (objFn) {
        ninpia_compiled_shader_t obj{};
        BOOL ok = ninpia_compile_object_variant(device, objFn, objLinked, nil,
                                             lookupArchives, target, NO,
                                             32u, 1u, 1u, &obj, nullptr, nullptr, err);
        ninpia_compiled_shader_free(&obj);
        if (!ok) return NO;
    }

    const NSUInteger maxMeshTG = desc.maxTotalThreadsPerMeshThreadgroup
                                     ? std::min<NSUInteger>(desc.maxTotalThreadsPerMeshThreadgroup, 256u)
                                     : 256u;
    const uint32_t initMeshWgX = static_cast<uint32_t>(
        std::min<NSUInteger>(32u, std::max<NSUInteger>(1u, maxMeshTG)));
    std::vector<ninpia_func_const_t> msConsts;
    ninpia_collect_func_consts(meshFn, msConsts);
    NinpiaLinkedFuncPack msLinkPack;
    msLinkPack.populate(msLinked);

    ninpia_mesh_compile_opts_t msOpts{};
    msOpts.workgroup_size[0] = initMeshWgX;
    msOpts.workgroup_size[1] = 1u;
    msOpts.workgroup_size[2] = 1u;
    msOpts.func_consts = msConsts.empty() ? nullptr : msConsts.data();
    msOpts.num_func_consts = static_cast<uint32_t>(msConsts.size());
    msOpts.linked_funcs = msLinkPack.ptrs.empty() ? nullptr : msLinkPack.ptrs.data();
    msOpts.num_linked_funcs = static_cast<uint32_t>(msLinkPack.ptrs.size());
    msOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
    if (lookupArchives && lookupArchives.count > 0u) {
        msOpts.archive_lookup = ninpia_archive_lookup_cb;
        msOpts.archive_lookup_ctx = (__bridge void *)lookupArchives;
    }
    msOpts.archive_store = ninpia_archive_store_cb;
    msOpts.archive_store_ctx = (__bridge void *)target;
    msOpts.mtlb_sha256 = [meshFn->_library ninpiaMtlbSha256];

    ninpia_compiled_vs_t ms{};
    int rc = ninpia_compile_metallib_mesh(
        static_cast<const uint8_t *>(meshFn->_library->_mtlbData.bytes),
        meshFn->_library->_mtlbData.length, meshFn->_name.UTF8String, &msOpts, &ms);
    if (rc != 0 || !ms.code || ms.code_dw == 0u) {
        if (err) {
            NSString *msg = (ms.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:ms.error_msg]
                                : [NSString stringWithFormat:@"Mesh shader compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 360);
        }
        ninpia_compiled_vs_free(&ms);
        return NO;
    }

    if (!useNullPs) {
        std::vector<ninpia_func_const_t> psConsts;
        ninpia_collect_func_consts(psFn, psConsts);
        NinpiaLinkedFuncPack psLinkPack;
        psLinkPack.populate(psLinked);

        ninpia_ps_compile_opts_t psOpts{};
        psOpts.vs_param_slots = ms.param_slots;
        psOpts.vs_param_names = ms.param_names;
        psOpts.num_vs_params = ms.num_param_exports;
        psOpts.vs_param_prim_mask = ms.param_prim_mask;
        psOpts.func_consts = psConsts.empty() ? nullptr : psConsts.data();
        psOpts.num_func_consts = static_cast<uint32_t>(psConsts.size());
        psOpts.mrt_col_fmts = mrtColFmts;
        psOpts.sample_count = static_cast<uint32_t>(rawSamples);
        psOpts.linked_funcs = psLinkPack.ptrs.empty() ? nullptr : psLinkPack.ptrs.data();
        psOpts.num_linked_funcs = static_cast<uint32_t>(psLinkPack.ptrs.size());
        psOpts.dual_src_blend = dualSrcBlend;
        psOpts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
        if (lookupArchives && lookupArchives.count > 0u) {
            psOpts.archive_lookup = ninpia_archive_lookup_cb;
            psOpts.archive_lookup_ctx = (__bridge void *)lookupArchives;
        }
        psOpts.archive_store = ninpia_archive_store_cb;
        psOpts.archive_store_ctx = (__bridge void *)target;
        psOpts.mtlb_sha256 = [psFn->_library ninpiaMtlbSha256];

        ninpia_compiled_ps_t ps{};
        rc = ninpia_compile_metallib_fragment_v6(
            static_cast<const uint8_t *>(psFn->_library->_mtlbData.bytes),
            psFn->_library->_mtlbData.length, psFn->_name.UTF8String, &psOpts, &ps);
        const BOOL psOk = (rc == 0 && ps.code && ps.code_dw > 0u);
        if (!psOk && err) {
            NSString *msg = (ps.error_msg[0] != '\0')
                                ? [NSString stringWithUTF8String:ps.error_msg]
                                : [NSString stringWithFormat:@"Mesh pipeline PS compile failed (rc=%d)", rc];
            *err = ninpia_mtl_make_error(msg, 362);
        }
        ninpia_compiled_ps_free(&ps);
        ninpia_compiled_vs_free(&ms);
        return psOk;
    }

    ninpia_compiled_vs_free(&ms);
    return YES;
}

BOOL ninpia_archive_add_function(NinpiaMTLDevice *device,
                              MTLFunctionDescriptor *desc,
                              id<MTLLibrary> library,
                              NinpiaMTLBinaryArchive *target,
                              NSError *__autoreleasing *err)
{
    if (err) *err = nil;
    if (!device || !device->_dev || !desc || !library || !target) {
        if (err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"addFunctionWithDescriptor: invalid arguments"}];
        }
        return NO;
    }
    id<MTLFunction> fn = [library newFunctionWithDescriptor:desc error:err];
    if (!fn) {
        return NO;
    }
    NinpiaMTLFunction *pfn = ninpia_resolve_gl_function(device, fn, err);
    if (!pfn || !pfn->_library || !pfn->_library->_mtlbData || !pfn->_name) {
        if (err && !*err) {
            *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                       code:MTLBinaryArchiveErrorCompilationFailure
                                   userInfo:@{NSLocalizedDescriptionKey: @"addFunctionWithDescriptor: invalid function"}];
        }
        return NO;
    }
    NSArray<NinpiaMTLBinaryArchive *> *lookupArchives = nil;
    if ([desc respondsToSelector:@selector(binaryArchives)]) {
        lookupArchives = ninpia_filter_binary_archives(desc.binaryArchives);
    }

    switch (pfn->_functionType) {
    case MTLFunctionTypeKernel: {
        uint32_t preX = 32u, preY = 1u, preZ = 1u;
        uint32_t reqd[3] = {};
        if (ninpia_extract_reqd_workgroup_size(pfn, reqd)) {
            preX = reqd[0]; preY = reqd[1]; preZ = reqd[2];
        }
        ninpia_compiled_shader_t sh{};
        BOOL ok = ninpia_compile_compute_variant(device, pfn, nil, nil,
                                              lookupArchives, target, NO,
                                              nullptr,
                                              preX, preY, preZ, NO,
                                              &sh, nullptr, nullptr, err);
        ninpia_compiled_shader_free(&sh);
        return ok;
    }
    case MTLFunctionTypeObject: {
        ninpia_compiled_shader_t sh{};
        BOOL ok = ninpia_compile_object_variant(device, pfn, nil, nil,
                                             lookupArchives, target, NO,
                                             32u, 1u, 1u, &sh, nullptr, nullptr, err);
        ninpia_compiled_shader_free(&sh);
        return ok;
    }
    case MTLFunctionTypeMesh: {
        std::vector<ninpia_func_const_t> consts;
        ninpia_collect_func_consts(pfn, consts);
        ninpia_mesh_compile_opts_t opts{};
        opts.workgroup_size[0] = 32u;
        opts.workgroup_size[1] = 1u;
        opts.workgroup_size[2] = 1u;
        opts.func_consts = consts.empty() ? nullptr : consts.data();
        opts.num_func_consts = static_cast<uint32_t>(consts.size());
        opts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
        if (lookupArchives && lookupArchives.count > 0u) {
            opts.archive_lookup = ninpia_archive_lookup_cb;
            opts.archive_lookup_ctx = (__bridge void *)lookupArchives;
        }
        opts.archive_store = ninpia_archive_store_cb;
        opts.archive_store_ctx = (__bridge void *)target;
        opts.mtlb_sha256 = [pfn->_library ninpiaMtlbSha256];
        ninpia_compiled_vs_t ms{};
        const int rc = ninpia_compile_metallib_mesh(
            static_cast<const uint8_t *>(pfn->_library->_mtlbData.bytes),
            pfn->_library->_mtlbData.length, pfn->_name.UTF8String, &opts, &ms);
        const BOOL ok = (rc == 0 && ms.code && ms.code_dw > 0u);
        if (!ok && err) *err = ninpia_mtl_make_error(@"addFunctionWithDescriptor: mesh compile failed", 360);
        ninpia_compiled_vs_free(&ms);
        return ok;
    }
    case MTLFunctionTypeVertex: {
        std::vector<ninpia_func_const_t> consts;
        ninpia_collect_func_consts(pfn, consts);
        ninpia_vs_compile_opts_t opts{};
        opts.func_consts = consts.empty() ? nullptr : consts.data();
        opts.num_func_consts = static_cast<uint32_t>(consts.size());
        opts.num_verts_per_prim = 3u;
        opts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
        if (lookupArchives && lookupArchives.count > 0u) {
            opts.archive_lookup = ninpia_archive_lookup_cb;
            opts.archive_lookup_ctx = (__bridge void *)lookupArchives;
        }
        opts.archive_store = ninpia_archive_store_cb;
        opts.archive_store_ctx = (__bridge void *)target;
        opts.mtlb_sha256 = [pfn->_library ninpiaMtlbSha256];
        ninpia_compiled_vs_t vs{};
        const int rc = ninpia_compile_metallib_vertex_v5(
            static_cast<const uint8_t *>(pfn->_library->_mtlbData.bytes),
            pfn->_library->_mtlbData.length, pfn->_name.UTF8String, &opts, &vs);
        const BOOL ok = (rc == 0 && vs.code && vs.code_dw > 0u);
        if (!ok && err) *err = ninpia_mtl_make_error(@"addFunctionWithDescriptor: vertex compile failed", 305);
        ninpia_compiled_vs_free(&vs);
        return ok;
    }
    case MTLFunctionTypeFragment: {
        std::vector<ninpia_func_const_t> consts;
        ninpia_collect_func_consts(pfn, consts);
        ninpia_ps_compile_opts_t opts{};
        opts.func_consts = consts.empty() ? nullptr : consts.data();
        opts.num_func_consts = static_cast<uint32_t>(consts.size());
        opts.sample_count = 1u;
        opts.cache_dir = device->_cacheDir ? device->_cacheDir.UTF8String : nullptr;
        if (lookupArchives && lookupArchives.count > 0u) {
            opts.archive_lookup = ninpia_archive_lookup_cb;
            opts.archive_lookup_ctx = (__bridge void *)lookupArchives;
        }
        opts.archive_store = ninpia_archive_store_cb;
        opts.archive_store_ctx = (__bridge void *)target;
        opts.mtlb_sha256 = [pfn->_library ninpiaMtlbSha256];
        ninpia_compiled_ps_t ps{};
        const int rc = ninpia_compile_metallib_fragment_v6(
            static_cast<const uint8_t *>(pfn->_library->_mtlbData.bytes),
            pfn->_library->_mtlbData.length, pfn->_name.UTF8String, &opts, &ps);
        const BOOL ok = (rc == 0 && ps.code && ps.code_dw > 0u);
        if (!ok && err) *err = ninpia_mtl_make_error(@"addFunctionWithDescriptor: fragment compile failed", 307);
        ninpia_compiled_ps_free(&ps);
        return ok;
    }
    case MTLFunctionTypeVisible:
    case MTLFunctionTypeIntersection:
    default:
        /* Visible/intersection functions are inlined into caller pipelines during specialization. */
        return YES;
    }
}

#pragma clang diagnostic pop
