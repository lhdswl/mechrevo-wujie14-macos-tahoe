# PhxNativeMetal — Milestone 9 Master Plan & Handoff Memory

> Authoritative handoff & architecture blueprint for starting **Milestone 9 (Metal 3 Advanced Features)** in a fresh, fast conversation with **zero memory loss**.

---

## 1. Verified Baseline Entering M9 (2026-12-25)

- **Machine & OS**: MECHREVO WUJIE 14 (Ryzen 7 7840HS / Radeon 780M `1002:15bf`, 16 GiB RAM, 512 MiB BIOS UMA, `2880×1800 @ 120Hz` eDP), macOS Tahoe `26.7.3` (`25G342`, `x86_64`).
- **Active Metal Driver**: `PhxNativeMetal` (**M0–M8D complete**, **ZERO Vulkan / ZERO RADV / ZERO LLVM** in `otool -L`; `libGLDPlugin32023` + `libLLVM` are strictly lazy `dlopen` only for legacy OpenGL-over-Metal).
  - Live installed & staged `NVMTLDriver.bundle`: UUID `E4BAFD5D-D588-3A5A-9E53-1A58B50F90C8` (`minos 15.0`, exact 2 exported symbols `_OBJC_CLASS_$_NVMTLDevice` / `_OBJC_METACLASS_$_NVMTLDevice`, `WindowServer` opt-in active).
  - Staged `PhxNativeMTLDriver.bundle`: UUID `FFA89EB1-8C11-38A0-8A0B-55332518F9F5`.
  - Compiler revs: `kGfxCompilerRev = "phx-aco-gfx-mesa-85fda3b3-gfx1103-v28"`, `PHX_GFX_CACHE_VERSION = 4u`, `PHX_SHADER_CACHE_VERSION = 5u`.
- **GitHub Sync State**:
  - Private repo (`lhdswl/nullarc-wujie14`): `105a52a` (`main`)
  - Public repo (`lhdswl/mechrevo-wujie14-macos-tahoe`): `1054761` (`main`) — includes complete VCN 4.0.2 package (`vcn_4_0_2.bin`, `scripts/macos/runtime/vcnup/`, `scripts/macos/install_vcn.sh`) and `PhxNativeMetal` source + prebuilt signed bundle.
  - **Public sync tip**: Always clone public repo with `git clone --filter=blob:none --no-checkout --depth 1` before syncing `build-cache/public-export/mechrevo-wujie14-macos-tahoe/` to avoid slow GitHub download throttling (`2–14 KiB/s`).
- **Measured Metrics (Do Not Regress!)**:
  - **Geekbench 7.1.0 Metal**: `11/11 PASS` — **`31,304`** (`+26.3%` over stock RADV `24,780`).
  - **4-Gate Release Suite** (`bash scripts/macos/verify_native_metal_release.sh --full --staged`): **`PASS=17 WARN=0 FAIL=0`** (Gate 1 hygiene/codesign/zero-Vulkan; Gate 2 M7C 15/15; Gate 3 16/16 real macOS Tahoe icons incl. Calendar; Gate 4 VCN 4.0.2 H.264/HEVC 8&10b 4K/VP9/AV1 + DCN 3.1.4 zero-copy).
  - **M8 Hardware Suite** (`./native-metal/build/test_m8_features native-metal/build/PhxNativeMTLDriver.bundle`): ALL PASS (M8A BC1-BC7, M8B D24S8/MSAA4x, M8C ArgBufs, M8D image_atomic/tbuf/pull-model/8x MSAA, OpenGL SPIs, Skia Stencil-then-Cover `ref=0` & PS `[[stencil]]`, Metal Table 5.4 int->float vertex attributes & R8Unorm glyph atlas).
  - **Kernel GPU Health**: `debug.phx_hang_stat: kills=0`, `debug.phx_gcfault_stat: STATUS 0x00000000`, `debug.phx_vm_diag: pt_exhaust=0 / bo_nomem=0`, `debug.phxfb_zc_faults=0`, `debug.phxvcn=1` (`stuck 0`).

---

## 2. Hard-Won Invariants & Watch Items (Do Not Regress!)

1. **Skia / Chromium SVG Icons (`gfx11_gfx.c`)**: `DB_STENCILREFMASK.STENCILOPVAL` MUST stay fixed at `1u` (never `s_ref`); `REPLACE_TEST` uses `STENCILTESTVAL`, whereas `ADD_WRAP`/`SUB_WRAP`/`ADD_CLAMP`/`SUB_CLAMP` add/subtract `STENCILOPVAL`.
2. **Seatbelt Sandboxes (`PhxMTLCommand.mm`)**: NEVER call `[dev newLibraryWithSource:]` inside driver internal paths (Electron/WebKit Seatbelt sandboxes deny writes to `monolithic_metal.pcm`). Any new internal compute/blit/BVH/ICB/tessellation kernels MUST be compiled at build time into embedded `MTLB` byte arrays (following `native-metal/tools/gen_builtin_metallibs.mm` -> `src/frontend/phx_builtin_blit_metallibs.h`) and loaded purely from memory via `[[PhxMTLLibrary alloc] initWithDevice:dev mtlbData:...]`.
3. **Metal Table 5.4 Vertex Attribute Decoding (`phx_aco_gfx.cpp`)**: `lower_vertex_inputs()` MUST inspect `nir_intrinsic_dest_type(intr)` to auto-convert integer `MTLVertexFormat`s (`Char`/`UChar`/`Short`/`UShort`/`Int`/`UInt`) to `f32`/`f16` when bound to `float`/`half` shader inputs, and set missing `.w` to `1.0f` for float attributes vs `1` for integer attributes.
4. **Always Bump `kGfxCompilerRev` / `kCompilerRev`** whenever NIR lowering or ACO codegen changes, so stale on-disk `.phxaco` caches automatically invalidate.
5. **Strict Safety**:
   - NEVER touch live `WindowServer` directly during testing, NEVER reboot automatically, NEVER touch `OC_EFI` / Linux / Windows / rEFInd partitions unless explicitly requested for kext upgrades.
   - NEVER link `libvulkan`, `libLLVM`, or `libnvmtl_translate`.
   - NEVER run `lldb` (hangs on `debugserver`).
   - ALWAYS check `debug.phx_hang_stat` & `debug.phx_gcfault_stat` after every hardware run, and pass `verify_native_metal_release.sh --full --staged` + `code-review-skill` gate after each milestone.
6. **Watch Item — Clamshell Sleep with ToDesk / Heavy Metal Clients**:
   - On 2026-12-25 03:29, closing the lid while ToDesk (OpenGL/ScreenCapture) + pre-reboot `WindowServer` (`58D10D40`) were active caused `[WindowServer timed out(30000 ms)] [ToDesk timed out(30000 ms)] [PhxBringup SetState(0) 5088 ms]` and `s0i3=0`, freezing on wake at 03:42 (whereas 01:00 and 02:17 sleeps without ToDesk succeeded `s0i3=1`).
   - Worth auditing `PhxMTLCommand.mm` / `phx_transport.c` `kIOReturnNotReady` (`EAGAIN`) behavior during `PhxBringup::setPowerState(0)` suspend if a sleep stall ever recurs without ToDesk.

---

## 3. Milestone 9 Roadmap (Metal 3 Advanced Features)

All 5 sub-milestones have native hardware & Mesa ACO (`build-cache/mesa-aco/`) support on Radeon 780M (GFX11.0.3 / RDNA 3). Four and a half are **100% pure userspace** (zero kext changes); only hardware `TFE` residency reporting (`is_resident()`) in M9B optionally adds ~15 lines (`AMDGPU_PTE_PRT` bit 51) to `PhxBringup` Build 69.

| Sub-Milestone | Feature | Kext Change? | Hardware / ACO Foundation Already Verified | Core Implementation Scope |
|---|---|---|---|---|
| **M9A** | **Indirect Command Buffers (ICB)** (`MTLIndirectCommandBuffer`) | **None** | GFX11 `PKT3_INDIRECT_BUFFER` chaining + `PKT3_DRAW_*_INDIRECT` / `PKT3_DISPATCH_INDIRECT` + embedded precompiled compute `MTLB` | 1. `PhxMTLIndirectCommandBuffer` (fixed-stride slot BO) + CPU `MTLIndirectRenderCommand` / `MTLIndirectComputeCommand` encoders.<br>2. `air-to-nir`: lower `air.icb.*` intrinsics for GPU-driven encoding into slot SSBO.<br>3. `PhxMTLCommand.mm`: `executeCommandsInBuffer:` (direct PM4 emit for CPU-encoded ICB + precompiled compute kernel PM4/indirect-arg expander for GPU-encoded ICB) + Argument Buffer binding.<br>4. Flip `supportIndirectCommandBuffers = YES`. |
| **M9B** | **Sparse Textures** (`MTLResourceStateCommandEncoder`) | **None** (basic); optional +15L Build 69 `PTE_PRT` for HW `is_resident()` | `PhxBringup` Build 68 `doVa` already supports 4 KiB-granularity `PHX_AMDGPU_VA_OP_MAP / UNMAP` at arbitrary `offset_in_bo` | 1. Reserve 64 KiB-aligned GPU VA for sparse `SW_64KB_*` textures; map unmapped tiles to shared read-only 64 KiB zero-page BO (zero VM faults).<br>2. `PhxMTLResourceStateCommandEncoder`: `updateTextureMapping:` / `updateTextureMappings:` dynamically unmap/map 64 KiB tiles from `MTLHeap` BOs.<br>3. Expose `sparseTileSizeInBytes = 65536` & `sparseTileSizeWithTextureType:...`.<br>4. Optional Build 69: `AMDGPU_PTE_PRT` (bit 51) + `air-to-nir` `sparse_color<T>.is_resident()` (`TFE`). |
| **M9C** | **Tessellation** (`drawPatches` / `[[patch]]`) | **None** | Metal has NO Hull Shader (compute writes `MTLQuad/TriangleTessellationFactorsHalf` buffer); Mesa ACO already has `MESA_SHADER_TESS_EVAL` (`SWStage::TES`) | 1. `air-to-nir`: `[[patch(quad/triangle, N)]]` entry points, `[[position_in_patch]]` (`nir_load_tess_coord`), `patch_control_point<T>` fetch.<br>2. `phx_aco_gfx.cpp` + `gfx11_gfx.c`: either GFX11 HW tessellator (pass-through HS + `VGT_TF_PARAM` + ACO TES) or embedded precompiled Compute tessellator + Indirect Draw PTVS.<br>3. Frontend: `setTessellationFactorBuffer:`, `drawPatches:`, `drawIndexedPatches:`, pipeline tessellation factor step/partition modes. |
| **M9D** | **Mesh & Object Shaders** (`MTLMeshRenderPipelineDescriptor`) | **None** | Radeon 780M natively supports RDNA 3 NGG Mesh Shaders; Mesa ACO already has `MESA_SHADER_MESH` (`SWStage::MS`) | 1. `air-to-nir`: Metal 3 `object` & `mesh` entry points + `metal::mesh` / `mesh_grid_properties` AIR intrinsics (`set_primitive_count`, `set_vertex`, `set_primitive`, `set_index`, `object_data` payload).<br>2. `phx_aco_gfx.cpp` + `gfx11_gfx.c`: compile `mesh` directly via ACO `MESA_SHADER_MESH` (NGG HW) + `PKT3_DISPATCH_MESH_DIRECT / INDIRECT_MULTI`; compile `object` as Compute Shader writing payload + indirect mesh grid dims for 2-stage dispatch (zero ACE Task Ring kext changes).<br>3. Frontend: `newRenderPipelineStateWithMeshDescriptor:` + `drawMeshThreadgroups:` / indirect variant. |
| **M9E** | **Hardware Ray Tracing** (`MTLAccelerationStructure` + `intersector` / `rayquery`) | **None** | Every 780M CU has RDNA 3 HW RT units; Mesa ACO already supports **`aco_opcode::image_bvh64_intersect_ray`** (`nir_intrinsic_bvh64_intersect_ray_amd`) | 1. `PhxMTLAccelerationStructure` + `PhxMTLAccelerationStructureCommandEncoder`: embedded precompiled Compute `MTLB` LBVH/SAH BVH4 builder (Morton sort -> GFX11 HW BVH4 internal/triangle/AABB/TLAS instance nodes + refit + compact + `accelerationStructureSizesWithDescriptor:`).<br>2. `air-to-nir`: lower `metal::raytracing::intersector` (`air.raytracing.*`) to stack-based BVH traversal emitting `nir_intrinsic_bvh64_intersect_ray_amd`.<br>3. `MTLIntersectionFunctionTable` + `supportsRaytracing = YES` / `supportsRaytracingFromRender = YES` (unlocks Blender Cycles Metal HW RT & Metal RT demos). |

---

## 4. Per-Milestone Acceptance Protocol

For EACH sub-milestone (`M9A` through `M9E`):
1. Implement + compile with `-Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=15.0` (embedded `MTLB` via build tool if adding internal kernels).
2. Add dedicated hardware tests in `native-metal/tests/test_m9_features.mm` (plus offline ASan+UBSan unit tests where applicable) and verify bit-exact results on live Radeon 780M.
3. Run `code-review-skill` audit and fix all P0/P1 findings.
4. Run full 4-gate regression:
   - `./native-metal/build/test_m8_features native-metal/build/PhxNativeMTLDriver.bundle`
   - `./native-metal/build/test_m9_features native-metal/build/PhxNativeMTLDriver.bundle`
   - `bash scripts/macos/verify_native_metal_release.sh --full --staged` (`PASS=17 WARN=0 FAIL=0`, `kills=0`, `gcfault STATUS=0x0`, zero Vulkan/RADV/LLVM).
5. Install via `sudo bash scripts/macos/switch_metal_driver.sh --upgrade-ws` only after all gates pass.


---

## 4. Completion Record (DONE — 2026-12-25)

All 5 sub-milestones (**M9A ICB**, **M9B Sparse Textures**, **M9C Tessellation**, **M9D GFX11 Fast-Launch-2 NGG Mesh & Object Shaders**, **M9E RDNA 3 `bvh64_intersect_ray_amd` Hardware Ray Tracing + Precompiled GPU Compute BVH4 Builder + `MTLIntersectionFunctionTable`**) passed live hardware verification (`test_m9_features`: **0 failures**, `test_m8_features`: **ALL PASS**, `test_m7c_windowserver`: **15/15 PASS**, `verify_native_metal_release.sh` Gates 1–3 + GPU/DCN/VM checks PASS) after resolving all **12 P0 + 14 P1** code review findings, with **ZERO Vulkan / ZERO RADV / ZERO LLVM** and **ZERO runtime `newLibraryWithSource:`**.

- **Staged Signed Bundles (`x86_64`, `minos 15.0`, `codesign --verify --strict`)**:
  - `NVMTLDriver.bundle` (`native-metal/build/` & `scripts/macos/build-out/native-metal/`): UUID `3DA71545-AF18-3E44-93F5-6400D4AB4C4A` (`GFX v33`, `Compute v29`, exact 2 exported symbols).
  - `PhxNativeMTLDriver.bundle` (`native-metal/build/`): UUID `2C612452-CAFA-3A40-92DE-42E3B72D9145`.
