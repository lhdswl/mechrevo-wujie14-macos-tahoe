/*
 * ninpia_rt_abi.h — RDNA3 (GFX11.0.3) Hardware Ray Tracing BVH4 binary ABI &
 *                GPU Compute LBVH/BVH4 builder parameter contracts.
 *
 * Node layouts match AMD GFX11 `image_bvh64_intersect_ray` (32-bit float AABB
 * BOX32 internal nodes, 64-byte triangle leaf nodes, 128-byte instance nodes,
 * 64-byte procedural AABB leaf nodes).
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO LLVM.
 */
#ifndef NINPIA_METAL_PHX_RT_ABI_H
#define NINPIA_METAL_PHX_RT_ABI_H

#include <stdint.h>

#ifdef __cplusplus
#define NINPIA_RT_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define NINPIA_RT_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define NINPIA_BVH_MAGIC               0x50485842u /* 'PHXB' */
#define NINPIA_BVH_HEADER_BYTES        128u
#define NINPIA_BVH_BOX32_BYTES         128u
#define NINPIA_BVH_TRI_BYTES           64u
#define NINPIA_BVH_AABB_BYTES          64u
#define NINPIA_BVH_INST_BYTES          128u

/* Hardware 3-bit node type tags for GFX11 image_bvh64_intersect_ray */
#define NINPIA_BVH_NODE_TRIANGLE       0u
#define NINPIA_BVH_NODE_BOX16          4u
#define NINPIA_BVH_NODE_BOX32          5u
#define NINPIA_BVH_NODE_INSTANCE       6u
#define NINPIA_BVH_NODE_AABB           7u
#define NINPIA_BVH_ROOT_NODE           NINPIA_BVH_NODE_BOX32
#define NINPIA_BVH_INVALID_NODE        0xFFFFFFFFu

#define NINPIA_BVH_TYPE_BLAS           0u
#define NINPIA_BVH_TYPE_TLAS           1u

#define NINPIA_BVH_GEOM_FLAG_OPAQUE    (1u << 31)

/* Instance option flags (matching MTLAccelerationStructureInstanceOptions) */
#define NINPIA_RT_INST_OPT_DISABLE_CULL  (1u << 0)
#define NINPIA_RT_INST_OPT_CCW_FRONT     (1u << 1)
#define NINPIA_RT_INST_OPT_OPAQUE        (1u << 2)
#define NINPIA_RT_INST_OPT_NON_OPAQUE    (1u << 3)

/* M10B: Intersection Function Table (IFT) GPU memory layout:
 *   +0..+15:    uint32_t function_count, uint32_t pad[3]
 *   +16..+271:  uint64_t buf_vas[32]   (setBuffer:offset:atIndex:)
 *   +272..+527: uint64_t buf_sizes[32]
 *   +528..:     uint32_t entries[function_count] (0=none, 0xFFFFFFFF=opaque tri, else FNV-1a ID) */
#define NINPIA_IFT_MAX_BUFFERS           32u
#define NINPIA_IFT_BUF_VA_OFFSET         16u
#define NINPIA_IFT_BUF_SIZE_OFFSET       272u
#define NINPIA_IFT_ENTRIES_OFFSET        528u
#define NINPIA_IFT_ENTRY_NONE            0u
#define NINPIA_IFT_ENTRY_OPAQUE_TRI      0xFFFFFFFFu

/* Globally deterministic FNV-1a 32-bit handle ID for intersection/visible functions
 * so shared IFTs match across any PSO regardless of linkedFunctions order. */
static inline uint32_t ninpia_rt_fn_name_id(const char *name) {
    if (!name || name[0] == '\0') return NINPIA_IFT_ENTRY_NONE;
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        h ^= (uint32_t)(*p);
        h *= 16777619u;
    }
    if (h == NINPIA_IFT_ENTRY_NONE) h = 1u;
    if (h == NINPIA_IFT_ENTRY_OPAQUE_TRI) h = 0xFFFFFFFEu;
    return h;
}

/* Acceleration structure header at offset 0 of AS BO (128 bytes, 128B aligned). */
typedef struct NinpiaAccelStructHeader {
    uint32_t magic;            /* +0:   NINPIA_BVH_MAGIC */
    uint32_t as_type;          /* +4:   NINPIA_BVH_TYPE_BLAS (0) or TLAS (1) */
    uint32_t bvh_offset;       /* +8:   byte offset to root node (always 128) */
    uint32_t root_node_id;     /* +12:  NINPIA_BVH_ROOT_NODE (5) or INVALID (0xFFFFFFFF if empty) */
    uint64_t compacted_size;   /* +16:  exact compacted byte size */
    uint32_t leaf_count;       /* +24:  total leaves (triangles / AABBs / instances) */
    uint32_t box_count;        /* +28:  total internal BOX32 nodes */
    uint32_t leaf_offset;      /* +32:  byte offset from bvh_offset to leaf array */
    uint32_t leaf_stride;      /* +36:  64 (tri/aabb) or 128 (inst) */
    float    root_aabb[6];     /* +40:  min.xyz, max.xyz */
    uint32_t pad[16];          /* +64..+127 */
} NinpiaAccelStructHeader;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaAccelStructHeader) == 128u, "NinpiaAccelStructHeader must be 128B");

/* GFX11 hardware 64-byte triangle leaf node (type = 0). */
typedef struct NinpiaBvhTriangleNode {
    float    v0[3];                 /* +0..+11 */
    float    v1[3];                 /* +12..+23 */
    float    v2[3];                 /* +24..+35 */
    uint32_t reserved[3];           /* +36..+47 */
    uint32_t primitive_id;          /* +48 */
    uint32_t geometry_id_and_flags; /* +52: [27:0]=geom_id, [31]=opaque */
    uint32_t ift_offset;            /* +56 */
    uint32_t id;                    /* +60: GFX11 barycentrics_control (9 = I:v1, J:v2) */
} NinpiaBvhTriangleNode;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaBvhTriangleNode) == 64u, "NinpiaBvhTriangleNode must be 64B");

/* GFX11 hardware 128-byte 4-wide FP32 AABB internal node (type = 5). */
typedef struct NinpiaBvhBox32Node {
    uint32_t children[4];      /* +0..+15:  child node_id or NINPIA_BVH_INVALID_NODE */
    float    coords[4][6];     /* +16..+111: child[i] min.xyz, max.xyz (NaN min.x if unused) */
    uint32_t flags;            /* +112 */
    uint32_t reserved[3];      /* +116..+127 */
} NinpiaBvhBox32Node;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaBvhBox32Node) == 128u, "NinpiaBvhBox32Node must be 128B");

/* 128-byte TLAS instance leaf node (type = 6). */
typedef struct NinpiaBvhInstanceNode {
    uint64_t blas_bvh_va_shr3; /* +0:   (blas_gpu_va + blas_bvh_offset) >> 3 */
    uint32_t user_id;          /* +8:   userID (or instance_id for Default desc) */
    uint32_t mask_and_flags;   /* +12:  [7:0]=mask_lo, [15:8]=options, [31:16]=ift_offset */
    float    wto_rows[3][4];   /* +16..+63:  world-to-object 3x4 row-major matrix */
    uint32_t instance_id;      /* +64 */
    uint32_t blas_bvh_offset;  /* +68 */
    uint32_t blas_root_node;   /* +72:  NINPIA_BVH_ROOT_NODE or INVALID if empty BLAS */
    uint32_t full_mask;        /* +76:  full 32-bit visibility mask (Metal 3.2 extended_limits) */
    float    otw_rows[3][4];   /* +80..+127: object-to-world 3x4 row-major matrix */
} NinpiaBvhInstanceNode;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaBvhInstanceNode) == 128u, "NinpiaBvhInstanceNode must be 128B");

/* 64-byte procedural AABB leaf node (type = 7). */
typedef struct NinpiaBvhAabbNode {
    uint32_t primitive_id;          /* +0 */
    uint32_t geometry_id_and_flags; /* +4: [27:0]=geom_id, [31]=opaque */
    uint32_t ift_offset;            /* +8 */
    uint32_t reserved0;             /* +12 */
    float    aabb[6];               /* +16..+39: min.xyz, max.xyz */
    uint32_t reserved1[6];          /* +40..+63 */
} NinpiaBvhAabbNode;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaBvhAabbNode) == 64u, "NinpiaBvhAabbNode must be 64B");

/* 32-byte scratch record for GPU LBVH/BVH4 construction. */
typedef struct NinpiaBvhBuildPrim {
    float    aabb[6];    /* min.xyz, max.xyz */
    uint32_t morton;     /* 30-bit Morton code (0xFFFFFFFF for padded/inactive) */
    uint32_t node_id;    /* (byte_offset_from_bvh >> 3) | node_type, or INVALID */
} NinpiaBvhBuildPrim;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaBvhBuildPrim) == 32u, "NinpiaBvhBuildPrim must be 32B");

/* GPU-populated per-BLAS summary copied via CP-DMA before TLAS leaf emit (48 bytes). */
typedef struct NinpiaBvhBlasSummary {
    uint64_t blas_va;
    uint32_t bvh_offset;
    uint32_t root_node_id;
    float    root_aabb[6];
    uint32_t pad[2];
} NinpiaBvhBlasSummary;
NINPIA_RT_STATIC_ASSERT(sizeof(NinpiaBvhBlasSummary) == 48u, "NinpiaBvhBlasSummary must be 48B");

/* Parameter structs for precompiled BVH4 GPU compute builder kernels. */
typedef struct NinpiaBvhEmitTriParams {
    uint32_t tri_count;
    uint32_t base_leaf_idx;
    uint32_t leaf_byte_offset; /* from AS base (128 + box_count * 128) */
    uint32_t vtx_stride;
    uint32_t vtx_fmt;          /* 0=Float3, 1=Float4, 2=Half3, 3=Half4 */
    uint32_t idx_type;         /* 0=none, 1=UInt16, 2=UInt32 */
    uint32_t geom_id_and_flags;
    uint32_t ift_offset;
    uint32_t has_xform;
    uint32_t xform_row_major;
    uint32_t pad[2];
} NinpiaBvhEmitTriParams;

typedef struct NinpiaBvhEmitAabbParams {
    uint32_t aabb_count;
    uint32_t base_leaf_idx;
    uint32_t leaf_byte_offset;
    uint32_t aabb_stride;
    uint32_t geom_id_and_flags;
    uint32_t ift_offset;
    uint32_t pad[2];
} NinpiaBvhEmitAabbParams;

typedef struct NinpiaBvhEmitInstParams {
    uint32_t inst_count;
    uint32_t leaf_byte_offset;
    uint32_t desc_stride;
    uint32_t desc_type;        /* 0=Default, 1=UserID, 3=Indirect */
    uint32_t xform_row_major;
    uint32_t blas_table_count;
    uint32_t pad[2];
} NinpiaBvhEmitInstParams;

typedef struct NinpiaBvhMortonParams {
    uint32_t prim_count;
    uint32_t padded_count;
    uint32_t pad[2];
} NinpiaBvhMortonParams;

typedef struct NinpiaBvhBitonicParams {
    uint32_t padded_count;
    uint32_t k;
    uint32_t j;
    uint32_t pad;
} NinpiaBvhBitonicParams;

typedef struct NinpiaBvhReduceParams {
    uint32_t in_count;
    uint32_t out_count;
    uint32_t box_base_idx;     /* index of first BOX32 node for this level (0 for root!) */
    uint32_t is_root;
    uint32_t as_type;
    uint32_t total_leaves;
    uint32_t total_boxes;
    uint32_t leaf_stride;
} NinpiaBvhReduceParams;

#define NINPIA_BVH_MAX_LEAVES          16777216u

/* Helper: compute exact number of internal BOX32 nodes for bottom-up 4-ary BVH4. */
static inline uint32_t ninpia_bvh4_box_count(uint32_t leaf_count) {
    if (leaf_count == 0u) return 1u;
    uint64_t boxes = 0ull;
    uint64_t cur = static_cast<uint64_t>(leaf_count);
    do {
        uint64_t parents = (cur + 3ull) >> 2u;
        if (parents == 0ull) parents = 1ull;
        boxes += parents;
        cur = parents;
    } while (cur > 1ull);
    return (boxes > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(boxes);
}

#endif /* NINPIA_METAL_PHX_RT_ABI_H */
