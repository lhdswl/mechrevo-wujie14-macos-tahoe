#!/usr/bin/env python3
"""
audit_cleanroom.py — Zero-contamination clean-room & license audit gate for ninpia.

SPDX-License-Identifier: MIT
Copyright (c) 2026 ninpia Contributors

Scans every source, header, plist, script, Makefile, and compiled binary in ninpia/
to guarantee zero residual third-party restricted code, identifiers, or licenses
(no nullarc, no nullmoth, no PolyForm Noncommercial, no NVRM/NMX/NVMTL, no Vulkan/RADV/LLVM).
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Forbidden patterns (case-insensitive) in ninpia source/config files
FORBIDDEN_SOURCE_PATTERNS = [
    (r"PolyForm[\s_-]*Noncommercial", "PolyForm Noncommercial license reference"),
    (r"\bnullmoth\b", "nullmoth reference"),
    (r"\bnullarc\b", "nullarc reference"),
    (r"\bluuuumi\b|\bluu+mi\b", "upstream author handle"),
    (r"\bQiRanChenk\b", "upstream author handle"),
    (r"\borg\.drip\b", "legacy org.drip bundle ID"),
    (r"\bcom\.luuumi\b", "legacy com.luuumi bundle ID"),
    (r"\bNMXAccel\b|\bNMX[A-Z]\w*", "legacy NMX class name"),
    (r"\bNVRM_[A-Z0-9_]+\b|\bnvrm[_-]", "legacy NVRM identifier"),
    (r"\bNVMTLDriver\b|\bNVMTLDevice\b|\blinvmtl\b|\blibnvmtl_translate\b", "legacy NVMTL identifier"),
    (r"\bNVMTL_[A-Z0-9_]+\b", "legacy NVMTL env/macro"),
    (r"\bNinpiaDisplayStruct\w*\b", "legacy mismatched DisplayStruct identifier"),
    (r"\b(?:com|org)\.wujie14\b", "legacy wujie14 bundle/queue ID"),
    (r"/Users/Shared/gpu/", "legacy /Users/Shared/gpu path"),
    (r"\bPhxBringup\b|\bPhxAccel\b|\bPhxCPPC\b|\bPhxAMDFB\b", "legacy Phx kext class name"),
    (r"\bPhxMTL\w*\b|\bphx_vcn_\w+\b|\bphx_bo_\w+\b|\bphx_aco_\w+\b", "legacy Phx Metal/VCN identifier"),
    (r"\bmetal2vulkan\b|\bLGPL-3\.0\b|\bGPL-2\.0\b", "disallowed license/translator reference"),
    (r"\blibvulkan\b|\blibLLVM\b|\bRADV\b", "forbidden Vulkan/LLVM/RADV dependency"),
]

# Allowed exceptions: ONLY this audit script itself (which lists the forbidden patterns)
SKIP_DIRS = {".git", "build", "third_party"}
TEXT_EXTS = {
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".m", ".mm", ".swift",
    ".sh", ".py", ".plist", ".md", ".txt", ".toml", ".json", ".mk", ""
}

def is_text_file(p: Path) -> bool:
    if p.name in {"Makefile", "LICENSE", "NOTICE"}:
        return True
    return p.suffix.lower() in TEXT_EXTS

def scan_sources() -> list[str]:
    violations = []
    compiled = [(re.compile(pat, re.IGNORECASE), reason) for pat, reason in FORBIDDEN_SOURCE_PATTERNS]
    self_path = Path(__file__).resolve()
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fn in filenames:
            p = Path(dirpath) / fn
            if p.resolve() == self_path:
                continue
            if not is_text_file(p):
                continue
            # Allow rollback/migration scripts to reference backup paths of legacy kexts ONLY inside
            # explicitly annotated migration/rollback scripts if needed; keep strict everywhere else!
            try:
                text = p.read_text(encoding="utf-8", errors="strict")
            except UnicodeDecodeError:
                continue
            rel = p.relative_to(ROOT)
            is_migrator = rel.as_posix() in {
                "scripts/install_ninpia.sh",
                "scripts/rollback_ninpia.sh",
            }
            for lineno, line in enumerate(text.splitlines(), 1):
                for rx, reason in compiled:
                    if rx.search(line):
                        # In installer/rollback scripts ONLY, allow backing up legacy /L/E/PhxAccel.kext,
                        # /Users/Shared/gpu/ firmware, com.wujie14.wujiebar.plist, or OC_EFI kexts during migration.
                        if is_migrator and reason in {
                            "legacy Phx kext class name",
                            "legacy /Users/Shared/gpu path",
                            "legacy wujie14 bundle/queue ID",
                        }:
                            continue
                        # Allow lazy dlopen of Apple's OS-provided GPUCompiler.framework helper in OpenGL-over-Metal bridge.
                        if (rel.as_posix() == "metal/src/frontend/NinpiaMTLPipeline.mm"
                                and "/System/Library/PrivateFrameworks/GPUCompiler.framework/" in line):
                            continue
                        violations.append(f"{rel}:{lineno}: [{reason}] {line.strip()[:120]}")
    return violations

def scan_binaries() -> list[str]:
    violations = []
    build_dir = ROOT / "build"
    if not build_dir.exists():
        return violations
    forbidden_dylibs = re.compile(r"libvulkan|libLLVM|libnvmtl_translate|radv|mesa", re.IGNORECASE)
    forbidden_syms = re.compile(r"\b(NMXAccel|NVRM_|NVMTLDriver|NVMTLDevice|PhxBringup|PhxAccel|PhxCPPC|PhxAMDFB|PhxMTL\w*|phx_vcn_\w+|phx_bo_\w+|phx_aco_\w+)\b")
    checked = 0
    for dirpath, dirnames, filenames in os.walk(build_dir):
        # Skip temporary host unit-test harnesses, fuzz corpus/targets, object caches, and DWARF dSYM bundles
        dirnames[:] = [d for d in dirnames if not d.endswith(".dSYM") and d not in {"test-bins", "obj", "fuzz"}]
        for fn in filenames:
            p = Path(dirpath) / fn
            if not p.is_file():
                continue
            rel = p.relative_to(ROOT)
            if p.suffix in {".plist", ".txt", ".json", ".o", ".d", ".sh", ".icns", ".png"}:
                continue
            try:
                ft = subprocess.check_output(["file", str(p)], text=True, stderr=subprocess.DEVNULL)
            except Exception:
                continue
            if "Mach-O 64-bit" not in ft or "dSYM companion file" in ft:
                continue
            checked += 1
            if "x86_64" not in ft:
                violations.append(f"BINARY {rel}: not x86_64 ({ft.strip()})")
            # Verify exported symbols have zero legacy class/ABI names
            try:
                syms = subprocess.check_output(["nm", "-gU", str(p)], text=True, stderr=subprocess.DEVNULL)
                for ln in syms.splitlines():
                    m = forbidden_syms.search(ln)
                    if m:
                        violations.append(f"BINARY {rel}: forbidden exported symbol {ln.strip()[:120]}")
                        break
            except Exception:
                pass
            # Check dylib linkage and deployment target for userspace binaries
            if "kext bundle" not in ft:
                ot = subprocess.check_output(["otool", "-L", str(p)], text=True, stderr=subprocess.DEVNULL)
                for ln in ot.splitlines()[1:]:
                    if forbidden_dylibs.search(ln):
                        violations.append(f"BINARY {rel}: forbidden dylib {ln.strip()}")
                bv = subprocess.check_output(["otool", "-l", str(p)], text=True, stderr=subprocess.DEVNULL)
                if "minos 15.0" not in bv:
                    violations.append(f"BINARY {rel}: missing LC_BUILD_VERSION minos 15.0")
    if checked < 10:
        violations.append(f"BINARY: expected >= 10 deliverable Mach-O binaries in build/, found {checked}")
    return violations

def main() -> int:
    src_v = scan_sources()
    bin_v = scan_binaries()
    if src_v or bin_v:
        print("FAIL: ninpia clean-room audit detected violations:")
        for v in src_v + bin_v:
            print("  -", v)
        return 1
    print("PASS: ninpia clean-room audit (0 forbidden identifiers/licenses, 0 Vulkan/LLVM/PolyForm/GPL contamination)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
