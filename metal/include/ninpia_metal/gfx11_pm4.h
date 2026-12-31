/*
 * gfx11_pm4.h — Bounds-checked AMD GFX11.0.3 (RDNA3 / Phoenix) PM4 command
 *               buffer emitter, Buffer SRD builder, and verified RDNA3 wave32
 *               compute shader ISA header.
 */

#ifndef NINPIA_METAL_GFX11_PM4_H
#define NINPIA_METAL_GFX11_PM4_H

#include <stdbool.h>
#include <stdint.h>

#include "gfx11_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Compute indirect PM4 opcodes (Mesa sid.h:40,44). */
#ifndef GFX11_PKT3_SET_BASE
#define GFX11_PKT3_SET_BASE             0x11u
#endif
#ifndef GFX11_PKT3_DISPATCH_INDIRECT
#define GFX11_PKT3_DISPATCH_INDIRECT    0x16u
#endif
#ifndef GFX11_PKT3_LOAD_SH_REG_INDEX
#define GFX11_PKT3_LOAD_SH_REG_INDEX    0x63u
#endif

/* --------------------------------------------------------------------------
 * Bounds-checked PM4 command buffer
 * -------------------------------------------------------------------------- */
typedef struct {
    uint32_t *buf;
    uint32_t  cap_dw;
    uint32_t  len_dw;
    int       err;    /* 0 while healthy, positive errno (e.g. ENOBUFS/EINVAL) on error */
} pm4_cmdbuf_t;

void     pm4_init(pm4_cmdbuf_t *cb, uint32_t *buf, uint32_t cap_dw);
void     pm4_reset(pm4_cmdbuf_t *cb);
bool     pm4_ok(const pm4_cmdbuf_t *cb);
uint32_t pm4_bytes(const pm4_cmdbuf_t *cb);

/* Overflow-safe raw dword append. On insufficient capacity, sets cb->err = ENOBUFS
 * and returns -ENOBUFS without writing any bytes. */
int pm4_emit_raw(pm4_cmdbuf_t *cb, const uint32_t *dwords, uint32_t count);

/* --------------------------------------------------------------------------
 * GFX11.0.3 PM4 packet emitters (return 0 on success, negative errno on error).
 * All multi-packet emitters check total space up front (all-or-nothing).
 * -------------------------------------------------------------------------- */

/* Emits a PM4 NOP packet.
 *   pad_dwords == 0: emits 1-dword header-only NOP (0xFFFF1000).
 *   1 <= pad_dwords <= 0x3FFF: emits header + pad_dwords zero payload dwords. */
int pm4_emit_nop(pm4_cmdbuf_t *cb, uint32_t pad_dwords);

/* Emits PKT3_LOAD_SH_REG_INDEX (0x63) loading count consecutive SH registers
 * starting at sh_reg_byte_off ([0xB000, 0xC000), 4B-aligned) from canonical
 * non-zero 4B-aligned GPU VA src_va (1 <= count <= 16).
 * Matches Mesa radv_cmd_buffer.c:14207-14211. */
int pm4_emit_load_sh_reg_index(pm4_cmdbuf_t *cb, uint64_t src_va,
                               uint32_t sh_reg_byte_off, uint32_t count);

/* Emits PKT3_SET_SH_REG (0x76) for consecutive SH registers starting at
 * reg_byte_off (must be in [0xB000, 0xC000) and 4-byte aligned). */
int pm4_emit_set_sh_reg(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                        const uint32_t *vals, uint32_t count);

int pm4_emit_set_sh_reg_1(pm4_cmdbuf_t *cb, uint32_t reg_byte_off, uint32_t val);

/* Emits PKT3_WRITE_DATA (0x37) to GPU memory (DST_SEL=5, ENGINE_SEL=ME,
 * canonical 64-bit dst_gpu_va, must be 4-byte aligned). */
int pm4_emit_write_data_mem(pm4_cmdbuf_t *cb, uint64_t dst_gpu_va,
                            const uint32_t *dwords, uint32_t count,
                            bool wr_confirm);

/* Emits one or more PKT3_DMA_DATA (0x50) packets copying byte_count bytes from
 * src_va to dst_va (chunked at GFX11_CP_DMA_MAX_BYTES = 32736 bytes, canonical
 * VAs, SRC_SEL=0 DST_SEL=0, CP_SYNC on the final chunk). */
int pm4_emit_dma_data_copy(pm4_cmdbuf_t *cb, uint64_t dst_va, uint64_t src_va,
                           uint32_t byte_count);

/* Emits one or more PKT3_DMA_DATA (0x50) packets filling byte_count bytes at
 * dst_va with 32-bit fill_value (dst_va and byte_count must be 4-byte aligned;
 * SRC_SEL=DATA(2), DST_SEL=0, CP_SYNC on the final chunk). */
int pm4_emit_dma_data_fill(pm4_cmdbuf_t *cb, uint64_t dst_va,
                           uint32_t fill_value, uint32_t byte_count);

/* Emits exact 8-dword GFX11 PKT3_ACQUIRE_MEM (0x58) packet matching
 * NinpiaKMD GFX11 compute cache flush (GCR_CNTL masked to [18:0]). */
int pm4_emit_acquire_mem_gfx11(pm4_cmdbuf_t *cb, uint32_t gcr_cntl);

typedef struct {
    uint64_t pgm_va;           /* Must be 256-byte aligned */
    uint32_t pgm_rsrc1;        /* COMPUTE_PGM_RSRC1 (0xB848) */
    uint32_t pgm_rsrc2;        /* COMPUTE_PGM_RSRC2 (0xB84C) */
    uint32_t pgm_rsrc3;        /* COMPUTE_PGM_RSRC3 (0xB8A0) */
    uint32_t num_thread_x;     /* 1..65535 (full threadgroup X) */
    uint32_t num_thread_y;     /* 1..65535 (full threadgroup Y) */
    uint32_t num_thread_z;     /* 1..65535 (full threadgroup Z) */
    uint32_t partial_thread_x; /* 0 = none; 1..65535 -> COMPUTE_NUM_THREAD_X[31:16] (PARTIAL_TG_EN) */
    uint32_t partial_thread_y; /* 0 = none; 1..65535 -> COMPUTE_NUM_THREAD_Y[31:16] (PARTIAL_TG_EN) */
    uint32_t partial_thread_z; /* 0 = none; 1..65535 -> COMPUTE_NUM_THREAD_Z[31:16] (PARTIAL_TG_EN) */
    uint32_t resource_limits;  /* COMPUTE_RESOURCE_LIMITS (0xB854), 0 = default */
    uint32_t start_x;          /* COMPUTE_START_X (0xB810) */
    uint32_t start_y;          /* COMPUTE_START_Y (0xB814) */
    uint32_t start_z;          /* COMPUTE_START_Z (0xB818) */
    uint32_t cu_en_se0;        /* SE0 CU mask if emit_static_mgmt; 0 -> 0xFFFFFFFF */
    bool     emit_static_mgmt; /* Emit SE0..SE3 masks (Phoenix = 1 SE, SE1..3 = 0) */
    uint32_t user_data[16];    /* COMPUTE_USER_DATA_0..15 (0xB900..0xB93C) */
    uint32_t num_user_data;    /* 0..16 */
    uint64_t scratch_va;       /* 0 = no scratch; otherwise 256-byte aligned canonical GPU VA */
    uint32_t tmpring_size;     /* 0 = no scratch; otherwise GFX11_TMPRING_WAVES | WAVESIZE */
} gfx11_compute_state_t;

/* Programs compute shader state registers. Rejects unaligned pgm_va, invalid
 * thread counts, or num_user_data > 16 with -EINVAL. */
int pm4_emit_compute_state(pm4_cmdbuf_t *cb, const gfx11_compute_state_t *st);

/* Emits only PKT3_SET_SH_REG for COMPUTE_USER_DATA_0..N-1 (num_user_data <= 16).
 * Used for state-delta elision when consecutive dispatches share shader state. */
int pm4_emit_compute_user_data(pm4_cmdbuf_t *cb, const uint32_t *user_data,
                               uint32_t num_user_data);

/* Emits PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH, idx=4) so compute waves drain
 * before subsequent ACQUIRE_MEM / cache flushes on the universal GFX ring. */
int pm4_emit_cs_partial_flush(pm4_cmdbuf_t *cb);

/* Emits GFX11 hardware GPU 64-bit timestamp write to canonical 8B-aligned dst_va:
 *   - pm4_emit_timestamp_top: PKT3_COPY_DATA(COPY_DATA_TIMESTAMP -> MEM, 64-bit, WR_CONFIRM) (6 dw)
 *   - pm4_emit_timestamp_eop: PKT3_RELEASE_MEM(BOTTOM_OF_PIPE_TS, DATA_SEL_TIMESTAMP -> MEM) (8 dw) */
int pm4_emit_timestamp_top(pm4_cmdbuf_t *cb, uint64_t dst_va);
int pm4_emit_timestamp_eop(pm4_cmdbuf_t *cb, uint64_t dst_va);

/* Emits PKT3_DISPATCH_DIRECT (0x15) with grid dimensions (dim_x/y/z >= 1) and
 * COMPUTE_DISPATCH_INITIATOR value. */
int pm4_emit_dispatch_direct(pm4_cmdbuf_t *cb, uint32_t dim_x, uint32_t dim_y,
                             uint32_t dim_z, uint32_t initiator);

/* Emits PKT3_SET_BASE(1, indirect_va) + PKT3_DISPATCH_INDIRECT(0, initiator)
 * with PKT3_SHADER_TYPE_COMPUTE (Mesa radv_cmd_buffer.c:11470-11478, 14266-14269).
 * indirect_va must be non-zero and 4-byte aligned (points to {x, y, z} uint32x3). */
int pm4_emit_dispatch_indirect(pm4_cmdbuf_t *cb, uint64_t indirect_va,
                               uint32_t initiator);

/* Builds an authoritative GFX11 128-bit Buffer SRD (SQ_BUF_RSRC_WORD0..3).
 * For raw buffers (stride == 0): num_records is byte size, OOB_SELECT=RAW(3).
 * For structured buffers (stride != 0): num_records is element count,
 * OOB_SELECT=STRUCTURED(1). FORMAT=GFX11_FORMAT_32_FLOAT, swizzle=XYZW. */
void gfx11_make_buffer_srd(uint32_t srd[4], uint64_t gpu_va,
                           uint32_t num_records, uint32_t stride);

/* --------------------------------------------------------------------------
 * Verified RDNA3 (GFX11.0.3) Wave32 Compute Shader ISA
 *
 * Verified instruction-by-instruction against Mesa commit
 * 85fda3b36405bcaea8bffc64aa4f2651dc90770d:
 *   src/amd/compiler/aco_opcodes.py
 *   src/amd/compiler/aco_assembler.cpp (incl. GFX11 sgpr_null=0x7C swap)
 *   src/amd/compiler/aco_ir.h & aco_ir.cpp (GFX11 wait_imm::pack)
 *   src/amd/compiler/tests/test_assembler.cpp (LLVM-verified GFX11 hex)
 *
 * Kernel ABI (USER_SGPR = 4, TGID_X_EN = 1, TIDIG_COMP_CNT = 0, wave32):
 *   s[0:1] = in_buf  64-bit canonical GPU VA
 *   s[2:3] = out_buf 64-bit canonical GPU VA
 *   s4     = workgroup_id_x
 *   v0     = local_invocation_id_x (0..31)
 *   NUM_THREAD_X = 32, NUM_THREAD_Y = 1, NUM_THREAD_Z = 1, dim_x = 2 (64 elems)
 *
 * Semantics per invocation:
 *   tid      = (workgroup_id_x << 5) + local_invocation_id_x
 *   byte_off = tid << 2
 *   val      = *(const uint32_t *)(in_buf + byte_off)
 *   out_buf[tid] = (val ^ 0x13370000u) + tid * 3u
 *
 * Registers used: SGPRs s0..s5, VGPRs v0..v4 (allocates 1 block = 8 VGPRs).
 * -------------------------------------------------------------------------- */
#define GFX11_TEST_KERNEL_XOR_CONST   0x13370000u
#define GFX11_TEST_KERNEL_DWORDS      15u
#define GFX11_TEST_KERNEL_BYTES       (GFX11_TEST_KERNEL_DWORDS * 4u) /* 60 B */

#define GFX11_TEST_KERNEL_PGM_RSRC1                                             \
    (GFX11_RSRC1_VGPRS(0u) |          /* (5-1)/8 = 0 -> 8 VGPRs/lane (wave32) */\
     GFX11_RSRC1_DX10_CLAMP |                                                   \
     GFX11_RSRC1_MEM_ORDERED |        /* radv_mem_ordered(GFX11) == true */     \
     GFX11_RSRC1_FWD_PROGRESS)

#define GFX11_TEST_KERNEL_PGM_RSRC2                                             \
    (GFX11_RSRC2_USER_SGPR(4u) |      /* s[0:1]=in_buf, s[2:3]=out_buf */       \
     GFX11_RSRC2_TGID_X_EN |          /* s4 = workgroup_id_x */                 \
     GFX11_RSRC2_TIDIG_COMP_CNT(0u))  /* v0 = local_invocation_id_x only */

#define GFX11_TEST_KERNEL_PGM_RSRC3   0u

#define GFX11_TEST_KERNEL_DISPATCH_INITIATOR                                    \
    (GFX11_CDI_COMPUTE_SHADER_EN |                                              \
     GFX11_CDI_FORCE_START_AT_000 |                                             \
     GFX11_CDI_ORDER_MODE |                                                     \
     GFX11_CDI_CS_W32_EN)             /* 0x00008045 */

static const uint32_t gfx11_compute_test_kernel_isa[GFX11_TEST_KERNEL_DWORDS] = {
    /* [ 0] s_lshl_b32 s5, s4, 5            ; SOP2 op=0x08 sdst=5 ssrc1=0x85(5) ssrc0=4 */
    0x84058504u,
    /* [ 1] v_add_nc_u32_e32 v1, s5, v0     ; VOP2 op=0x25 vdst=1 vsrc1=0(v0) src0=5(s5) */
    0x4A020005u,
    /* [ 2] v_lshlrev_b32_e32 v2, 2, v1     ; VOP2 op=0x18 vdst=2 vsrc1=1(v1) src0=0x82(2) */
    0x30040282u,
    /* [ 3] global_load_b32 v3, v2, s[0:1]  ; GLOBAL op=0x14 seg=2 off=0 (test_assembler.cpp:980) */
    0xDC520000u,
    /* [ 4]   dw1: vdst=3 saddr=0 vaddr=2 */
    0x03000002u,
    /* [ 5] s_waitcnt vmcnt(0)              ; SOPP op=0x09 imm=(0<<10)|(0x3F<<4)|0x7 = 0x03F7 */
    0xBF8903F7u,
    /* [ 6] v_xor_b32_e32 v3, lit, v3       ; VOP2 op=0x1D vdst=3 vsrc1=3(v3) src0=0xFF(lit32) */
    0x3A0606FFu,
    /* [ 7]   literal32: 0x13370000 */
    GFX11_TEST_KERNEL_XOR_CONST,
    /* [ 8] v_lshlrev_b32_e32 v4, 1, v1     ; VOP2 op=0x18 vdst=4 vsrc1=1(v1) src0=0x81(1) */
    0x30080281u,
    /* [ 9] v_add_nc_u32_e32 v4, v1, v4     ; VOP2 op=0x25 vdst=4 vsrc1=4(v4) src0=0x101(v1) */
    0x4A080901u,
    /* [10] v_add_nc_u32_e32 v3, v4, v3     ; VOP2 op=0x25 vdst=3 vsrc1=3(v3) src0=0x104(v4) */
    0x4A060704u,
    /* [11] global_store_b32 v2, v3, s[2:3] ; GLOBAL op=0x1A seg=2 off=0 */
    0xDC6A0000u,
    /* [12]   dw1: vdst=0 saddr=2 vdata=3 vaddr=2 */
    0x00020302u,
    /* [13] s_waitcnt_vscnt null, 0         ; SOPK op=0x18 sdst=0x7C(null on GFX11!) imm=0 */
    0xBC7C0000u,
    /* [14] s_endpgm                        ; SOPP op=0x30 imm=0 */
    0xBFB00000u,
};

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_GFX11_PM4_H */
