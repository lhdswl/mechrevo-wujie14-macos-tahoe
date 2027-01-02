# ninpia — Clean-Room macOS AMD Phoenix / Hawk Point (Radeon 780M) Full-Stack Driver Suite

[简体中文](README.md) | **English**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: macOS Tahoe 26.x x86\_64](https://img.shields.io/badge/macOS-Tahoe%2026.x%20(x86__64)-black.svg)](#hardware-compatibility-matrix)
[![Architecture: RDNA 3 / GFX11.0.3](https://img.shields.io/badge/AMD-RDNA%203%20(GFX11.0.3)-red.svg)](#architecture-overview)

> **Repository Independence & Rename Notice**: This repository was previously named `lhdswl/mechrevo-wujie14-macos-tahoe`. To deliver a **100% standalone, pure MIT, clean-room** full-stack graphics, video, display, and power-management driver suite for AMD Phoenix / Hawk Point (`Radeon 780M / 760M / 740M`) macOS systems, the stack was rewritten from scratch and renamed in-place to **`lhdswl/ninpia`**. All existing Stars, Forks, Issues, and automatic GitHub URL redirects are preserved.

**`ninpia`** is a native macOS Tahoe 26.x driver suite for AMD Phoenix / Hawk Point APUs (GFX11.0.3 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4 / PSP 13.0.4) — covering kernel GPUVM & ring scheduling (`NinpiaKMD`), 4-head zero-copy display & hardware ProMotion DRR (`NinpiaDisplay`), true hardware S0i3 sleep & virtual E-Core scheduling (`NinpiaS0ix`), direct-to-ISA Metal 3.2 (`NinpiaMTLDriver`), system-wide VideoToolbox H.264/HEVC/VP9/AV1 hardware codecs (`NinpiaVADriver` / `NinpiaAV1Video*`), zero-wakeup daemons, and a menu-bar control center (`NinpiaBar`).

---

## Highlights & Verified Live Baselines

> Verified empirically via automated gates on **MECHREVO WUJIE 14 (Ryzen 7 7840HS / Radeon 780M 12 CU / 16 GiB RAM / 2880×1800@120Hz eDP / macOS Tahoe 26.7.3)**:

| Subsystem | Verified Live Metrics & Capabilities |
|---|---|
| **Native Metal 3.2** (`NinpiaMTLDriver`) | Direct `AIR → Mesa NIR → ACO GFX11.0.3` native ISA compilation with zero translation runtime; **Geekbench 7.1.0 Metal `35,227` peak** (`0` faults / `0` kills); **HTILE Hi-Z / Fast Depth Clear + Compute Expand**, **PWS zero-bubble hardware barriers**, global full GL2 writeback (`hot_gl2=0` default, eliminating 16px wallpaper/compositor stripes) + bit-universal DCC, WindowServer display-swapchain-gated early `Scheduled` (zero-stall 120 Hz display flips + GPU-completed coherent capture/screenshot `IOSurface`s for `CGDisplayCreateImage`/QQ/`SCStream`/ToDesk/OBS), same-PDB0 size-segregated VA, synchronous `deallocator:nil` zero-copy BO free, MetalFX, WMMA, MTLIO, `MTLResidencySet`, Adaptive Burst CB Coalescing, 16-slot pipeline, ARC-safe 16-BO batched inline reap (`-86.8%` kernel traps), 512 MiB IOSurface cache; dynamic unified memory pool (75% RAM, **12 GiB UMA / 8 GiB max BO** on 16 GiB) + RAM-scaled **16,384 / 32,768 GPUVM PT pool** + **`>= 2 GB` reported VRAM floor** |
| **VCN 4.0.2 HW Codecs** (`VideoToolbox`) | System-wide **H.264 / HEVC (8&10-bit 4K) / VP9 (8&10-bit) / AV1 (8&10-bit 4K)** hardware decode & encode with 16-slot IOSurface GPUVM zero-copy LRU; 7-profile live PSNR scorecard **7/7 PASS**: `AV1 8b 1080p 175.0 fps`, `AV1 10b 1080p 158.1 fps`, `AV1 10b 4K 41.9 fps`, `HEVC 8b 1080p 85.9 fps` (`stuck=0`, `MMHUB fault=0x0`) |
| **DCN 3.1.4 4-Head Display** (`NinpiaDisplay`) | **True hardware DCN OTG `VUPDATE_NO_LOCK` VBLANK interrupts** via OSSSYS IH v6.0 (1:1 parity, 0 fallbacks, auto-masked on Battery 20 Hz `vbl_relax`); dynamic UEFI GOP/HUBP0 native panel & refresh detection + `DisplayProductID=0x717` + **universal zero-FPU `DSCL0` 64-phase hardware HiDPI scaling** (16:10 / 16:9 / 3:2) + 4-head 4K60 external displays; **100% VMID15 zero-copy scanout** across native & scaled modes (`~11 µs` flip, atomic `0x3B03` L1 TLB teardown, `systemWillShutdown` clean-black `-v` handoff + backlight mute); DPCD/EDID VRR-gated ProMotion DRR v2.1; zero-FPU `MPCC_OGAM` Gamma LUT v2 + 4-preset `MPC_OUT0_CSC` color matrix |
| **True S0i3 & Power** (`NinpiaS0ix` + `NinpiaKMD`) | Clamshell true hardware S0i3 standby **`< 0.5 W`** (`98.5%` HW residency, lid-reopen abort guard, `shallow` pre-sleep ZC drain, 3-layer `display`-mode sleep guard & kernel GPE wake safety), automatic cold-boot host eDP capture (`ninpiadmub edpcapture`) + **cold-boot/post-S0i3 `vcn-prime` & `DCFCLK 400/100 MHz` relaxation (`-1.65 W` `VDDCR_SOC`, idle APU down to `4.49 W`)**; 0-WRMSR idle per-core CLPC + embedded AMD CPPC MSR engine; full-speed AC CLPC (**`1.077 TFLOP/s` Zen 4 AVX2**); Battery Virtual E-Core cluster (`6P+2E`) + `15 W` quiet wall + 30 s wake burst + `vcn_boost=0` (auto-lifts to 28 W / 2400 MHz on heavy load) |
| **Automated Verification** | `make test` runs all **ASan+UBSan unit suites**, host Tahoe KC **100% KPI symbol resolution**, **VRAM non-overlap & sysctl/CLI contract prover** (`audit_contracts.py`), and **clean-room license audit** (`audit_cleanroom.py`); live `verify_ninpia.sh` **35/35 PASS** and `test_ninpia_hil.sh` **25/25 PASS** |

---

## Hardware Compatibility Matrix

`NinpiaBoardProfile.hpp` auto-detects AMD APU PCI IDs/CU counts, ACPI FADT PM1/GPE0 ports, and integer-only EDID 1.4 panel profiles:

| Silicon Family | PCI Device ID | iGPU Model | CUs | Status |
|---|---|---|---|---|
| **Phoenix1** (Ryzen 7040) | `1002:15BF` | AMD Radeon 780M / 760M | 12 CU / 8 CU | Live full-stack verified (780M) |
| **Hawk Point** (Ryzen 8040) | `1002:15BF` (rev `0xD0+`) / `1002:1900` | AMD Radeon 780M / 760M | 12 CU / 8 CU | Auto-detected architecture compatible |
| **Phoenix2** (Ryzen 7540U / 8540U) | `1002:15C8` | AMD Radeon 740M | 4 CU | Auto-detected with automatic `gc_11_0_4` / `psp_13_0_11` firmware selection |

- **Target OS**: macOS Tahoe 26.x (`x86_64`), userspace deployment target `mmacosx-version-min=15.0`.
- **Firmware**: Unmodified AMD Phoenix microcode `.bin` files from upstream `linux-firmware/amdgpu` plus the host's ACPI `VFCT` VBIOS (`vbios.bin`) are required at runtime and are not distributed in this source repository.

---

## Architecture Overview

| Layer | Component | Bundle ID / Path | Responsibilities |
|---|---|---|---|
| **Power & Scheduler Kext** | `NinpiaS0ix.kext` | `com.ninpia.NinpiaS0ix` | True hardware S0i3, ACPI `PM1_EN.RTC_EN` DarkWake suppression, 0-WRMSR per-core CLPC (`down_hold_us=4000` / `bg_up_hold_us=500`, 0 µs RT/FG fast-path), `pmChooseCPU`, Virtual E-Core cluster (`6P+2E`), embedded AMD CPPC MSR engine, 15W/28W RSMU profiles |
| **Display & Accel Kext** | `NinpiaDisplay.kext` | `com.ninpia.NinpiaDisplay` | 4-head DCN 3.1.4 `IOFramebuffer`, true HW DCN OTG `VUPDATE_NO_LOCK` VBL, ProMotion DRR v2.1 + `vbl_relax`, MPCC OGAM v2 + 4-preset HW CSC, VMID15 zero-copy (4-head 10-bit `'l10r'`, atomic `0x3B03` L1 TLB teardown & `systemWillShutdown` drain), host-generated Tahoe `IOGraphicsAccelerator2` + `AGDC` + silent sandbox proxy |
| **GPU Kernel Driver** | `NinpiaKMD.kext` | `com.ninpia.NinpiaKMD` | Modular AMD Phoenix KMD: 4-level non-contiguous GPUVM (RAM-scaled **16,384 / 32,768 PT pool**, empty-PT sweeper, `NINPIA_SEL_VM_MAP_BATCH` 16-BO free, `PTE_FRAG`, 256 KiB contig BOs, deferred TLB dedup), GFX/Compute/VCN rings + IH v6.0 pure MSI (with DCN VBL routing) + `SQ_CMD` soft recovery, HW CU fuse probing, SMU 13.0.4 DPM / adaptive GFXOFF / VCN watchdog, PSP 13.0.4 loader, native `'NPGA'` ABI |
| **Native Metal 3.2** | `NinpiaMTLDriver.bundle` | `com.ninpia.NinpiaMTLDriver` | `NinpiaMTLDevice` native Metal 3.2 (`AIR → NIR → ACO GFX11.0.3`), ARC-safe inline 16-BO batch reap, Adaptive Burst CB Coalescing, 16-slot pipeline, 512 MiB IOSurface cache, sandbox-aware `.phxaco` shader cache |
| **VCN 4.0.2 Codecs** | `NinpiaVADriver.bundle`<br>`NinpiaAV1VideoDecoder.bundle`<br>`NinpiaAV1VideoEncoder.bundle` | `com.ninpia.*` | VideoToolbox H.264 / HEVC (8&10-bit 4K) / VP9 (8&10-bit) / AV1 (8&10-bit 4K) hardware decode & encode, recursive-mutex reentrancy safety, zero-copy bitstream output, 16-slot IOSurface GPUVM LRU cache |
| **CLI & Zero-Wakeup Daemons** | `ninpiactl`, `ninpiabringup`, `ninpiadmub`, `ninpias0ixd`, `ninpiappcd`, `ninpiahdmid`, `ninpiaboot.sh` | `/Users/Shared/ninpia/bin/` | Hardware CLI, fail-safe cold-boot orchestrator, DCN/DMUB tools, 0-wakeup-while-awake S0i3 daemon, event-driven C++ power/CLPC/AWDL/VCN adaptive daemon (`IOPS` + `kqueue`) |
| **Menu Bar Control Center** | `NinpiaBar.app` | `com.ninpia.NinpiaBar` | Live power/thermal/GPU-UMA/VCN/DRR/DSCL0/CSC HUD, customizable Virtual E-Core background cage (`off/cloud/standard/custom` + allow/deny dialog), 100%-occluded app auto-hide on Battery, one-click health repair & Desktop diagnostics bundle export |

---

## Standalone Build & Installation Guide

> For first-time setup on a fresh machine, read the complete **[OpenCore Prerequisites & Fresh Installation Guide (docs/INSTALL_EN.md)](docs/INSTALL_EN.md)** (BIOS settings, SIP/AMFI boot-args, conflicting kext handling, multi-ESP override, non-2880×1800 panel S0i3 notes, and rollback).

### 1. One-Command Dependency & Firmware Setup

Requires Xcode Command Line Tools (`Apple clang`) and `python3`:

```bash
# Automatically clones MacKernelSDK, applies patches/mesa-26.2-macos-aco.patch and builds static
# Mesa 26.2 NIR/ACO/Addrlib archives, and fetches the 11 AMD Phoenix microcode .bin files from
# upstream linux-firmware/amdgpu (offsets are parsed dynamically from standard AMD headers)
make deps
```

(Individual steps: `bash scripts/setup_deps.sh --macksdk` / `--mesa` / `--firmware` / `sudo ... --vbios`, or override via `MAC_KERNEL_SDK`, `MESA_ACO_MK`, `NINPIA_FW_DIR`.)

### 2. Build, Unit Tests & Clean-Room Audit

```bash
# 1. Full build (auto-generates Apple Tahoe KPI ABI headers from local KernelCollections)
make build

# 2. Full ASan+UBSan unit suite + Tahoe KC 100% KPI check + static contracts/VRAM prover + clean-room audit
make test

# 3. Read-only installation preflight (no sudo required)
make preflight
```

### 3. Install, Upgrade from Prior Versions, Rollback & HIL Verification

- **Fresh install OR one-command migration from legacy `mechrevo-wujie14-macos-tahoe` (`Phx*` stack)**:
  ```bash
  # Auto-detects OpenCore ESP, verifies required microcode, extracts host ACPI VFCT VBIOS,
  # disables legacy conflicting kexts/daemons, and pins a permanent pre-ninpia backup
  # (pass OC_EFI_DEV=/dev/diskXsY on multi-ESP systems)
  sudo bash scripts/install_ninpia.sh --cutover
  ```
- **Upgrade from an earlier `ninpia` release to latest (`v1.1.0+`)** (no need to re-run `make deps`):
  ```bash
  git pull --ff-only
  make build && make test
  sudo bash scripts/install_ninpia.sh --update   # updates kexts + AuxKC + bundles; reboot afterward
  ```
- **Userspace-only hot-update (Metal / VCN / tools / daemons / NinpiaBar)**:
  ```bash
  sudo bash scripts/install_ninpia.sh --userspace
  ```
- **Rollback & post-reboot verification**:
  ```bash
  sudo bash scripts/rollback_ninpia.sh           # 1-command full rollback
  bash scripts/verify_ninpia.sh                  # baseline checks (35/35)
  sudo bash scripts/test_ninpia_hil.sh           # 25/25 hardware-in-the-loop stress suite
  make contracts && bash scripts/bench_ninpia_suite.sh --all
  ```

---

## License & Clean-Room Attributions

`ninpia` is licensed under the **MIT License** (see [LICENSE](LICENSE)) and relies exclusively on commercial-friendly open-source components and public hardware specifications (full notices in [NOTICE](NOTICE) and [LICENSES/](LICENSES/)):

- **Mesa NIR / ACO / Addrlib** — MIT License ([LICENSES/MIT.txt](LICENSES/MIT.txt))
- **UniXNU `air-to-nir`** — BSD-2-Clause-Patent ([LICENSES/BSD-2-Clause-Patent.txt](LICENSES/BSD-2-Clause-Patent.txt))
- **Acidanthera MacKernelSDK** — BSD-3-Clause ([LICENSES/BSD-3-Clause-MacKernelSDK.txt](LICENSES/BSD-3-Clause-MacKernelSDK.txt))
- **AMD Public Register Definitions & `linux-firmware` Microcode Notice** — MIT / AMD Firmware License ([LICENSES/LICENSE.amdgpu.txt](LICENSES/LICENSE.amdgpu.txt))

Every test run and standalone export is verified by [scripts/audit_cleanroom.py](scripts/audit_cleanroom.py) and [scripts/export_standalone_repo.sh](scripts/export_standalone_repo.sh) for zero restricted code, zero non-commercial license contamination, zero binaries, and zero personal data leaks.
