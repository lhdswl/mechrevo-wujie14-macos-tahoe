# PhxNativeMetal Code Review Log

## Gate #1 — Milestone 0 + Milestone 1 (2026-12-23)

- **Reviewer**: `NativeMetal M1 Code Reviewer` (following `code-review-skill`)
- **Initial Verdict**: `GATE: FIX_REQUIRED` (0 P0, 4 P1, 9 P2, 10 P3)
- **Final Verdict**: **ALL P0/P1 + key P2 RESOLVED & RE-VERIFIED ON LIVE RADEON 780M**

### Fixed Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | `pm4_emit_nop(0x4000u)` collided with 1-dw `GFX11_PKT3_NOP_PAD` (`0xFFFF1000`), emitting 16,384 stray Type-0 dwords | Capped `pad_dwords <= GFX11_PKT3_COUNT_MAX` (`0x3FFF`) in `gfx11_pm4.c`, updated header & added `0x4000` reject + `0x3FFF` (`0xFFFE1000`) unit test |
| **P1** | #2 | `phx_bo_free()` recycled GPU VA even if `PHXN_SEL_BOFREE` failed | Guarded `phx_va_free_range()` on `free_rc == 0 \|\| free_rc == ENOENT` (both `phx_bo_free` and `phx_bo_alloc` unwind path) |
| **P1** | #3 | `phx_bo_alloc()` / `phx_bo_import_host()` did not check returned BO/map size >= requested | Added `sout[1] < req_size`, `map_len < bo->size` (with clean unmap+free unwind), and `sout[1] != size` checks |
| **P1** | #4 | `dev->abi_minor` and `dev->max_ibs` from `PHXN_SEL_HELLO` were never validated/enforced | Validated `hello_out[2] > 0` & upper-32-bit bounds, clamped `dev->max_ibs` to `PHXN_MAX_IBS`, enforced `abi_minor >= 9` on `BOIMPORTHOST`, added `phx_dev_abi_minor()` |
| **P2** | #5 | `pm4_emit_write_data_mem()` allowed `pkt3 count == 0x3FFF` | Tightened limit to `count <= GFX11_PKT3_COUNT_MAX - 3u` (`0x3FFC`) |
| **P2** | #6 | Missing VA wraparound / canonical-hole checks and `pgm_va == 0` guard | Added `pm4_va_range_ok()`, `WRITE_DATA` overflow check, `phx_submit_ibs()` IB end check, and rejected `st->pgm_va == 0` |
| **P2** | #8 | Canonicalization mismatch risk between `align_va_bounds()` and `map_bo_va()` | Verified `phx_va_is_canonical(base && end-1)` in `align_va_bounds()` and `canon_va == raw_va` in `map_bo_va()` |
| **P2** | #9 | Missing `dev->conn != IO_OBJECT_NULL` and unknown `alloc_flags` guards | Added guards across all transport entry points and rejected unknown `alloc_flags` / `PHX_BO_CPU_MAP` on host import |
| **P2** | #10 | `iokit_to_errno()` dropped `kIOReturnNotPermitted` to `EIO` | Added `case kIOReturnNotPermitted: return EPERM;` |
| **P2** | #12 | `PKT3_RELEASE_MEM` dw[1] and dw[2] macros shared one block without word labels | Explicitly labeled `Word 2 (dw[1])` and `Word 3 (dw[2])` in `gfx11_regs.h` |
| **P2** | #13 | `phx_bo_import_host()` lacked live HW verification | Added **Live HW Test 4** (`posix_memalign` 4 KiB -> `PHXN_SEL_BOIMPORTHOST` -> `WRITE_DATA` -> bit-exact readback) |
| **P3** | #1, #10 | Redundant `-Inative-metal/include` in `Makefile`; literal timeout & `reserved[2]` peek in `test_hw_compute.c` | Cleaned `Makefile`, switched to `PHXN_WAIT_CAP_NS` and `phx_dev_abi_minor(dev)` |

### Tracked for Milestone 2
- Expose `PHXN_PLACED_READ_ONLY` from `PhxBringup::doBoImportHost` (P2 #11) so userspace knows when kernel fell back to `kIODirectionOut`.
- Validate `stride <= 0x3FFFu` in `gfx11_make_buffer_srd()` (P2 #7) when changing signature for M2/M3 descriptors.

---

## Gate #2 — Milestone 2 (`AIR -> NIR -> ACO` + `.phxaco` Cache) (2026-12-23)

- **Reviewer**: `NativeMetal M2 Code Reviewer` (following `code-review-skill`)
- **Initial Verdict**: `GATE: FIX_REQUIRED` (0 P0, 5 P1, 5 P2, 7 P3)
- **Final Verdict**: **ALL P0/P1 + key P2 RESOLVED & RE-VERIFIED ON LIVE RADEON 780M**

### Fixed Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | Unbounded `buf_table` slot index (`>= 32` aliases `buf_sizes[]` as GPU VA under `ACCESS_CAN_SPECULATE`) & silent binding drop | Added `sanitize_buf_slot()` (rejects const `>= 32`, clamps dynamic via `nir_umin`) and failed compilation on `metal_index >= 32` or `nb >= 32` |
| **P1** | #2 | `workgroup_size` `uint32_t -> uint16_t` truncation before bounds check + 32-bit product | Validated each dim in `[1, 1024]` and `uint64_t` product `<= 1024` before lowering in `phx_aco_pipeline.cpp` and guarded `air_to_nir.cpp:549` |
| **P1** | #3 | Unchecked `lds_size > 65536`, `num_vgprs > 256`, `num_sgprs > 108`, `user_sgpr_count > 16` under `-DNDEBUG` | Enforced limits both before `aco_compile_shader()` (`shared_size`, `user_sgpr_count`) and on ACO output before encoding `rsrc1`/`rsrc2` |
| **P1** | #4 | Cache read lacked `O_NOFOLLOW \| O_NONBLOCK`; shard dirs used `0755` and `stat()` | Switched `open()` to `O_RDONLY \| O_CLOEXEC \| O_NOFOLLOW \| O_NONBLOCK` (`ELOOP -> EBADMSG`), `mkdir(..., 0700)`, and `lstat()` |
| **P1** | #5 | C++ exceptions escaping `extern "C"`, leak on `impl->cache_dir` throw, unbounded `num_func_consts` | Wrapped all `extern "C"` entry points in `try/catch` (freeing `impl` / `out` cleanly) and capped `num_func_consts <= 4096` (`E2BIG`) |
| **P2** | #1 | Unvalidated `.phxaco` metadata & header `reserved[3]` | Validated `reserved[0..2] == 0`, `bool_flags`, `wave_size==32`, `vgprs/sgprs/lds/usgpr`, `metal_index < 32`, `valid_bind_kind()`, and switched digest compare to `timingsafe_bcmp()` |
| **P2** | #2 | `shared_type_size_align` used explicit size instead of natural size | Switched to `glsl_get_natural_size_align_bytes()` |
| **P2** | #3 | Duplicate `func_consts` index caused non-canonical cache key | Rejected duplicate `fc.index` after sorting in `phx_shader_cache_compute_key()` |
| **P2** | #4 | Missing `-MMD -MP` header deps in `Makefile` | Added `-MMD -MP` + `-include $(wildcard $(BUILD_DIR)/*.d)` |
| **P3** | #2 | `valid_hex64()` accepted uppercase hex | Restricted to lowercase hex matching `digest_to_hex()` |

### Tracked for Milestone 3
- Add live HW tests for global-memory `threadgroup_barrier(mem_flags::mem_device)`, `num_workgroups`, and `local_invocation_index` / shared memory kernels (P2 #5).
- Populate GFX11 `rsrc3` `INST_PREF_SIZE` (`ac_get_instr_prefetch_size`) for prefetch perf (P3 #4).
- Add `static_assert(sizeof(ac_compiler_info) == 56)` (P3 #5) and replace `system("rm -rf")` in `test_air_aco_hw.cpp` (P3 #7).

---

## Gate #3 — Milestone 3 (GFX11.0.3 Graphics Pipeline, Hazard Planner & Live IOSurface Render) (2026-12-23)

- **Reviewer**: `NativeMetal M3 Code Reviewer` (following `code-review-skill`)
- **Initial Verdict**: `CONDITIONAL PASS` (0 P0, 6 P1, P2 hardening notes)
- **Final Verdict**: **ALL P0/P1 + KEY P2 RESOLVED & RE-VERIFIED ON LIVE RADEON 780M**

### Root Causes Fixed in M3B Live Bring-up
- **`0xB320/0xB324` merged ES/GS PC register** (`gfx11_gfx_regs.h`, `gfx11_gfx.c`): GFX10/GFX11 NGG uses `SPI_SHADER_PGM_LO/HI_ES` (`0xB320/0xB324`) for shader PC while RSRC1..4 & USER_DATA stay in `0xB2xx` (`radv_shader.c:2065-2081`); fixed `cid=9` (`SQC (inst)`) VM fault completely.
- **`alpha_func = COMPARE_FUNC_ALWAYS`** (`phx_aco_gfx.cpp:1147`): zero-initializing `ac_nir_lower_ps_early_options` left `alpha_func == COMPARE_FUNC_NEVER`, causing `ac_nir_lower_ps_early` to inject `nir_discard()` into every alpha-writing PS; added `discard_early_exit` regression guard in `test_gfx_compile_unit.cpp`.
- **Non-PWS flush & 8-dw IB padding** (`gfx11_gfx.{h,c}`): replaced untested PWS body of `pm4_emit_gfx_flush_cb_db()` with live-verified 12-dw sequence (`FLUSH_AND_INV_CB_META` + `PS_PARTIAL_FLUSH` + `ACQUIRE_MEM(0xC3B1)`), exported `pm4_pad_ib_8dw()` (`0xFFFF1000`, `ib_pad_dw_mask = 0x7`), and updated `PIXEL_PIPE_STAT_CONTROL` `rb_mask = 0xFu` (4 RBs verified live).

### Fixed Gate #3 Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | Hardcoded `GE_CNTL` `(128,128,252)` could overrun NGG LDS for larger VS shaders | Exported `ge_cntl` computed from `ngg_info` in `phx_compiled_vs_t` (`phx_gfx_compiler.h`, `phx_aco_gfx.cpp`); consumed `vs->ge_cntl` in `test_hw_render.cpp` |
| **P1** | #2 | `PA_CL_VS_OUT_CNTL` mirrored `clip_dist_mask` into cull bits & had unchecked shift UB | Rejected `clip+cull > 8`, separated `clip_dist_mask` / `cull_dist_mask` per `radv_shader.c:1641-1653`, emitted `(cull << 8) \| clip` |
| **P1** | #3 | `phx_compiled_vs_t` omitted `uses_base_vertex` / `uses_base_instance` SGPR flags | Exported both booleans from `phx_compiled_vs_t` |
| **P1** | #4 | Incomplete PS system inputs (`load_layer_id`, `load_point_coord`, `at_offset`/`at_sample`) | Set `ANCILLARY_ENA` for `load_layer_id` and cleanly rejected `load_point_coord` / `at_offset` / `at_sample` with `ENOTSUP` |
| **P1** | #5 | `phx_planner.c:293` dropped undrained prior readers on RAW after combined R+W transition | Changed `entry->last_reads = next_reads` to `entry->last_reads \|= next_reads` + added regression test in `test_planner_unit.c` |
| **P1** | #6 | Unchecked `ib_slot` and 4 KiB shader `memcpy` bounds in `test_hw_render.cpp` | Added `max_ib_slots` check in `begin_ib_slot()` and `kShaderSlotBytes` checks before R1/R2 `memcpy` |
| **P2** | #1-#4 | Exception/RAII/bounds hardening | Added `NirGuard` RAII + `try/catch` (`cap->oom`) in `aco_binary_cb`, 16B `load_attr_ring_srd` align, `0xB220/0xB224` warning comment, `attr_size <= 16 MiB`, `emit_preamble_subset` bounds check, `IOSurfaceLock` check, `tex_bo` planner barrier, and dominant R/G/B pixel assertions |

### Verified Post-Fix Metrics (2026-12-23, ZERO Vulkan / ZERO RADV / ZERO Metal / ZERO LLVM)
- Unit tests (`ASan+UBSan` clean, `-Wall -Wextra -Werror`): `test_va_alloc`, `test_pm4_unit`, `test_gfx_pm4_unit` (287 dw preamble), `test_planner_unit`, `test_gfx_compile_unit` (`SUMMARY: 0 failure(s)`).
- Live `test_hw_render --stage safe`: **ALL 12 stages PASS**, `hang_kills delta: 0 (pre=0 post=0)`, `STATUS=0x00000000`
  - `r1_nopws` (RGB gradient triangle → `IOSurface`, **172 µs**): `top(128,64)=0xffe90a0c`, `left(96,176)=0xff2f9c34`, `right(160,176)=0xff2f329e`, `center=0xff7f3f41`
  - `r2_nopws` (Textured Quad, 256b Image + 128b Sampler SRD → `IOSurface`, **724 µs**): `border=0xff102030`, quadrants `0xffff0000 / 0xff00ff00 / 0xff0000ff / 0xffffff00` (`top-down`)
- Live `test_hw_compute`: **4/4 PASS** (`1 SE x 2 SA x 6 CU/SH = 12 active CUs, 4 RBs (mask 0xf)`).
- Live `test_air_aco_hw`: **11/60** CoreImage compiled in `46.90 ms`, **11/11** `.phxaco` cache hits in `0.86 ms`, **3/3** live GPU kernels bit-exact.

### Tracked for Milestone 4
- Add DB flush event to `pm4_emit_gfx_flush_cb_db()` before enabling depth/stencil targets.
- Tighten `ct->base_va + pitch_bytes * height` canonical-hole check and `vgt_gs_out_prim_type <= 3u` in `gfx11_gfx.c`.
- Check `sysctlbyname` error return in `get_hang_kills()` and add SkyLight compile-count floor assertion in `test_gfx_compile_unit.cpp`.

---

## Gate #4 — Milestone 4 (Standalone `PhxNativeMTLDriver.bundle` ObjC++ Metal Frontend) (2026-12-23)

- **Reviewer**: `NativeMetal M4 Code Reviewer` (following `code-review-skill`)
- **Initial Verdict**: `REQUEST CHANGES` (8 P0, 9 P1, 6 P2, 5 P3)
- **Final Verdict**: **ALL 8 P0 + ALL 9 P1 + KEY P2/P3 + BONUS GFX11 SHARED-QUEUE STATE LEAK RESOLVED & LIVE-VERIFIED ON RADEON 780M**

### Fixed Gate #4 Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P0** | #1 | All 4 texture DMA fast paths (`MTLLoadActionClear`, `CopyTexToBuf`, `CopyBufToTex`, `CopyTexToTex`) used `height * bpr` instead of `(height - 1) * bpr + row_bytes`, overflowing tight buffers / IOSurface planes | Replaced all 4 sites in `PhxMTLCommand.mm` with overflow-checked tight byte spans `(height - 1) * bpr + row_bytes`; verified live with Test 6b (`10×4` BGRA8 -> `808 B < 1024 B` buffer) |
| **P0** | #2 | Non-uniform `dispatchThreads:` ran OOB threads on edge threadgroups, overflowed `(w + tg - 1) / tg`, and set `uses_full_subgroups = true` | Added `partial_thread_{x,y,z}` to `gfx11_compute_state_t` (`gfx11_pm4.{h,c}`), programmed `NUM_THREAD_PARTIAL` + `GFX11_CDI_PARTIAL_TG_EN` matching `radv_cmd_buffer.c:14275-14308`, used overflow-safe `((w - 1) / tg) + 1`, set `uses_full_subgroups = false` + bumped `kCompilerRev` (`v2`) in `phx_aco_pipeline.cpp`; verified live with Test 6a (`100` threads, `tg=64`, 28 OOB canaries untouched) |
| **P0** | #3 | `map_primitive_type` accepted `Point`/`Line`/`LineStrip` against triangle-only NGG VS | Rejected non-triangle topologies cleanly with `ENOTSUP` until per-topology NGG variants are wired up; verified live with Test 6g |
| **P0** | #4 | Per-queue `_submitLock` raced across queues on shared `_dev` / `_attrRingBo`, and synchronous `commit` deadlocked `encodeWaitForEvent:` | Added device-level `_gpuSubmitLock` on `PhxMTLDevice` (held only around GPU batches, never event waits) and per-queue serial GCD `_execQueue` for async `commit`; verified live with Test 6d (single-thread post-commit signal + concurrent 2-queue render/compute stress) |
| **P0** | #5 | `>64`-elem indirect local arrays & unhandled intrinsics triggered ACO `SIGABRT`; indirect-deref pass ran before `vars_to_ssa` + opt loop | Reordered `nir_lower_vars_to_ssa` + `run_nir_opt_loop` before `nir_lower_indirect_derefs_to_if_else_trees(..., 64u)` and added pre-ACO rejection of surviving `*_deref` / `load_base_workgroup_id` / `load_base_vertex` in `phx_aco_pipeline.cpp` & `phx_aco_gfx.cpp`; verified live with Test 6e (`lut[72]` returns `NSError`, zero `SIGABRT`) |
| **P0** | #6 | `setThreadgroupMemoryLength:atIndex:` was a no-op -> 0-byte hardware LDS allocation | Recorded `_tgMemLengths[32]`, summed static `sh->lds_bytes` + dynamic `PHX_BIND_THREADGROUP` length (`<= 64 KiB`), and re-encoded GFX11 `COMPUTE_PGM_RSRC2.LDS_SIZE` (`align(1024)/512`); verified live with Test 6f (`4096 B` dynamic LDS reversal kernel bit-exact) |
| **P0** | #7 | ARC `-O2` shortened lifetime UAF on `dispatch_data_t contig` and private constant arrays | Annotated `contig` (`PhxMTLDevice.mm`), `namedArr`, `indexedArr`, and `item` (`PhxMTLPipeline.mm`) with `__attribute__((objc_precise_lifetime))` |
| **P0** | #8 | `PhxMTLSharedEvent` `UINT64_MAX` timeout hit Darwin `EINVAL` infinite spin/deadlock; `notifyListener:` parked GCD threads | Switched `waitUntilSignaledValue:` to monotonic `pthread_cond_timedwait_relative_np` (chunked `<= 86400s`, exits on `rc != 0 && rc != EINTR`); replaced parked GCD threads with event-driven `_waiters` array; verified live with Test 6c |
| **P1** | #1-#9 | Unlocked `IOSurface` RGBA16F clear; `/tmp` shader cache poisoning fallback; non-atomic `label`/timestamps & post-completion handler leaks; `phx_aco_pipeline.cpp` `NirGuard`/`nir_text` leak & `aco_binary_cb` exception safety; SPI ivar type/offset validation & graphics func-const rejection; `[[instance_id]]` + `baseInstance`, real GFX11 sRGB (`NUMBER_SRGB=6` / `IMG_8_8_8_8_SRGB=66`), RT format & blend/writeMask checks; 7 `withRange:` wrap-around loops; strict 2D/single-mip/single-slice texture & blit validation; `phx_av1_auto_register` `dlclose` on failure | All 9 P1 findings fixed cleanly across `gfx11_gfx_regs.h`, `gfx11_gfx.{h,c}`, `phx_aco_pipeline.cpp`, `phx_aco_gfx.cpp`, `PhxMTLInternal.h`, `PhxMTLDevice.mm`, `PhxMTLResources.mm`, `PhxMTLPipeline.mm`, `PhxMTLCommand.mm` |
| **P2** | #1-#6 | `alloc_ring` rounding overflow; monotonic GPU `PhxMTLSharedEvent` signal; `phxValidateRegion:` overflow & IOSurface `bpr % bpe == 0`; viewport `isfinite`/non-negative check; `Makefile` `codesign --verify --strict` + exported symbol whitelist (`_OBJC_CLASS_$_PhxMTLDevice` & metaclass only) | All resolved and verified (`nm -gU` exports only 2 ObjC symbols, zero Mesa/NIR/ACO leakage) |
| **Bonus HW Fix** | GFX11 Shared-Queue | Live stress testing uncovered ~1.5% intermittent blank draws when `WindowServer` (RADV) interleaved blended frames on shared `gq[1]` (because GFX11 has `has_clear_state == false`, leaving `SX_MRT0_BLEND_OPT` / `DB_RENDER_OVERRIDE` / VRS / sample locs dirty) | Added `DB_RENDER_OVERRIDE`, `PA_SC_VRS_OVERRIDE_CNTL`, `GE_VRS_RATE`, `CB_BLEND0..7_CONTROL`, `SX_MRT0..7_BLEND_OPT = OPT_COMB_BLEND_DISABLED (0x06000600)`, `PA_SU_POLY_OFFSET_DB_FMT_CNTL`, `PA_SC_CENTROID_PRIORITY_0..1`, and `PA_SC_AA_SAMPLE_LOCS_*` resets to `pm4_emit_gfx11_preamble()` (332 dw); stress failures dropped from **10/600 -> 0/600** |

### Verified Post-Fix Metrics (2026-12-23, ZERO Vulkan / ZERO RADV / ZERO `libnvmtl_translate` / ZERO LLVM)
- **Binary hygiene** (`build/PhxNativeMTLDriver.bundle`): `-Wall -Wextra -Werror` 0 warnings, `LC_BUILD_VERSION minos 15.0 / sdk 26.5`, `codesign --verify --strict` PASS, `nm -gU` exports strictly 2 symbols (`_OBJC_CLASS_$_PhxMTLDevice`, `_OBJC_METACLASS_$_PhxMTLDevice`), `otool -L` links only system frameworks/libs.
- **Unit & Compiler suites (`ASan+UBSan` clean)**: `test_va_alloc`, `test_pm4_unit`, `test_gfx_pm4_unit` (332 dw preamble), `test_planner_unit`, `test_air_parse`, `test_gfx_compile_unit` — **ALL PASS**.
- **Live Radeon 780M hardware suites (`hang_kills delta == 0`, `STATUS=0x00000000`)**:
  - `test_hw_compute`: **4/4 PASS**
  - `test_air_aco_hw`: **11/60** CoreImage compiled, **11/11** `.phxaco` cache hits, **3/3** live Apple AIR kernels bit-exact
  - `test_hw_render --stage safe`: **ALL 12 stages PASS** (`r1_nopws` + `r2_nopws`)
  - `test_bundle_mtlprobe` (**5/5 consecutive runs × 6 suites**): Test 1 Compute (`4096/4096`), Test 2 Render (`red=32640 blue=32896 other=0`), Test 3 Multi-plane IOSurface (`BGRA8` + `NV12` + `P010`), Test 4 (`NoCopy` + `setBytes:` + `Blit` + `MTLSharedEvent`), Test 5 (`hang_kills delta == 0`), Test 6 (7/7 Gate #4 hardening regressions) — **100% PASS**.
  - Concurrency stress alongside live `WindowServer`: **600/600 draws PASS (0 failures)**.

### Tracked for Milestone 5 (Before Opt-in Desktop / `WindowServer` A/B Switch)
- Vertex buffer attributes (`load_input` / `MTLVertexDescriptor`), indexed draws (`drawIndexedPrimitives:`), depth/stencil targets (`DB` + `pm4_emit_gfx_flush_cb_db` DB flush), color blending (`CB_BLEND0_CONTROL` + `SX_MRT0_BLEND_OPT`), compute textures/samplers + NV12/P010 shader image SRDs, argument buffers, `MTLHeap`/`MTLFence`, and `NVMTLDevice` drop-in class shim + `scripts/macos/switch_metal_driver.sh --native | --radv`.

---

## Gate #5A — Milestone 5A (Desktop, Video & Compute Readiness + Universal GFX-Ring Routing) (2026-12-23)

- **Reviewer**: `NativeMetal M5A Code Reviewer` (following `code-review-skill`, 20 files audited in full against Mesa 26.2)
- **Initial Verdict**: `PASS` (**0 P0**, 5 P1, 5 P2)
- **Final Verdict**: **ALL 5 P1 + KEY P2 + 2 LIVE-CAUGHT BUGS + UNIVERSAL GFX-RING COMPUTE/BLIT ROUTING RESOLVED & LIVE-VERIFIED ON RADEON 780M**

### Milestone 5A Highlights
- **Universal GFX-Ring Compute/Blit Routing** (eliminates pre-existing `PhxBringup` Build 68 `gq[0]` VMID-12 GCVM read fault `0x00c009bc` at `0x8_00000000` / `0xffff800000000000`):
  - Added `GFX11_PKT3_SHADER_TYPE_COMPUTE` (`1u << 1`) on `PKT3_DISPATCH_DIRECT`, added `pm4_emit_cs_partial_flush()` (`EVENT_WRITE CS_PARTIAL_FLUSH=7 | idx=4`), routed all Compute & Blit IBs to `PHX_AMDGPU_HW_IP_GFX` (`gq[1]`) with 8-dw IB padding matching Mesa RADV's universal queue design (`ring flushes == 0`).
- **GFX11 PM4 Extensions & `addrlib` Depth/Stencil (`gfx11_gfx_regs.h`, `gfx11_gfx.{h,c}`, `phx_ds_layout.{h,cpp}`)**:
  - GFX11-renumbered `CB_BLEND0_CONTROL` (`CONSTANT_COLOR=11..INV_CONSTANT_ALPHA=18`), `CB_BLEND_RED..ALPHA`, `SX_MRT0_BLEND_OPT`; `PKT3_SET_UCONFIG_REG_INDEX` + `PKT3_DRAW_INDEX_2`; `DB_*` target/state (`ITERATE_256=1`, no HTILE, `ADDR_SW_64KB_Z_X=24` via Mesa 26.2 `ac_addrlib_create` + `ac_compute_surface`, `gb_addr_config=0x00000242`); 11 new image formats (`R8`/`RG8`/`R16`/`RG16`/`R16F`/`RG16F`/`R32F`/`R32U`/`RG32F`/`RGBA16`/`RGBA32F`, strict 256B linear pitch alignment).
- **Compiler Upgrades (`phx_compiler.h`, `phx_shader_cache.{h,cpp}`, `phx_aco_pipeline.cpp`, `phx_gfx_compiler.h`, `phx_aco_gfx.cpp`)**:
  - Unified compute resource table (`+512` Image SRDs, `+1024` Sampler SRDs); compute 2D `nir_tex_instr` & `bindless_image_{load,store}` lowering; `kCompilerRev` bumped to `v3` & `PHX_SHADER_CACHE_VERSION` bumped to `2u` persisting `uses_textures`/`uses_images`.
  - VS `[[stage_in]]` descriptor lowering (`phx_compile_metallib_vertex_ex`, 13 vertex formats, `CONSTANT`/`PER_VERTEX`/`PER_INSTANCE` w/ `step_rate`, 64-bit bounds check, runs before `lower_vertex_id_cb`/`lower_metal_instance_id` to prevent double-addition).
  - Fixed pre-existing ASan `stack-use-after-scope` on `nir_opts` in `lower_mtlb_stage_to_nir` and added `nir_lower_flrp`/`nir_normalize_sin_cos`.
- **Live-Caught Bugs Fixed During Bring-Up**:
  - Fixed `MTLColorWriteMask` bit ordering in `PhxMTLPipeline.mm` (Metal `R=3,G=2,B=1,A=0` -> AMD `CB_TARGET_MASK` `R=0,G=1,B=2,A=3`, caught by Test 7a).
  - Fixed Test 7b shader declaration (`float4` for `MTLVertexFormatUChar4Normalized`) and Test 7c `backFaceStencil = frontFaceStencil` (CCW screen-space triangle under default CW front face).

### Fixed Gate #5A Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | `PhxBlitOpCopyTexToBuf`/`CopyBufToTex`/`CopyTexToTex` lacked `_isDepthStencil` guards (DS textures have `_bytesPerRow == 0` and tiled layout) | Rejected `_isDepthStencil` with `ENOTSUP` in all 3 blit ops (`PhxMTLCommand.mm`) |
| **P1** | #2 | Abandoned or failed `updateFence:` left `_encodedGen` permanently ahead, stalling waiters for `PHXN_WAIT_CAP_NS` | Added `phxAbortSignal` / `_abortedGen` (`ECANCELED`) on `PhxMTLFence` (`PhxMTLInternal.h`, `PhxMTLResources.mm`) + `PhxFenceBatch::_dispatched` & `dealloc`/error-path abort (`PhxMTLCommand.mm`) |
| **P1** | #3 | `draw->_baseVertex` lacked `INT32_MIN..INT32_MAX` check before narrowing to `int32_t` | Added signed 32-bit range validation in `phxExecRenderBatch` (`PhxMTLCommand.mm`) |
| **P1** | #4 | `PhxMTLHeap::maxAvailableSizeWithAlignment:` lacked power-of-two & overflow checks | Validated `(a & (a - 1)) == 0 && a <= _size` and checked `_usedSize <= NSUIntegerMax - (a - 1)` (`PhxMTLResources.mm`) |
| **P1** | #5 | `dma_fill_chunked` omitted leading `ACQUIRE_MEM` after IB slot split on universal GFX ring | Removed `if (ip_type == PHX_AMDGPU_HW_IP_COMPUTE)` guard so GFX ring slot splits always emit leading `ACQUIRE_MEM` (`PhxMTLCommand.mm`) |
| **P2** | #1 | `PhxMTLHeap::newBufferWithLength:options:` round-up wrap & `PhxMTLBuffer::allocatedSize` returned full heap BO size | Guarded `length > _size` / wrap before rounding; returned `_length` for heap-backed buffers (`PhxMTLResources.mm`) |
| **P2** | #2 | Heap DS alignment verification & `MTLHeapTypePlacement` check | Verified `(baseVa & (lay.alignment - 1)) == 0` in `initWithHeap:offset:descriptor:`; restricted offset placement methods to `MTLHeapTypePlacement` (`PhxMTLResources.mm`) |
| **P2** | #3 | `D16_UNORM` depth clear `NaN` clamp UB | Switched to `!(batch->_clearDepth > 0.0) ? 0.0 : ...` (`PhxMTLCommand.mm`) |
| **P2** | #4 | Defensive `phx_ds_layout.cpp` plane-bound & 4-byte alignment checks | Changed `s_off > total_size` to `>=`, verified `surf_slice_size > 0 && <= s_off`, and verified `z_size`/`s_size` 4B alignment |
| **P2** | #5 | `PhxMTLPipeline.mm` depth/stencil attachment format plane validation | Verified `depthAttachmentPixelFormat` has a depth plane and `stencilAttachmentPixelFormat` has a stencil plane |

### Verified Post-Fix Metrics (2026-12-23, ZERO Vulkan / ZERO RADV / ZERO LLVM)
- **Build & Hygiene**: `make -j8 all` 0 warnings, `LC_BUILD_VERSION minos 15.0 / sdk 26.5`, `codesign --verify --strict` PASS, `nm -gU` strictly 2 ObjC symbols, `otool -L` system libs/frameworks only.
- **Unit & Compiler Suites (`ASan+UBSan` clean)**: `test_va_alloc`, `test_pm4_unit`, `test_gfx_pm4_unit` (332 dw preamble), `test_planner_unit`, `test_air_parse`, `test_gfx_compile_unit` (0 failures, CoreImage CS tex/img + cache hit, SkyLight 6/7 `[[stage_in]]` VS + `HALF2+UCHAR4_NORM+PER_INSTANCE+CONSTANT`) — **ALL PASS**.
- **Live Radeon 780M Hardware Suites (`hang_kills delta == 0`, `STATUS=0x00000000`, `ring flushes 0`)**:
  - `test_hw_compute`: **3/3 consecutive runs × 4/4 PASS** (31–413 µs)
  - `test_air_aco_hw`: **52/60** CoreImage compiled (up from 11/60), **52/52** `.phxaco` v2 cache hits (`2.36 ms`, `0.045 ms/shader`), **3/3** live Apple AIR kernels bit-exact
  - `test_hw_render --stage safe`: **ALL 12 stages PASS** (`r1_nopws` + `r2_nopws`)
  - `test_bundle_mtlprobe` (**3/3 consecutive runs × 7 suites**): Tests 1–4, 5 (`hang_kills delta == 0`), 6 (7/7 Gate #4 regressions), and **7 (6/6 M5A suites: 7a BlendColor+InvBlendColor+writeMask `BGRA=(255,0,128,255)`, 7b VertexDesc+U16 indexed+`baseVertex=3` `BGRA=(0,255,0,255)`, 7c `Depth32Float+Stencil8` `SW_64KB_Z_X` `BGRA=(0,255,255,255)`, 7d NV12 `IOSurface` FS sampling `BGRA=(50,100,200,255)`, 7e Compute `texture2d` read+write `4096/4096`, 7f `MTLHeap`+`MTLFence` `1024/1024`)** — **100% PASS**.

### Tracked for Milestone 5B (Opt-in A/B Switcher & Live Desktop Bring-Up)
- Remaining P2 polish from Gate #5A (`phx_shader_cache.cpp` redundant slash normalization, `bindless_image_{load,store}` defensive check in `phx_aco_pipeline.cpp`, avoid precompiling `(32,1,1)` compute variant when `reqd_workgroup_size` differs).
- `NVMTLDevice` drop-in class shim + opt-in `scripts/macos/switch_metal_driver.sh --native | --radv`. Live `NVMTLDriver.bundle`, kexts, and `OC_EFI` remain **completely untouched**.

---

## Gate #5B — SkyLight 31/31, Real-App Readiness & Drop-In `NVMTLDriver.bundle` A/B Switcher

**Date:** 2026-12-23
**Reviewer:** Fresh read-only `research` subagent (`code-review-skill` methodology)
**Initial Verdict:** **Request Changes** (0 P0 Critical, 5 P1 High, 7 P2 Medium, 7 P3 Low) -> **All 5 P1 + key P2/P3 fixed & re-verified**

### Milestone 5B Highlights
- **Compiler Upgrades (`phx_gfx_compiler.h`, `phx_aco_gfx.cpp`, `phx_aco_pipeline.cpp`, `phx_shader_cache.cpp`)**:
  - Graphics function constants forwarded into `air_to_nir` (`phx_compile_metallib_vertex_v2`/`fragment_v2`); hardware `[[color(0)]]` framebuffer fetch (slot `192` -> 256-bit SRD at `res_table_va + 1312`); `nir_intrinsic_load_frag_coord` lowered into GFX11 separate `xy`/`z`/`frcp(w_rcp)`; built-in null PS for depth/stencil-only pipelines (`code_dw=6`).
  - SkyLight archive compile sweep: **7/7 VS + 24/24 FS (3/3 `fb_fetch`) = 31/31 (100%)**.
  - Closed Gate #5A P2s: trailing-slash normalization in `ensure_parent_dirs`, pre-lower `bindless_image_{load,store,size}` check, and `_primaryWG[3]` tracking.
- **Formats, Sampler SRD & Real-App SPIs (`gfx11_gfx_regs.h`, `gfx11_gfx.{h,c}`, `PhxMTL{Internal,Device,Pipeline,Resources,Command}.*`)**:
  - Added `RGB10A2_UNORM`, `BGR10A2_UNORM` (`SWAP_ALT`/`ZYXW`), and sampleable-only `A8_UNORM`.
  - Fixed GFX11 Sampler SRD `FORCE_UNNORMALIZED` (bit 15), full wrap modes (`WRAP=0`, `MIRROR=1`, `CLAMP_LAST_TEXEL=2`, `MIRROR_ONCE_LAST_TEXEL=3`, `CLAMP_BORDER=6`), and border colors (`TRANS_BLACK=0`, `OPAQUE_BLACK=1`, `OPAQUE_WHITE=2`), enabling **`CoreImage` (`CIGaussianBlur + CIColorControls`)**.
  - Added `copyIOSurfaceSharedTextureProperties:`, `newSharedTextureWithHandle:`, CoreImage DAG/extern/filter bridge + NN guard, buffer-backed 2D textures, odd-pitch/sub-page `IOSurface` shadow fallback, `CAMetalLayer` `presentDrawable:` ordering before `Completed`, `PhxMTLDepthStencilState` SPIs (`readsDepth`/`writesDepth`/`readsStencil`/`writesStencil`), and `PhxMTLDevice` explicit `objc_msgSendSuper` targeting `[PhxMTLDevice class]`.
- **Drop-In `NVMTLDriver.bundle` & Safe A/B Switcher (`PhxNVMTLAlias.mm`, `PhxNVMTLDriver_Info.plist`, `scripts/macos/switch_metal_driver.sh`)**:
  - Staged separately at `.../PhxGPU/Native/NVMTLDriver.bundle` leaving stock RADV untouched; global kill-switch `/Users/Shared/gpu/phx-native-off`, `WindowServer` opt-in gate `/Users/Shared/gpu/phx-native-windowserver`, and `/Library/GPUBundles/nvmtl-allow.txt` deny-list.

### Fixed Gate #5B Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | `switch_metal_driver.sh` TOCTOU (verified build dir before root copy), non-atomic bundle swap without rollback trap, silent `otool -L` error, missing `Info.plist`/symlink checks | Verify *after* `ditto --noqtn` into root-owned staging dir, capture `otool -l`/`-L`/`nm -gU` exits explicitly, validate `Info.plist` keys and reject symlinks, refuse `--install` while `--native` active, and add `EXIT` rollback trap |
| **P1** | #2 | `cmd_native_ws()` symlink-following `touch`/`chmod` as root & `atomic_relink()` predictable temp symlink / `mv -f` directory trap | Reject symlinked `/Users/Shared/gpu` and flag, use `install -m 0644 -o root -g wheel /dev/null`, and switch `atomic_relink()` to `mktemp` + `mv -fh` with non-symlink refusal |
| **P1** | #3 | Missing `buf->_heapOffset` at 9 buffer VA/CPU sites in `PhxMTLCommand.mm` | Added `phx_buf_gpu_va()` and `phx_buf_cpu_ptr()` adding `_heapOffset` at all 9 sites; added `Test 7f` sentinel regression check (`buf0@0` untouched while `buf1@4K` runs) |
| **P1** | #4 | `_iosurfaceShadow` data race, same-pass `rt` overwrite, and partial-write clobber (`replaceRegion:`, `MTLLoadActionDontCare`, blit dest) | Guarded shadow sync & CPU region ops with `@synchronized(syncRoot)`, skipped `phxSyncFromIOSurface` when `tex == rt`, synced host before partial `replaceRegion:` / `MTLLoadActionDontCare` / partial blit dest, deduped blit syncs |
| **P1** | #5 | Unsynchronized strong ARC `_completionQueue` ivar (UAF race + unused) | Guarded getter/setter with `@synchronized(self)` and dispatched completion handlers onto `_completionQueue` when non-nil |
| **P2** | #6 | `PhxNVMTLAlias.mm` deny-list >255B line splitting & fail-open `fopen` errors | Drained overlong lines and treated only `ENOENT` as absent |
| **P2** | #7 | `phxSwapToAppleFunctions:error:` silently dropped `constantValues` | Explicitly returned `MTLLibraryErrorUnsupported` when `_funcConstEntries.count > 0` |
| **P2** | #9 | `PhxMTLPipeline.mm` function constant SPI ivar readers lacked instance-size bounds, readability probe, and overflow errors | Added `class_getInstanceSize` checks, `mach_vm_read_overwrite` probe, and `NSError` on overflow/index `> UINT32_MAX` |
| **P2** | #12 | `phxSync*IOSurface` lacked runtime `planeCount`/bounds checks & `init` overflow hardening | Added full runtime `planeCount` + `allocSz` bounds checks in both `phxSync*IOSurface` and overflow-safe subtraction in `init` |
| **P3** | #14/#16 | `scan_nir_usage()` omitted `bindless_image_{load,store,size}`; `rootResource` returned `nil` for buffer-backed textures | Added the 3 cases in `phx_aco_pipeline.cpp` and returned `_parentBuffer` in `rootResource` |

### Verified Post-Fix Metrics (2026-12-23, ZERO Vulkan / ZERO RADV / ZERO LLVM)
- **Build & Hygiene**: `bash -n switch_metal_driver.sh` clean; `make -j8 all` 0 warnings; BOTH `PhxNativeMTLDriver.bundle` & `NVMTLDriver.bundle` pass `minos 15.0`, system libs only, strictly 2 exported ObjC symbols each, `codesign --verify --strict` PASS.
- **Unit & Compiler Suites**: `test_va_alloc`, `test_pm4_unit`, `test_gfx_pm4_unit` (incl. `FORCE_UNNORMALIZED`/wrap/border checks, ASan+UBSan clean), `test_planner_unit`, `test_air_parse`, `test_gfx_compile_unit` (**SkyLight 7/7 VS + 24/24 FS (3/3 `fb_fetch`) = 31/31**, `SUMMARY: 0 failure(s)`).
- **Live Radeon 780M Hardware & Stability (`kills=0`, `STATUS=0x00000000`, `ring flushes 0`, `timeouts 0 max 3 us`)**:
  - `test_hw_compute`: **4/4 PASS**; `test_air_aco_hw`: **PASS**; `test_hw_render --stage safe`: **ALL PASS**.
  - `test_bundle_mtlprobe` (**3/3 runs × 7 suites**): incl. `Test 7f` (`buf0+buf1@4K+tex` sentinel exact `1024/1024`) and **all 7/7 `Test 7g` M5B sub-tests** (`7g-1` func const, `7g-2` `fb_fetch`, `7g-3` depth-only null PS, `7g-4` `BGR10A2Unorm`, `7g-5` `A8Unorm`, `7g-6` buffer-backed 2D tex, `7g-7` odd-pitch `IOSurface` shadow fallback) — **100% PASS**.
  - `test_m5b_apps` (**2/2 runs**, standalone): `CoreImage` (`CIGaussianBlur + CIColorControls`, `nonZero=65536`, `midTone=27670`, `center=(132,132,132,255)`), `CAMetalLayer` (`red=32640 blue=32896 completedHandler=1`), `CVMetalTextureCache` NV12 (`(130,130,130,255)` exact) — **100% PASS**.

### Remaining Known Limitations (Deferred to Future Milestone)
- `P2 #8`: `newSharedTextureWithHandle:` currently returns Apple `MTLIOAccelTexture` (needs wrapping into `PhxMTLTexture` if shared cross-process handles are passed back to Phx encoders).
- `P2 #10`: Mixing `ClampToZero` with `ClampToBorderColor(Opaque*)` on S/T axes shares a single GFX11 `BORDER_COLOR_TYPE`.
- `P2 #11`: Timed `presentAtTime:` / `presentAfterMinimumDuration:` run synchronously on `_execQueue` before `Completed`.
- `P3 #13`: `fb_fetch` flushes prior draws/clears (`pm4_emit_gfx_flush_cb_db`), not intra-draw overlapping triangles on non-TBR GFX11 IMR.
- `P3 #18/#19`: `newLibraryWithStitchedDescriptor:error:` only swaps `desc.functions` (not `functionGraphs`); `test_m5b_apps` presentation ordering check can be tightened with a stub drawable.

---

## Gate #6A — Milestone 6A: Real-App Shader Audit, Performance Tuning, 2D-Array Textures & Crash Closure (2026-12-23)

- **Reviewer**: Fresh `research` subagent (`NativeMetal M6A Code Reviewer`, `4e829539-0fa9-4148-a1f5-e452f35e48e1`) following `code-review-skill/SKILL.md`.
- **Scope**: `gfx11_gfx_regs.h`, `gfx11_gfx.h`, `gfx11_gfx.c`, `phx_aco_pipeline.cpp` (`v5`), `phx_aco_gfx.cpp`, `bitcode_reader.cpp`, `air_to_nir.cpp`, `PhxMTLInternal.h`, `PhxMTLDevice.mm`, `PhxMTLResources.mm`, `PhxMTLCommand.mm`, `test_gfx_pm4_unit.c`, `test_bundle_mtlprobe.mm`, `bench_radv_vs_native.mm`, `sweep_real_apps.cpp`.
- **Verdict**: **Conditional Approve -> ALL P0/P1/P2 FIXED (0 P0, 3 P1 fixed, 6 P2 fixed, P3 noted)**.

### Explicitly Verified Safe
- `PHXN_PLACED_ZEROED` userspace `memset` skip (`PhxBringup_wujie14.cpp:4738-4777` unconditionally runs kernel `bzero`).
- `air.quad_shuffle_rotate_down.` / `air.quad_shuffle_rotate_up.` match Metal 2.1+ wrap semantics.
- `initWithDevice:descriptor:iosurface:plane:` has no `_bo` leak or missing `IOSurfaceUnlock`.
- `gfx11_make_image2d_srd` (`GFX11_SQ_RSRC_IMG_2D_ARRAY=13u`, natural 256B linear pitch, `DEPTH=layers-1`, `PITCH_MSB=0`), `PA_SC_BINNER_CNTL_0`, and GL2 LRU cache control are safe on GFX11.0.3 without DCC/HTILE/PWS.
- `PhxRenderBatch._colorSlice0` preserved across fence continuations, overflow-checked, and forwarded to `RGBA16Float` CPU clear & `fb_fetch`.
- `kCompilerRev = "phx-aco-mesa-85fda3b3-gfx1103-v5"` cleanly invalidates stale pre-M6A cache entries.

### Fixed Gate #6A Findings

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | `bitcode_reader.cpp`: unchecked `align_enc` shift UB (`>= 33`) & missing forward-ref trailing `val_type` skip for `FN_INST_STORE_OLD (24)` | Added `align_enc > 30u` bounds checks at load & store sites and skipped trailing type ID when `fwd` is true |
| **P1** | #2 | `phx_aco_gfx.cpp`: `scan_unsupported_gfx_ops` missed `image_deref_{size,atomic,atomic_swap,samples}` and `bindless_image_*` | Rejected all `image_deref_*` and `bindless_image_*` in both `scan_unsupported_gfx_ops` and `check_nir_supported_gfx_post_lower` |
| **P1** | #3 | `PhxMTLCommand.mm`: `CopyTexToTex` coerced `sliceCount == 0` / `levelCount == 0` to `1` | Early `break;` when `op->_sliceCount == 0u || op->_levelCount == 0u` |
| **P2** | #1 | `PhxMTLResources.mm`: `allocatedSize` ignored `_arrayLength` for heap-backed `2DArray` textures | Returned `_sliceBytes ? (_sliceBytes * _arrayLength) : (_bytesPerRow * _height)` |
| **P2** | #2 | `PhxMTLResources.mm`: `parentRelativeSlice` hardcoded to `0u` on sliced views | Added `_parentRelativeSlice = sliceRange.location` ivar & accessor (verified `== 2u` in Test 8a) |
| **P2** | #3 | `PhxMTLResources.mm`: `phxSync*IOSurface` / `replaceRegion:` / `getBytes:` only walked one `_parentTexture` level | Added `-phxSyncRoot` helper walking to the root texture |
| **P2** | #4 | `phx_aco_pipeline.cpp` / `phx_aco_gfx.cpp`: `kMaxLinkedMods = 64u` checked only on outer loop & base-name fallback risked wrong C++ overload | Checked `parsed_cache.size() >= kMaxLinkedMods` inside inner loop and required exact mangled match (`allow_base_fallback=false`) |
| **P2** | #5 | `PhxMTLCommand.mm`: blit `syncedShadows` keyed on `PhxMTLTexture *` instead of `IOSurfaceRef` | Keyed dedup set on `[NSValue valueWithPointer:tex->_iosurface]` |
| **P2** | #6 | `PhxMTLCommand.mm`: persistent `_execRingBo`/`_execIbBo` reused after non-zero `phx_wait_seq` failure | Cleared `mtlDev->_execRingBo`/`_execIbBo` & cleared `borrowed` flags on non-zero `phx_wait_seq` so destructor frees safely after kernel drain and next CB allocates fresh BOs |
| **P3** | #3/#5 | `test_bundle_mtlprobe.mm` `view2` nil check before `getBytes:`; `phx_aco_gfx.cpp` missing explicit `<memory>`/`<unordered_map>` | Checked `!view2 || view2.parentRelativeSlice != 2u` before `getBytes:` and added explicit includes |

### Verified Post-Fix Metrics (2026-12-23, ZERO Vulkan / ZERO RADV / ZERO LLVM)
- **Build & Hygiene**: `0` warnings; BOTH `PhxNativeMTLDriver.bundle` & `NVMTLDriver.bundle` pass `minos 15.0`, zero Vulkan/RADV/LLVM, strictly 2 exported ObjC symbols each, `codesign --verify --strict` PASS.
- **Unit & Compiler Suites**: `test_va_alloc`, `test_pm4_unit`, `test_gfx_pm4_unit` (incl. `SQ_RSRC_IMG_2D_ARRAY`, ASan+UBSan clean), `test_planner_unit`, `test_air_parse`, `test_gfx_compile_unit` — **ALL PASS**.
- **3,750-Shader Real-App Corpus (`sweep_real_apps`, Phase 3)**:
  - **All 84 `SIGSEGV` (`pack_32_2x16`) crashes eliminated.**
  - **VideoFusion (剪映)**: 169 `.metallib`s, 0 parse_fail, 0 crashes, standalone **203/203 (100%)** (`libVEMtl.metallib` uses dynamic companion libs `libVEMtlCore_*_dy.metallib`, 164 unresolved).
  - **Apple MPS (Geekbench 7 backend)**: **2,654 -> 2,964 / 3,312 (`80.1% -> 89.5%`, +310 shaders)**; remaining 58 `sig=6` aborts diagnosed as missing `nir_lower_subgroups` (`@shuffle_down`, deferred to M6B).
  - **Adobe Photoshop CrmSdk**: **33/71 (46.5%, 10 crashes) -> 43/71 (60.6%, 0 crashes)**.
- **Live Radeon 780M Hardware & Stability (`hang_kills delta == 0`, `STATUS=0x00000000`, `ring flushes 0`, `timeouts 0 max 3 us`)**:
  - `test_hw_compute`, `test_air_aco_hw`, `test_hw_render --stage safe`, `test_bundle_mtlprobe` (×2 cold + cache hit, incl. `Test 8a` `MTLTextureType2DArray` + `parentRelativeSlice == 2u` + blit slice `2->1`, `Test 8b` `quad_shuffle_rotate_down/up`, `Test 8c` `half2 pack_32_2x16`), `test_m5b_apps`, `bench_radv_vs_native --native` — **ALL PASS**.
- **Paired A/B Benchmark (Phase 3 vs Stock RADV)**: `cpu_submit_us` **`55.0` vs `84.0 us/CB`** (`1.53×` faster), `compute_bw_gbs` **`64.04` vs `61.01 GB/s`** (`1.05×` faster), `img_sobel_1080p_fps` **`2560.8` vs `2392.3 FPS`** (`1.07×` faster), `multi_dispatch_64_ms` `0.387` vs `0.289 ms`, `compute_lds_ms` `0.276` vs `0.183 ms`, `compute_alu_gflops` `951.7` vs `1753.4 GFLOP/s`, `gfx_quads_1080p_fps` `37.1` vs `119.6 FPS`, `coreimage_1080p_fps` `31.7 FPS (31.6 ms)` (up +44% from `22.0 FPS / 45.4 ms`) vs RADV `168.8 FPS (5.9 ms)`.
- **Deferred to M6B**: `nir_lower_subgroups` for `@shuffle_down` (58 MPS `sig=6` aborts -> `~91.2%+` MPS, 0 crashes); tiled render targets / `CoreImage` gap; VideoFusion dynamic library (`air.dyld_lib_table`) linking; P3 items (`att.level != 0` / `da.slice != 0` checks, `sweep_real_apps` crash stage attribution).

---

## Gate #6B — Milestone 6B Final Code Review & Geekbench 7.1.0 Metal 11/11 PASS (2026-12-24)

- **Reviewer**: `research` subagent (`cd1373bf-d9a9-4cab-bae1-c48d0be9d5f4`, `code-review-skill`).
- **Initial Verdict**: **CONDITIONAL PASS** (`0` P0, `2` P1, `4` P2).
- **Final Verdict**: **PASS** (**`0` P0, `0` P1 remaining**; both P1s + 1 P2 + GFX11 SQ prefetch tail padding root-cause fixed and verified on hardware with **2/2 consecutive Geekbench 7.1.0 Metal 11/11 PASS, `hang_kills delta == 0`**).

### Findings & Resolutions

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P1** | #1 | `PhxMTLCommand.mm`: `uint64_t` underflow in `1024u - ib_wgs` defeated compute IB workgroup flush cap when dispatch 0 exceeded `1024` WGs | Added `ib_wgs >= 1024u` guard plus `is_heavy_dispatch` / `ib_has_heavy` single-dispatch IB isolation (`scratch_bytes_per_wave > 0`, `totalLds >= 8192`, or `totalLds > 0 && dispatch_wgs >= 64`) |
| **P1** | #2 | `PhxMTLCommand.mm` / `PhxMTLDevice.mm` / `PhxMTLInternal.h`: timed-out persistent `_execRingBo` / `_execIbBo` freed immediately in `~PhxExecCtx()` while GPU could still read them | Added `_quarantinedBos` quarantine list (`-phxQuarantineBo:`, freed in `PhxMTLDevice::dealloc` before `phx_dev_close`); on `wrc != 0`, deduplicated quarantine of `_execRingBo`, `ring_bo`, `_execIbBo`, `ib_bo`, and `extra_bos` |
| **HW Fix** | SQ-Pad | `PhxMTLPipeline.mm`: `Super Resolution` `AMDConvolution` shader `2fc6c1ca603e` (`24,532 B`) sat 44 B below the 4 KiB page boundary (`24,576 B`), violating GFX11 SQ instruction-prefetch distance (`ac_align_shader_binary_for_prefetch`); caused the final `kills +1` `ETIMEDOUT (60)` | Added `kPhxIsaPrefetchPad = 512ull` zero-filled tail padding before 4 KiB rounding on compute, VS, and PS ISA BOs; added zero-overhead failure-only compute IB diagnostics (`frc != 0 && phx_diag_level() >= 1`). Result: `hang_kills` dropped from `+1` to **`0`** across 2 consecutive runs |
| **P2** | #4 | `phx_aco_pipeline.cpp`: `post_usage.has_global_writes` not merged back into `usage` | Added `usage.has_global_writes |= post_usage.has_global_writes;` |
| **P2** | #1–#3 | Non-blocking items documented for future hardening: `air_to_nir.cpp` `asin`/`acos` `1e-20` clamp & `atan2(±Inf,±Inf)` edge cases; `PhxMTLResources.mm` split `@synchronized(syncRoot)` lock windows on `_iosurfaceShadow`; `PhxMTLDevice.mm` `newBufferWithBytesNoCopy:` shadow-copy fallback diagnostics | Documented; deferred (non-blocking, all tests and real-app workloads pass) |

### Verified Post-Fix Metrics (2026-12-24, ZERO Vulkan / ZERO RADV / ZERO LLVM)
- **Compiler Rev**: `phx-aco-mesa-85fda3b3-gfx1103-v14` (includes strict-dominance fix in `opt_redundant_phi_cycles()` resolving `Path Tracer` `trace_bvh` mismatches).
- **Build & Dual-Bundle Hygiene**: `make -j4 all` (`-Wall -Wextra -Werror`) **0 warnings / 0 errors**; both bundles pass `minos 15.0`, zero Vulkan/RADV/LLVM/`nvmtl_translate`, and `codesign --verify --strict`:
  - `build/PhxNativeMTLDriver.bundle` UUID: `BA378DB7-9BDC-37A7-9603-6EFBECA3639F`
  - `build/NVMTLDriver.bundle` (installed apps-only `--native` mode, `WS opt-in: OFF`) UUID: `312BB543-7A18-3C80-859E-64B91890F487`
- **Full Live Test Suite**: `test_gfx_pm4_unit` (ASan+UBSan clean), `test_air_aco_hw`, `test_hw_render`, `test_bundle_mtlprobe` (incl. `Test 8a–8o`), `test_m5b_apps` — **ALL PASS** (`kills: 9 -> 9`, `bo_nomem=0`, `STATUS=0x00000000`, `tlb timeouts=0`).
- **Geekbench 7.1.0 Metal — 11/11 PASS (ZERO `failed validation`, ZERO `error code=60`)**:
  - Final Clean Run (default env): **GPU Score `15,937`** (`https://browser.geekbench.com/v7/gpu/538760`), **`hang_kills: 9 -> 9` (delta `0`)**, `bo_nomem=0`, `STATUS=0x00000000`, `tlb timeouts=0`.
  - Final `PHX_NATIVE_DIAG=1` Run: **GPU Score `15,882`** (`https://browser.geekbench.com/v7/gpu/538751`), **`hang_kills: 9 -> 9` (delta `0`)**, zero `compute IB failed`, `bo_nomem=0`, `STATUS=0x00000000`, `tlb timeouts=0`.
  - Earlier `v14` pre-SQ-pad baseline runs (isolated P1 #1 / `Super Resolution`): `16,607` (`https://browser.geekbench.com/v7/gpu/538646`) and `21,923` (`https://browser.geekbench.com/v7/gpu/538659`), both 11/11 PASS with `hang_kills +1`.

---

## Gate #7A — Milestone 7A Final Code Review & Geekbench 7.1.0 Metal **`31,304`** PASS (2026-12-24)

- **Reviewer**: `research` subagent (`937fd6dc-8942-4b4e-8828-51859e6439be`, `code-review-skill`).
- **Initial Verdict**: **CONDITIONAL PASS** (`1` P0, `5` P1, `4` P2).
- **Final Verdict**: **PASS** (**`0` P0, `0` P1 remaining**; all P0, P1, and P2 items resolved and verified on hardware with full test suite + **Geekbench 7.1.0 Metal `31,304` (+26.3% vs Stock RADV), `hang_kills delta == 0`**).

### Findings & Resolutions

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P0** | #1 | `PhxMTLResources.mm`: AB-BA lock-order inversion in tiled `phxSyncToIOSurface` fallback (`IOSurfaceLock -> _gpuSubmitLock` vs `_gpuSubmitLock -> @synchronized(bk) -> IOSurfaceLock`) | Staged pixel transfer through temporary `std::vector<uint8_t>` host buffer strictly outside locks, preserving global lock order `_gpuSubmitLock -> @synchronized(backing) -> IOSurfaceLock` |
| **P1** | #1 | `PhxMTLResources.mm`: linear `_iosurfaceShadow` `replaceRegion:` / `getBytes:` lacked continuous `syncLock` across shadow access and `phxSyncLinearToIOSurfaceLocked` | Locked shared `PhxIOSurfaceBacking` (`bk`) continuously across shadow read/write + `phxSyncLinearToIOSurfaceLocked` |
| **P1** | #2 | `PhxMTLResources.mm`: `allowDcc` did not exclude `MTLTextureUsagePixelFormatView` | Excluded `MTLTextureUsagePixelFormatView` from `allowDcc` |
| **P1** | #3 | `PhxMTLCommand.mm`: `MTLLoadActionClear` / non-uniform `clear_u` risked non-bit-universal DCC clear codes (`0001_UNORM`, `1111_FP16`) across reinterpreted formats | Emitted only bit-universal `GFX11_DCC_CLEAR_0000` / `GFX11_DCC_CLEAR_1111_UNORM`; routed `0001_UNORM` / `1111_FP16` via `DMA_FILL + DCC_UNCOMPRESSED`; emitted `DCC_UNCOMPRESSED` before non-uniform tiled `clear_u` |
| **P1** | #4 | `PhxMTLCommand.mm`: `phxMarkShadowSyncedFromGpu` ran before confirming IB/batch submit succeeded | Deferred `phxMarkShadowSyncedFromGpu` in compute, render (`LoadActionClear` + pre-pass `b2t`), and blit until IB/batch submit returned `0` |
| **P1** | #5 | `gfx11_gfx.c`: `GFX11_CB_NUM_SINT` omitted `GFX11_CB_INFO_BLEND_BYPASS` | Added `GFX11_CB_INFO_BLEND_BYPASS` for `GFX11_CB_NUM_SINT`; added regression assertion in `test_gfx_pm4_unit.c` |
| **P2** | #1–#4 | Dealloc teardown re-entrancy on `_ioSurfKeep`; `meta_alignment_log2` lower bound; conditional post-insert cache prune; `dst_bpr`/`src_bpr` overflow check | Added `_drainingDealloc` guard in `PhxIOSurfaceBacking` & `PhxMTLDevice` dealloc; checked `surf.meta_alignment_log2 >= 8u` in `phx_color_layout.cpp`; made post-insert cache prune unconditional in `PhxMTLDevice.mm`; added `dst_bpr`/`src_bpr <= UINT32_MAX` guards in tiled blits |

### Regression Tests Added
- `tests/test_gfx_pm4_unit.c`: `RGBA8_SINT` `GFX11_CB_INFO_BLEND_BYPASS` check.
- `tests/test_bundle_mtlprobe.mm`: `Test 9e-1b`, `Test 9f-1`, `Test 9f-2`.

### Verified Post-Fix Metrics (2026-12-24, ZERO Vulkan / ZERO RADV / ZERO LLVM)
- **Build & Dual-Bundle Hygiene**: `make -j4 all` **0 errors / 0 warnings**; both bundles pass `minos 15.0`, zero Vulkan/RADV/LLVM, and `codesign --verify --strict`:
  - `build/PhxNativeMTLDriver.bundle` UUID: `877520A6-C338-3FC0-BEA3-BBCC6905FF86`
  - `build/NVMTLDriver.bundle` (installed apps-only `--native` mode, `WS opt-in: OFF`) UUID: `D483EA31-E03C-3E54-AB1B-F299298D00A0`
- **Full Chained Test Suite**: `test_gfx_pm4_unit && test_air_aco_hw && test_hw_render && test_bundle_mtlprobe && test_m5b_apps && bench_radv_vs_native --native` — **ALL PASS** (`kills: 9 -> 9`, `STATUS=0x00000000`, `tlb timeouts=0`, `bo_nomem=0`).
- **8-Benchmark Final (`PhxNativeMetal` M7A vs Stock RADV)**:
  - `cpu_submit_us`: **`57.0–63.0 us/CB`** vs `84.0 us/CB` (~1.35× faster)
  - `multi_dispatch_64_ms`: `0.334–0.339 ms` vs `0.289 ms`
  - `compute_alu_gflops`: `1,532–1,672 GFLOP/s` vs `1,753.4 GFLOP/s`
  - `compute_bw_gbs`: `56.8 GB/s` vs `61.01 GB/s`
  - `compute_lds_ms`: `0.190–0.202 ms` vs `0.183 ms`
  - `img_sobel_1080p_fps`: **`2,688–2,778 FPS`** vs `2,392.3 FPS` (~1.14× faster)
  - `gfx_quads_1080p_fps`: `111.6 FPS` (`8.963 ms`) vs `119.6 FPS` (`8.36 ms`)
  - `coreimage_1080p_fps`: **`162.0–168.4 FPS`** (`5.938–6.172 ms`) vs `168.8 FPS` (`5.9 ms`) (**99.8% parity**)
- **Geekbench 7.1.0 Metal — 11/11 PASS (user-verified)**:
  - **GPU Score `31,304`** (`https://browser.geekbench.com/v7/gpu/538940`) — **`+96.4%` vs M6B (`15,937`)**, **`+26.3%` vs Stock RADV (`24,780`)**.
  - Post-run `sysctl`: `kills=9 -> 9` (**delta `0`**), `STATUS=0x00000000`, `tlb flushes 93133 stale-ack 66671 timeouts 0 max 1 us`, `pt_max=681 pt_reclaimed=26319 pt_exhaust=0 pt_fail=0 bo_nomem=0 bo_nores=0 va_nomem=0 host_ro=0`.

---

## Gate #7B — Milestone 7B Adversarial Code Review & Full Feature Matrix PASS (2026-12-24)

- **Reviewer**: `research` subagent (`9b6da62f-c9aa-45c8-addd-8566ca5cb822`, `code-review-skill`).
- **Initial Verdict**: **PASS WITH FIXES** (`1` P0, `4` P1, `6` P2).
- **Final Verdict**: **PASS** (**`0` P0, `0` P1 remaining**; all P0, P1, and safe P2 items fixed, spot-checked in source, rebuilt with 0 warnings / 0 errors, and verified on hardware incl. `NSZombieEnabled=YES`).

### Findings & Resolutions

| Severity | ID | Finding | Resolution |
|---|---|---|---|
| **P0** | #1 | `PhxMTLCommand.mm`: `phx_tiled_texture_transfer_ex` recycled/freed `stageBo` unconditionally after `submit_and_wait` timeout (GPU UAF) | Quarantined `stageBo` under `dev->_gpuSubmitLock` via `[dev phxQuarantineBo:stageBo]` when `rc != 0 && (rc == ETIMEDOUT || tgen != dev->_gpuTimeoutGen.load(...))` |
| **P1** | #1 | `phx_aco_pipeline.cpp`: compute `encode_air_inline_sampler_srd()` dropped `mip_filter`, `lod_min`, `lod_max` | Added `map_air_mip_filter_to_gfx11` and `encode_gfx11_lod_fixed8`, updating compute inline sampler SRD encoding to match `phx_aco_gfx.cpp` |
| **P1** | #2 | `PhxMTLResources.mm`: `newTextureViewWithPixelFormat:` inherited `_dccEnabled` across different pixel formats when `newBpe == _bpe` | Required `pixelFormat == _pixelFormat` to inherit `_dccEnabled` and DCC metadata |
| **P1** | #3 | `PhxMTLCommand.mm`: TOCTOU race in `phx_ensure_ext_blit_kernels()` (`_blitExtInitDone = true` set before compiling `kBlitExtSrc`) | Added `gPhxExtInitLock` with double-checked locking outside `dev->_lock` during compile; set `_blitExtInitDone = true` only after PSO install (or compile failure) |
| **P1** | #4 | `PhxMTLCommand.mm`: `PhxBlitOpGenerateMipmaps` accepted `UINT`/`SINT` formats against float-only `genmip_*` kernels | Rejected `phx_format_is_uint || phx_format_is_sint` with `ENOTSUP` |
| **P2** | #1, #2, #4–#6 | `dealloc` missing `_blitExt*` teardown; `load_barycentric_at_offset` unscanned; defense-in-depth DCC/indirect-VA checks in `gfx11_gfx.c`; OOB `in_static_init_` shadow write; `sample_count` allowing `8`; `1DArray` linear pitch check; dead inner `if (isRoot2D)` branch | Cleared `_blitExt*` ivars in `PhxMTLDevice::dealloc`; explicitly rejected `load_barycentric_at_offset`; added `gfx_va_range_ok(16/20)` and DCC array/mip/1D guards in `gfx11_gfx.c`; set `ok = false` on OOB shadow write in `air_to_nir.cpp`; restricted `is_valid_sample_count` to `{1,2,4}`; checked `natBpr` for linear `1DArray` views; removed dead `if (isRoot2D)` branch |

### Deferred Non-Blocking P2 Follow-Ups (for M7C)
- `phx_aco_gfx.cpp`: `mrt_col_fmts[i] == 0u` coerced to `32_ABGR` (preserved for `fragment_v3` compat test 6e).
- `PhxMTLCommand.mm`: `gPhxExtAuxPsos` global map retain-cycle refactor.
- `air_to_nir.cpp`: loop-header pre-pass for loop-carried mutable `ConstGlobalData` stores.
- `PhxMTLCommand.mm`: linear→sRGB re-encoding for `genmip_*` on sRGB formats (and cosmetic error string `"or 8"` at `phx_aco_gfx.cpp:2852`).

### Pre-Gate M7B Fixes Verified
- **Test 10b (MSAA 4× resolve)**: IB-boundary EOP `CACHE_FLUSH_AND_INV_TS_EVENT` flush inserted before compute MSAA resolve dispatches (`phxExecRenderBatch`).
- **Test 10c (Mipmap `SW_64KB_R_X`)**: Added `_rootMipmapLevelCount <= 1u` guard to `isRoot2D`, `isFast2D`, and `mrt_is_legacy_2d`; propagated `_rootWidth`/`_rootHeight`/`_rootMipmapLevelCount` in `write_raw_srd`.
- **Test 10g (`MTLDynamicLibrary`)**: Implemented `-[PhxMTLDynamicLibrary airData] NS_RETURNS_RETAINED` (confirmed `*_objc_retain` in `PhxMTLPipeline.o` disassembly; `NSZombieEnabled=YES` clean `EXIT=0`), `binaryData`/`exportedFunctions`/`exportedVariables`/`libraryPath`/`serializeToURL:options:error:`, and `PhxMTLLibrary._libraryType`/`_installName`.

### Verified Post-Fix Metrics (2026-12-24, ZERO Vulkan / ZERO RADV / ZERO LLVM)
- **Build & Dual-Bundle Hygiene**: `make -j4 all && make -j4 build/sweep_real_apps` **0 errors / 0 warnings**; both bundles pass `minos 15.0`, zero Vulkan/RADV/LLVM, and `codesign --verify --strict`:
  - `build/PhxNativeMTLDriver.bundle` UUID: `9A58C812-87EE-3722-A5E2-71DC44539518`
  - `build/NVMTLDriver.bundle` UUID: `D6405D57-6512-3581-BCBC-A5A9D21A1D96`
- **Offline Suites & Corpus Sweep**: `test_va_alloc`, `test_pm4_unit`, `test_gfx_pm4_unit` (ASan+UBSan), `test_planner_unit`, `test_air_parse`, `test_gfx_compile_unit` — **ALL PASS**; `sweep_real_apps`: VideoFusion **`367/367 (100.0%)`**, Photoshop CrmSdk **`71/71 (100.0%)`**, Apple MPS **`3,070/3,312 (92.7%)`**, `0` crashes.
- **Live GPU Suite (`&&` chained)**: `test_air_aco_hw && test_hw_render && test_bundle_mtlprobe && NSZombieEnabled=YES test_bundle_mtlprobe && test_m5b_apps` — **ALL PASS** (incl. `Test 10a–10g`), `hang_kills: 9 -> 9` (**delta `0`**), `STATUS=0x00000000`, `tlb timeouts=0 max 1 us`, `pt_exhaust=0`, `bo_nomem=0`, `va_nomem=0`.
