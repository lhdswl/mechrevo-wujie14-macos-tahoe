#!/usr/bin/env bash
# export_standalone_repo.sh — Export ninpia/ as a clean, single-commit orphan MIT repository
# with strict clean-room, contract, syntax, zero-binary, and zero-privacy verification gates.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Usage:
#   bash scripts/export_standalone_repo.sh [OUT_DIR]
#   COMMIT_MSG="feat: ..." bash scripts/export_standalone_repo.sh /tmp/ninpia-standalone-export
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${1:-/tmp/ninpia-standalone-export}"
COMMIT_MSG="${COMMIT_MSG:-feat: initial clean-room MIT release of ninpia (AMD Phoenix macOS Tahoe driver stack)}"

# Guard against destructive target paths
case "${OUT_DIR}" in
    ""|"/"|"${HOME}"|"${ROOT}"|"${ROOT}"/*)
        echo "ERROR: Refusing unsafe export target: ${OUT_DIR}" >&2
        exit 1
        ;;
esac

echo "=== [1/5] Staging clean ninpia source tree -> ${OUT_DIR} ==="
rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}"

rsync -a \
    --exclude='.git/' \
    --exclude='AGENTS.md' \
    --exclude='build/' \
    --exclude='kexts/NinpiaDisplay/abi/*.hpp' \
    --exclude='third_party/MacKernelSDK/' \
    --exclude='third_party/mesa-aco/' \
    --exclude='firmware/' \
    --exclude='samples/' \
    --exclude='.DS_Store' \
    --exclude='*.o' \
    --exclude='*.d' \
    --exclude='*.a' \
    --exclude='*.dylib' \
    --exclude='*.dSYM/' \
    --exclude='*.bak' \
    --exclude='*.bak-*' \
    --exclude='*.orig' \
    --exclude='*.tmp' \
    --exclude='*.log' \
    --exclude='*.ips' \
    "${ROOT}/" "${OUT_DIR}/"

chmod +x "${OUT_DIR}/scripts/"*.sh "${OUT_DIR}/daemons/"*.sh "${OUT_DIR}/display/"*.sh \
         "${OUT_DIR}/tools/"*.sh "${OUT_DIR}/vcn/"*.sh "${OUT_DIR}/kexts/"*/build.sh \
         "${OUT_DIR}/apps/NinpiaBar/"*.sh 2>/dev/null || true

echo "=== [2/5] Running clean-room & cross-contract audits inside exported tree ==="
python3 "${OUT_DIR}/scripts/audit_cleanroom.py"
python3 "${OUT_DIR}/scripts/audit_contracts.py"

echo "=== [3/5] Running zero-privacy, zero-secret & zero-binary gates ==="
python3 - "${OUT_DIR}" <<'PY'
import os
import re
import subprocess
import sys
from pathlib import Path

root = Path(sys.argv[1])
errors: list[str] = []

# 1. Forbid compiled artifacts, firmware blobs, and archives in source export
forbidden_exts = {".o", ".a", ".dylib", ".kext", ".bundle", ".bin", ".ips", ".dmg", ".pkg", ".zip", ".tar", ".gz"}
for p in root.rglob("*"):
    if ".git" in p.parts:
        continue
    if p.suffix.lower() in forbidden_exts:
        errors.append(f"BINARY/ARCHIVE artifact present: {p.relative_to(root)}")
        continue
    if p.is_file():
        try:
            head = p.read_bytes()[:4]
        except Exception:
            continue
        # Mach-O magic (32/64/fat) or ELF
        if head in {b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xce\xfa\xed\xfe",
                    b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca", b"\x7fELF"}:
            errors.append(f"Mach-O/ELF binary present: {p.relative_to(root)}")

# 2. Scan all text files for private home paths, keys, tokens, or LAN IPs
user_path_rx = re.compile(r"/Users/([A-Za-z0-9._-]+)/")
secret_patterns = [
    (re.compile(r"BEGIN\s+[A-Z0-9 ]*PRIVATE KEY"), "private key block"),
    (re.compile(r"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}\b"), "GitHub token"),
    (re.compile(r"\bgithub_pat_[A-Za-z0-9_]{20,}\b"), "GitHub fine-grained PAT"),
    (re.compile(r"\b192\.168\.\d{1,3}\.\d{1,3}\b"), "private LAN IPv4 (192.168.x.x)"),
    (re.compile(r"\bssh-(?:ed25519|rsa)\s+AAAA[A-Za-z0-9+/=]{20,}"), "SSH public key literal"),
]

allowed_user_segments = {"Shared", "test", "username"}
for p in root.rglob("*"):
    if not p.is_file() or ".git" in p.parts:
        continue
    try:
        text = p.read_text(encoding="utf-8", errors="strict")
    except UnicodeDecodeError:
        continue
    rel = p.relative_to(root).as_posix()
    for lineno, line in enumerate(text.splitlines(), 1):
        for m in user_path_rx.finditer(line):
            seg = m.group(1)
            if seg not in allowed_user_segments:
                errors.append(f"PERSONAL PATH {rel}:{lineno}: /Users/{seg}/")
        for rx, label in secret_patterns:
            if rx.search(line):
                errors.append(f"SECRET/PRIVATE {rel}:{lineno} [{label}]")

if errors:
    print("FAIL: export zero-privacy/zero-binary gate failed:")
    for e in errors[:40]:
        print("  -", e)
    sys.exit(1)

print("PASS: zero-privacy, zero-secret & zero-binary gate (0 violations)")
PY

echo "=== [4/5] Validating shell scripts, plists & Python files ==="
for shf in "${OUT_DIR}"/scripts/*.sh "${OUT_DIR}"/daemons/*.sh "${OUT_DIR}"/display/*.sh \
           "${OUT_DIR}"/tools/*.sh "${OUT_DIR}"/vcn/*.sh "${OUT_DIR}"/kexts/*/build.sh \
           "${OUT_DIR}"/apps/NinpiaBar/*.sh; do
    [[ -f "${shf}" ]] && bash -n "${shf}"
done
for pf in "${OUT_DIR}"/kexts/*/Info.plist "${OUT_DIR}"/vcn/*_Info.plist \
          "${OUT_DIR}"/metal/src/frontend/*_Info.plist "${OUT_DIR}"/apps/NinpiaBar/*.plist \
          "${OUT_DIR}"/daemons/launchd/*.plist; do
    [[ -f "${pf}" ]] && plutil -lint "${pf}" >/dev/null
done
python3 -m py_compile \
    "${OUT_DIR}/scripts/gen_tahoe_abi.py" \
    "${OUT_DIR}/scripts/audit_cleanroom.py" \
    "${OUT_DIR}/scripts/audit_contracts.py" \
    "${OUT_DIR}/display/ninpiamode.py"
echo "PASS: all shell, plist & Python syntax checks passed"

echo "=== [5/5] Initializing single-commit orphan MIT repository ==="
AUTHOR_NAME="${GIT_AUTHOR_NAME:-$(git -C "${ROOT}" config user.name 2>/dev/null || true)}"
AUTHOR_EMAIL="${GIT_AUTHOR_EMAIL:-$(git -C "${ROOT}" config user.email 2>/dev/null || true)}"
if [[ -z "${AUTHOR_NAME}" || -z "${AUTHOR_EMAIL}" ]]; then
    echo "ERROR: git user.name / user.email not configured; set GIT_AUTHOR_NAME & GIT_AUTHOR_EMAIL or git config." >&2
    exit 1
fi
git -C "${OUT_DIR}" init -q -b main
git -C "${OUT_DIR}" config user.name "${AUTHOR_NAME}"
git -C "${OUT_DIR}" config user.email "${AUTHOR_EMAIL}"
git -C "${OUT_DIR}" add -A
git -C "${OUT_DIR}" commit -q -m "${COMMIT_MSG}"

FILE_CNT="$(git -C "${OUT_DIR}" ls-files | wc -l | tr -d ' ')"
TREE_SZ="$(du -sh "${OUT_DIR}" | awk '{print $1}')"
HEAD_SHA="$(git -C "${OUT_DIR}" rev-parse --short HEAD)"
echo ""
echo "PASS: Clean standalone MIT repo ready at ${OUT_DIR}"
echo "  Branch : main (1 orphan commit: ${HEAD_SHA})"
echo "  Files  : ${FILE_CNT} tracked files (${TREE_SZ} total incl. .git)"
echo "  Status : $(git -C "${OUT_DIR}" status --short | wc -l | tr -d ' ') dirty paths"
