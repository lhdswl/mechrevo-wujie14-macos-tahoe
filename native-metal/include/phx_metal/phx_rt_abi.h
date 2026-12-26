/*
 * phx_rt_abi.h — RDNA3 (GFX11.0.3) Hardware Ray Tracing BVH4 binary ABI &
 *                GPU Compute LBVH/BVH4 builder parameter contracts.
 *
 * Node layouts match AMD GFX11 `image_bvh64_intersect_ray` (32-bit float AABB
 * BOX32 internal nodes, 64-byte triangle leaf nodes, 128-byte instance nodes,
 * 64-byte procedural AABB leaf nodes).
 *
 * ZERO Vulkan. ZERO RADV. ZERO LLVM.
 */
#ifndef PHX_METAL_PHX_RT_ABI_H
#define PHX_METAL_PHX_RT_ABI_H

#include <stdint.h>

#ifdef __cplusplus
#define PHX_RT_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define PHX_RT_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define PHX_BVH_MAGIC               0x50485842u /* 'PHXB' */
#define PHX_BVH_HEADER_BYTES        128u
#define PHX_BVH_BOX32_BYTES         128u
#define PHX_BVH_TRI_BYTES           64u
#define PHX_BVH_AABB_BYTES          64u
#define PHX_BVH_INST_BYTES          128u

/* Hardware 3-bit node type tags for GFX11 image_bvh64_intersect_ray */
#define PHX_BVH_NODE_TRIANGLE       0u
#define PHX_BVH_NODE_BOX16          4u
#define PHX_BVH_NODE_BOX32          5u
#define PHX_BVH_NODE_INSTANCE       6u
#define PHX_BVH_NODE_AABB           7u
#define PHX_BVH_ROOT_NODE           PHX_BVH_NODE_BOX32
#define PHX_BVH_INVALID_NODE        0xFFFFFFFFu

#define PHX_BVH_TYPE_BLAS           0u
#define PHX_BVH_TYPE_TLAS           1u

#define PHX_BVH_GEOM_FLAG_OPAQUE    (1u << 31)

/* Instance option flags (matching MTLAccelerationStructureInstanceOptions) */
#define PHX_RT_INST_OPT_DISABLE_CULL  (1u << 0)
#define PHX_RT_INST_OPT_CCW_FRONT     (1u << 1)
#define PHX_RT_INST_OPT_OPAQUE        (1u << 2)
#define PHX_RT_INST_OPT_NON_OPAQUE    (1u << 3)

/* Acceleration structure header at offset 0 of AS BO (128 bytes, 128B aligned). */
typedef struct PhxAccelStructHeader {
    uint32_t magic;            /* +0:   PHX_BVH_MAGIC */
    uint32_t as_type;          /* +4:   PHX_BVH_TYPE_BLAS (0) or TLAS (1) */
    uint32_t bvh_offset;       /* +8:   byte offset to root node (always 128) */
    uint32_t root_node_id;     /* +12:  PHX_BVH_ROOT_NODE (5) or INVALID (0xFFFFFFFF if empty) */
    uint64_t compacted_size;   /* +16:  exact compacted byte size */
    uint32_t leaf_count;       /* +24:  total leaves (triangles / AABBs / instances) */
    uint32_t box_count;        /* +28:  total internal BOX32 nodes */
    uint32_t leaf_offset;      /* +32:  byte offset from bvh_offset to leaf array */
    uint32_t leaf_stride;      /* +36:  64 (tri/aabb) or 128 (inst) */
    float    root_aabb[6];     /* +40:  min.xyz, max.xyz */
    uint32_t pad[16];          /* +64..+127 */
} PhxAccelStructHeader;
PHX_RT_STATIC_ASSERT(sizeof(PhxAccelStructHeader) == 128u, "PhxAccelStructHeader must be 128B");

/* GFX11 hardware 64-byte triangle leaf node (type = 0). */
typedef struct PhxBvhTriangleNode {
    float    v0[3];                 /* +0..+11 */
    float    v1[3];                 /* +12..+23 */
    float    v2[3];                 /* +24..+35 */
    uint32_t reserved[3];           /* +36..+47 */
    uint32_t primitive_id;          /* +48 */
    uint32_t geometry_id_and_flags; /* +52: [27:0]=geom_id, [31]=opaque */
    uint32_t ift_offset;            /* +56 */
    uint32_t id;                    /* +60: GFX11 barycentrics_control (9 = I:v1, J:v2) */
} PhxBvhTriangleNode;
PHX_RT_STATIC_ASSERT(sizeof(PhxBvhTriangleNode) == 64u, "PhxBvhTriangleNode must be 64B");

/* GFX11 hardware 128-byte 4-wide FP32 AABB internal node (type = 5). */
typedef struct PhxBvhBox32Node {
    uint32_t children[4];      /* +0..+15:  child node_id or PHX_BVH_INVALID_NODE */
    float    coords[4][6];     /* +16..+111: child[i] min.xyz, max.xyz (NaN min.x if unused) */
    uint32_t flags;            /* +112 */
    uint32_t reserved[3];      /* +116..+127 */
} PhxBvhBox32Node;
PHX_RT_STATIC_ASSERT(sizeof(PhxBvhBox32Node) == 128u, "PhxBvhBox32Node must be 128B");

/* 128-byte TLAS instance leaf node (type = 6). */
typedef struct PhxBvhInstanceNode {
    uint64_t blas_bvh_va_shr3; /* +0:   (blas_gpu_va + blas_bvh_offset) >> 3 */
    uint32_t user_id;          /* +8:   userID (or instance_id for Default desc) */
    uint32_t mask_and_flags;   /* +12:  [7:0]=mask, [15:8]=options, [31:16]=ift_offset */
    float    wto_rows[3][4];   /* +16..+63:  world-to-object 3x4 row-major matrix */
    uint32_t instance_id;      /* +64 */
    uint32_t blas_bvh_offset;  /* +68 */
    uint32_t blas_root_node;   /* +72:  PHX_BVH_ROOT_NODE or INVALID if empty BLAS */
    uint32_t reserved0;        /* +76 */
    float    otw_rows[3][4];   /* +80..+127: object-to-world 3x4 row-major matrix */
} PhxBvhInstanceNode;
PHX_RT_STATIC_ASSERT(sizeof(PhxBvhInstanceNode) == 128u, "PhxBvhInstanceNode must be 128B");

/* 64-byte procedural AABB leaf node (type = 7). */
typedef struct PhxBvhAabbNode {
    uint32_t primitive_id;          /* +0 */
    uint32_t geometry_id_and_flags; /* +4: [27:0]=geom_id, [31]=opaque */
    uint32_t ift_offset;            /* +8 */
    uint32_t reserved0;             /* +12 */
    float    aabb[6];               /* +16..+39: min.xyz, max.xyz */
    uint32_t reserved1[6];          /* +40..+63 */
} PhxBvhAabbNode;
PHX_RT_STATIC_ASSERT(sizeof(PhxBvhAabbNode) == 64u, "PhxBvhAabbNode must be 64B");

/* 32-byte scratch record for GPU LBVH/BVH4 construction. */
typedef struct PhxBvhBuildPrim {
    float    aabb[6];    /* min.xyz, max.xyz */
    uint32_t morton;     /* 30-bit Morton code (0xFFFFFFFF for padded/inactive) */
    uint32_t node_id;    /* (byte_offset_from_bvh >> 3) | node_type, or INVALID */
} PhxBvhBuildPrim;
PHX_RT_STATIC_ASSERT(sizeof(PhxBvhBuildPrim) == 32u, "PhxBvhBuildPrim must be 32B");

/* GPU-populated per-BLAS summary copied via CP-DMA before TLAS leaf emit (48 bytes). */
typedef struct PhxBvhBlasSummary {
    uint64_t blas_va;
    uint32_t bvh_offset;
    uint32_t root_node_id;
    float    root_aabb[6];
    uint32_t pad[2];
} PhxBvhBlasSummary;
PHX_RT_STATIC_ASSERT(sizeof(PhxBvhBlasSummary) == 48u, "PhxBvhBlasSummary must be 48B");

/* Parameter structs for precompiled BVH4 GPU compute builder kernels. */
typedef struct PhxBvhEmitTriParams {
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
} PhxBvhEmitTriParams;

typedef struct PhxBvhEmitAabbParams {
    uint32_t aabb_count;
    uint32_t base_leaf_idx;
    uint32_t leaf_byte_offset;
    uint32_t aabb_stride;
    uint32_t geom_id_and_flags;
    uint32_t ift_offset;
    uint32_t pad[2];
} PhxBvhEmitAabbParams;

typedef struct PhxBvhEmitInstParams {
    uint32_t inst_count;
    uint32_t leaf_byte_offset;
    uint32_t desc_stride;
    uint32_t desc_type;        /* 0=Default, 1=UserID, 3=Indirect */
    uint32_t xform_row_major;
    uint32_t blas_table_count;
    uint32_t pad[2];
} PhxBvhEmitInstParams;

typedef struct PhxBvhMortonParams {
    uint32_t prim_count;
    uint32_t padded_count;
    uint32_t pad[2];
} PhxBvhMortonParams;

typedef struct PhxBvhBitonicParams {
    uint32_t padded_count;
    uint32_t k;
    uint32_t j;
    uint32_t pad;
} PhxBvhBitonicParams;

typedef struct PhxBvhReduceParams {
    uint32_t in_count;
    uint32_t out_count;
    uint32_t box_base_idx;     /* index of first BOX32 node for this level (0 for root!) */
    uint32_t is_root;
    uint32_t as_type;
    uint32_t total_leaves;
    uint32_t total_boxes;
    uint32_t leaf_stride;
} PhxBvhReduceParams;

#define PHX_BVH_MAX_LEAVES          16777216u

/* Helper: compute exact number of internal BOX32 nodes for bottom-up 4-ary BVH4. */
static inline uint32_t phx_bvh4_box_count(uint32_t leaf_count) {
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

#endif /* PHX_METAL_PHX_RT_ABI_H */
