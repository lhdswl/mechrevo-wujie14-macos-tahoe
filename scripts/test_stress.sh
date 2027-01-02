#!/usr/bin/env bash
# test_stress.sh — Frontier Harness Session 1:
#   1. NinpiaGpuVm production C++ under TSan (-fsanitize=thread) + concurrent randomized stress
#   2. NinpiaGpuVm production C++ under ASan+UBSan + shadow-oracle PT/sweep equivalence
#   3. ninpia_s0ix_fsm + NinpiaDisplayPolicies 200,000-step randomized stateful property suite
#   4. S0i3 GPE/lid-reopen & GPUVM pendingRetire bounded state-space BFS verifier + mutant self-tests
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP_OUT="${ROOT}/build/test-bins"
STRESS_DIR="${ROOT}/tests/stress"
SHIM_DIR="${STRESS_DIR}/host_shims"
mkdir -p "${TMP_OUT}"

COMMON_FLAGS=(
    -arch x86_64
    -mmacosx-version-min=15.0
    -std=c++17
    -Wall -Wextra -Werror
    -Wno-unused-parameter
    -fno-omit-frame-pointer
)

GPUVM_INC_FLAGS=(
    -I"${SHIM_DIR}"
    -I"${ROOT}/kexts/NinpiaKMD"
    -I"${ROOT}/include"
    -include "${SHIM_DIR}/host_kmd_mock.hpp"
)

echo "=== [1/5] NinpiaGpuVm TSan (-fsanitize=thread) Concurrent Stress Suite ==="
clang++ "${COMMON_FLAGS[@]}" -O1 -g -fsanitize=thread -pthread \
    "${GPUVM_INC_FLAGS[@]}" \
    "${ROOT}/kexts/NinpiaKMD/NinpiaGpuVm.cpp" \
    "${STRESS_DIR}/test_gpuvm_stress.cpp" \
    -o "${TMP_OUT}/test_gpuvm_stress_tsan"
"${TMP_OUT}/test_gpuvm_stress_tsan"

echo "=== [2/5] NinpiaGpuVm ASan+UBSan Shadow-Oracle & Sweep Stress Suite ==="
clang++ "${COMMON_FLAGS[@]}" -O1 -g -fsanitize=address,undefined -pthread \
    "${GPUVM_INC_FLAGS[@]}" \
    "${ROOT}/kexts/NinpiaKMD/NinpiaGpuVm.cpp" \
    "${STRESS_DIR}/test_gpuvm_stress.cpp" \
    -o "${TMP_OUT}/test_gpuvm_stress_asan"
"${TMP_OUT}/test_gpuvm_stress_asan"

echo "=== [3/5] ninpia_s0ix_fsm + NinpiaDisplayPolicies 200k-Step Property Suite (ASan+UBSan) ==="
clang++ "${COMMON_FLAGS[@]}" -O1 -g -fsanitize=address,undefined \
    -I"${ROOT}/daemons" \
    -I"${ROOT}/kexts/NinpiaS0ix" \
    -I"${ROOT}/kexts/NinpiaDisplay" \
    -I"${ROOT}/include" \
    "${STRESS_DIR}/test_s0ix_display_prop.cpp" \
    -o "${TMP_OUT}/test_s0ix_display_prop"
"${TMP_OUT}/test_s0ix_display_prop"

echo "=== [4/5] Bounded State-Space BFS Exhaustive Model Checker + Mutant Self-Test (ASan+UBSan) ==="
clang++ "${COMMON_FLAGS[@]}" -O2 -g -fsanitize=address,undefined \
    -I"${ROOT}/daemons" \
    -I"${ROOT}/kexts/NinpiaS0ix" \
    -I"${ROOT}/kexts/NinpiaKMD" \
    -I"${ROOT}/include" \
    "${STRESS_DIR}/test_bfs_model_checker.cpp" \
    -o "${TMP_OUT}/test_bfs_model_checker"
"${TMP_OUT}/test_bfs_model_checker"
"${TMP_OUT}/test_bfs_model_checker" --self-test-mutants

echo "=== [5/5] Metal Frontier Fuzz Corpus & Regression Replay (ASan+UBSan) ==="
bash "${ROOT}/scripts/run_fuzz.sh" --regress

echo ""
echo "ALL NINPIA FRONTIER STRESS, PROPERTY, EXHAUSTIVE BFS & FUZZ REGRESSION CHECKS PASSED!"
