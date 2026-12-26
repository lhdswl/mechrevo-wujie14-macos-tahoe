# MECHREVO WUJIE 14 (Ryzen 7 7840HS / Radeon 780M) — macOS Tahoe Full-Stack Bring-Up

<p align="center">
  <a href="README.md">简体中文</a> | <strong>English</strong>
</p>

[![macOS](https://img.shields.io/badge/macOS-Tahoe%2026.7.3%20(x86__64)-black?logo=apple)](https://www.apple.com/macos/)
[![NativeMetal](https://img.shields.io/badge/PhxNativeMetal-Zero%20Vulkan%20%7C%20GB7%2031%2C304%20(%2B26.3%25)-ED1C24?logo=amd)](https://browser.geekbench.com/v7/gpu/538940)
[![VCN](https://img.shields.io/badge/VCN%204.0.2-H.264%20%7C%20HEVC%20%7C%20VP9%20%7C%20System%20AV1-2ea44f)](#3-vcn-402-full-codec-hardware-acceleration-including-system-wide-av1)
[![S0i3](https://img.shields.io/badge/True%20S0i3-0.34%E2%80%930.42%20W%20(99.95%25)-0969da)](#4-true-hardware-s0i3-deep-sleep--runtime-power-management)
[![SSV](https://img.shields.io/badge/System%20Volume-Zero%20SSV%20Edits-brightgreen)](#architecture--safety-boundaries)
[![License](https://img.shields.io/badge/License-MIT%20%2F%20BSD%20%2F%20PolyForm--NC%201.0-blue)](LICENSE)

Built on top of [`luuumi-dev/nullarc`](https://github.com/luuumi-dev/nullarc), [`QiRanChenk/nullarc`](https://github.com/QiRanChenk/nullarc), and [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver), this repository shares the pure macOS MECHREVO WUJIE 14 (`1002:15bf`, stock 512 MiB BIOS UMA, `2880×1800 @ 120Hz` eDP) kernel/userspace drivers, sanitized OpenCore config, custom ACPI SSDTs, signed artifacts, and companion apps — with **zero sealed macOS SSV system volume modifications**.

---

## Highlights

| Subsystem | Active Components | Measured Live Results on WUJIE 14 (macOS Tahoe `26.7.3`) |
|---|---|---|
| **Clean-Room Native Metal 3 Driver (`PhxNativeMetal` M0–M9E, Zero Vulkan)** | `native-metal/` + prebuilt signed `scripts/macos/build-out/native-metal/NVMTLDriver.bundle` (direct GFX11.0.3 PM4 + `air-to-nir` + static Mesa ACO/NIR, **ZERO Vulkan / ZERO RADV / ZERO LLVM**) + `switch_metal_driver.sh` atomic A/B switcher | **Geekbench 7.1.0 Metal `11/11` PASS — `31,304`** ([result](https://browser.geekbench.com/v7/gpu/538940), **`+26.3%` faster than stock RADV `24,780`**); **full `WindowServer` native takeover** (16/16 real Tahoe icon gate PASS); **full Metal 3 advanced features** (M9A ICB / M9B 64 KiB PRT Sparse Textures / M9C GPU Tessellation / M9D native Mesh & Object Shaders / M9E RDNA 3 Hardware Ray Tracing `bvh64_intersect_ray_amd`); **Blender 4.5 EEVEE Next**, **CoreImage / Photo Booth `.cikernel`** (Issue #1 `air.stitching_info` + `bitCodeHash` + `MTLTextureUsageUnknown`), **ToDesk HW video remote** (Apple `_MTLCommandBuffer`-exact handler completion ordering) & **OpenGL-over-Metal** |
| **Stock RADV Fallback Baseline** | `PhxBringup` **Build 70** + `PhxAccel` + `NVMTLDriver.new` (GFX in-ring VM flush + `PFP_SYNC_ME` + lock-dropping waits + per-queue VMID eviction fixing multi-client/remote-in freezes, SPIR-V barrier fix, upstream perf pack `PR #67/#68/#73/#74/#75 P2`, compute PSO cache, IH v6.0 MSI, S0i3 wake GFXHUB/dual-queue `RELEASE_MEM` probe & multi-workgroup hang recovery) | `2880×1800 @ 120Hz` desktop **`114.4 FPS`**; Geekbench 7.1.0 Metal `24,780` ([result](https://browser.geekbench.com/v7/gpu/532221)); 24-process concurrent VMID thrash + full VCN codecs with 0 hangs / 0 faults; RADV cold `dlopen` `210.5 ms → 2.13 ms` (99× faster); MSI hit **`99.98%`**; Displays Settings `1.27s`; 4K HEIC `6–7.5×` faster |
| **4-Head 4K@60Hz HiDPI & Zero-Copy Scanout** | `PhxAccel.kext` (4-head `DCN_VM_CONTEXT15` zero-copy + off-thread VSYNC-latched async flip + `DSCL0` HiDPI + 120/60Hz + `brightness-probe` 1:1 slider sync + zero-flash wake) + `dmubboot` / `ddcbb` / `local.hdmid` | Built-in eDP `2880×1800@120Hz` + HDMI 2.0 + Dual USB-C DP all **4K@60Hz Retina HiDPI**; scanout flip **`1–6 µs/frame`** (vs `766 µs` SSE, **128–766× faster**), `zc_faults=0`; 1:1 brightness slider & full `0xc000fa00` PWM; zero display-sleep/wake flash (`+7 ms` hardware latch) |
| **VCN 4.0.2 Full Video Codec Suite (Complete Firmware, Bring-Up & System AV1)** | `hardware-profile/linux-firmware-wujie14/vcn_4_0_2.bin` + `scripts/macos/runtime/vcnup/` + **`scripts/macos/install_vcn.sh`** + `PhxVADriver.bundle` / `AMDRadeonVADriver2.bundle` / `PhxAV1VideoDecoder.bundle` + `PhxAV1Decoder.appex` + `phx_av1` CLI | **One-click complete deployment (firmware + `local.vcnboot` + all 3 VideoToolbox bundles)**; **H.264** 1080p/4K dec & enc (incl. custom 4×4/8×8 scaling-matrix `.MOV` 120/120 bit-exact); **HEVC 8-bit & 10-bit P010** dec & enc (`90–103 fps` 1080p / `52.5 fps` 4K); **VP9 8-bit & 10-bit** MD5 exact (`309 / 227 fps`); **AV1 8-bit & 10-bit** **59/59 AOM MD5 exact** + **native Safari / Chrome / QuickTime / AVFoundation `'av01'` HW decode** |
| **True Hardware S0i3 Deep Sleep** | `PhxS0ix.kext` **v21.5.0** + `SSDT-DEEPIDLE.aml` + `PhxBringup` **Build 70** + `local.phxs0ixd` + `edp-on.sh` (wake health snapshots) | Pure battery clamshell **`0.34–0.42 W`** (`99.945%` hardware S0i3 residency); 3-display True S0i3 **`141.84 s`** (`WakeTime 0.54–0.74 s`); post-wake `RELEASE_MEM` queue liveness probe + GFXHUB TLB/`CP_DEBUG` restore; single-reveal zero-flash wake; RTC DarkWake block without touching HPET IRQ 8; AC-only `0xAC` lockup fixed; `~8 s` post-wake single-channel Wi-Fi auto-reconnect |
| **Zen 4 Power, CPPC & Battery Cold-Boot Fix** | `PhxS0ix.kext` **v21.5.0** (adaptive C2/CC6 on Battery, native C1 on AC, `+2.5s` battery RSMU ALIB, AX200 ASPM L1.2) + `PhxCPPC.kext` **1.0.3** + `GFXOFF/CG` + `local.phxcppcd` | Fixed unplugged battery cold-boot `400/545 MHz` PROCHOT/EDC lock (`phxboot` `54–69s → 8s`, `throttler=0x0`, **36× faster** single-core); battery idle **`3.68–4.03 W`**; Geekbench 7 CPU **`2069` SC / `10027` MC** |
| **Native Wi-Fi / AirDrop / Instant Hotspot / Audio / Input** | `ForbiddenItlwm 0.7.0-beta.4` + `BTLEAdvFixup 0.9.13` + `BlueToolFixup` + `SimpleHDA` + SN6140 `AppleALC` + `XHCILagFix.kext` + `WujieBar.app` | Native `en0` + `awdl0` AirDrop & iPhone Instant Hotspot (`beta.4` + `0.9.13` recommended to fix `beta.2` Intel LAR / stale-queue Wi-Fi dropouts; `bluetoothd` 0 crashes); 48 kHz speakers & mic; 1K Hz wireless mouse lag reduced **1000–4000×** via Ring 0 xHCI routing; native menu bar control center `WujieBar.app` |

---

## Hardware & OS Target

| Item | Specification |
|---|---|
| **Laptop** | MECHREVO WUJIE 14 |
| **CPU / iGPU** | AMD Ryzen 7 7840HS (Zen 4 / Phoenix, 8C/16T) · AMD Radeon 780M (`1002:15bf`, rev `0xc7`, subsys `1e50:8018`, 12 CU) |
| **RAM / BIOS UMA** | 16 GiB LPDDR5-6400 · Stock 512 MiB BIOS UMA (no BIOS UMA mod required) |
| **Internal Panel** | 14" eDP `2880×1800 @ 120.00 Hz` (`3040×1889` OTG0, `60/120 Hz` + `DSCL0` HiDPI) |
| **4-Head Topology** | Head 0 `eDP` · Head 1 `HDMI 2.0` (`HPD1 0x53dc`) · Head 2 `USB-C DP #1` (`HPD2 0x53e4`) · Head 3 `USB-C DP #2` (`HPD3 0x53ec`) |
| **Wi-Fi / BT / Audio** | Intel AX200 (`8086:2723` / `8087:0029`) · Senary SN6140 (`0x14F11F87`, `layout-id=21`) |
| **Touchpad** | I2C HID `PNP0C50:00 093A:0255` on `AMDI0010:00` |
| **OS** | macOS Tahoe `26.7.3` (`25G342`, `x86_64`), OpenCore on dedicated ESP, **zero SSV modifications** |

---

## Key Technical Breakthroughs

### 1. Clean-Room Native Metal 3 Driver (`PhxNativeMetal` M0–M9E, GB7 `31,304`) & 512 MiB UMA GPUVM
- **Zero-Vulkan / Zero-RADV / Zero-LLVM Native Metal Stack** (`native-metal/`, prebuilt signed drop-in at `scripts/macos/build-out/native-metal/NVMTLDriver.bundle`): compiles Apple AIR bitcode via `air-to-nir` + static Mesa NIR/ACO/Addrlib directly to AMD GFX11.0.3 ISA and PM4 command streams. Reaches **Geekbench 7.1.0 Metal `31,304`** (`+26.3%` over stock RADV), passes 16/16 real Tahoe icon verification and full `WindowServer` takeover, supports **all Metal 3 advanced features (M9A ICB / M9B 64 KiB PRT Sparse Textures / M9C GPU Tessellation / M9D native Mesh & Object Shaders / M9E RDNA 3 Hardware Ray Tracing `bvh64_intersect_ray_amd`)**, **Blender 4.5 EEVEE Next**, **CoreImage / Photo Booth `.cikernel`** (Issue #1: `air.stitching_info` reflection, `bitCodeHash` 32B pointer ABI, `MTLTextureUsageUnknown` safe normalization), **ToDesk HW remote rendering** (`_MTLCommandBuffer`-exact handler completion ordering), **OpenGL-over-Metal** (`AppleMetalOpenGLRenderer`), precompiled embedded Seatbelt-sandbox-safe blit/tess/BVH metallibs, Skia `STENCILOPVAL=1` SVG icon fix, and Metal Table 5.4 integer-to-float vertex attribute decoding.
- **512 MiB UMA Adaptation & Non-Contiguous 4K Page Table Pool** (`scripts/macmini/PhxBringup_wujie14.cpp` Build 70): relocates PSP/TMR/SMU tables clear of the `2880×1800` GOP framebuffer, expands GPUVM to 4,096 non-contiguous 4K page tables (`~8 GiB` VA) with automatic empty-PT reclamation (`kVisTotal=2048 MiB`, `kGttCap=4096 MiB`), implements full Linux-grade GFX ring (`gq[1]`) in-ring VM flush (`pipeline_sync` + `WRITE_DATA(PFP|WR_CONFIRM)` + `WAIT_REG_MEM(PFP, ENG0)` + `PACKET3_PFP_SYNC_ME` + `ACQUIRE_MEM`, `debug.phx_gfx_ringflush=7`), replaces 3s `gpuLock`-held spin loops with lock-dropping MSI-woken waits and per-queue `HwVmid::lastSeq[3]` / `vmidFree(qmask)` isolation (eliminating multi-client/ToDesk remote-in GFX wedges & `WindowServer` watchdog convoys), adds OSSSYS IH v6.0 hardware MSI fence interrupts (`99.98%` hit rate) + kernel IH overflow auto-recovery + looped `SQ_CMD` multi-workgroup hang soft-recovery + post-S0i3 `gcS0i3RestoreIfReset()` GFXHUB recovery & unconditional dual-queue `RELEASE_MEM` wake probe (`debug.phx_wake_fence_ok`), and supports read-only `kIODirectionOut` host-pointer zero-copy (`kPteSysRoFlags`).
- **SPIR-V Global-Memory Workgroup Barrier Fix** (`scripts/macmini/nvmtl_vk_wujie14.c`): `libnvmtl_translate.dylib` lowers wrapper-inlined `@air.wg.barrier(i32 %0, i32 1)` calls (such as `_Z7barrierj(2)` in Geekbench 7 ORB `sort_keypoints`, `face_descriptors`, `find_min_and_max`) to WorkgroupMemory-only `OpControlBarrier(..., 0x108)`, causing RADV/ACO on RDNA3 to omit `s_waitcnt_vscnt(0)` / `s_waitcnt vmcnt(0)` before `s_barrier`. `nvmtl_spirv_fix_wg_dev_barrier()` promotes barriers in LDS-free compute shaders with writable SSBOs by adding `UniformMemory (0x40)` via fresh SPIR-V constant IDs (zero cost on LDS-tiled shaders), lifting Geekbench 7.1.0 Metal from `10/11 (8,663)` to **`11/11 (24,780)`**.
- **In-Process Compute PSO Cache, Upstream Perf Pack & Multi-Plane Surface DMA** (`scripts/macmini/NVMTLDevice_wujie14.m`, `NVMTLLibraryLoad_wujie14.m`, `NVMTLObjects_wujie14.m`, `scripts/macos/strip_radv_flat_binds.py`): adds bounded compute PSO reuse (`countLimit=96`), binary SHA-256 function-constant memoization, device-wide `VkPipelineCache`, per-plane host-page import for NV12/P010 video `IOSurface`s, and `mach_vm_read_overwrite` safety for read-only `CoreAnimation` host pointers; integrates upstream `luuumi-dev/nullarc` perf pack (`PR #67/#68/#73/#74/#75 P2`) — pure-Python stripping of `6,601` flat-namespace weak-import binds from `libvulkan_radeon.dylib` (`bind_size 292,776 → 712 B`, cold `dlopen` **`210.5 ms → 2.13 ms`, 99× faster**), in-process `libLLVM.dylib` DCE pre-specialization of `air.static_init` function constants (kill-switch `NVMTL_NO_FC_DCE=1`), immutable `__NSCFString` fix for `nvmtl_air_state` / `visible-link` caches, UMA `res2` migration default OFF + VRAM headroom=0, and async in-command-buffer `IOSurface` host-page upload (`nvmtl_vk_cmd_image_host_upload()`). Cuts 4K HEIC thumbnail latency by `6–7.5×` and System Settings → Displays load time from `~14–30s` to **`1.27s`**.

### 2. 4-Head 4K@60Hz HiDPI, DCN 3.1.4 Zero-Copy & Zero-Flash Wake
- `PhxAccel.kext` (`scripts/macmini/{phxfb,phxagdc,nvrm_accel}_wujie14.cpp`) implements `DCN_VM_CONTEXT15` 4-head zero-copy scanout directly from scattered macOS `IOSurface` pages (`1–6 µs/flip`), off-thread VSYNC-latched async flips (`gIopAsyncFlipVblSeq`), `DSCL0` hardware HiDPI scaling (`1280×800` / `1440×900` / `1680×1050` / `1920×1200`), 4-register S0i3 BLON gate, and `EARLIEST_INUSE`-latched zero-flash display wake (`+7 ms`).

### 3. VCN 4.0.2 Full Codec Hardware Acceleration (Including System-Wide AV1)
- **Complete Self-Contained VCN Package**: includes official redistributable `hardware-profile/linux-firmware-wujie14/vcn_4_0_2.bin`, full bring-up scripts & `vcn0_{area,ram}.bin` under `scripts/macos/runtime/vcnup/`, all 3 signed VideoToolbox bundles under `scripts/macos/build-out/phxva/`, and one-click installer/rollback **`scripts/macos/install_vcn.sh`**.
- Pure-C VCN 4.0.2 VideoToolbox drivers (`scripts/macmini/phxva/`), staged on the writable Data-volume firmlink `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/` (allowed by Safari's `com.apple.WebKit.GPUProcess.sb` sandbox, **zero SSV edits**):
  - `PhxVADriver.bundle` / `AMDRadeonVADriver2.bundle`: H.264 (with custom 4×4/8×8 scaling-matrix zigzag→raster scatter fix), HEVC 8-bit & 10-bit P010 decode/encode, VP9 8-bit & 10-bit decode, concurrent `stream_handle` isolation.
  - **System-Wide Native `'av01'` Hardware Decode**: pure-C `VTVideoDecoder` `CMBaseObject` plugin `PhxAV1VideoDecoder.bundle` (`scripts/macmini/phxva/phx_av1_vt_decoder.c`, 8-bit NV12 + 10-bit P010 + HDR CICP) auto-registered at `VTRating=1000` by `NVMTLDriver.bundle` (`nvmtl_phx_av1_register()`, skipping `WindowServer` with root-only path checks), paired with sysctl-gated `debug.phx_av1_cap` (`IOAVDAV1DecodeCapabilities`, boot-arg `-phx_no_av1_cap`) in `PhxAccel.kext` and kill-switch sync in `phxcppcd.sh`. Verified live across **Safari (`WKWebView` / `com.apple.WebKit.GPU`)**, **Google Chrome** (default GPU sandbox ON), **AVFoundation / QuickTime**, and bare CLI Call #1 (**59/59 AOM conformance MD5 exact**).

### 4. True Hardware S0i3 Deep Sleep & Runtime Power Management
- `PhxS0ix.kext` **v21.5.0** (`scripts/macmini/phxs0ix/PhxS0ix.cpp`) + `SSDT-DEEPIDLE.aml`:
  - True AMD PMC `OS_HINT` + CC6 S0i3 (`0.34–0.42 W` clamshell, `141.84 s` 3-display S0i3) with pure ACPI `PM1_EN.RTC_EN` DarkWake blocking (never touching HPET IOAPIC IRQ 8).
  - Eliminates AC-only `0xAC` wake lockups via `debug.phxs0ix_trace_awake=0` (zero `AppleRTC` Bank 0 CMOS `0x70/0x71` race), `dc_dirty` gating (preserving pristine BIOS `msg=0x49` AC state on AC cold-boot/wake while applying `28 W / 0x12 DC` on battery cold-boot at `+2.5 s` to prevent `400/545 MHz` PROCHOT/EDC lock), and `ctl/idle-cstate=auto` (`C1 HLT` on AC, adaptive `C2/CC6` on Battery for `3.68–4.03 W` idle).

---

## Prerequisites & Quick Start

> ⚠️ **Important Disclaimer**
> - Intended for **noncommercial research and personal use**. Always keep a working Linux/Windows boot entry or USB OpenCore recovery EFI before touching `OC_EFI` or AuxKC.
> - **Third-Party Binaries Not Bundled**:
>   1. **OpenCore & Standard Kexts**: see [`scripts/macos/custom-efi/REQUIRED_KEXTS.md`](scripts/macos/custom-efi/REQUIRED_KEXTS.md).
>   2. **Vulkan / Translator Runtime**: obtain Mesa RADV (`libvulkan_radeon.dylib`), Vulkan Loader, and `libnvmtl_translate.dylib` (`v3.2`, plus `air-runtime/`) from upstream [`luuumi-dev/nullarc`](https://github.com/luuumi-dev/nullarc) / [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver).
>   3. **OEM VBIOS (`vbios.bin`, optional for external displays)**: dump your laptop's own ACPI `VFCT` table under Linux (`/sys/firmware/acpi/tables/VFCT`) and extract the embedded AMD VBIOS image to `/Users/Shared/gpu/hdmi/vbios.bin`.
>   4. **Unique SMBIOS**: generate your own unique `MacBookPro16,1` SMBIOS via [GenSMBIOS](https://github.com/corpnewt/GenSMBIOS) before booting [`scripts/macos/custom-efi/config.sanitized.plist`](scripts/macos/custom-efi/config.sanitized.plist).

### Common Deployment Commands
```bash
# 1) Core kernel kexts (PhxBringup B70 / PhxAccel / PhxS0ix v21.5.0 / PhxCPPC 1.0.3)
sudo bash scripts/macos/install_kernel_hardening_b68_v21_4.sh
sudo bash scripts/macos/install_phxs0ix_v21_5.sh              # PhxS0ix v21.5.0 + idle-cstate=auto
sudo bash scripts/macos/install_s0i3_wake_backlight_fix.sh    # PhxBringup + PhxAccel brightness-probe + wake health log
sudo bash scripts/macos/install_phxbringup_b70.sh             # PhxBringup B70 GFX in-ring VM flush + lock-dropping waits

# 2) Complete VCN 4.0.2 HW codec stack (vcn_4_0_2.bin + runtime/vcnup + all 3 VideoToolbox bundles + local.vcnboot, zero SSV edits)
sudo bash scripts/macos/install_vcn.sh                # H.264 / HEVC 8&10b / VP9 / AV1 + live VCN bring-up
sudo bash scripts/macos/install_av1_phxaccel.sh       # enable PhxAccel debug.phx_av1_cap + phxcppcd (reboot)

# 3) Clean-Room PhxNativeMetal driver (Zero Vulkan, GB7 31,304; atomic A/B rollback to stock RADV anytime)
sudo bash scripts/macos/switch_metal_driver.sh --install       # stage prebuilt signed PhxNativeMetal
sudo bash scripts/macos/switch_metal_driver.sh --native        # apps-only safe mode (WindowServer stays stock)
sudo bash scripts/macos/switch_metal_driver.sh --upgrade-ws    # full system incl. WindowServer (reboot to unify)
bash scripts/macos/verify_native_metal_release.sh --quick      # 4-gate health & release check
# Instant rollback to stock RADV: sudo bash scripts/macos/switch_metal_driver.sh --radv

# 4) (Optional, stock RADV path) Upstream GPU perf pack (PR #67/#68/#73/#74/#75 P2)
sudo bash scripts/macos/install_upstream_perf_pack.sh

# 5) Fix Tahoe AppleSystemInfo SIGBUS (System Settings / About This Mac / system_profiler crash, Acidanthera #2575, reboot)
sudo bash scripts/macos/fix_restrictevents_cpuname.sh

# 6) Menu bar control center (WujieBar.app + local.phxcppcd + one-click health repair)
sudo bash scripts/macos/install_wujiebar.sh
```

### Architecture & Safety Boundaries
- **Zero SSV Modifications**: All userspace Metal/VideoToolbox bundles live on the writable Data-volume firmlink `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`.
- **OTA Update Warning**: Remove all `-btleadv*` boot-args in OpenCore `config.plist` before macOS OTA updates; never touch FileVault in System Settings while `amfi=0x80` is enabled.
- **Verified Hardware & OS Invariants**: Keep `debug.phx_pm_dcn_s0i3=127`, never mask IOAPIC IRQ 8 (HPET), keep `debug.phxs0ix_trace_awake=0` & `debug.phx_wake_cmos=0`, and keep `revpatch=sbvmm` / `revcpu=0` on macOS Tahoe (avoid `revpatch=cpuname`, which triggers APFS `_apfs_vnop_verify` `SIGBUS` in `AppleSystemInfo` after long uptime / S0i3).

---

## Credits & Licenses

See [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE) for full terms:
- [`luuumi-dev/nullarc`](https://github.com/luuumi-dev/nullarc) · [`QiRanChenk/nullarc`](https://github.com/QiRanChenk/nullarc) · [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver) (**PolyForm Noncommercial 1.0.0**, `Copyright (c) 2026 NullMoth Systems`) · [`retropineaple/ForbiddenItlwm`](https://github.com/retropineaple/ForbiddenItlwm) · [Acidanthera](https://github.com/acidanthera)
