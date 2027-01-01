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

## ADR-10: Wake Idempotency, Live VMID15 Teardown & Mode-Switch/Boot ZC Synchronization (`v1.0.2`)
- **Problem 1 (+1.45s Post-S0i3 Wake Single Black Flash)**: Unified logs on WUJIE 14 caught `ACPI lid state changed: 1` -> `PMRD: Clamshell opened` -> `setPowerState(1)` -> `setDarkPower(false)` firing 1.45 s *after* `ninpia_edp_on.sh` had already armed `DCN VMID15 head 0` and lit the screen. Because `setDarkPower(false)` unconditionally set `fZcPowerDirty = true` even when `wasDark == false && fZcActive == true`, the next frame entered `ensureZcVmReadyLocked()` and hot-wiped all 51,200 live PTEs to black `safePte` (`VRAM+0x0`) + flushed VMID15 TLB while `HUBP0` was actively scanning out on `VMID=15` (causing both a 1-frame black flash and a latent DMA use-after-unwire hazard).
- **Problem 2 (Boot / Mode-Switch `DCN_VM_FAULT_ADDR = 0x0_08000000` on Multi-Panel 2560×1600)**: `0x0_08000000` in 4 KiB page units equals `0x80_0000_0000` (`fHomeMc` linear VRAM accessed under `VMID=15`). Beyond `v1.0.1`'s `0x3ADB` VSYNC sanitize, three real synchronization gaps remained: (a) `ninpiaboot.sh` armed `debug.ninpia_fb_zerocopy=1` after a single `iop_ok` frame while WindowServer was restoring scaled HiDPI mode; (b) `applyHardwareScaleMode()` neither drained in-flight async flips (`fAsyncBusy`) nor waited 1 hardware VBLANK (`SURFACE_FLIP_PENDING == 0 && OTG_FC` advance) after programming `DSCL0` + `VMID=0` linear address; and (c) `tryPresentSurfaceZeroCopy()` did not re-validate mode epoch/geometry after re-acquiring `fLock` past `md->prepare()`, nor wait for `SURFACE_FLIP_PENDING == 0` / verified `otgLockLocked()` on `VMID 0 -> 15` crossings.
- **Decision**:
  1. Make `setDarkPower(false)` idempotent via `shouldDirtyZcOnWake(wasDark, fZcActive, fZcVmReady)`, and refresh `fBlWakeZeroGraceEndNs (+500 ms)` inside `setWakeCurtain(2->0)`.
  2. Enforce mandatory `returnToHomeLocked()` (waiting for `EARLIEST_INUSE != 15 && SURFACE_FLIP_PENDING == 0`) inside `ensureZcVmReadyLocked()` before ever wiping PTEs or unwiring `fZcSlotMd[0..4]` (unwiring deferred outside `gZcVmLock`).
  3. Add atomic `fModeSwitching` + `fModeEpoch` gate across `applyHardwareScaleMode()`, `NinpiaDisplayPipe::{performTransaction,runAsyncFlip}`, `presentBacking()`, `onVblTimer()` DSCL0 self-heal, and `tryPresentSurfaceZeroCopy()` (`canCommitZcAfterPrepare`), plus `waitHwFlipSettledLocked()` after DSCL/native mode writes, `waitFlipPendingClearLocked()` before `VMID 0 -> 15` crossings, and verified `bool otgLockLocked()`.
  4. Gate `ninpiaboot.sh` cold-boot `zerocopy=1` on `iop_ok >= 12` AND 2 consecutive stable `scl=` ticks (`STABLE_TICKS`).
- **Automated Regression Gates**: Enforced statically by `audit_contracts.py` (`shouldDirtyZcOnWake`, `isHubpOnVmid15Locked`, `canCommitZcAfterPrepare`, `waitHwFlipSettledLocked`, `waitFlipPendingClearLocked`, `isModeSwitching`, `STABLE_TICKS`) and ASan+UBSan `test_ninpia_display_unit` suite #18.

---

## ADR-11: Metal Hot-GL2 Writeback Hygiene, Bit-Universal DCC Clears & Hardware WGP/CU Fuse Probing (`v1.0.2`)

### Context
Community A/B testing on a `2560×1440 @ 240 Hz` 10-bit (`zc10>0`) 7840HS / 780M laptop isolated two `v1.0.0` regressions:
1. A full-width 8px-high / 16px-period horizontal checkerboard dashed stripe on the desktop persisted even with `debug.ninpia_fb_drr=0` and `debug.ninpia_fb_zerocopy=0` (`wcStreamCopy`, `scl=0`, `l10r=0`), and vanished immediately when rolling back only `NinpiaMTLDriver.bundle`.
2. Some 12-CU Radeon 780M (`1002:15BF`) laptops with PCI RevIDs in `{0xC2, 0xC6, 0xC8, 0xD2, 0xD6, 0xD8}` were misidentified as Radeon 760M because `NinpiaAccelerator.cpp` passed `activeCuCount = 0u` to `detectAmdGpuProfile()`, forcing RevID guessing.

### Decisions
1. **WindowServer full GL2 writeback + airtight IB-exit GL2 flushes (`NinpiaMTLCommand.mm`)**:
   - Default `hot_gl2 = 0` for `WindowServer` (preserving `NINPIA_HOT_GL2` / `metal-debug.cfg` overrides for A/B) so desktop compositing on 2560×1440 (`bytesPerRow = 10,240 B = 40 × 256 B`, exact multiple of Phoenix 4-channel TCC bank interleave) and 10-bit IOSurfaces never exposes un-flushed GL2 cache lines to DCN or CPU scanout.
   - Keep intra-IB Hot-GL2 enabled for apps/games/benchmarks (preserving `34,908` Geekbench 7.1.0 Metal), while fixing all four latent cache-hygiene defects: (a) always emit `GFX11_GCR_CNTL_COMPUTE_ALL` at every IB exit (`flush_compute_ib`, blit `flush_ib`, `shadow_rb`, `shadow_up`, BVH `CopyAndCompact` pre-readback); (b) fix `compute_dirty_l2 = ((acquireGcrCntl & GFX11_GCR_GL2_WB) == 0u)` so `HOT_GL2_META` no longer clears the dirty bit; (c) upgrade compute `memoryBarrier` under Hot-GL2 to `GFX11_GCR_CNTL_HOT_GL2_META` (`GLM_WB|GLM_INV`); (d) restrict DCC fast clears strictly to bit-universal `GFX11_DCC_CLEAR_0000` and `GFX11_DCC_CLEAR_1111_UNORM` (preventing cross-format `R32_UINT` blit misdecoding).
   - Keep `NinpiaRings.cpp` EOP `RELEASE_MEM` (`0x06603514` / `0x06703514`) unchanged — verified bit-exact with upstream Linux `gfx_v11_0_ring_emit_fence()`.
2. **Real Hardware WGP/CU Fuse Probing (`NinpiaKMD` + `NinpiaDisplay`)**:
   - Reject hardcoding `activeCuCount = 12u` (which breaks genuine 8-CU Radeon 760M laptops).
   - Probe `CC_GC_SA_UNIT_DISABLE | GC_USER_SA_UNIT_DISABLE` (`0x2249` / `0xFB92`) and per-SA `CC_GC_SHADER_ARRAY_CONFIG | GC_USER_SHADER_ARRAY_CONFIG` (`0x226F` / `0xFB90`) via `GRBM_GFX_INDEX` (`0xC200`, always restored to `0xE0000000`) under strict `fQueueLock -> ScopedGfxAwake` lock ordering in `NinpiaKMD::start()` and `publishGpuReady(true)` (strictly before `NinpiaAccelerator` matches `ninpia-gpu-ready`).
   - Publish `ninpia-cu-active` (`NINPIA_PROP_CU_ACTIVE`) to `IOPCIDevice`, consume it in `NinpiaAccelerator::start()`, and serve real probed CU bitmaps from `handleTopology()` (`NINPIA_SEL_TOPOLOGY`).
- **Automated Regression Gates**: Enforced statically by `audit_contracts.py` (`NINPIA_PROP_CU_ACTIVE`, `decodeGfx11PhoenixCuTopology`, `kGcGrbmGfxIndexBroadcast`, WindowServer `c.hot_gl2 = 0`, `GFX11_GCR_GL2_WB`, bit-universal DCC) and ASan+UBSan `test_ninpia_kmd_unit` suite #20 + `test_ninpia_board_profile_unit`.

---

## ADR-12: Clamshell Sleep-Commit Lid-Reopen Abort Guard (`v1.0.2`)

### Context
During a short ~10–15 s clamshell sleep test on WUJIE 14, macOS's 12–15 s `darkwakelinger` plus ~1.5 s `apsd` sleep ack deferred actual `Entering Sleep state` until `t + 17 s`. When the user reopened the lid right inside the `t = 15..17 s` non-cancellable sleep-commit window (after `Entering Sleep` started, before BSP executed `inb(0x415)`), `NinpiaS0ix::amdPmCPUHalt()` ran `gEcDrain=1` (swallowing the EC lid-open SCI) and `gGpeClear=1` (clearing `GPE0_STS`), then entered True S0i3 (`inb(0x415)`) with the clamshell already wide open. Keyboard presses could not wake S0i3 (`gGpeOnly=1`), forcing a 4-second power-button hold (which woke S0i3 at `t=0 ms` to `0xA7 kTrActive` and hard-cut power 4 s later before `powerd` resumed).

### Decision
1. **Kernel BSP Halt Guard (`NinpiaS0ix.cpp` + `NinpiaClpcPolicy.h`)**:
   - Record `gLidClosedAtSleep` from live EC RAM `0x7F` bit 0 (`ninpia_s0ix_is_ec_lid_closed()`, ignoring `0xFF` absent/non-WUJIE14 EC) on `kIOMessageSystemWillSleep` (and OR-set on `setPowerState(0)` for DarkWake re-sleep), clearing on `kIOMessageSystemWillNotSleep` / `kIOMessageSystemHasPoweredOn` / `onWake()`.
   - In `amdPmCPUHalt()` **before** `gEcDrain`/`gGpeClear` and inside the `for (;;)` loop before `inb(0x415)`, if `ninpia_s0ix_should_abort_halt_for_lid(gLidClosedAtSleep, gEcRamReg[0x7F])` is true, increment `debug.ninpia_s0ix_lid_reopen_aborts`, preserve EC SCI & `GPE0_STS`, and abort the halt immediately so macOS wakes cleanly. Open-lid Apple Menu / Idle Sleep (`gLidClosedAtSleep == 0`) and non-WUJIE14 boards (`0xFF`) are completely unaffected.
2. **Daemon DarkWake Promotion Parity (`ninpia_s0ix_fsm.h`)**:
   - In `ninpia_s0ix_fsm_on_poll_tick()` Branch A (`cur_sleeps > prev_sleeps`), treat `f->saw_lid_closed && ((lids & 1ul) != 0ul)` as a direct user wake (`lid_opened`) so even an aborted 0 ms halt with `w0 == pm1_sts == gpe0_sts == 0` immediately promotes DarkWake to FullWake and lights eDP, while open-lid idle DarkWakes (`saw_lid_closed == 0`) and closed-lid DarkWakes (`(lids & 1) == 0`) remain dark.
- **Automated Regression Gates**: Enforced statically by `audit_contracts.py` (`ninpia_s0ix_should_abort_halt_for_lid`, `gLidClosedAtSleep`, `lid_opened`) and ASan+UBSan `test_ninpia_clpc_unit` (`test_s0ix_clamshell_lid_reopen_guard`) + `test_ninpias0ixd_sim` (Scenario S13).
