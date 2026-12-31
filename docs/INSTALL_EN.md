# ninpia Fresh Installation & OpenCore Configuration Guide

[简体中文](INSTALL.md) | **English** | [Back to README](../README_EN.md)

This step-by-step guide covers deploying `ninpia` on a brand-new AMD Phoenix / Hawk Point macOS Tahoe system: **BIOS & OpenCore prerequisites → Automated dependency setup → Build & tests → Atomic cutover → Post-reboot verification → Emergency rollback**.

---

## 1. Hardware & OS Prerequisites

| Item | Requirement & Notes |
|---|---|
| **APU / iGPU** | AMD Phoenix1 (`1002:15BF`, Radeon 780M / 760M) and Hawk Point (`1002:15BF` rev `0xD0+` / `1002:1900`) work out of the box.<br>Phoenix2 (`1002:15C8`, Radeon 740M) is detected by `NinpiaBoardProfile`, and requires matching `gc_11_0_4_*` / `psp_13_0_11_*` firmware files. |
| **Operating System** | macOS Tahoe 26.x (`x86_64`) with Xcode Command Line Tools (`xcode-select --install`) and `python3`. |
| **BIOS Settings** | `UMA Frame Buffer Size >= 512 MB` (`512 MB` or `1 GB` recommended); `Above 4G Decoding = Enabled`; disable `Secure Boot` and `Fast Boot`. |
| **Built-in Panel & S0i3 Note** | Boot scanout, Metal 3, VCN 4.0.2, ProMotion DRR, and external HDMI/USB-C DP dynamically adapt to **any panel resolution** via UEFI GOP + EDID.<br>Deep S0i3 cold eDP retrain (`display/plans/plan_edp_*.txt`) ships pre-captured timings for **2880×1800@120Hz**; if your laptop uses a different built-in panel (e.g., 1920×1200 or 2560×1600), set `echo dark > /Users/Shared/ninpia/ctl/sleep-mode` until capturing a matching panel plan. |

---

## 2. Required OpenCore `config.plist` Settings

Before running `install_ninpia.sh --cutover`, confirm your OpenCore setup boots macOS Tahoe cleanly with:

1. **Disable SecureBootModel & SIP** (required for `kmutil create -n aux` and ad-hoc signed GPU/VCN bundles):
   - `Misc -> Security -> SecureBootModel`: `Disabled`
   - `NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> csr-active-config`: `<03080000>` (and add `csr-active-config` + `boot-args` to `NVRAM -> Delete` under the same GUID so updates take effect)
2. **AMFI & Boot Arguments** (`NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> boot-args`):
   ```text
   -v keepsyms=1 -lilubetaall revpatch=sbvmm ipc_control_port_options=0 -amfipassbeta amfi=0x80 amfi_get_out_of_my_way=0x1
   ```
   > **Safety Rule**: Never enable FileVault in System Settings while running with `amfi=0x80`.
3. **Base Kexts & Conflict Handling** (`Kernel -> Add`):
   - Keep `Lilu.kext`, `VirtualSMC.kext`, `AMFIPass.kext`, and standard AMD Vanilla kernel patches.
   - **Conflicting kexts**: `NootedRed.kext` and `WhateverGreen.kext` conflict with `NinpiaKMD` / `NinpiaDisplay`; `install_ninpia.sh --cutover` automatically disables them in `config.plist` (and preserves a full rollback backup).
   - You do NOT need to manually copy `NinpiaS0ix.kext` / `NinpiaKMD.kext` into `EFI/OC/Kexts` — the installer stages and registers them automatically.
4. **SMBIOS**: `MacBookPro16,1` (or `MacPro7,1` / `iMacPro1,1`) is recommended so AppleGVA enables hardware HEVC encoding alongside `NinpiaDisplay`.

---

## 3. One-Command Dependency & Firmware Setup

From the repository root:

```bash
git clone https://github.com/lhdswl/ninpia.git
cd ninpia

# Automatically prepares:
#   1) third_party/MacKernelSDK (BSD-3-Clause)
#   2) third_party/mesa-aco (Mesa 26.2 commit 85fda3b3 + patches/mesa-26.2-macos-aco.patch static archives)
#   3) firmware/ (11 unmodified AMD Phoenix microcode .bin files from linux-firmware/amdgpu;
#                 offsets are parsed dynamically from standard AMD firmware headers)
make deps
```

> **Mirrors & VBIOS Notes**:
> - Custom mirrors are supported via `MESA_REPO=... MKSDK_REPO=... LINUX_FW_BASE_URL=... bash scripts/setup_deps.sh --all`.
> - Individual stages can be run via `--macksdk`, `--mesa`, `--firmware`, or `sudo bash scripts/setup_deps.sh --vbios`.
> - `vbios.bin` (used for external HDMI/DP and S0i3 DMUB resume) is **automatically extracted from host ACPI `VFCT`** during `sudo bash scripts/install_ninpia.sh --cutover`. If your firmware does not expose `VFCT`, copy it from Linux (`sudo cp /sys/kernel/debug/dri/0/amdgpu_vbios firmware/vbios.bin`).

---

## 4. Build, Unit Tests & Preflight

```bash
# Full build (auto-generates exact KPI ABI headers from local macOS Tahoe KernelCollections)
make build

# Full ASan+UBSan unit suite + Tahoe KC 100% KPI check + VRAM/contract prover + clean-room audit
make test
```

Proceed to installation once you see `ALL NINPIA TESTS, KPI CHECKS, PREFLIGHT, AND CLEAN-ROOM AUDITS PASSED!`.

---

## 5. Atomic Installation & Updates

```bash
# Auto-detects OpenCore ESP, backs up config.plist/AuxKC, installs kexts, bundles, daemons & NinpiaBar
sudo bash scripts/install_ninpia.sh --cutover
```

- **Multiple ESPs**: If more than one partition contains `EFI/OC/config.plist`, the installer refuses to guess and prints the candidates. Specify yours explicitly:
  ```bash
  OC_EFI_DEV=/dev/disk0s1 sudo bash scripts/install_ninpia.sh --cutover
  ```
- **Pre-Cutover Safeguards**:
  - Verifies all 10 core AMD Phoenix microcode `.bin` files exist before touching AuxKC or `config.plist`.
  - Saves `EFI/OC/config.plist.bak-YYYYMMDD-HHMMSS` on the ESP and pins the original pre-ninpia snapshot at `/Users/Shared/ninpia-backup-origin`.
- Reboot to activate the full `ninpia` stack.

### Incremental Updates
- **Userspace hot-update (Metal 3 / VCN / tools / daemons / NinpiaBar)**:
  ```bash
  make build && sudo bash scripts/install_ninpia.sh --userspace
  ```
- **Full update (including kexts & AuxKC)**:
  ```bash
  make build && make test && sudo bash scripts/install_ninpia.sh --update
  ```

---

## 6. Post-Reboot Verification

```bash
# 1. Baseline subsystem health check (target: 0 FAIL)
bash scripts/verify_ninpia.sh

# 2. Hardware-in-the-loop (HIL) stress suite (Kext UUID parity, PSP/DMUB, zero-copy, Metal, HEVC+AV1+VP9)
sudo bash scripts/test_ninpia_hil.sh

# 3. Live kernel sysctl contract verification
make contracts
```

---

## 7. Emergency Rescue & One-Command Rollback

`ninpiaboot.sh` includes a single-boot fail-safe watchdog that automatically disarms and falls back if cold firmware bring-up fails. For manual recovery or full uninstall:

- **One-command full rollback** (restores original `config.plist`, original `AuxiliaryKernelExtensions.kc`, and prior LaunchDaemons):
  ```bash
  sudo bash scripts/rollback_ninpia.sh
  ```
- **Temporarily bypass `NinpiaDisplay` boot**:
  - Add `-ninpiadisplayoff` to OpenCore `boot-args`, or run `sudo nvram ninpiafb-boot=0` / `sudo touch /Users/Shared/ninpia/boot-off`.
- **Offline EFI recovery**:
  - Mount your OpenCore ESP from OpenCore Shell, macOS Recovery, or Linux and restore `EFI/OC/config.plist.bak-YYYYMMDD-HHMMSS` over `EFI/OC/config.plist`.
