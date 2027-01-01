# ninpia Architecture Decision Records (ADRs) & Verified Dead Ends

This document records **why** key architectural choices in `ninpia` were made and which tempting optimizations were empirically disproven on real AMD Phoenix silicon (**Ryzen 7 7840HS / Radeon 780M 12 CU, macOS Tahoe 26.7.3**).

Read the relevant ADR before changing defaults or revisiting an archived optimization.

---

## ADR-01: Keep `Comp0` Async Compute (`NINPIA_ASYNC_COMPUTE=1`) Opt-In (Default OFF)

- **Context**: `NinpiaKMD` initializes both universal `Gfx0` and MEC `Comp0` rings with independent FIFO tracking, 256-dw wrap alignment, and solo MSI proof. We evaluated enabling `Comp0` by default for compute-only Metal command buffers.
- **Empirical Evidence (AC full-power A/B)**:
  - 4-way microbench (2 rounds, bit-exact outputs):
    - Default `Gfx0`: `pure_comp = 4.45 / 4.79 ms`, `overlap_gfx+comp = 23.28 / 22.32 ms`
    - `NINPIA_ASYNC_COMPUTE=1`: `pure_comp = 4.94 / 5.43 ms` (**11–13% slower**), `overlap = 23.22 / 22.63 ms` (**~0% overlap gain**).
  - Geekbench 7.1.0 Metal (`NINPIA_ASYNC_COMPUTE=1`): completed `35,141` vs `34,908` default (`+0.67%`, within noise), **but triggered a real hardware page fault and permanent MEC halt on submit #40 (`wptr=10496`)**:
    - `debug.ninpia_gcfault_stat`: `STATUS 0x0090099c ADDR 0x8_00000a14 (vmid=9 cid=4 rw=0 perm=0x9)` (`cid=4` = `CPF` IB fetcher, `perm=0x9` = `VALID|EXEC` + `mappingErr=1`, VA `0xFFFF_8000_00A1_4000`).
    - `debug.ninpia_hang_stat`: `kills=2 recovered=0 lost fences 2`.
- **Root Cause**: `CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (0x8000)` only protects `CPG` (`Gfx0`), not `CPC/MEC` (`Comp0`), and MEC has no `PFP_SYNC_ME` barrier before IB prefetch. Any transient UTCL1 fault on `Comp0` halts MEC permanently (`SQ_CMD` wave kill cannot unwedge a halted CP).
- **Decision**: Keep `NINPIA_ASYNC_COMPUTE` **default OFF**. Universal `Gfx0` already schedules compute across all 12 CUs (`34,908`, `0` faults). Keep KMD Build 111's `Comp0` offline quarantine (`NinpiaRings.cpp`) + Metal `EAGAIN -> Gfx0` transparent fallback (`NinpiaMTLCommand.mm`), which kept `WindowServer` and Geekbench 100% alive during the fault.

---

## ADR-02: Keep `NINPIA_GFX_NGG_WGP=1` Opt-In (Default OFF)

- **Context**: RDNA 3 supports both CU mode and WGP mode for NGG VS/GS shaders.
- **Empirical Evidence & Hardware Rule**:
  - Radeon 780M has 12 CUs (6 WGPs). RDNA 3 forbids `WGP_MODE=1` with half-WGP mask `0xFFFD`.
  - Default CU mode (`0xFFFD`) uses **10/12 CUs (83.3%)**; enabling `NINPIA_GFX_NGG_WGP=1` forces whole-WGP mask `0xFFFC` (`ninpia_aco_gfx.cpp`), dropping active geometry compute to **8/12 CUs (66.7%, `-20%`)**.
  - Live microbench (`pure_ngg_gfx`): Default `36.31 / 35.00 ms` vs `NINPIA_GFX_NGG_WGP=1` `36.39 / 38.63 ms` (zero gain / slight regression).
- **Decision**: Match upstream Mesa GFX11 practice and keep NGG VS/GS in CU mode by default. Note that **Compute shaders** already enable WGP mode automatically in `ninpia_aco_pipeline.cpp`.

---

## ADR-03: Keep eDP PSR1 (`debug.ninpia_fb_psr=0`) Default OFF

- **Context**: Panel Self Refresh 1 (PSR1) stores static frames in the panel TCON's local Remote Frame Buffer (RFB) and powers down DCN memory scan + eDP PHY (`~0.5–1.0 W` theoretical static savings).
- **Empirical Evidence**: Live test on BOE 2880×1800 panel (`ninpiadmub psrinit` and `debug.ninpia_fb_psr=1`) returned `fw_psr_state=err(0xffffffff) dpcd_170=0x00` with `enters=0`. OEM panel TCON / DMUB PSR handshakes vary widely and cause black screens, frozen frames, or cursor lag when mismatched.
- **Decision**: Keep `debug.ninpia_fb_psr=0` by default (full state machine + circuit breaker remain available for opt-in testing on compatible panels). Rely on hardware **ProMotion DRR v2.1** (`48↔60/120 Hz` + Battery `vbl_relax`) for safe, universal idle display power savings.

---

## ADR-04: AC vs Battery CLPC, Virtual E-Core & Thermal Guard Boundaries

- **Sacred Invariants (DO NOT VIOLATE)**:
  1. **`idle_epp_ac = -1` AND `idle_epp_dc = -1` (0-WRMSR Idle Invariant)**: Writing idle EPP on context switch to idle causes `8,300–20,775 WRMSR/s` SMU mailbox contention, `1.42–1.45 ms IF=0` scheduler stalls, `+0.6–0.9 W` idle power, and S0i3 wake black-screen lockups.
  2. **`trace_awake = 0` & `dc_dirty = 0` on AC**: Multi-core Bank 0 CMOS `0x70/0x71` tracing races `AppleRTC`; overwriting pristine BIOS AC SMU state causes AC DarkWake hard-lockups. Keep `clpcNeutralizeForSleep()` before S0i3 entry.
  3. **NEVER mask IOAPIC IRQ 8 (`0x20u`)**: On Phoenix/WUJIE 14, IRQ 8 is `HPET`, not `AppleRTC`. Suppress RTC DarkWakes exclusively via ACPI `PM1_EN.RTC_EN=0` + W1C `PM1_STS.RTC_STS`.
- **AC Full-Speed Boost Fix (`v1.0.0`)**:
  - Under XCPM `use_task_qos=2`, macOS classifies CLI/compiler/compute/benchmark processes as `NORM`.
  - Earlier AC `AUTO` (`EPP=64`) + `85 °C` thermal clamp cut Zen 4 AVX2 throughput by `20–28%` (`16T: 795.6` vs `1,044.4 GFLOP/s`; `1T: 3,685` vs `4,563 MHz`) because 54 W AC Phoenix normally cruises at `85–94 °C` (`TjMax = 100 °C`).
  - **Fix (`v1.0.0`)**: AC `AUTO` set to `RT=0 / FG=0 / NORM=16` (`SPRINT`: `0 / 0 / 0`; `ctl/cppc-mode=perf` supported), and AC `NORM/FG` soft thermal derate raised to `95 °C` (`NinpiaClpcPolicy.h` + `ninpiappcd_policy.hpp`). Verified live post-reboot on default AC `AUTO`: `1T = 152.5 GFLOP/s (+9.6%)`, `8T = 977.3 GFLOP/s (+37.0%)`, `16T = 1,076.7 GFLOP/s (+35.3%)`.
- **Battery Dual-Track Power Envelope**:
  - Steady state: `15 W` RSMU quiet wall (`dc15`), `FG=56 / NORM=144 / UTIL=192 / BG=200`, `6P+2E` Virtual E-Core cluster (`cap=108`), `85 °C` thermal guard, GPU `1500 MHz` burst / `1150 MHz` sustained, `vcn_boost=0`, `idle_cstate=3` (CC6), UI-critical PID fast-path (`iconservicesd`/`iconservicesagent`/`QuickLook`) for instant icon loads.
  - Heavy editing/VCN/GPU auto-boost: automatically lifts to `28 W` RSMU (`dc`), `2200 MHz` GPU, `2400 MHz` VCN VCLK, and uncapped FG boost, then settles cleanly back to `15 W`.

---

## ADR-05: True Hardware S0i3 Display & Universal Panel Wake

- **NEVER lower `debug.ninpia_pm_dcn_s0i3` from `127` to `123`**: Dropping bit `0x04 (phy_ref_clk_off)` blocks SMU `DISPLAY` idlemask bit 5 and prevents hardware S0i3 (`0/3` entries). Keep `127` + 4-reg `BLON` gate + `pmset -a tcpkeepalive 0 proximitywake 0 womp 0`.
- **Abandoned S0i3 paths (DO NOT REINTRODUCE)**: manual `SMU 0x16 1` wake scripts, `vcn_s0i3=0` + manual `PowerDownVcn`, `debug.ninpia_s0ix_lps0=1`, or EC RAM `WCAM +0x13` writes.
- **Universal Panel Auto-Capture (`ninpiadmub edpcapture`)**: On first cold boot, `ninpiaboot.sh` captures live host Pipe 0 timings, dynamic 1/2/4-lane DPCD link rates, and host PWM dividers so S0i3 cold retrain works on any panel resolution without hardcoded 2880×1800 tables. Note: BIOS GOP sets `DSCL0_SCL_MODE=0x1` even on 1:1 native scanout, so 1:1 detection checks `((scl & 1) && vp0 != recout)`.

---

## ADR-06: Universal `DSCL0` Hardware HiDPI Scaling, Zero-Copy & VRAM Contract

- **Universal Zero-FPU `DSCL0` Scaler (`NinpiaScaleTables.hpp` / `NinpiaFramebuffer.cpp`)**: Pure integer 64-phase (33 symmetric) Mitchell-Netravali filter supporting arbitrary 16:10 / 16:9 / 3:2 panels (e.g., 12 modes on 2880×1800) with **100% DCN VMID15 zero-copy scanout** (`~11 µs` flip, `0` faults). Staging offset `kVramDsclLinearOff = 0x16000000` (38 MiB) is mathematically verified disjoint from all KMD/PSP/DMUB/VCN VRAM slices by `scripts/audit_contracts.py`.
- **Reported VRAM & Dynamic GPUVM**: Report a **`>= 2 GB` VRAM floor** to macOS (`ninpia_vram_mb=` override) even with 512 MiB BIOS UMA, while dynamically sizing the GPUVM UMA/GTT pool to **75% of host RAM** (`12 GiB` UMA / `8 GiB` max BO on 16 GiB; `24 GiB` on 32 GiB).
- **Display Sync & OTG Phase Lock**: Keep `debug.ninpia_disp_surf_gpu_on=1` paired with VSYNC-latched async zero-copy flip (`debug.ninpia_fb_async_flip=1`). Battery 60 Hz OTG phase-lock deadband widened to `[96 .. min(effVTotal/5, 450)]` (`-2.4×` plock nudges).

---

## ADR-07: Metal 3.2, KMD & VCN 4.0.2 Stability Boundaries

- **KMD Fault Containment**: Always arm `CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (0x8000)` on GC queue adopt and S0i3 resume; maintain non-contiguous 4-level 4K PTs, lazy empty-PT retention, deferred GFXHUB TLB coalescing, `PTE_FRAG`, 256 KiB latency-guarded contiguous BOs, and IH v6.0 pure MSI with bounded `RPTR_REARM` overflow drain.
- **Multi-APU Firmware Selection**: `ninpiabringup.c`, `setup_deps.sh`, and `install_ninpia.sh` dynamically parse standard AMD firmware headers and auto-switch between Phoenix1/Hawk Point (`1002:15BF` / `1002:1900` → `gc_11_0_1 / psp_13_0_4`) and Phoenix2 (`1002:15C8` Radeon 740M → `gc_11_0_4 / psp_13_0_11`).
- **Metal 3.2**: Direct `AIR → Mesa 26.2 NIR → ACO GFX11.0.3` native ISA; HTILE Hi-Z + Fast Depth Clear + Compute Expand; PWS zero-bubble CB/DB barriers; 16-slot submit pipeline; ARC-safe 16-BO batch free; sandboxed `CFBundleIdentifier` ACO disk shader cache.
- **VCN 4.0.2 Zero-Copy v2.1**: 16-slot × 32 MiB `IOSurfaceID` GPUVM LRU cache in `[512..1024 MiB)` with `next_va` isolation guard + recursive mutex preventing VideoToolbox reentrancy deadlocks; 7/7 PSNR PASS (`stuck=0`, `MMHUB fault=0x0`).

---

## ADR-08: Clean-Room MIT & Non-Driver Triage Notes

- **Clean-Room Enforcement**: `scripts/audit_cleanroom.py` and `scripts/export_standalone_repo.sh` are release blockers ensuring zero restricted identifiers, zero non-MIT/BSD-compatible license contamination, zero binaries, and zero personal data.
- **Verified Non-Driver Behavior (Avoid False Chases)**:
  - **Finder JPEG thumbnail green top bars on Xiaodu/MediaTek cameras**: Empirically verified on `IMG_*` 2560×1440 JPEGs (`ImageIO_FULL`, `CI_GPU_FULL`, `CI_CPU_FULL`, and `QL_THUMB_256@2x` all had `0.0%` green; only `ImageIO_THUMB_IFABS` reading the camera's own embedded `160×128` EXIF thumbnail showed `70.9%` green `(0,134,0)` from zero-filled YCbCr padding). Not a Metal/display bug.
  - **App Store `HTTP/2 503` under proxy**: Set `apple.com` / `mzstatic.com` / `icloud.com` to `DIRECT`.

---

## ADR-09: Multi-Panel 7840HS Display & S0i3 Hardening (`v1.0.1`)

- **PSP KM Ring Relocation (`0x013E0000 -> 0x02010000`)**: `0x013E0000` (20.84 MiB, 36 KiB) cleared `2880×1800×4` (20.74 MiB) by only 104 KiB and collided directly with Head 0 linear framebuffers on `3072×1920` (scanline `Y=1696`), `3200×2000` (`Y=1628`), padded-pitch `2880×1800`, and `3840×2160` panels — producing a crisp 3px horizontal stripe on boot/linear scanout and risking reciprocal ring corruption. Moved `kVramPspRingOff` to `0x02010000` (inside the 960 KiB unused gap between `SMU_Table` `0x02000000` and `GART_PT` `0x02100000`), leaving `[0..32 MiB)` completely free up to 4K `3840×2160`.
- **Hardware DPCD/EDID VRR-Gated DRR & VSYNC Flip Guard**: Default `gFbDrr=0` until `edpcapture` probes DPCD `0x00007 bit 6 (MSA_TIMING_PAR_IGNORED)` + EDID `0xFD` V-range into `edp_link_host.txt` (`vrr_ok`, `vrr_min_hz`, `vrr_max_hz`). `ninpiaboot.sh` and `ninpiappcd` only auto-enable DRR when `vrr_ok=1` and clamp `drr_idle_hz` to `[max(48, vrr_min_hz)..120]`, preventing 48 Hz `OTG0_V_TOTAL` scanline banding on fixed-Hz/OLED/non-VRR panels. `NinpiaFramebuffer` and `ninpiadmub` also clear `HUBPREQ0_DCSURF_FLIP_CONTROL (0x3ADB)` bit 0 (`SURFACE_FLIP_TYPE=0` VSYNC) to block OEM immediate-flip horizontal tearing, and honor non-zero UEFI GOP BAR0 offsets within `[0..32 MiB)`.
- **`DSCL0` Scaled-Mode S0i3 White-Screen Prevention**: `ninpiadmub` reads native post-scaler `DSCL0_RECOUT_SIZE (0x41D2)` / `edp_link_host.txt` (never pre-scaler `HUBP0` `3360×2100`/`3840×2400`) for `DPG0_DPG_DIMENSIONS` and caps `edp_clear()` at `0x02000000`; `edp_kick()` preserves `fScaleMc (+0x16000000)` when `DSCL0` is active and uses live `DCN_VM_FB_LOCATION_BASE` instead of hardcoded `0x80`; `ninpia_edp_on.sh` refuses `edpbl (BLON=1)` if `TRAIN_OK != 1` and clears `wake_curtain=0` on shallow exit; `NinpiaFramebuffer` polls `DSCL0_MEM_PWR_CTRL` SRAM wake, checks all 6 DSCL0 registers via `needsDsclReprogram()`, recovers immediately in `setDarkPower(false)`, and runs lightweight VBL self-heal; `ninpias0ixd` checks `OTG0` bit 0 instead of hardcoded `0x00011201`.
- **Automated Regression Gates**: Enforced statically by `audit_contracts.py` (`Head0_NativeFB_UpTo4K_3840x2160`, `kVramPspRingOff >= 0x02000000`, `TRAIN_OK` BLON gate, zero `0x00011201` hardcoding, `0x041d2u` + `0x02000000ull`, `ensureVsyncFlipCtrlLocked`, `needsDsclReprogram`) and ASan+UBSan unit tests (`test_ninpia_display_unit`, `test_ninpiappcd_unit`).
