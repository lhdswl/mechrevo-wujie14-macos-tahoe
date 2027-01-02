#!/usr/bin/env bash
# ninpia_diag.sh — Layer 4 Zero-Sudo Multi-Angle Stack Diagnostic, Anomaly Scanner & JSON Flight Recorder.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Usage:
#   bash scripts/ninpia_diag.sh [--json] [--compact] [--no-pmset-log] [--out <path>]
#   Default mode emits the human-readable 5-section report (used by NinpiaBar & `make diag`).
#   `--json` emits a strictly valid schema_version=1 structured flight-recorder snapshot to stdout
#   (or atomically to <path> with `--out`) with PII redaction and automated invariant health alerts.
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BASE="/Users/Shared/ninpia"

JSON_MODE=0
COMPACT=0
SKIP_PMSET_LOG=0
OUT_PATH=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --json)
            JSON_MODE=1
            shift
            ;;
        --compact)
            COMPACT=1
            shift
            ;;
        --no-pmset-log)
            SKIP_PMSET_LOG=1
            shift
            ;;
        --out)
            if [[ $# -lt 2 || -z "$2" || "$2" == -* ]]; then
                echo "ERROR: --out requires a non-empty file path" >&2
                exit 2
            fi
            if [[ -d "$2" ]]; then
                echo "ERROR: --out path is a directory: $2" >&2
                exit 2
            fi
            OUT_PATH="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: bash $0 [--json] [--compact] [--no-pmset-log] [--out <path>]"
            echo "  (default)       Human-readable 5-section diagnostic report"
            echo "  --json          Emit schema_version=1 structured JSON flight-recorder snapshot"
            echo "  --compact       Single-line compact JSON (with --json)"
            echo "  --no-pmset-log  Skip slow 'pmset -g log' scan (fast ~0.3s flight-recorder poll)"
            echo "  --out PATH      Write output atomically to PATH"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

run_json_snapshot() {
    python3 - "${ROOT}" "${BASE}" "${COMPACT}" "${SKIP_PMSET_LOG}" "${OUT_PATH}" <<'PY'
import datetime
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

root = Path(sys.argv[1])
base = Path(sys.argv[2])
compact = (sys.argv[3] == "1")
skip_pmset_log = (sys.argv[4] == "1")
out_path = sys.argv[5]

USER_PATH_RX = re.compile(r"/Users/([A-Za-z0-9._-]+)(/?)")
ALLOWED_USERS = {"Shared", "test", "username"}


def redact(s: str) -> str:
    if not s:
        return s
    def repl(m: re.Match) -> str:
        seg = m.group(1)
        slash = m.group(2)
        return m.group(0) if seg in ALLOWED_USERS else f"/Users/<redacted>{slash}"
    return USER_PATH_RX.sub(repl, s)


def run_cmd(argv: list[str], timeout: float = 5.0) -> tuple[int, str]:
    try:
        cp = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
        return cp.returncode, cp.stdout
    except Exception:
        return -1, ""


def parse_int(val, default=None):
    if val is None:
        return default
    s = str(val).strip()
    if not s:
        return default
    try:
        return int(s, 0)
    except ValueError:
        return default


def grab_int(text: str, key: str, default=None):
    m = re.search(rf"\b{re.escape(key)}=(-?\d+)\b", text)
    return int(m.group(1)) if m else default


def grab_str(text: str, key: str, default=None):
    m = re.search(rf"\b{re.escape(key)}=([^\s,;)]+)", text)
    return m.group(1) if m else default


# Collect all debug.ninpia_* sysctls in a single atomic call for speed & snapshot consistency.
sc_map: dict[str, str] = {}
_, sc_raw = run_cmd(["sysctl", "debug"], timeout=6.0)
for ln in sc_raw.splitlines():
    if ln.startswith("debug.ninpia_") and ": " in ln:
        k, v = ln.split(": ", 1)
        sc_map[k.strip()] = v.strip()


def sc(name: str, default: str = "") -> str:
    return sc_map.get(name, default)


def sc_int(name: str, default=None):
    return parse_int(sc_map.get(name), default)


# Host metadata
_, sw_prod = run_cmd(["sw_vers", "-productName"])
_, sw_ver = run_cmd(["sw_vers", "-productVersion"])
_, sw_build = run_cmd(["sw_vers", "-buildVersion"])
_, uname_r = run_cmd(["uname", "-r"])
_, uname_m = run_cmd(["uname", "-m"])
_, cpu_brand = run_cmd(["sysctl", "-n", "machdep.cpu.brand_string"])
_, memsize_s = run_cmd(["sysctl", "-n", "hw.memsize"])
_, boottime_s = run_cmd(["sysctl", "-n", "kern.boottime"])
mem_bytes = parse_int(memsize_s, 0) or 0
uptime_sec = None
m_bt = re.search(r"sec\s*=\s*(\d+)", boottime_s)
if m_bt:
    uptime_sec = max(0, int(time.time()) - int(m_bt.group(1)))

_, ioreg_acc = run_cmd(["ioreg", "-rc", "NinpiaAccelerator", "-d0"])
_, ioreg_kmd = run_cmd(["ioreg", "-rc", "NinpiaKMD", "-d1"])
_, ioreg_fb = run_cmd(["ioreg", "-l", "-w", "0", "-r", "-c", "NinpiaAMDFramebuffer"])

m_gpu = re.search(r'"model"\s*=\s*<"([^"]+)"|"model"\s*=\s*"([^"]+)"', ioreg_acc)
gpu_model = (m_gpu.group(1) or m_gpu.group(2)) if m_gpu else None
m_vram = re.search(r'"VRAM,totalMB"\s*=\s*(\d+)', ioreg_acc)
vram_mb = int(m_vram.group(1)) if m_vram else None
m_kmdb = re.search(r'"ninpia-kmd-build"\s*=\s*(\d+)', ioreg_kmd)
kmd_build = int(m_kmdb.group(1)) if m_kmdb else None
m_cu = re.search(r'"ninpia-cu-active"\s*=\s*(\d+)', ioreg_kmd)
cu_active = int(m_cu.group(1)) if m_cu else None
m_fbmc = re.search(r'"ninpia-fb-mc-base"\s*=\s*(\d+)', ioreg_kmd)
fb_mc_base = f"0x{int(m_fbmc.group(1)):x}" if m_fbmc else None

# Kexts
_, kstat_out = run_cmd(["kextstat"])
kexts = {}
for kname in ("NinpiaS0ix", "NinpiaKMD", "NinpiaDisplay"):
    bid = f"com.ninpia.{kname}"
    live_uuid = None
    for ln in kstat_out.splitlines():
        parts = ln.split()
        if len(parts) >= 8 and parts[5] == bid:
            live_uuid = parts[7]
            break
    build_bin = root / "build" / f"{kname}.kext" / "Contents" / "MacOS" / kname
    build_uuid = None
    if build_bin.is_file():
        _, du = run_cmd(["dwarfdump", "--uuid", str(build_bin)])
        parts = du.splitlines()[0].split() if du.splitlines() else []
        if len(parts) >= 2:
            build_uuid = parts[1]
    if not live_uuid:
        status = "NOT-LOADED"
    elif build_uuid and live_uuid != build_uuid:
        status = "STALE"
    else:
        status = "IN-SYNC"
    kexts[kname] = {
        "bundle_id": bid,
        "loaded": bool(live_uuid),
        "live_uuid": live_uuid,
        "build_uuid": build_uuid,
        "status": status,
    }

# Installed userspace bundles
bundle_specs = [
    ("NinpiaMTLDriver", "/Library/GPUBundles/NinpiaMTLDriver.bundle", "Contents/MacOS/NinpiaMTLDriver"),
    ("NinpiaVADriver", "/Library/GPUBundles/NinpiaVADriver.bundle", "Contents/MacOS/NinpiaVADriver"),
    ("AMDRadeonVADriver2", "/Library/GPUBundles/AMDRadeonVADriver2.bundle", "Contents/MacOS/AMDRadeonVADriver2"),
    ("NinpiaAV1VideoDecoder", "/Library/Video/Plug-Ins/NinpiaAV1VideoDecoder.bundle", "Contents/MacOS/NinpiaAV1VideoDecoder"),
    ("NinpiaAV1VideoEncoder", "/Library/Video/Plug-Ins/NinpiaAV1VideoEncoder.bundle", "Contents/MacOS/NinpiaAV1VideoEncoder"),
    ("NinpiaBar", "/Applications/NinpiaBar.app", "Contents/MacOS/NinpiaBar"),
]
bundles = {}
for bname, bpath, brel in bundle_specs:
    p = Path(bpath)
    present = p.exists()
    signed_ok = False
    buuid = None
    if present:
        cs_rc, _ = run_cmd(["codesign", "--verify", "--strict", bpath])
        signed_ok = (cs_rc == 0)
        bin_p = p / brel
        if bin_p.is_file():
            _, du = run_cmd(["dwarfdump", "--uuid", str(bin_p)])
            parts = du.splitlines()[0].split() if du.splitlines() else []
            if len(parts) >= 2:
                buuid = parts[1]
    bundles[bname] = {
        "path": bpath,
        "present": present,
        "signed_ok": signed_ok,
        "uuid": buuid,
    }

# Installed binaries sync status
binaries = {}
for bname in ("ninpiactl", "ninpias0ixd", "ninpiadmub", "ninpiappcd"):
    inst = base / "bin" / bname
    built = root / "build" / "bin" / bname
    inst_ok = inst.is_file() and os.access(inst, os.X_OK)
    in_sync = None
    if inst_ok and built.is_file():
        crc, _ = run_cmd(["cmp", "-s", str(inst), str(built)])
        in_sync = (crc == 0)
    binaries[bname] = {"installed": inst_ok, "in_sync": in_sync}


# Control files (/Users/Shared/ninpia/ctl/* & metal-debug.cfg)
def read_ctl(path: Path):
    try:
        v = path.read_text(encoding="utf-8", errors="replace").strip()
        return redact(v) if v else None
    except Exception:
        return None


ctl_dir = base / "ctl"
sleep_mode_ctl = read_ctl(ctl_dir / "sleep-mode") or "s0i3"
ctl = {
    "sleep_mode": sleep_mode_ctl,
    "drr": read_ctl(ctl_dir / "drr"),
    "cppc_mode": read_ctl(ctl_dir / "cppc-mode"),
    "lpm": read_ctl(ctl_dir / "lpm"),
    "auto_boost": read_ctl(ctl_dir / "auto-boost"),
    "metal_debug_cfg": read_ctl(base / "metal-debug.cfg"),
}

# S0i3 CMOS trace & power health
tr_map = {
    0xA5: "kTrBspHaltIn",
    0xA6: "kTrBspHaltOut",
    0xA7: "kTrActive(normal S0i3 exit)",
    0xA8: "kTrApWake",
    0xA9: "kTrWakeOut",
    0xAA: "kTrSetPwrWake",
    0xAC: "kTrSetPwrWakeDone",
    0xAD: "kTrEcRestoreIn",
    0xE2: "kTrHaltEnter",
}
pt_raw = sc_int("debug.ninpia_s0ix_prev_trace")
ps_raw = sc_int("debug.ninpia_s0ix_prev_s0i3")
s0ix_stat_raw = sc("debug.ninpia_s0ix_stat")
idle_stat_raw = sc("debug.ninpia_s0ix_idle_stat")

pt_valid = (pt_raw is not None and 0 <= pt_raw <= 255)
ps_valid = (ps_raw is not None and 0 <= ps_raw <= 255)
s0ix = {
    "prev_trace": {
        "raw": pt_raw,
        "hex": f"0x{pt_raw:02x}" if pt_valid else None,
        "name": tr_map.get(pt_raw, "unknown") if pt_valid else None,
    },
    "prev_s0i3": {
        "raw": ps_raw,
        "hex": f"0x{ps_raw:02x}" if ps_valid else None,
        "valid": (ps_raw >> 7) & 1 if ps_valid else None,
        "vdd0": (ps_raw >> 3) & 1 if ps_valid else None,
        "s0i3": ps_raw & 1 if ps_valid else None,
    },
    "prev_pmrd": sc_int("debug.ninpia_s0ix_prev_pmrd"),
    "prev_pmcap": sc_int("debug.ninpia_s0ix_prev_pmcap"),
    "sleeps": sc_int("debug.ninpia_s0ix_sleeps"),
    "status": sc_int("debug.ninpia_s0ix_s0i3_status"),
    "last_ms": sc_int("debug.ninpia_s0ix_s0i3_last_ms"),
    "last_us": sc_int("debug.ninpia_s0ix_s0i3_last_us"),
    "total_us": sc_int("debug.ninpia_s0ix_s0i3_total_us"),
    "lid_reopen_aborts": sc_int("debug.ninpia_s0ix_lid_reopen_aborts"),
    "rtc_blocked": sc_int("debug.ninpia_s0ix_rtc_blocked"),
    "blockers": sc("debug.ninpia_s0ix_blockers") or None,
    "cstate": sc_int("debug.ninpia_s0ix_cstate"),
    "oshint": sc_int("debug.ninpia_s0ix_oshint"),
    "d3hot": sc_int("debug.ninpia_s0ix_d3hot"),
    "gpe_only": sc_int("debug.ninpia_s0ix_gpe_only"),
    "gpe_mask": sc_int("debug.ninpia_s0ix_gpe_mask"),
    "gpio_wake": sc_int("debug.ninpia_s0ix_gpio_wake"),
    "dcn_s0i3": sc_int("debug.ninpia_pm_dcn_s0i3"),
    "dcn_s0i3_rc": sc_int("debug.ninpia_pm_dcn_s0i3_rc"),
    "trace_awake": sc_int("debug.ninpia_s0ix_trace_awake"),
    "clpc_idle_epp_ac": sc_int("debug.ninpia_s0ix_clpc_idle_epp_ac"),
    "clpc_idle_epp_dc": sc_int("debug.ninpia_s0ix_clpc_idle_epp_dc"),
    "cppc_supported": sc_int("debug.ninpia_cppc_supported"),
    "cppc_enable": sc_int("debug.ninpia_cppc_enable"),
    "cppc_stat_raw": sc("debug.ninpia_cppc_stat") or None,
    "stat_raw": s0ix_stat_raw or None,
    "stat": {
        "ready": grab_int(s0ix_stat_raw, "ready"),
        "tsc_khz": grab_int(s0ix_stat_raw, "tsc_khz"),
        "pmc": grab_int(s0ix_stat_raw, "pmc"),
        "idlemask": grab_str(s0ix_stat_raw, "idlemask"),
        "hpet": grab_int(s0ix_stat_raw, "hpet"),
    },
    "ec_ram_raw": sc("debug.ninpia_s0ix_ec_ram") or None,
    "rsmu_stat_raw": sc("debug.ninpia_s0ix_rsmu_stat") or None,
    "idle_stat_raw": idle_stat_raw or None,
    "idle": {
        "mode": grab_int(idle_stat_raw, "mode"),
        "c1": grab_int(idle_stat_raw, "c1"),
        "c2": grab_int(idle_stat_raw, "c2"),
        "c3": grab_int(idle_stat_raw, "c3"),
        "c3_pct": parse_int((grab_str(idle_stat_raw, "c3_pct") or "").rstrip("%")),
    },
    "pcie_aspm_raw": sc("debug.ninpia_s0ix_pcie_aspm") or None,
}

# GPU PM, Wake, VM, Faults, IRQ, VCN
vm_raw = sc("debug.ninpia_vm_diag")
hang_raw = sc("debug.ninpia_hang_stat")
gcf_raw = sc("debug.ninpia_gcfault_stat")
irq_raw = sc("debug.ninpia_irq_stat")
vcn_raw = sc("debug.ninpia_vcn_stat")

m_lost = re.search(r"lost fences\s+(\d+)", hang_raw)
m_pend = re.search(r"longest pending\s+(\d+)\s*ms", hang_raw)
m_gfst = re.search(r"STATUS\s+(0x[0-9a-fA-F]+)", gcf_raw)
m_gfad = re.search(r"ADDR\s+(0x[0-9a-fA-F_]+)", gcf_raw)
m_fl = re.search(r"flushes\s+(\d+)\s+defer\s+(\d+)\s+coal\s+(\d+)", gcf_raw)

gpu = {
    "pm": {
        "gfxclk_mhz": sc_int("debug.ninpia_pm_gfxclk"),
        "busy_pct": sc_int("debug.ninpia_pm_busy"),
        "gfxoff_state": sc_int("debug.ninpia_pm_gfxoff_state"),
        "dpm_min_mhz": sc_int("debug.ninpia_pm_dpm_min"),
        "dpm_max_mhz": sc_int("debug.ninpia_pm_dpm_max"),
        "apu_mw": sc_int("debug.ninpia_pm_apu_mw"),
        "socket_mw": sc_int("debug.ninpia_pm_socket_mw"),
        "core_mw": sc_int("debug.ninpia_pm_core_mw"),
        "vdd_mw": sc_int("debug.ninpia_pm_vdd_mw"),
        "soc_mw": sc_int("debug.ninpia_pm_soc_mw"),
        "fclk_mhz": sc_int("debug.ninpia_pm_fclk"),
        "socclk_mhz": sc_int("debug.ninpia_pm_socclk"),
        "vclk_mhz": sc_int("debug.ninpia_pm_vclk"),
        "dclk_mhz": sc_int("debug.ninpia_pm_dclk"),
        "vcn_busy_pct": sc_int("debug.ninpia_pm_vcn_busy"),
        "cg_state": sc_int("debug.ninpia_pm_cg_state"),
        "gfx_wakes": sc_int("debug.ninpia_pm_gfx_wakes"),
        "gfx_allows": sc_int("debug.ninpia_pm_gfx_allows"),
        "errors": sc_int("debug.ninpia_pm_errors"),
    },
    "wake": {
        "deep_idle_wakes": sc_int("debug.ninpia_deep_idle_wakes"),
        "wake_flags": sc_int("debug.ninpia_wake_flags"),
        "wake_stage": sc_int("debug.ninpia_wake_stage"),
        "wake_fence_ok": sc_int("debug.ninpia_wake_fence_ok"),
    },
    "vm": {
        "raw": vm_raw or None,
        "pt_used": grab_int(vm_raw, "pt_used"),
        "pt_cap": grab_int(vm_raw, "pt_cap"),
        "pt_reclaimed": grab_int(vm_raw, "pt_reclaimed"),
        "pt_swept": grab_int(vm_raw, "pt_swept"),
        "pt_hits": grab_int(vm_raw, "pt_hits"),
        "wired_mb": grab_int(vm_raw, "wired_mb"),
        "host_mb": grab_int(vm_raw, "host_mb"),
        "uma_mb": grab_int(vm_raw, "uma_mb"),
        "maxbo_mb": grab_int(vm_raw, "maxbo_mb"),
        "wired_cap_hit": grab_int(vm_raw, "wired_cap_hit"),
        "flushes": grab_int(vm_raw, "flushes"),
        "defer": grab_int(vm_raw, "defer"),
        "coal": grab_int(vm_raw, "coal"),
        "bo_nomem": grab_int(vm_raw, "bo_nomem"),
        "bo_nores": grab_int(vm_raw, "bo_nores"),
        "tlb_defer_en": sc_int("debug.ninpia_tlb_defer"),
        "vm_frag_en": sc_int("debug.ninpia_vm_frag"),
        "bo_contig_en": sc_int("debug.ninpia_bo_contig"),
    },
    "faults": {
        "hang_raw": hang_raw or None,
        "kills": grab_int(hang_raw, "kills"),
        "recovered": grab_int(hang_raw, "recovered"),
        "lost_fences": int(m_lost.group(1)) if m_lost else None,
        "longest_pending_ms": int(m_pend.group(1)) if m_pend else None,
        "gcfault_raw": gcf_raw or None,
        "gcfault_status": m_gfst.group(1) if m_gfst else None,
        "gcfault_addr": m_gfad.group(1) if m_gfad else None,
        "tlb_flushes": int(m_fl.group(1)) if m_fl else None,
        "tlb_defer": int(m_fl.group(2)) if m_fl else None,
        "tlb_coal": int(m_fl.group(3)) if m_fl else None,
    },
    "irq": {
        "raw": irq_raw or None,
        "active": grab_int(irq_raw, "active"),
        "irqs": grab_int(irq_raw, "irqs"),
        "ovf": grab_int(irq_raw, "ovf"),
        "comp_irq": grab_int(irq_raw, "comp_irq"),
        "dcn_vbl": grab_int(irq_raw, "dcn_vbl"),
    },
    "vcn": {
        "enabled": sc_int("debug.ninpia_vcn"),
        "hevc_boardid": sc_int("debug.ninpia_hevc_boardid"),
        "av1_cap": sc_int("debug.ninpia_av1_cap"),
        "raw": vcn_raw or None,
        "ready": grab_int(vcn_raw, "ready"),
        "submits": grab_int(vcn_raw, "submits"),
        "stuck": grab_int(vcn_raw, "stuck"),
        "mm_en": grab_int(vcn_raw, "mm_en"),
        "mm_fault": grab_str(vcn_raw, "mm_fault"),
    },
}

# Display & DisplayPipe
drr_raw = sc("debug.ninpia_fb_drr_stat")
disp_raw = sc("debug.ninpia_disp_stat")
m_zc = re.search(r"\bzc=(\d+)\(zc10=(\d+),hit=(\d+),miss=(\d+),flt=(\d+)\)", drr_raw)
m_scl = re.search(r"\bscl=(\d+)\(([^)]+)\)", drr_raw)
m_hwv = re.search(r"\bhwvbl=(\d+)/(\d+)\((\d+),(\d+)\)", drr_raw)
m_blt = re.search(r"\bblits=(\d+)", drr_raw)
m_vsy = re.search(r"\bvsync=(\d+)\(w=(\d+),hw_w=(\d+),late=(\d+)\)", disp_raw)
m_swp = re.search(r"\bswap=(\d+)/(\d+)", disp_raw)

display = {
    "fb_drr_raw": drr_raw or None,
    "drr_en": grab_int(drr_raw, "en"),
    "mode_mhz": grab_int(drr_raw, "mode_mhz"),
    "eff_mhz": grab_int(drr_raw, "eff_mhz"),
    "vbl": grab_int(drr_raw, "vbl"),
    "flips": grab_int(drr_raw, "flips"),
    "blits": int(m_blt.group(1)) if m_blt else None,
    "zc_flips": int(m_zc.group(1)) if m_zc else None,
    "zc_10bit_flips": int(m_zc.group(2)) if m_zc else None,
    "zc_hit": int(m_zc.group(3)) if m_zc else None,
    "zc_miss": int(m_zc.group(4)) if m_zc else None,
    "zc_faults": sc_int("debug.ninpia_fb_zc_faults"),
    "last_flip_us": grab_int(drr_raw, "last_us"),
    "max_flip_us": grab_int(drr_raw, "max_us"),
    "plock": grab_int(drr_raw, "plock"),
    "scl_active": int(m_scl.group(1)) if m_scl else None,
    "scl_res": m_scl.group(2) if m_scl else None,
    "hw_vbl_cfg": sc_int("debug.ninpia_fb_hw_vbl"),
    "hw_vbl_armed": int(m_hwv.group(2)) if m_hwv else None,
    "hw_vbl_ticks": int(m_hwv.group(3)) if m_hwv else None,
    "hw_vbl_fallbacks": int(m_hwv.group(4)) if m_hwv else None,
    "wake_curtain": sc_int("debug.ninpia_fb_wake_curtain"),
    "zerocopy": sc_int("debug.ninpia_fb_zerocopy"),
    "async_flip": sc_int("debug.ninpia_fb_async_flip"),
    "gamma_raw": sc("debug.ninpia_fb_gamma_stat") or None,
    "csc_raw": sc("debug.ninpia_fb_csc_stat") or None,
    "psr_raw": sc("debug.ninpia_fb_psr_stat") or None,
    "disp_pipe_raw": disp_raw or None,
    "disp_pipe": {
        "iop_all": grab_int(disp_raw, "iop_all"),
        "iop_h0": grab_int(disp_raw, "iop_h0"),
        "surf_sync": sc_int("debug.ninpia_disp_surf_gpu_on"),
        "surf_waits": grab_int(disp_raw, "surf_waits"),
        "surf_tmo": grab_int(disp_raw, "surf_tmo"),
        "surf_skip": grab_int(disp_raw, "surf_skip"),
        "async": grab_int(disp_raw, "async"),
        "vsync": int(m_vsy.group(1)) if m_vsy else None,
        "vsync_w": int(m_vsy.group(2)) if m_vsy else None,
        "vsync_hw_w": int(m_vsy.group(3)) if m_vsy else None,
        "vsync_late": int(m_vsy.group(4)) if m_vsy else None,
        "swap_display": int(m_swp.group(1)) if m_swp else None,
        "swap_capture": int(m_swp.group(2)) if m_swp else None,
    },
    "heads_power_on": len(re.findall(r'"CurrentPowerState"=1', ioreg_fb)),
}

# Daemons, clamshell, assertions
chk_bin = None
for cand in (base / "bin" / "ninpias0ixd", root / "build" / "bin" / "ninpias0ixd"):
    if cand.is_file() and os.access(cand, os.X_OK):
        _, st_out = run_cmd(["strings", str(cand)])
        if "--check-state" in st_out.splitlines():
            chk_bin = cand
            break
s0ixd_raw = None
s0ixd_parsed = {}
if chk_bin:
    rc, out = run_cmd([str(chk_bin), "--check-state"])
    if rc == 0 and out.strip():
        s0ixd_raw = out.strip()
        for tok in s0ixd_raw.split():
            if "=" in tok:
                tk, tv = tok.split("=", 1)
                iv = parse_int(tv) if not tv.startswith("0x") else None
                s0ixd_parsed[tk] = iv if iv is not None else tv

# Strictly match only actual ninpia daemon processes (never unrelated user editors/commands)
_, ps_out = run_cmd(["ps", "-Ao", "pid=,args="])
running_daemons = []
daemon_exec_names = {"ninpias0ixd", "ninpiappcd", "ninpiahdmid_wait", "NinpiaBar"}
daemon_sh_names = {"ninpiahdmid.sh", "ninpiappcd.sh"}
for ln in ps_out.splitlines():
    ln = ln.strip()
    if not ln:
        continue
    parts = ln.split(None, 1)
    if len(parts) != 2 or not parts[0].isdigit():
        continue
    pid_i = int(parts[0])
    cmdline = parts[1]
    argv_toks = cmdline.split()
    if not argv_toks:
        continue
    exe_base = os.path.basename(argv_toks[0])
    is_ninpia_daemon = (exe_base in daemon_exec_names) or (
        exe_base in {"bash", "sh", "zsh"} and len(argv_toks) >= 2 and os.path.basename(argv_toks[1]) in daemon_sh_names
    )
    if is_ninpia_daemon:
        running_daemons.append({"pid": pid_i, "cmd": redact(cmdline)})

_, clam_out = run_cmd(["ioreg", "-r", "-k", "AppleClamshellState"])
m_ccs = re.search(r'"AppleClamshellCausesSleep"\s*=\s*(Yes|No)', clam_out)
m_cst = re.search(r'"AppleClamshellState"\s*=\s*(Yes|No)', clam_out)
_, asrt_out = run_cmd(["pmset", "-g", "assertions"])
assertions = {}
for akey in ("PreventSystemSleep", "PreventUserIdleSystemSleep", "InternalPreventSleep"):
    m_a = re.search(rf"^\s*{akey}\s+(\d+)", asrt_out, re.M)
    if m_a:
        assertions[akey] = int(m_a.group(1))

daemons = {
    "ninpias0ixd_check_state_raw": s0ixd_raw,
    "ninpias0ixd_state": s0ixd_parsed,
    "running": running_daemons,
    "clamshell": {
        "causes_sleep": (m_ccs.group(1) == "Yes") if m_ccs else None,
        "closed": (m_cst.group(1) == "Yes") if m_cst else None,
    },
    "assertions": assertions,
}

# Recent sleep/wake events
sleep_wake_log = []
if not skip_pmset_log:
    _, pm_log = run_cmd(["pmset", "-g", "log"], timeout=8.0)
    sw_rx = re.compile(r"Entering Sleep|Wake from|darkwakelinger|timed out|slow\(")
    sleep_wake_log = [redact(ln.strip()) for ln in pm_log.splitlines() if sw_rx.search(ln)][-12:]

# Automated Log Anomaly Scan + Deterministic Invariant Health Alerts
log_anom_rx = re.compile(r"status=0x[1-9a-fA-F]|rc=[1-9]|FAILED|WARN|faulted|stalled|abortedSleepWatchdog|willNotSleep")
log_hits: dict[str, list[str]] = {}
for lf in (base / "ninpias0ixd.log", base / "s0i3-edpon.log"):
    if lf.is_file():
        try:
            tail = lf.read_text(encoding="utf-8", errors="replace").splitlines()[-120:]
        except Exception:
            tail = []
        hits = [redact(ln) for ln in tail if "status=0xdeadbeef" not in ln and log_anom_rx.search(ln)]
        if hits:
            log_hits[lf.name] = hits[-10:]

health_alerts: list[dict[str, str]] = []


def alert(code: str, severity: str, detail: str) -> None:
    health_alerts.append({"code": code, "severity": severity, "detail": detail})


for kn, kv in kexts.items():
    if kv["status"] == "NOT-LOADED":
        alert(f"KEXT_NOT_LOADED_{kn}", "error", f"{kn}.kext is not loaded")
    elif kv["status"] == "STALE":
        alert(f"KEXT_STALE_{kn}", "warn", f"{kn}.kext live UUID != on-disk build UUID (reboot needed)")

for bn, bv in bundles.items():
    if not bv["present"]:
        alert(f"BUNDLE_MISSING_{bn}", "error", f"{bv['path']} is missing")
    elif not bv["signed_ok"]:
        alert(f"BUNDLE_CODESIGN_FAIL_{bn}", "error", f"{bv['path']} failed codesign --verify --strict")

if gpu["faults"]["kills"] not in (None, 0):
    alert("GPU_HANG_KILLS", "error", f"kills={gpu['faults']['kills']}")
if gpu["faults"]["gcfault_status"] not in (None, "0x00000000"):
    alert("GFXHUB_PAGE_FAULT", "error", f"status={gpu['faults']['gcfault_status']} addr={gpu['faults']['gcfault_addr']}")
if gpu["vcn"]["stuck"] not in (None, 0):
    alert("VCN_STUCK", "error", f"stuck={gpu['vcn']['stuck']}")
if gpu["vcn"]["mm_fault"] not in (None, "0x00000000"):
    alert("MMHUB_PAGE_FAULT", "error", f"mm_fault={gpu['vcn']['mm_fault']}")
if gpu["vm"]["bo_nomem"] not in (None, 0) or gpu["vm"]["bo_nores"] not in (None, 0):
    alert("GPUVM_OOM", "warn", f"bo_nomem={gpu['vm']['bo_nomem']} bo_nores={gpu['vm']['bo_nores']}")
if display["zc_faults"] not in (None, 0):
    alert("DCN_ZC_FAULT", "error", f"zc_faults={display['zc_faults']}")
if display["disp_pipe"]["surf_tmo"] not in (None, 0):
    alert("DISP_SURF_SYNC_TIMEOUT", "warn", f"surf_tmo={display['disp_pipe']['surf_tmo']}")
if display["hw_vbl_fallbacks"] not in (None, 0):
    alert("HW_VBL_FALLBACK", "warn", f"hw_vbl_fallbacks={display['hw_vbl_fallbacks']}")
if s0ix["clpc_idle_epp_ac"] not in (None, -1) or s0ix["clpc_idle_epp_dc"] not in (None, -1):
    alert("CLPC_IDLE_EPP_VIOLATION", "error", f"ac={s0ix['clpc_idle_epp_ac']} dc={s0ix['clpc_idle_epp_dc']}")
if s0ix["trace_awake"] not in (None, 0):
    alert("S0IX_TRACE_AWAKE_VIOLATION", "error", f"trace_awake={s0ix['trace_awake']}")
if sleep_mode_ctl == "s0i3" and s0ix["dcn_s0i3"] not in (None, 127):
    alert("S0IX_DCN_MASK_VIOLATION", "error", f"dcn_s0i3={s0ix['dcn_s0i3']} (expected 127 in s0i3 mode)")
if sleep_mode_ctl == "shallow" and s0ix["dcn_s0i3"] not in (None, 0):
    alert("SHALLOW_MODE_DCN_VIOLATION", "error", f"dcn_s0i3={s0ix['dcn_s0i3']} (expected 0 in shallow mode)")
if sleep_mode_ctl == "display":
    if s0ix["dcn_s0i3"] not in (None, 0):
        alert("DISPLAY_MODE_DCN_VIOLATION", "error", f"dcn_s0i3={s0ix['dcn_s0i3']} (expected 0 in display mode)")
    if assertions.get("PreventSystemSleep") != 1:
        alert("DISPLAY_MODE_GUARD_MISSING", "error", f"PreventSystemSleep={assertions.get('PreventSystemSleep')} (expected 1 in display mode)")
if (s0ix["gpe_only"] == 1 and s0ix["gpe_mask"] is not None and
        (s0ix["gpe_mask"] & ~0x4800) == 0 and s0ix["gpio_wake"] == 0):
    alert("S0IX_GPE_WAKE_DEAF", "error", f"gpe_only=1 with gpe_mask=0x{s0ix['gpe_mask']:x} (no non-EC/LID wake bits) and gpio_wake=0")

now_utc = datetime.datetime.now(datetime.timezone.utc)
snapshot = {
    "schema_version": 1,
    "tool": "ninpia_diag",
    "captured_at_utc": now_utc.strftime("%Y-%m-%dT%H:%M:%SZ"),
    "captured_epoch_ms": int(now_utc.timestamp() * 1000),
    "host": {
        "os_product": sw_prod.strip() or None,
        "os_version": sw_ver.strip() or None,
        "os_build": sw_build.strip() or None,
        "kernel_release": uname_r.strip() or None,
        "arch": uname_m.strip() or None,
        "cpu_brand": cpu_brand.strip() or None,
        "mem_gb": int(round(mem_bytes / (1024 ** 3))) if mem_bytes else None,
        "uptime_sec": uptime_sec,
        "gpu_model": gpu_model,
        "kmd_build": kmd_build,
        "cu_active": cu_active,
        "vram_reported_mb": vram_mb,
        "fb_mc_base": fb_mc_base,
    },
    "kexts": kexts,
    "bundles": bundles,
    "binaries": binaries,
    "ctl": ctl,
    "s0ix": s0ix,
    "gpu": gpu,
    "display": display,
    "daemons": daemons,
    "sleep_wake_log": sleep_wake_log,
    "anomalies": {
        "clean": (len(health_alerts) == 0 and len(log_hits) == 0),
        "count": len(health_alerts) + sum(len(v) for v in log_hits.values()),
        "health_alerts": health_alerts,
        "log_hits": log_hits,
    },
}

if compact:
    payload = json.dumps(snapshot, ensure_ascii=False, separators=(",", ":")) + "\n"
else:
    payload = json.dumps(snapshot, ensure_ascii=False, indent=2) + "\n"

if out_path:
    dst = Path(out_path)
    if dst.is_dir():
        sys.stderr.write(f"ERROR: --out path is a directory: {dst}\n")
        sys.exit(2)
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(f".{dst.name}.tmp.{os.getpid()}")
    try:
        tmp.write_text(payload, encoding="utf-8")
        os.replace(tmp, dst)
    except Exception as exc:
        try:
            tmp.unlink(missing_ok=True)
        except Exception:
            pass
        sys.stderr.write(f"ERROR: failed writing {dst}: {exc}\n")
        sys.exit(1)
else:
    sys.stdout.write(payload)
PY
}

run_text_report() {
    echo "=== [1/5] Loaded Kexts vs Build UUIDs ==="
    for k in NinpiaS0ix NinpiaKMD NinpiaDisplay; do
        live="$(kextstat 2>/dev/null | awk -v id="com.ninpia.${k}" '$6==id {print $8; exit}')"
        bin="${ROOT}/build/${k}.kext/Contents/MacOS/${k}"
        disk=""
        [[ -f "${bin}" ]] && disk="$(dwarfdump --uuid "${bin}" 2>/dev/null | awk 'NR==1{print $2}')"
        tag="IN-SYNC"
        if [[ -z "${live}" ]]; then tag="NOT-LOADED"
        elif [[ -n "${disk}" && "${live}" != "${disk}" ]]; then tag="STALE(needs reboot)"
        fi
        printf "  %-14s live=%-36s build=%-36s [%s]\n" "${k}" "${live:-NONE}" "${disk:-N/A}" "${tag}"
    done

    echo "=== [2/5] S0i3 CMOS Trace Decoder & Power Health ==="
    python3 - <<'PY'
import subprocess
def g(k):
    try:
        return subprocess.check_output(["sysctl", "-n", k], text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return "?"
tr_map = {
    0xA5: "kTrBspHaltIn", 0xA6: "kTrBspHaltOut", 0xA7: "kTrActive(normal S0i3 exit)",
    0xA8: "kTrApWake", 0xA9: "kTrWakeOut", 0xAA: "kTrSetPwrWake",
    0xAC: "kTrSetPwrWakeDone", 0xAD: "kTrEcRestoreIn", 0xE2: "kTrHaltEnter",
}
pt = g("debug.ninpia_s0ix_prev_trace")
pt_s = f"{pt} (0x{int(pt):02x} {tr_map.get(int(pt), 'unknown')})" if pt.isdigit() else pt
ps = g("debug.ninpia_s0ix_prev_s0i3")
ps_s = f"{ps} (0x{int(ps):02x} valid={int(ps)>>7} vdd0={(int(ps)>>3)&1} s0i3={int(ps)&1})" if ps.isdigit() else ps
print(f"  prev_trace : {pt_s}")
print(f"  prev_s0i3  : {ps_s}  prev_pmrd={g('debug.ninpia_s0ix_prev_pmrd')}  prev_pmcap={g('debug.ninpia_s0ix_prev_pmcap')}")
print(f"  live_s0i3  : sleeps={g('debug.ninpia_s0ix_sleeps')} status={g('debug.ninpia_s0ix_s0i3_status')} last_ms={g('debug.ninpia_s0ix_s0i3_last_ms')} blockers={g('debug.ninpia_s0ix_blockers')}")
print(f"  s0ix_stat  : {g('debug.ninpia_s0ix_stat')}")
print(f"  ec_ram     : {g('debug.ninpia_s0ix_ec_ram')}")
print(f"  kmd_wake   : gpu_wakes={g('debug.ninpia_deep_idle_wakes')} wf={g('debug.ninpia_wake_flags')} stage={g('debug.ninpia_wake_stage')} fence={g('debug.ninpia_wake_fence_ok')} dcn_s0i3={g('debug.ninpia_pm_dcn_s0i3')}")
print(f"  gpu_pm     : gfxclk={g('debug.ninpia_pm_gfxclk')}MHz busy={g('debug.ninpia_pm_busy')}% gfxoff={g('debug.ninpia_pm_gfxoff_state')} sock={g('debug.ninpia_pm_socket_mw')}mW vdd={g('debug.ninpia_pm_vdd_mw')}mW cg={g('debug.ninpia_pm_cg_state')}")
print(f"  fb_drr_zc  : {g('debug.ninpia_fb_drr_stat')}")
print(f"  disp_pipe  : {g('debug.ninpia_disp_stat')}")
print(f"  vcn / irq  : vcn={g('debug.ninpia_vcn')} ({g('debug.ninpia_vcn_stat')}) | {g('debug.ninpia_irq_stat')}")
print(f"  faults/hng : {g('debug.ninpia_hang_stat')} | {g('debug.ninpia_gcfault_stat')}")
PY

    echo "=== [3/5] Daemons & Power Assertions ==="
    for b in ninpiactl ninpias0ixd ninpiadmub; do
        inst="${BASE}/bin/${b}"
        built="${ROOT}/build/bin/${b}"
        if [[ -x "${inst}" && -x "${built}" ]]; then
            if cmp -s "${inst}" "${built}"; then
                printf "  %-14s [IN-SYNC]\n" "${b}"
            else
                printf "  %-14s [STALE(needs --userspace)]\n" "${b}"
            fi
        fi
    done
    CHK_BIN=""
    if [[ -x "${BASE}/bin/ninpias0ixd" ]] && strings "${BASE}/bin/ninpias0ixd" 2>/dev/null | grep -Fxq -- "--check-state"; then
        CHK_BIN="${BASE}/bin/ninpias0ixd"
    elif [[ -x "${ROOT}/build/bin/ninpias0ixd" ]] && strings "${ROOT}/build/bin/ninpias0ixd" 2>/dev/null | grep -Fxq -- "--check-state"; then
        CHK_BIN="${ROOT}/build/bin/ninpias0ixd"
    fi
    if [[ -n "${CHK_BIN}" ]]; then
        echo "  ninpias0ixd : $("${CHK_BIN}" --check-state 2>/dev/null || echo err)"
    fi
    echo "  daemons     : $(pgrep -lf 'ninpias0ixd|ninpiappcd|ninpiahdmid|NinpiaBar' 2>/dev/null | tr '\n' ';' || echo none)"
    echo "  clamshell   : $(ioreg -r -k AppleClamshellState 2>/dev/null | grep -E 'AppleClamshell(State|CausesSleep)' | tr '\n' ' ')"
    echo "  sleep_assert: $(pmset -g assertions 2>/dev/null | grep -E 'PreventSystemSleep|PreventUserIdleSystemSleep|InternalPreventSleep' | tr '\n' ' ')"

    echo "=== [4/5] Recent Sleep/Wake Events (pmset -g log) ==="
    if [[ "${SKIP_PMSET_LOG}" -eq 1 ]]; then
        echo "  (skipped via --no-pmset-log)"
    else
        pmset -g log 2>/dev/null | grep -E "Entering Sleep|Wake from|darkwakelinger|timed out|slow\(" | tail -n 12 | sed 's/^/  /'
    fi

    echo "=== [5/5] Automated Log Anomaly Scan ==="
    ANOM=0
    for lf in "${BASE}/ninpias0ixd.log" "${BASE}/s0i3-edpon.log"; do
        if [[ -f "${lf}" ]]; then
            hits="$(tail -n 120 "${lf}" | grep -Fv "status=0xdeadbeef" | grep -E "status=0x[1-9a-fA-F]|rc=[1-9]|FAILED|WARN|faulted|stalled|abortedSleepWatchdog|willNotSleep" || true)"
            if [[ -n "${hits}" ]]; then
                echo "  [ANOMALIES in $(basename "${lf}")]:"
                echo "${hits}" | tail -n 10 | sed 's/^/    /'
                ANOM=$((ANOM + 1))
            fi
        fi
    done
    if [[ "${ANOM}" -eq 0 ]]; then
        echo "  [CLEAN] No recent errors/warnings in ninpias0ixd.log or s0i3-edpon.log"
    fi
}

if [[ "${JSON_MODE}" -eq 1 ]]; then
    run_json_snapshot
elif [[ -n "${OUT_PATH}" ]]; then
    out_dir="$(dirname "${OUT_PATH}")"
    mkdir -p "${out_dir}"
    tmp_out="${out_dir}/.$(basename "${OUT_PATH}").tmp.$$"
    trap 'rm -f "${tmp_out}" 2>/dev/null || true' EXIT INT TERM HUP
    if run_text_report > "${tmp_out}" && mv -f "${tmp_out}" "${OUT_PATH}"; then
        trap - EXIT INT TERM HUP
    else
        rm -f "${tmp_out}" 2>/dev/null || true
        exit 1
    fi
else
    run_text_report
fi
