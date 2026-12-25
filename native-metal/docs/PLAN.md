# PhxNativeMetal — Radeon 780M (RDNA3 / GFX11.0.3) Native Metal Driver Plan

## Objective
Rewrite the macOS Tahoe userspace Metal driver stack for **AMD Radeon 780M (`1002:15bf`, Phoenix / GFX11.0.3)** with:
- **Zero Vulkan / Zero RADV**
- **Zero `libnvmtl_translate.dylib` / Zero `libLLVM`**
- Direct `ObjC++ Metal Bundle -> AIR->NIR->ACO (GFX1103 ISA) -> Hazard Planner -> GFX11 PM4 -> PhxBringup Build 68 ('N48N')`

## Safety Isolation Rules
1. All development stays strictly inside `native-metal/`.
2. NEVER modify live `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle`, any kernel kext, or `OC_EFI` until Milestone 5 opt-in A/B switching.
3. Every C/C++ unit compiles with `-Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -arch x86_64 -mmacosx-version-min=15.0`.
4. All offline unit tests run with `-fsanitize=address,undefined -fno-omit-frame-pointer`.
5. Every milestone MUST pass a mandatory **Code Review Gate** using `code-review-skill` (all P0/P1 findings fixed and re-tested on real hardware) before advancing.

## Architecture

```text
Metal API (MTLDevice / MTLCommandQueue / Compute / Render / Blit / IOSurface)
  │
  ▼  src/frontend/    ObjC++ Metal Bundle (MTLIOAccelDevice / MTLDeviceSPI)
  ├──▶ src/compiler/  Zero-LLVM AIR 2.4–2.9 -> Mesa NIR -> Mesa ACO -> GFX1103 ISA
  │                   (port UniXNU BSD air-to-nir + aco_pipeline + .phxaco cache)
  ▼  src/planner/     O(1) Hazard Tracker / descriptor ring / explicit cache sync
  ▼  src/pm4/         Bounds-checked GFX11.0.3 PM4 emitter + Buffer/Image/Sampler SRDs
  ▼  src/backend/     PhxBringup Build 68 ('N48N') transport + GPUVM VA allocator
```

## Milestones

| Milestone | Scope | Acceptance Gate |
|---|---|---|
| **M0 + M1** | Scaffold, `phx_va_alloc`, `phx_transport`, `gfx11_regs`, `gfx11_pm4`, unit tests, live 780M `WRITE_DATA` + `DMA_DATA` 64 KiB + real RDNA3 wave32 compute shader | ASan+UBSan pass + live 780M bit-exact + **Code Review Gate #1** |
| **M2** | Build Mesa `libnir.a` + `libamd_aco.a` + `libamd_common.a` (no Vulkan/LLVM); port UniXNU `air-to-nir` (`HAVE_FUNC_ATTRIBUTE_PACKED=1`); write `aco_pipeline.cpp` + `.phxaco` SHA-256 disk cache | Real `.metal` compute shader (FP16, atomics, global barrier) runs bit-exact on 780M + **Code Review Gate #2** |
| **M3** | `gfx11_gfx.{h,c}` (CSB init, SPI/PA/CB/DB/VGT, Image/Sampler SRDs) + `src/planner/` (O(1) hazard tracking, automatic `ACQUIRE_MEM`/`RELEASE_MEM`) | Real `.metal` VS+FS renders textured triangle to `IOSurface` (BGRA8Unorm / RGBA16Float) + **Code Review Gate #3** |
| **M4** | Clean-room `PhxNativeMTLDriver.bundle` (`MTLIOAccelDevice`, queues, buffers, textures, NV12/P010 `IOSurface`, encoders, events, AV1 auto-registration) | Standalone `dlopen` `mtlprobe` (Compute + Render) & Geekbench 7 Metal 11/11 + **Code Review Gate #4** |
| **M5** | Opt-in A/B switch `switch_metal_driver.sh --native \| --radv` + kill-switch `/Users/Shared/gpu/metal-use-radv` | Desktop 120Hz, 4-head zero-copy, Safari/Chrome/CapCut, GB7 & S0i3 comparison + **Code Review Gate #5** |
