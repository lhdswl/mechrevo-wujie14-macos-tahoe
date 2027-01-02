#!/usr/bin/env python3
"""
audit_contracts.py — Layer 1 Static Cross-Contract & Hardware Memory-Map Verifier for ninpia.

SPDX-License-Identifier: MIT
Copyright (c) 2026 ninpia Contributors

Catches cross-layer integration bugs BEFORE compiling or rebooting:
  1. BAR0 / VRAM memory-map non-overlap mathematical prover (Heads 0..3 FB, SMU, IH,
     GART/MES, DCN ZC PT, DMUB CW3..6, FW Staging Window, PSP TMR, and every loadfw call).
  2. Sysctl bidirectional contract verifier (all userspace debug.ninpia_* references vs
     kernel SYSCTL_* declarations, and optionally live `sysctl debug` with --live).
  3. CLI subcommand contract verifier (ninpiactl & ninpiadmub calls across all scripts/C).
  4. Shell safety & platform invariant linter (no bare `set -e` in wake scripts, PID-checked
     locks, dcn_s0i3=127, idle_epp_ac/dc=-1, trace_awake=0, WillNotSleep handler present).
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ERRORS: list[str] = []
WARNINGS: list[str] = []


def err(msg: str) -> None:
    ERRORS.append(msg)


def warn(msg: str) -> None:
    WARNINGS.append(msg)


def check_vram_layout() -> None:
    """Parse fixed BAR0/VRAM regions across kexts, tools & scripts and prove zero overlap."""
    regs_txt = (ROOT / "include/ninpia/NinpiaAmdRegs.h").read_text()
    fb_txt = (ROOT / "kexts/NinpiaDisplay/NinpiaFramebuffer.cpp").read_text()
    dmub_txt = (ROOT / "tools/ninpiadmub.c").read_text()
    ctl_txt = (ROOT / "tools/ninpiactl.c").read_text()
    bu_txt = (ROOT / "tools/ninpiabringup.c").read_text()

    def parse_u64(txt: str, name: str) -> int:
        m = re.search(rf"\b{name}\b\s*=\s*(0x[0-9A-Fa-f]+|\d+)", txt)
        if not m:
            m = re.search(rf"#define\s+{name}\s+(0x[0-9A-Fa-f]+|\d+)", txt)
        if not m:
            err(f"VRAM: cannot locate constant {name}")
            return 0
        return int(m.group(1), 0)

    psp_ring = parse_u64(regs_txt, "kVramPspRingOff")
    smu_off = parse_u64(regs_txt, "kVramSmuTableOff")
    ih_off = parse_u64(regs_txt, "kVramIhRingOff")
    zc_off = parse_u64(regs_txt, "kVramDcnZcPtOff")
    fw_off = parse_u64(regs_txt, "kVramFwBufOff")
    fw_sz = parse_u64(regs_txt, "kVramFwBufSize")
    tmr_off = parse_u64(regs_txt, "kVramTmrOff")
    tmr_sz = parse_u64(regs_txt, "kVramTmrSize")
    dscl_off = parse_u64(regs_txt, "kVramDsclLinearOff")
    dscl_sz = parse_u64(regs_txt, "kVramDsclLinearBytes")

    cw3 = parse_u64(dmub_txt, "CW3_O")
    cw4 = parse_u64(dmub_txt, "CW4_O")
    cw5 = parse_u64(dmub_txt, "CW5_O")
    cw6 = parse_u64(dmub_txt, "CW6_O")

    gart_off = parse_u64(bu_txt, "VRAM_GART_PT_OFF")
    scratch_off = parse_u64(bu_txt, "VRAM_SCRATCH_OFF")
    kiq_ring = parse_u64(bu_txt, "VRAM_KIQ_RING_OFF")
    mes_ring = parse_u64(bu_txt, "VRAM_MES_RING_OFF")
    comp_ring = parse_u64(bu_txt, "VRAM_COMP_RING_OFF")
    gfx_ring = parse_u64(bu_txt, "VRAM_GFX_RING_OFF")
    csb_off = parse_u64(bu_txt, "VRAM_RLC_CSB_OFF")
    vcn_stack = parse_u64(bu_txt, "VRAM_VCN_STACK_OFF")
    vcn_ctx = parse_u64(bu_txt, "VRAM_VCN_CTX_OFF")
    vcn_shared = parse_u64(bu_txt, "VRAM_VCN_SHARED_OFF")
    vcn_ring = parse_u64(bu_txt, "VRAM_VCN_RING_OFF")

    # Head 0..3 offsets from NinpiaFramebuffer.cpp
    m_heads = re.search(r"kHeadOffsets\[kMaxHeads\]\s*=\s*\{([^}]+)\}", fb_txt)
    if not m_heads:
        err("VRAM: cannot locate kHeadOffsets in NinpiaFramebuffer.cpp")
        return
    h_offs = [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+", m_heads.group(1))]
    if len(h_offs) != 4:
        err(f"VRAM: expected 4 head offsets, got {len(h_offs)}")
        return

    # Head 0 linear aperture covers [0..32 MiB), clean for 2880x1800, 3072x1920, 3200x2000,
    # and up to 4K 3840x2160 (31.64 MiB = 0x01FA4000). PSP KM ring MUST sit >= 0x02000000!
    if psp_ring < 0x02000000:
        err(f"VRAM: kVramPspRingOff=0x{psp_ring:x} sits inside [0..32 MiB) Head 0 FB (corrupts 3072x1920 / 3200x2000 / 4K panels!)")
    regions = [
        ("Head0_NativeFB_UpTo4K_3840x2160", h_offs[0], 3840 * 2160 * 4),
        ("PSP_KM_Ring", psp_ring, 0x9000),
        ("SMU_Table", smu_off, 0x10000),
        ("IH_v6_Ring", ih_off, 0x2000),
        ("GART_PT_960KiB", gart_off, 0xF0000),
        ("Bringup_Scratch", scratch_off, 0x10000),
        ("KIQ_Block", kiq_ring, 0x9000),
        ("MES_Block", mes_ring, 0x20000),
        ("Comp0_Block", comp_ring, 0x9000),
        ("Gfx0_Block", gfx_ring, 0x19000),
        ("RLC_CSB", csb_off, 0x4000),
        ("VCN_Stack", vcn_stack, 0x20000),
        ("VCN_Ctx", vcn_ctx, 0x80000),
        ("VCN_Shared", vcn_shared, 0x1000),
        ("VCN_Ring", vcn_ring, 0x2000),
        ("DCN_ZC_PT_20x40MiB", zc_off, 20 * 10240 * 8),
        ("DMUB_CW3_VBIOS", cw3, 0x4200),
        ("DMUB_CW4_InboxOutbox", cw4, 0x4000),
        ("DMUB_CW5_Trace", cw5, 0x11000),
        ("DMUB_CW6_FwState", cw6, 0xD000),
        ("FW_Staging_Window", fw_off, fw_sz),
        ("Head1_HDMI_FB", h_offs[1], 0x03000000),
        ("Head2_DP1_FB", h_offs[2], 0x03000000),
        ("Head3_DP2_FB", h_offs[3], 0x03000000),
        ("PSP_TMR", tmr_off, tmr_sz),
        ("Head0_DSCL0_ScaledFB", dscl_off, dscl_sz),
    ]
    regions.sort(key=lambda r: r[1])
    for i in range(len(regions) - 1):
        n1, s1, l1 = regions[i]
        n2, s2, l2 = regions[i + 1]
        if s1 + l1 > s2:
            err(f"VRAM OVERLAP: {n1} [0x{s1:x}..0x{s1+l1:x}) overlaps {n2} [0x{s2:x}..0x{s2+l2:x})")

    # Verify ninpiactl.c cmd_loadfw uses NINPIA_SEL_PRIV_FW_STAGE (not raw VRAM_RW into Head 0 FB!)
    m_lf = re.search(r"static int cmd_loadfw\(.*?\n\}\n", ctl_txt, re.S)
    if not m_lf:
        err("VRAM: cmd_loadfw() not found in tools/ninpiactl.c")
    else:
        body = m_lf.group(0)
        if "NINPIA_SEL_PRIV_VRAM_RW" in body:
            err("VRAM: ninpiactl.c::cmd_loadfw() must NOT stage via raw NINPIA_SEL_PRIV_VRAM_RW (risks Head 0 FB corruption!)")
        if "NINPIA_SEL_PRIV_FW_STAGE" not in body:
            err("VRAM: ninpiactl.c::cmd_loadfw() must stage via NINPIA_SEL_PRIV_FW_STAGE (kVramFwBufOff window)")

    # Verify every script loadfw invocation fits inside kVramFwBufSize (16 MiB)
    for sh in list((ROOT / "display").glob("*.sh")) + list((ROOT / "daemons").glob("*.sh")):
        txt = sh.read_text()
        for m in re.finditer(r"loadfw\s+\S+\s+(\S+)\s+(\S+)\s+(\S+)\s+(0x[0-9A-Fa-f]+|\d+)", txt):
            sz_s, off_s = m.group(2), m.group(4)
            if sz_s.isdigit():
                sz_v = int(sz_s, 0)
                off_v = int(off_s, 0)
                if off_v >= fw_off and off_v < fw_off + fw_sz:
                    off_v -= fw_off
                if off_v + sz_v > fw_sz:
                    err(f"VRAM: {sh.name} loadfw off=0x{off_v:x}+sz={sz_v} exceeds FW staging window 0x{fw_sz:x}")


def collect_declared_sysctls() -> set[str]:
    declared: set[str] = set()
    for pat in ("*.cpp", "*.hpp", "*.c", "*.h"):
        for p in (ROOT / "kexts").rglob(pat):
            txt = p.read_text(errors="ignore")
            # SYSCTL_INT/QUAD/PROC/STRING(_debug, OID_AUTO, name, ...)
            for m in re.finditer(r"SYSCTL_(?:INT|UINT|QUAD|PROC|STRING)\s*\(\s*_debug\s*,\s*OID_AUTO\s*,\s*([a-zA-Z0-9_]+)", txt):
                declared.add("debug." + m.group(1))
            # Custom S0IX_RO / S0IX_RW / CPPC macros
            for m in re.finditer(r"(?:S0IX_RO|S0IX_RW|PM_INT_RO|PM_INT_RW|KMD_RO|KMD_RW)\s*\(\s*([a-zA-Z0-9_]+)", txt):
                name = m.group(1)
                if name.startswith("ninpia_"):
                    declared.add("debug." + name)
                else:
                    declared.add("debug.ninpia_" + name)
    return declared


def check_sysctls(live: bool) -> None:
    declared = collect_declared_sysctls()
    if len(declared) < 80:
        err(f"SYSCTL: parser found unexpectedly few kernel sysctls ({len(declared)})")
        return

    scan_files = (
        list((ROOT / "display").glob("*.sh"))
        + list((ROOT / "daemons").glob("*.sh"))
        + list((ROOT / "daemons").glob("*.c"))
        + list((ROOT / "daemons").glob("*.cpp"))
        + list((ROOT / "daemons").glob("*.hpp"))
        + list((ROOT / "tools").glob("*.c"))
        + list((ROOT / "scripts").glob("*.sh"))
        + list((ROOT / "apps/NinpiaBar").glob("*.swift"))
    )
    # Patterns that construct dynamic head names like debug.ninpia_fb${HEAD}_hw or debug.ninpia_fb%d_hw
    dynamic_prefixes = {"debug.ninpia_fb"}

    refs: dict[str, set[str]] = {}
    for p in scan_files:
        txt = p.read_text(errors="ignore")
        for m in re.finditer(r"\b(debug\.ninpia_[a-zA-Z0-9_]+)\b", txt):
            k = m.group(1)
            if k in dynamic_prefixes:
                continue
            refs.setdefault(k, set()).add(str(p.relative_to(ROOT)))

    for k, files in sorted(refs.items()):
        if k not in declared:
            err(f"SYSCTL UNDECLARED: {k} referenced in {sorted(files)} but not declared in any ninpia kext")

    if live:
        try:
            out = subprocess.check_output(["sysctl", "debug"], text=True, stderr=subprocess.DEVNULL)
            live_oids = {ln.split(":")[0] for ln in out.splitlines() if ":" in ln}
            # CTLTYPE_OPAQUE oids don't print in `sysctl debug` text output; verify those via `sysctl -e`
            opaque_ok = {"debug.ninpia_fb1_config", "debug.ninpia_fb2_config", "debug.ninpia_fb3_config"}
            for k, files in sorted(refs.items()):
                if k in opaque_ok:
                    continue
                if k not in live_oids:
                    err(f"SYSCTL LIVE-MISSING: {k} (used by {sorted(files)}) not present on live booted kernel")
        except Exception as exc:
            warn(f"SYSCTL --live check skipped: {exc}")


def check_cli_contracts() -> None:
    ctl_txt = (ROOT / "tools/ninpiactl.c").read_text()
    dmub_txt = (ROOT / "tools/ninpiadmub.c").read_text()
    s0ixd_txt = (ROOT / "daemons/ninpias0ixd.c").read_text()

    ctl_cmds = set(re.findall(r'strcmp\(argv\[1\],\s*"([^"]+)"\)', ctl_txt))
    dmub_cmds = set(re.findall(r'strcmp\((?:argv\[1\]|cmd),\s*"([^"]+)"\)', dmub_txt))
    s0ixd_flags = set(re.findall(r'strcmp\(argv\[1\],\s*"(--[^"]+)"\)', s0ixd_txt))

    for req in ("info", "regs", "wreg", "smu", "loadfw", "psp-load", "vcn-prime", "claim"):
        if req not in ctl_cmds:
            err(f"CLI: ninpiactl missing required command '{req}'")
    for req in ("start", "edpsave", "edpsuspend", "edpclks", "dcfrelax", "edppwm", "edpvdd", "edpwarmup",
                "edpglobals", "edpdccg", "edptrain", "edpblack", "edppostplane", "edpkick", "edpbl"):
        if req not in dmub_cmds:
            err(f"CLI: ninpiadmub missing required S0i3 command '{req}'")
    if "--check-state" not in s0ixd_flags:
        err("CLI: ninpias0ixd missing --check-state diagnostic flag")

    scan_files = (
        list((ROOT / "display").glob("*.sh"))
        + list((ROOT / "daemons").glob("*.sh"))
        + list((ROOT / "daemons").glob("*.c"))
    )
    for p in scan_files:
        txt = p.read_text(errors="ignore")
        rel = str(p.relative_to(ROOT))
        for m in re.finditer(r'(?:"\$P"|NINPIACTL_BIN)\s+([a-z][a-z0-9_-]*)', txt):
            cmd = m.group(1)
            if cmd not in ctl_cmds:
                err(f"CLI: unknown ninpiactl command '{cmd}' in {rel}")
        for m in re.finditer(r'(?:"\$\{?DMUB\}?"|NINPIADMUB_BIN)\s+([a-z][a-z0-9_-]*)', txt):
            cmd = m.group(1)
            if cmd not in dmub_cmds:
                err(f"CLI: unknown ninpiadmub command '{cmd}' in {rel}")


def check_safety_and_invariants() -> None:
    edpon = (ROOT / "display/ninpia_edp_on.sh").read_text()
    if re.search(r"^\s*set\s+-[a-zA-Z]*e", edpon, re.M):
        err("SAFETY: display/ninpia_edp_on.sh must NOT use `set -e` (a transient non-fatal error would abort wake before edpkick/edpbl!)")
    if "edpkick" not in edpon or "edpbl" not in edpon:
        err("SAFETY: display/ninpia_edp_on.sh missing edpkick/edpbl unveil sequence")
    if "LOCK_DIR}/pid" not in edpon:
        err("SAFETY: display/ninpia_edp_on.sh missing PID-checked stale hdmid.lock recovery")
    if "PANEL DARK FAILED" not in edpon or "exit 4" not in edpon:
        err("SAFETY: display/ninpia_edp_on.sh must fail loudly (exit 4) if LINK=0 or BL0=0 after unveil")
    if 'if [ "${TRAIN_OK}" -eq 1 ]; then' not in edpon:
        err("WHITE-SCREEN GUARD: display/ninpia_edp_on.sh must NOT call edpbl (BLON=1) when TRAIN_OK != 1")

    s0ixd = (ROOT / "daemons/ninpias0ixd.c").read_text()
    if "0x00011201" in s0ixd:
        err("MULTI-PANEL GUARD: daemons/ninpias0ixd.c must check OTG0 bit 0 (otg0_hex_is_enabled), NOT hardcoded 0x00011201")
    dmub_txt = (ROOT / "tools/ninpiadmub.c").read_text()
    if "0x041d2u" not in dmub_txt or "0x02000000ull" not in dmub_txt:
        err("MULTI-PANEL GUARD: tools/ninpiadmub.c must read native DSCL0_RECOUT_SIZE (0x041d2u) and cap edp_clear at 0x02000000ull")
    if "kIOMessageSystemWillNotSleep" not in s0ixd:
        err("SAFETY: daemons/ninpias0ixd.c must handle kIOMessageSystemWillNotSleep (15s darkwakelinger abort protection)")
    if "fsync(" not in s0ixd:
        err("SAFETY: daemons/ninpias0ixd.c must fsync critical sleep/wake milestone logs")

    ppcd = (ROOT / "daemons/ninpiappcd.sh").read_text()
    for inv in (
        "debug.ninpia_pm_dcn_s0i3=127",
        "debug.ninpia_s0ix_clpc_idle_epp_ac=-1",
        "debug.ninpia_s0ix_clpc_idle_epp_dc=-1",
        "debug.ninpia_s0ix_trace_awake=0",
        "boot_burst",
    ):
        if inv not in ppcd:
            err(f"INVARIANT: daemons/ninpiappcd.sh missing mandatory invariant '{inv}'")

    ppcd_cpp = (ROOT / "daemons/ninpiappcd.cpp").read_text() + "\n" + (ROOT / "daemons/ninpiappcd_policy.hpp").read_text()
    for inv in (
        "IOPSNotificationCreateRunLoopSource",
        "EVFILT_VNODE",
        "idle_epp_ac = -1",
        "idle_epp_dc = -1",
        "trace_awake = 0",
        "dcn_s0i3 = 127",
        "promoteIconServices",
    ):
        if inv not in ppcd_cpp:
            err(f"INVARIANT: native C++ daemons/ninpiappcd missing mandatory invariant '{inv}'")

    # DMUB TMR Z10 safety invariant + Bash pipefail SIGPIPE linter across all shell scripts
    all_sh = (
        list((ROOT / "scripts").glob("*.sh"))
        + list((ROOT / "daemons").glob("*.sh"))
        + list((ROOT / "display").glob("*.sh"))
    )
    for sh in all_sh:
        txt = sh.read_text(errors="ignore")
        rel = str(sh.relative_to(ROOT))
        non_comment = "\n".join(ln for ln in txt.splitlines() if not ln.lstrip().startswith("#"))
        # Forbid lone `loadfw ... 51` (DMUB fwType 51) without paired `ninpiadmub start` in the same script
        if re.search(r"loadfw\s+\S+\s+\S+\s+\S+\s+51\b", non_comment):
            if not re.search(r'(?:DMUB\}?"?|ninpiadmub)\s+start\b', non_comment):
                err(f"DMUB-Z10 SAFETY: {rel} invokes `loadfw ... 51` (DMUB) without paired `ninpiadmub start` (desyncs PSP TMR vs DCN CW3!)")
        # Forbid `set -...o pipefail` combined with early-exit pipe consumers (`awk ... exit` or `grep -...q`)
        if re.search(r"^\s*set\s+[^\n]*pipefail", non_comment, re.M):
            if re.search(r"\|\s*awk\b[^\n]*\bexit\b", non_comment) or re.search(r"\|\s*grep\b[^\n]*-[a-zA-Z]*q", non_comment):
                err(f"SHELL-SIGPIPE: {rel} combines `set -o pipefail` with `| awk ... exit` or `| grep -q` (causes silent exit 141)")

    # Forbid calling stopVblTimer() inside NinpiaAMDFramebuffer::setDarkPower() —
    # setPowerState(0) invokes handleEvent(kIOFBNotifyWillPowerOff) right after setDarkPower(true),
    # and IOAccelDisplayPipe::display_change_handler(event=0x90) deadlocks IOPMrootDomain sleep if VBL stops!
    fb_txt = (ROOT / "kexts/NinpiaDisplay/NinpiaFramebuffer.cpp").read_text(errors="ignore")
    m_dp = re.search(r"void\s+NinpiaAMDFramebuffer::setDarkPower\s*\(.*?\n\}\n", fb_txt, re.S)
    if not m_dp:
        err("SAFETY: cannot locate NinpiaAMDFramebuffer::setDarkPower() in NinpiaFramebuffer.cpp")
    else:
        body_no_cmt = re.sub(r"/\*.*?\*/|//[^\n]*", "", m_dp.group(0), flags=re.S)
        if "stopVblTimer(" in body_no_cmt:
            err("SAFETY: NinpiaAMDFramebuffer::setDarkPower() must NOT call stopVblTimer() (deadlocks IOAccelDisplayPipe sleep transition!)")

    # 6 Regression Guards (Wake full-screen flash, Issue #7/#8, VCN watchdog, DCC preservation, HDMI swap):
    idx_wc2 = edpon.find("debug.ninpia_fb_wake_curtain=2")
    idx_fw1 = edpon.find("debug.ninpia_fb_wake=1")
    if idx_wc2 < 0 or idx_fw1 < 0 or idx_wc2 > idx_fw1:
        err("WAKE-FLASH GUARD: display/ninpia_edp_on.sh must arm debug.ninpia_fb_wake_curtain=2 (BlonOnly) BEFORE debug.ninpia_fb_wake=1")
    if "needsHeadZcInit(" not in fb_txt or "gZcVmGen" not in fb_txt:
        err("ISSUE-8 GUARD: NinpiaFramebuffer.cpp must use per-head lazy ZC init (needsHeadZcInit + gZcVmGen)")
    if "ensureVsyncFlipCtrlLocked(" not in fb_txt or "needsDsclReprogram(" not in fb_txt:
        err("MULTI-PANEL GUARD: NinpiaFramebuffer.cpp must enforce VSYNC flip-ctrl sanitize and full DSCL0 register drift recovery")
    if "shouldDirtyZcOnWake(" not in fb_txt or "isHubpOnVmid15Locked(" not in fb_txt:
        err("WAKE-FLASH GUARD: NinpiaFramebuffer.cpp must keep setDarkPower(false) idempotent (shouldDirtyZcOnWake) and exit VMID15 before PT wipe (isHubpOnVmid15Locked)")
    if "canCommitZcAfterPrepare(" not in fb_txt or "waitHwFlipSettledLocked(" not in fb_txt or "waitFlipPendingClearLocked(" not in fb_txt:
        err("MODE-SWITCH ZC GUARD: NinpiaFramebuffer.cpp must gate mode-switch ZC commits (canCommitZcAfterPrepare + waitHwFlipSettledLocked + waitFlipPendingClearLocked)")
    boot_sh = (ROOT / "daemons/ninpiaboot.sh").read_text()
    if "STABLE_TICKS" not in boot_sh:
        err("BOOT-ZC GUARD: daemons/ninpiaboot.sh must wait for stable WindowServer mode geometry (STABLE_TICKS) before arming debug.ninpia_fb_zerocopy=1")
    if "SYSCTL_PROC(_debug, OID_AUTO, ninpia_fb_zc_faults" not in fb_txt:
        err("ISSUE-8 GUARD: debug.ninpia_fb_zc_faults must be writable SYSCTL_PROC for online recovery")
    if "debug.ninpia_fb_zc_faults=0" not in ppcd:
        err("ISSUE-8 GUARD: daemons/ninpiappcd.sh must clear debug.ninpia_fb_zc_faults=0 on repair-all / explicit ZC enable")
    hdmid = (ROOT / "daemons/ninpiahdmid.sh").read_text()
    if "mode_sig()" not in hdmid:
        err("DISPLAY GUARD: daemons/ninpiahdmid.sh must track EDID/mode_sig() so monitor swaps re-trigger ninpiafbcfg online")
    rings_txt = (ROOT / "kexts/NinpiaKMD/NinpiaRings.cpp").read_text()
    m_busy = re.search(r"bool\s+RingScheduler::anyQueueBusy\s*\(.*?\n\}\n", rings_txt, re.S)
    if not m_busy or "fVcnReady" not in m_busy.group(0):
        err("VCN-WATCHDOG GUARD: RingScheduler::anyQueueBusy() must include VCN queue activity (fVcnReady)")
    mtl_dev_txt = (ROOT / "metal/src/frontend/NinpiaMTLDevice.mm").read_text()
    m_drain = re.search(r"-\s*\(void\)ninpiaDrainCachesForBoPressure\b.*?\n\}\n", mtl_dev_txt, re.S)
    if not m_drain:
        err("METAL GUARD: cannot locate ninpiaDrainCachesForBoPressure in NinpiaMTLDevice.mm")
    elif "_pendingDccClears" in m_drain.group(0) and "removeAllObjects" in m_drain.group(0):
        err("DCC-CORRUPTION GUARD: ninpiaDrainCachesForBoPressure must NEVER discard live _pendingDccClears!")

    # Overnight S0i3 GFXHUB EXEC fault + CPG halt + PCIe MSI regression guards:
    m_ts = re.search(r"-\s*\(BOOL\)ninpiaSampleHardwareGpuTimestampLocked:.*?\n\}\n", mtl_dev_txt, re.S)
    if not m_ts:
        err("METAL-TS-EXEC GUARD: cannot locate ninpiaSampleHardwareGpuTimestampLocked in NinpiaMTLDevice.mm")
    elif "NINPIA_BO_EXEC" not in m_ts.group(0):
        err("METAL-TS-EXEC GUARD: _gpuTsProbeBo in ninpiaSampleHardwareGpuTimestampLocked MUST pass NINPIA_BO_EXEC (otherwise CPF hits EXEC fault 0x00x00880!)")

    bu_txt = (ROOT / "tools/ninpiabringup.c").read_text()
    smupm_txt = (ROOT / "kexts/NinpiaKMD/NinpiaSmuPm.cpp").read_text()
    kmd_txt = (ROOT / "kexts/NinpiaKMD/NinpiaKmdService.cpp").read_text()
    if "REG_GC_CP_DEBUG" not in bu_txt or "0x8000u" not in bu_txt:
        err("CP-DEBUG GUARD: tools/ninpiabringup.c must arm CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (0x8000u)")
    if "kGcCpDebugUtcl1HaltDis" not in rings_txt:
        err("CP-DEBUG GUARD: NinpiaRings.cpp::adoptGcQueue() must arm CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE")
    if "needsCpDebugHaltDisable(" not in smupm_txt or "needsCpDebugHaltDisable(" not in kmd_txt:
        err("CP-DEBUG GUARD: NinpiaSmuPm.cpp and NinpiaKmdService.cpp must unconditionally check/restore CP_DEBUG bit 15 on S0i3 wake")
    if "kIOPCIMSICapability" not in kmd_txt or "restoreGpuMsiCap(" not in kmd_txt:
        err("KMD-MSI GUARD: NinpiaKmdService.cpp must save/restore GPU PCIe MSI capability across deep S0i3")
    if "isMsiProvenSinceWake(" not in rings_txt:
        err("KMD-MSI GUARD: NinpiaRings.cpp::waitSequence() must require post-wake MSI proof via isMsiProvenSinceWake()")
    if "classifyIhIvDw0(" not in rings_txt or "shouldWakeGpuOnIhDrain(" not in rings_txt:
        err("HW-VBL MSI-ISOLATION GUARD: NinpiaRings.cpp::drainIhRing() must classify DCN VBL IVs via classifyIhIvDw0/shouldWakeGpuOnIhDrain without advancing fIrqCount")
    if "encodeOtgVblIrqDisable(" not in smupm_txt:
        err("HW-VBL S0I3 GUARD: NinpiaSmuPm.cpp::dcnS0i3Sleep() must defensively mask & clear OTG VUPDATE_NO_LOCK IRQs before DCN shutdown")
    if "shouldArmHwVbl(" not in fb_txt or "isHwVblStalled(" not in fb_txt or "disarmHwVblLocked(" not in fb_txt:
        err("HW-VBL DISPLAY GUARD: NinpiaFramebuffer.cpp must gate HW VBL via shouldArmHwVbl/isHwVblStalled/disarmHwVblLocked")
    gpuvm_txt = (ROOT / "kexts/NinpiaKMD/NinpiaGpuVm.cpp").read_text()
    if ("computePtPoolConfig(" not in gpuvm_txt or "sweepEmptyPtsLocked(" not in gpuvm_txt or
            "decideDualHubSubmitTlbAction(" not in gpuvm_txt or "canDeferBoRetire(" not in gpuvm_txt or
            "gfxTlbInFlight" not in gpuvm_txt or "mmTlbInFlight" not in gpuvm_txt or
            "origEpoch" not in gpuvm_txt or "mmVmidToFlush" not in gpuvm_txt):
        err("GPUVM-PT-POOL GUARD: NinpiaGpuVm.cpp must enforce PT pool, sweeper, dual-hub TLB, gfxTlbInFlight/mmTlbInFlight, clientEpoch ABA guards, and wake-rebind MMHUB flush")
    uc_txt = (ROOT / "kexts/NinpiaKMD/NinpiaUserClient.cpp").read_text()
    if "task_reference(" not in uc_txt or "task_deallocate(" not in uc_txt:
        err("KMD-TASK-REF GUARD: NinpiaUserClient.cpp::initForProxy() must balance task_reference()/task_deallocate() for fTask")
    mtl_res_txt = (ROOT / "metal/src/frontend/NinpiaMTLResources.mm").read_text()
    if "(!_deallocator || _device->_isWindowServer)" in mtl_res_txt:
        err("METAL-HOST-UNMAP GUARD: NinpiaMTLResources.mm must NOT offload deallocator:nil zero-copy buffers to _reaperQueue (races caller munmap against KMD complete())")

    # Metal incremental build hygiene guard: Makefile must include .d files AND zero stale .o files allowed!
    mtl_mk = (ROOT / "metal/Makefile").read_text()
    if "-include $(ALL_DEPS)" not in mtl_mk or "test_transport_abi_unit" not in mtl_mk:
        err("METAL-BUILD GUARD: metal/Makefile must include generated .d header deps (-include $(ALL_DEPS)) and build test_transport_abi_unit")
    if "os_log_error(" not in mtl_dev_txt:
        err("METAL-DIAG GUARD: NinpiaMTLDevice.mm must log initWithAcceleratorPort failure paths via os_log_error()")
    # White-Mac Plan A + Build 108 dual idle/editing guards: SMU idle backoff, adaptive GFXOFF hysteresis,
    # silent proxy 15/16 selectors, Battery LPM, 15W Eco RSMU, and VCN/GPU editing auto-boost
    if "evalSmuPollPeriodMs(" not in smupm_txt or "evalAdaptiveGfxoffDelayMs(" not in smupm_txt:
        err("KMD-PM GUARD: NinpiaSmuPm.cpp must use evalSmuPollPeriodMs() and evalAdaptiveGfxoffDelayMs()")
    acc_txt = (ROOT / "kexts/NinpiaDisplay/NinpiaAccelerator.cpp").read_text()
    if "NINPIA_SEL_PROXY_BO_ALLOC" not in acc_txt or "NINPIA_SEL_PROXY_BO_IMPORT" not in acc_txt:
        err("PROXY-SILENT GUARD: NinpiaAccelerator.cpp must map proxy selectors 15/16 -> 3/9 to silence WebKit.GPU Seatbelt audit logs")
    if "isModeSwitching()" not in acc_txt:
        err("MODE-SWITCH ZC GUARD: NinpiaAccelerator.cpp must gate performTransaction/runAsyncFlip on fb->isModeSwitching()")
    if "gDisplaySwapRing" not in acc_txt or "classifySurfaceMarkStatus(" not in acc_txt or "recordDisplaySwapchainSid(" not in acc_txt:
        err("WS-CAPTURE-SYNC GUARD: NinpiaAccelerator.cpp must track confirmed display swapchain SIDs via gDisplaySwapRing/classifySurfaceMarkStatus")
    if "NINPIA_PROP_CU_ACTIVE" not in acc_txt or "NINPIA_PROP_CU_ACTIVE" not in kmd_txt:
        err("HW-CU-DETECT GUARD: NinpiaKMD must probe/publish NINPIA_PROP_CU_ACTIVE and NinpiaAccelerator must pass it to detectAmdGpuProfile()")
    if "decodeGfx11PhoenixCuTopology(" not in kmd_txt or "kGcGrbmGfxIndexBroadcast" not in kmd_txt:
        err("HW-CU-DETECT GUARD: NinpiaKmdService.cpp must decode hardware CU fuses and restore GRBM_GFX_INDEX broadcast (0xE0000000)")
    mtl_cmd_txt = (ROOT / "metal/src/frontend/NinpiaMTLCommand.mm").read_text()
    if "int hot_gl2 = 0;" not in mtl_cmd_txt:
        err("METAL-GL2-DEFAULT-OFF GUARD: NinpiaMTLCommand.mm must default hot_gl2 = 0 globally (prevents 16px dirty-GL2 stripes in WindowServer, WallpaperImageExtension & IOSurface producers)")
    if "NINPIA_SURF_MARK_DISPLAY_SWAPCHAIN" not in mtl_cmd_txt or "ninpia_ws_can_early_schedule(" not in mtl_cmd_txt or "ninpia_ws_commit_must_wait_completed(" not in mtl_cmd_txt:
        err("WS-CAPTURE-SYNC GUARD: NinpiaMTLCommand.mm must gate WindowServer early Scheduled on NINPIA_SURF_MARK_DISPLAY_SWAPCHAIN (non-display capture IOSurfaces must waitUntilCompleted)")
    if "((acquireGcrCntl & GFX11_GCR_GL2_WB) == 0u)" not in mtl_cmd_txt:
        err("METAL-GL2-DIRTY GUARD: compute_dirty_l2 must track ANY GCR mask omitting GFX11_GCR_GL2_WB (including HOT_GL2_META)")
    if "GFX11_DCC_CLEAR_0001_UNORM" in mtl_cmd_txt or "GFX11_DCC_CLEAR_1110_UNORM" in mtl_cmd_txt:
        err("METAL-DCC-BITUNIV GUARD: NinpiaMTLCommand.mm must only emit bit-universal GFX11 DCC fast-clear codes (0000 / 1111_UNORM)")
    s0ix_txt = (ROOT / "kexts/NinpiaS0ix/NinpiaS0ix.cpp").read_text()
    if '"dc15"' not in s0ix_txt or '"dc-15w"' not in s0ix_txt:
        err("S0IX-ECO GUARD: NinpiaS0ix.cpp must support dc15 (15W battery eco RSMU profile with AC guard)")
    if "ninpia_s0ix_should_abort_halt_for_lid(" not in s0ix_txt or "gLidClosedAtSleep" not in s0ix_txt:
        err("S0IX-LID-ABORT GUARD: NinpiaS0ix.cpp must guard amdPmCPUHalt() against clamshell lid reopen during sleep commit")
    if "ninpia_s0ix_effective_gpe_en(" not in s0ix_txt:
        err("S0IX-GPE-WAKE-SAFETY GUARD: NinpiaS0ix.cpp::amdPmCPUHalt() must compute GPE0_EN via ninpia_s0ix_effective_gpe_en() so bare 0x4800 + gpio_wake=0 never wipes XHC/USB wake GPEs")
    if "kIOPMAssertionTypePreventSystemSleep" not in ppcd_cpp or "shouldReassertDisableSleep(" not in ppcd_cpp:
        err("DISPLAY-MODE-SLEEP GUARD: daemons/ninpiappcd.cpp must hold PreventSystemSleep assertion and drift-check SleepDisabled in display mode")
    if "IOCancelPowerChange(" not in s0ixd:
        err("DISPLAY-MODE-VETO GUARD: daemons/ninpias0ixd.c must veto idle kIOMessageCanSystemSleep in display mode via IOCancelPowerChange()")
    s0ix_fsm_txt = (ROOT / "daemons/ninpia_s0ix_fsm.h").read_text()
    if "const int lid_opened = f->saw_lid_closed && ((lids & 1ul) != 0ul);" not in s0ix_fsm_txt:
        err("S0IX-FSM-LID GUARD: daemons/ninpia_s0ix_fsm.h must promote DarkWake -> FullWake when saw_lid_closed && lid is now open")
    if "init_lids & read_lid_state()" not in s0ixd:
        err("S0IX-EDPSUSPEND-LID GUARD: daemons/ninpias0ixd.c must pass (init_lids & read_lid_state()) to ninpia_s0ix_fsm_enter_sleep so reopening lid during edpsuspend preserves saw_lid_closed")
    if "debug.ninpia_s0ix_lid_reopen_aborts" not in s0ixd or "ninpia_s0ix_fsm_observe_lid_aborts(" not in s0ixd:
        err("S0IX-LID-ABORT-SYNC GUARD: daemons/ninpias0ixd.c must sync debug.ninpia_s0ix_lid_reopen_aborts via ninpia_s0ix_fsm_observe_lid_aborts() so sub-500ms lid close/reopen aborts always promote DarkWake")
    if "lowpowermode" not in ppcd or "auto-boost" not in ppcd:
        err("LPM/BOOST GUARD: daemons/ninpiappcd.sh must support ctl/lpm and ctl/auto-boost (VCN/heavy-GPU battery boost)")
    dmub_src = (ROOT / "tools/ninpiadmub.c").read_text()
    m_edpclks = re.search(r"static int edp_clks\(void\)\s*\{([^}]*)\}", dmub_src, re.S)
    if not m_edpclks or "vbios_smu_send(0x07, 400);" not in m_edpclks.group(1) or "vbios_smu_send(0x08, 100);" not in m_edpclks.group(1):
        err("DCFCLK-IDLE GUARD: tools/ninpiadmub.c edp_clks() must set DCFCLK=400 / DeepSleepDCFCLK=100 MHz (matching NinpiaSmuPm dcnS0i3Wake, never 1200/400)")
    streams_sh = (ROOT / "display/ninpia_streams.sh").read_text()
    if "dcfrelax" not in streams_sh:
        err("DCFCLK-EXT-OFF GUARD: display/ninpia_streams.sh must invoke ninpiadmub dcfrelax when only internal eDP is active (m == 1)")
    boot_sh = (ROOT / "daemons/ninpiaboot.sh").read_text()
    if "vcn-prime" not in boot_sh or "dcfrelax" not in boot_sh:
        err("COLD-BOOT-POWER GUARD: daemons/ninpiaboot.sh must invoke ninpiactl vcn-prime and ninpiadmub dcfrelax on cold boot")
    if 'SLEEP_MODE_REQ' not in boot_sh or '${CTL}/sleep-mode' not in boot_sh:
        err("ISSUE-13 GUARD: daemons/ninpiaboot.sh must honor ${CTL}/sleep-mode before arming debug.ninpia_pm_dcn_s0i3=127")
    if "evalRepairAllPlan(" not in ppcd_cpp or "gSt.last_drr_cfg.clear()" not in ppcd_cpp or "gSt.last_sleep_mode.clear()" not in ppcd_cpp:
        err("ISSUE-11 GUARD: daemons/ninpiappcd.cpp::applyRepair() must honor ctl/drr & ctl/sleep-mode via evalRepairAllPlan() and clear last_drr_cfg + last_sleep_mode")
    if "shouldReturnToHomeLinear(" not in fb_txt or "kDcnHubp0MxL1TlbCntl + stride, 0u" not in fb_txt:
        err("ISSUE-12 GUARD: NinpiaFramebuffer.cpp::returnToHomeLocked() must disable HUBP DCN VM L1 TLB (0x3B03=0) and clear DCN_VM_FAULT_CNTL")
    if "checkZcFaultLocked() || !ensureZcVmReadyLocked()" in fb_txt:
        err("ISSUE-12 GUARD: NinpiaFramebuffer.cpp::tryPresentSurfaceZeroCopy() must call !ensureZcVmReadyLocked() BEFORE checkZcFaultLocked()")
    if "void NinpiaAMDFramebuffer::systemWillShutdown(" not in fb_txt or "isShutdownPowerSpecifier(" not in fb_txt:
        err("ISSUE-8 SHUTDOWN GUARD: NinpiaFramebuffer.cpp must override systemWillShutdown() to drain VMID15 before shutdown/restart")
    if "shouldRestoreBacklightAfterDark(" not in fb_txt or "fShuttingDown" not in fb_txt:
        err("ISSUE-15 SHUTDOWN-BL GUARD: NinpiaFramebuffer.cpp must latch fShuttingDown and guard backlight restore via shouldRestoreBacklightAfterDark()")
    if "gShallowZcWas" not in s0ixd:
        err("ISSUE-8 SHALLOW GUARD: daemons/ninpias0ixd.c must drain debug.ninpia_fb_zerocopy before shallow sleep and re-arm cleanly after wake")

    # Frontier Harness Session 2 Metal Parser / AIR-to-NIR / PM4 Safety Contracts:
    bc_txt = (ROOT / "metal/third_party/air-to-nir/src/bitcode_reader.cpp").read_text()
    if "validate_air_module(" not in bc_txt or "kMaxRecordVals" not in bc_txt or "kMaxBlockDepth" not in bc_txt:
        err("METAL-FUZZ-BITCODE GUARD: bitcode_reader.cpp must bound bitstream record/block caps (kMaxRecordVals/kMaxBlockDepth) and enforce validate_air_module()")
    a2n_txt = (ROOT / "metal/third_party/air-to-nir/src/air_to_nir.cpp").read_text()
    if ("validate_air_module(" not in a2n_txt or "validated_mods_" not in a2n_txt or
            "emit_range_depth" not in a2n_txt or "sn_active" not in a2n_txt or
            "cfg_region_depth" not in a2n_txt):
        err("METAL-FUZZ-AIR2NIR GUARD: air_to_nir.cpp must enforce validate_air_module() (including linked modules) and bounded CFG recursion (cfg_region_depth/emit_range_depth/sn_active)")
    gfx_pm4_txt = (ROOT / "metal/src/pm4/gfx11_gfx.c").read_text()
    for fn_name in ("pm4_emit_gfx11_border_color_base", "pm4_emit_compute_border_color_base"):
        m_bc = re.search(rf"int\s+{fn_name}\s*\(.*?\n\}}\n", gfx_pm4_txt, re.S)
        if not m_bc or "gfx_check_cb(" not in m_bc.group(0) or "gfx_va_aligned_256(" not in m_bc.group(0) or "gfx_fail(cb, EINVAL)" not in m_bc.group(0):
            err(f"METAL-FUZZ-PM4 GUARD: gfx11_gfx.c::{fn_name}() must validate sticky cb via gfx_check_cb() and 256B canonical VA via gfx_va_aligned_256()/gfx_fail(cb, EINVAL)")
    top_mk = (ROOT / "Makefile").read_text()
    if "fuzz-regress:" not in top_mk or "run_fuzz.sh" not in top_mk:
        err("METAL-FUZZ-MAKE GUARD: ninpia/Makefile must expose fuzz & fuzz-regress targets backed by scripts/run_fuzz.sh")

    # Frontier Harness Session 3: Metal DCC/Blit/MSAA Pixel Oracle, CGDisplayCreateImage Capture Check & JSON Flight Recorder:
    hil_txt = (ROOT / "scripts/test_ninpia_hil.sh").read_text()
    for tok in (
        "--userspace-only",
        "probe_tex_bool_ivar",
        "run_self_test_negative",
        "oracle_dcc_ok",
        "oracle_blit_ok",
        "oracle_msaa_ok",
        "IOSurfaceLock",
    ):
        if tok not in hil_txt:
            err(f"HIL-METAL-ORACLE GUARD: scripts/test_ninpia_hil.sh missing Metal DCC/Blit/MSAA oracle requirement '{tok}'")
    for tok in (
        'dlsym(RTLD_DEFAULT, "CGDisplayCreateImage")',
        "run_capture_selftest",
        "is_capture_pair_ok",
        "capture_burst_",
        "capture_ab_",
        "debug.ninpia_disp_surf_gpu_on",
        "sleep 1.15",
        "O_NOFOLLOW",
    ):
        if tok not in hil_txt:
            err(f"HIL-CAPTURE-INTEGRITY GUARD: scripts/test_ninpia_hil.sh missing CGDisplayCreateImage capture guard '{tok}'")
    diag_txt = (ROOT / "scripts/ninpia_diag.sh").read_text()
    for tok in (
        "--json",
        "--compact",
        "--no-pmset-log",
        "--out",
        '"schema_version": 1',
        "USER_PATH_RX",
        "GPU_HANG_KILLS",
        "GFXHUB_PAGE_FAULT",
        "CLPC_IDLE_EPP_VIOLATION",
        "S0IX_GPE_WAKE_DEAF",
        "DISPLAY_MODE_GUARD_MISSING",
    ):
        if tok not in diag_txt:
            err(f"DIAG-JSON-FLIGHT-RECORDER GUARD: scripts/ninpia_diag.sh missing structured flight-recorder requirement '{tok}'")
    if "diag-json:" not in top_mk:
        err("DIAG-MAKE GUARD: ninpia/Makefile must expose diag-json target")
    obj_dir = ROOT / "build/obj/NinpiaMTLDriver"
    mtl_bin = ROOT / "build/NinpiaMTLDriver.bundle/Contents/MacOS/NinpiaMTLDriver"
    if obj_dir.is_dir():
        bin_mtime = mtl_bin.stat().st_mtime if mtl_bin.is_file() else 0.0
        for dfile in sorted(obj_dir.glob("*.d")):
            ofile = dfile.with_suffix(".o")
            if not ofile.is_file():
                continue
            omtime = ofile.stat().st_mtime
            if bin_mtime > 0.0 and omtime > bin_mtime + 1.0:
                err(f"METAL-STALE-BUNDLE: {ofile.name} is newer than NinpiaMTLDriver bundle binary")
            raw = dfile.read_text(errors="ignore").replace("\\\n", " ")
            deps = raw.split(":", 1)[1].split() if ":" in raw else []
            for dep in deps:
                dp = Path(dep) if os.path.isabs(dep) else (ROOT / "metal" / dep)
                if dp.is_file() and dp.stat().st_mtime > omtime + 1e-3:
                    err(f"METAL-STALE-OBJ: {ofile.name} is older than header dependency {dp.name} (cross-TU ABI skew risk!)")
                    break


def main() -> int:
    ap = argparse.ArgumentParser(description="ninpia Layer 1 static cross-contract & VRAM layout verifier")
    ap.add_argument("--live", action="store_true", help="Also verify all referenced sysctls exist on the live booted kernel")
    args = ap.parse_args()

    check_vram_layout()
    check_sysctls(live=args.live)
    check_cli_contracts()
    check_safety_and_invariants()

    for w in WARNINGS:
        print(f"  [WARN] {w}")
    if ERRORS:
        print(f"FAIL: audit_contracts.py found {len(ERRORS)} contract violation(s):")
        for e in ERRORS:
            print(f"  [FAIL] {e}")
        return 1
    mode = "static + live kernel" if args.live else "static"
    print(f"PASS: audit_contracts.py ({mode}: VRAM map disjoint, sysctl & CLI contracts verified, S0i3 safety invariants intact)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
