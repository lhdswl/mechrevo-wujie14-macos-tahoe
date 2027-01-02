#!/usr/bin/env bash
# test_all.sh — Full ASan+UBSan unit test suite, Tahoe KC KPI symbol check, and clean-room audit gate.
# SPDX-License-Identifier: MIT
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP_OUT="${ROOT}/build/test-bins"
mkdir -p "${TMP_OUT}"

echo "=== [1/6] NinpiaS0ix ASan+UBSan tests (CLPC + Virtual E-Core + Embedded CPPC) ==="
clang -arch x86_64 -mmacosx-version-min=15.0 -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/kexts/NinpiaS0ix" "${ROOT}/kexts/NinpiaS0ix/test_ninpia_clpc_unit.c" -o "${TMP_OUT}/test_ninpia_clpc_unit"
"${TMP_OUT}/test_ninpia_clpc_unit"
clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/kexts/NinpiaS0ix" "${ROOT}/kexts/NinpiaS0ix/test_ninpia_cppc_unit.cpp" -o "${TMP_OUT}/test_ninpia_cppc_unit"
"${TMP_OUT}/test_ninpia_cppc_unit"

echo "=== [2/6] NinpiaDisplay & NinpiaKMD ASan+UBSan policy tests ==="
clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/include" \
    "${ROOT}/include/ninpia/test_ninpia_board_profile_unit.cpp" -o "${TMP_OUT}/test_ninpia_board_profile_unit"
"${TMP_OUT}/test_ninpia_board_profile_unit"

clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/kexts/NinpiaDisplay" -I"${ROOT}/include" \
    "${ROOT}/kexts/NinpiaDisplay/test_ninpia_display_unit.cpp" -o "${TMP_OUT}/test_ninpia_display_unit"
"${TMP_OUT}/test_ninpia_display_unit"

clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/kexts/NinpiaKMD" -I"${ROOT}/include" \
    "${ROOT}/kexts/NinpiaKMD/test_ninpia_kmd_unit.cpp" -o "${TMP_OUT}/test_ninpia_kmd_unit"
"${TMP_OUT}/test_ninpia_kmd_unit"

clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/daemons" \
    "${ROOT}/daemons/test_ninpias0ixd_sim.cpp" -o "${TMP_OUT}/test_ninpias0ixd_sim"
"${TMP_OUT}/test_ninpias0ixd_sim"

clang++ -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/daemons" \
    "${ROOT}/daemons/test_ninpiappcd_unit.cpp" -o "${TMP_OUT}/test_ninpiappcd_unit"
"${TMP_OUT}/test_ninpiappcd_unit"

clang -arch x86_64 -mmacosx-version-min=15.0 -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/tools" \
    "${ROOT}/tools/test_ninpia_ucode_hdr_unit.c" -o "${TMP_OUT}/test_ninpia_ucode_hdr_unit"
"${TMP_OUT}/test_ninpia_ucode_hdr_unit"

echo "=== [3/6] NinpiaVCN 4.0.2 ASan+UBSan DPB/Zero-Copy v2.1 tests ==="
clang -arch x86_64 -mmacosx-version-min=15.0 -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"${ROOT}/vcn" -framework CoreFoundation -framework IOKit -framework IOSurface \
    "${ROOT}/vcn/test_vcn_dpb_bounds_unit.c" -o "${TMP_OUT}/test_ninpia_vcn_unit"
"${TMP_OUT}/test_ninpia_vcn_unit"

echo "=== [4/6] NinpiaMTLDriver 14 host unit tests (13 ASan+UBSan + linked .o ABI/KMD smoke) ==="
make -C "${ROOT}/metal" -j"$(sysctl -n hw.ncpu)" test-unit

echo "=== [5/6] Kext KPI resolution vs macOS Tahoe KernelCollections & syntax/plist lint ==="
for shf in "${ROOT}"/scripts/*.sh "${ROOT}"/daemons/*.sh "${ROOT}"/tools/*.sh "${ROOT}"/vcn/*.sh "${ROOT}"/kexts/*/build.sh "${ROOT}"/apps/NinpiaBar/*.sh; do
    [[ -f "${shf}" ]] && bash -n "${shf}"
done
for pf in "${ROOT}"/kexts/*/Info.plist "${ROOT}"/vcn/*_Info.plist "${ROOT}"/metal/src/frontend/*_Info.plist "${ROOT}"/apps/NinpiaBar/*.plist "${ROOT}"/daemons/launchd/*.plist; do
    [[ -f "${pf}" ]] && plutil -lint "${pf}" >/dev/null
done
python3 -m py_compile "${ROOT}/scripts/gen_tahoe_abi.py" "${ROOT}/scripts/audit_cleanroom.py" "${ROOT}/scripts/audit_contracts.py"

python3 - "${ROOT}" <<'PY'
import mmap, struct, subprocess, sys
from pathlib import Path

root = Path(sys.argv[1])
def collect_kc_syms(path, allow):
    syms = set()
    with open(path, "rb") as f:
        mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", mm, 0)
        off = 32
        entries = []
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", mm, off)
            if cmd == 0x80000035:
                _, fo, so, _ = struct.unpack_from("<QQII", mm, off + 8)
                end = mm.find(b"\0", off + so)
                entries.append((mm[off + so:end].decode(), fo))
            off += cmdsize
        for ename, eoff in entries:
            if ename not in allow:
                continue
            _, _, _, _, nc, _, _, _ = struct.unpack_from("<IIIIIIII", mm, eoff)
            o = eoff + 32
            for _ in range(nc):
                c, cs = struct.unpack_from("<II", mm, o)
                if c == 0x2:
                    symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", mm, o + 8)
                    for i in range(nsyms):
                        n_strx, n_type, _, _, _ = struct.unpack_from("<IBBHQ", mm, symoff + i * 16)
                        if n_strx and (n_type & 0x0e) != 0:
                            end = mm.find(b"\0", stroff + n_strx)
                            syms.add(mm[stroff + n_strx:end].decode("ascii", errors="replace"))
                o += cs
        mm.close()
    return syms

allow = {
    "com.apple.kernel", "com.apple.iokit.IOPCIFamily", "com.apple.iokit.IOACPIFamily",
    "com.apple.iokit.IOAcceleratorFamily2", "com.apple.iokit.IOGraphicsFamily",
    "com.apple.AppleGraphicsDeviceControl", "com.apple.iokit.IOSurface",
}
kc_syms = collect_kc_syms("/System/Library/KernelCollections/BootKernelExtensions.kc", allow)
kc_syms |= collect_kc_syms("/System/Library/KernelCollections/SystemKernelExtensions.kc", allow)

for kname in ["NinpiaS0ix", "NinpiaDisplay", "NinpiaKMD"]:
    kdir = root / "build" / f"{kname}.kext"
    kbin = kdir / "Contents" / "MacOS" / kname
    undef = [s.strip() for s in subprocess.check_output(["nm", "-u", str(kbin)], text=True).splitlines() if s.strip()]
    missing = [s for s in undef if s not in kc_syms]
    # Guard against forbidden userspace C++ allocator symbols and undeclared unsupported KPIs
    import plistlib
    pl = plistlib.loads((kdir / "Contents" / "Info.plist").read_bytes())
    libs = set(pl.get("OSBundleLibraries", {}).keys())
    forbidden_cpp = [s for s in undef if s in {"__Znwm", "__ZdlPv", "__Znam", "__ZdaPv"}]
    if forbidden_cpp:
        print(f"  [FAIL] {kname}.kext uses non-XNU global C++ operator new/delete: {forbidden_cpp}")
        sys.exit(1)
    if "_thread_call_cancel_wait" in undef and "com.apple.kpi.unsupported" not in libs:
        print(f"  [FAIL] {kname}.kext imports _thread_call_cancel_wait without com.apple.kpi.unsupported in Info.plist")
        sys.exit(1)
    print(f"  [KPI] {kname}.kext: {len(undef)} imports, {len(missing)} missing from Tahoe KC")
    if missing:
        for m in missing[:20]:
            print("    MISSING:", m)
        sys.exit(1)
PY

echo "=== [6/6] Clean-Room, Cross-Contract, JSON Flight-Recorder Schema & VRAM Overlap Audit ==="
python3 "${ROOT}/scripts/audit_contracts.py"
python3 "${ROOT}/scripts/audit_cleanroom.py"
bash "${ROOT}/scripts/ninpia_diag.sh" --help >/dev/null
bash "${ROOT}/scripts/test_ninpia_hil.sh" --help >/dev/null
python3 - "${ROOT}" <<'PY'
import json, os, re, shutil, subprocess, sys, tempfile
from pathlib import Path
root = Path(sys.argv[1])
diag_sh = str(root / "scripts/ninpia_diag.sh")
raw = subprocess.check_output(["bash", diag_sh, "--json", "--no-pmset-log"], text=True)
snap = json.loads(raw)
req_keys = {
    "schema_version", "tool", "captured_at_utc", "captured_epoch_ms",
    "host", "kexts", "bundles", "binaries", "ctl", "s0ix", "gpu",
    "display", "daemons", "sleep_wake_log", "anomalies",
}
missing = sorted(req_keys - set(snap.keys()))
assert not missing, f"ninpia_diag --json missing keys: {missing}"
assert snap["schema_version"] == 1 and snap["tool"] == "ninpia_diag"
assert isinstance(snap["anomalies"]["clean"], bool)
assert isinstance(snap["anomalies"]["health_alerts"], list)
bad_paths = [m.group(0) for m in re.finditer(r"/Users/([A-Za-z0-9._-]+)(?:[/\s\"':)]|$)", raw)
             if m.group(1) not in {"Shared", "test", "username"}]
assert not bad_paths, f"ninpia_diag --json leaked personal path: {bad_paths}"
td = tempfile.mkdtemp(prefix="ninpia_diag_gate_")
try:
    out_p = os.path.join(td, "sub", "snap.json")
    subprocess.check_call(["bash", diag_sh, "--json", "--compact", "--no-pmset-log", "--out", out_p])
    c_raw = Path(out_p).read_text(encoding="utf-8")
    assert len(c_raw.splitlines()) == 1, "expected single-line --compact JSON"
    assert json.loads(c_raw)["schema_version"] == 1
    assert subprocess.run(["bash", diag_sh, "--out", td], capture_output=True).returncode == 2
finally:
    shutil.rmtree(td)
print(f"  [JSON-DIAG] schema_version={snap['schema_version']} keys={len(snap)} alerts={len(snap['anomalies']['health_alerts'])} compact+out+pii=OK PASS")
PY
bash "${ROOT}/scripts/install_ninpia.sh" --preflight

echo ""
echo "ALL NINPIA TESTS, KPI CHECKS, PREFLIGHT, AND CLEAN-ROOM AUDITS PASSED!"
