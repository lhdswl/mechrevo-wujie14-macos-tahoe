#!/usr/bin/env bash
# fix_restrictevents_cpuname.sh — Disable RestrictEvents `cpuname` userspace dyld_shared_cache
# patching on macOS Tahoe 26.7.3 (keeps `revpatch=sbvmm` intact) to permanently eliminate the
# Acidanthera Issue #2575 APFS `_apfs_vnop_verify` SIGBUS (KERN_MEMORY_ERROR) in
# AppleSystemInfo (+0x3000) that breaks System Settings / About This Mac / system_profiler
# after extended uptime or S0i3 sleep/wake.
#
# Strict Safety:
#   - ONLY touches OC_EFI (/dev/disk0s2). NEVER touches Linux (p1), rEFInd (p5), or Windows (p6/p7).
#   - Backs up config.plist to both OC_EFI and /Users/Shared/gpu/backup-pre-revpatch-*/.
#   - Preserves `-v` and all other boot-args / kexts / SMBIOS fields verbatim.
#   - Validates modified config.plist via `plutil -lint` before replacing.
#
# Usage:
#   sudo bash scripts/macos/fix_restrictevents_cpuname.sh
#   sudo bash scripts/macos/fix_restrictevents_cpuname.sh --rollback [BACKUP_DIR]

set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "请使用 sudo 运行: sudo bash $0 $*" >&2
    exit 1
fi

EFI_DEV="/dev/disk0s2"
EFI_MNT=""
MOUNTED_BY_US=0

cleanup() {
    if [[ "$MOUNTED_BY_US" -eq 1 && -n "$EFI_MNT" ]]; then
        diskutil unmount "$EFI_DEV" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

# Strict partition verification: must be OC_EFI FAT32
VOL_NAME="$(diskutil info "$EFI_DEV" | awk -F: '/Volume Name:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2}')"
FS_TYPE="$(diskutil info "$EFI_DEV" | awk -F: '/File System Personality:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2}')"
if [[ "$VOL_NAME" != "OC_EFI" ]] || [[ "$FS_TYPE" != *"FAT32"* ]]; then
    echo "ERROR: $EFI_DEV is NOT OC_EFI FAT32 (got name='$VOL_NAME', fs='$FS_TYPE'). Aborting!" >&2
    exit 1
fi

EFI_MNT="$(diskutil info "$EFI_DEV" | awk -F: '/Mount Point:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2}')"
if [[ -z "$EFI_MNT" ]]; then
    diskutil mount "$EFI_DEV" >/dev/null
    MOUNTED_BY_US=1
    EFI_MNT="$(diskutil info "$EFI_DEV" | awk -F: '/Mount Point:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2}')"
fi

CFG="$EFI_MNT/EFI/OC/config.plist"
if [[ ! -f "$CFG" ]]; then
    echo "ERROR: $CFG not found!" >&2
    exit 1
fi

if [[ "${1:-}" == "--rollback" ]]; then
    BK_DIR="${2:-/Users/Shared/gpu/backup-pre-revpatch-latest}"
    BK_CFG="$BK_DIR/config.plist"
    if [[ ! -f "$BK_CFG" ]]; then
        echo "ERROR: Backup config not found: $BK_CFG" >&2
        exit 1
    fi
    plutil -lint "$BK_CFG" >/dev/null
    cp "$BK_CFG" "$CFG.tmp.$$"
    plutil -lint "$CFG.tmp.$$" >/dev/null
    mv "$CFG.tmp.$$" "$CFG"
    echo "✅ 已从 $BK_CFG 恢复 OC_EFI/EFI/OC/config.plist（请重启生效）"
    exit 0
fi

STAMP="$(date +%Y%m%d-%H%M%S)"
BK_DIR="/Users/Shared/gpu/backup-pre-revpatch-$STAMP"
mkdir -p "$BK_DIR"
cp "$CFG" "$BK_DIR/config.plist"
ln -sfn "$BK_DIR" /Users/Shared/gpu/backup-pre-revpatch-latest
cp "$CFG" "$EFI_MNT/EFI/OC/config.plist.bak-revpatch-$STAMP"

echo "=== [1/3] 备份完成 ==="
echo "  APFS 备份: $BK_DIR/config.plist"
echo "  EFI  备份: $EFI_MNT/EFI/OC/config.plist.bak-revpatch-$STAMP"

echo "=== [2/3] 安全更新 revpatch / revcpu（移除 cpuname，保留 sbvmm 与 -v）==="
TMP_CFG="$CFG.tmp.$$"
python3 - "$CFG" "$TMP_CFG" << 'PYEOF'
import plistlib, re, sys

src, dst = sys.argv[1], sys.argv[2]
with open(src, "rb") as f:
    pl = plistlib.load(f)

nv_add = pl.setdefault("NVRAM", {}).setdefault("Add", {})
nv_del = pl.setdefault("NVRAM", {}).setdefault("Delete", {})

g_apple = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
g_oc    = "4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102"

# 1. boot-args: remove cpuname from revpatch=... while keeping sbvmm and every other flag verbatim
apple_dict = nv_add.setdefault(g_apple, {})
old_args = apple_dict.get("boot-args", "")
tokens = old_args.split()
new_tokens = []
for tok in tokens:
    if tok.startswith("revpatch="):
        vals = [v for v in tok.split("=", 1)[1].split(",") if v and v != "cpuname"]
        if vals:
            new_tokens.append("revpatch=" + ",".join(vals))
    else:
        new_tokens.append(tok)
new_args = " ".join(new_tokens)

if "-v" not in new_tokens:
    raise SystemExit("SAFETY ABORT: -v missing from boot-args!")
apple_dict["boot-args"] = new_args

# 2. OC NVRAM vars: set revcpu=0 and remove cpuname from revpatch
oc_dict = nv_add.setdefault(g_oc, {})
old_revcpu = oc_dict.get("revcpu", None)
old_revpatch = oc_dict.get("revpatch", None)
oc_dict["revcpu"] = 0
if isinstance(old_revpatch, str):
    vals = [v for v in old_revpatch.split(",") if v and v != "cpuname"]
    oc_dict["revpatch"] = ",".join(vals) if vals else "sbvmm"
else:
    oc_dict["revpatch"] = "sbvmm"

# 3. Ensure NVRAM Delete clears cached values on next boot
del_apple = nv_del.setdefault(g_apple, [])
if "boot-args" not in del_apple:
    del_apple.append("boot-args")
del_oc = nv_del.setdefault(g_oc, [])
for k in ("revcpu", "revpatch"):
    if k not in del_oc:
        del_oc.append(k)

with open(dst, "wb") as f:
    plistlib.dump(pl, f, sort_keys=False)

print("  boot-args BEFORE:", old_args)
print("  boot-args AFTER: ", new_args)
print(f"  revcpu    BEFORE: {old_revcpu!r} -> AFTER: {oc_dict['revcpu']!r}")
print(f"  revpatch  BEFORE: {old_revpatch!r} -> AFTER: {oc_dict['revpatch']!r}")
PYEOF

echo "=== [3/3] 校验并原子替换 OC_EFI/EFI/OC/config.plist ==="
plutil -lint "$TMP_CFG" >/dev/null
mv "$TMP_CFG" "$CFG"
plutil -lint "$CFG" >/dev/null

# Also clear live NVRAM cache entries (harmless if absent)
nvram -d 4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:revcpu >/dev/null 2>&1 || true
nvram -d 4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:revpatch >/dev/null 2>&1 || true

echo ""
echo "✅ 方案 A 已安全写入 OC_EFI/EFI/OC/config.plist！"
echo "   下一步：重启电脑即可恢复「系统设置」和「关于本机」，且以后长期开机/休眠不再触发 AppleSystemInfo SIGBUS。"
echo "   如需一键回滚：sudo bash $0 --rollback \"$BK_DIR\""
