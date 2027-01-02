#!/usr/bin/env bash
# run_fuzz.sh — Frontier Harness Session 2:
#   Coverage-guided libFuzzer + ASan+UBSan fuzzing for ninpia/metal:
#     1. fuzz_mtlb_parser    (mtlb_parser.cpp)
#     2. fuzz_bitcode_reader (bitcode_reader.cpp + air_metadata.cpp + mtlb_parser.cpp)
#     3. fuzz_air_to_nir     (air_to_nir.cpp + bitcode_reader.cpp + air_metadata.cpp + Mesa libnir)
#     4. fuzz_gfx11_pm4      (gfx11_pm4.c + gfx11_gfx.c)
#
# Auto-detects native `-fsanitize=fuzzer` (Homebrew/upstream LLVM) or falls back
# cleanly to Apple CLT `-fsanitize=fuzzer-no-link` + clean-room MIT SanitizerCoverage
# driver (`tests/fuzz/ninpia_fuzzer_main.cpp`).
#
# Usage:
#   bash scripts/run_fuzz.sh                       # Default: 250k runs/target (1M total)
#   FUZZ_RUNS=500000 bash scripts/run_fuzz.sh      # Custom runs per target
#   FUZZ_TARGET=bitcode_reader bash scripts/run_fuzz.sh
#   bash scripts/run_fuzz.sh --regress             # Fast ASan+UBSan replay of all seeds/regressions
#   bash scripts/run_fuzz.sh --build-only          # Compile binaries & materialize corpus only
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FUZZ_SRC="${ROOT}/tests/fuzz"
BUILD_DIR="${ROOT}/build/fuzz"
OBJ_DIR="${BUILD_DIR}/obj"
BIN_DIR="${BUILD_DIR}/bin"
CORPUS_DIR="${BUILD_DIR}/corpus"
REGRESS_CORPUS_DIR="${BUILD_DIR}/regress_corpus"
ARTIFACT_DIR="${BUILD_DIR}/artifacts"
METAL_DIR="${ROOT}/metal"
AIR_ROOT="${METAL_DIR}/third_party/air-to-nir"

FUZZ_CC="${FUZZ_CC:-/usr/bin/clang}"
FUZZ_CXX="${FUZZ_CXX:-/usr/bin/clang++}"
FUZZ_RUNS="${FUZZ_RUNS:-250000}"
FUZZ_MAX_TIME="${FUZZ_MAX_TIME:-0}"
FUZZ_TARGET="${FUZZ_TARGET:-all}"
FUZZ_SEED="${FUZZ_SEED:-0}"
FUZZ_TIMEOUT="${FUZZ_TIMEOUT:-10}"
FUZZ_USE_HOST_METALLIBS="${FUZZ_USE_HOST_METALLIBS:-1}"
MODE="fuzz"

for arg in "$@"; do
    case "${arg}" in
        --regress)    MODE="regress" ;;
        --build-only) MODE="build-only" ;;
        *)            FUZZ_TARGET="${arg}" ;;
    esac
done

mkdir -p "${OBJ_DIR}" "${BIN_DIR}" "${CORPUS_DIR}" "${ARTIFACT_DIR}"

# Locate Mesa 26.2 static NIR/ACO build (same discovery order as metal/Makefile).
MESA_ACO_MK="${MESA_ACO_MK:-}"
if [[ -z "${MESA_ACO_MK}" ]]; then
    if [[ -f "${ROOT}/third_party/mesa-aco/mesa_aco.mk" ]]; then
        MESA_ACO_MK="${ROOT}/third_party/mesa-aco/mesa_aco.mk"
    elif [[ -f "${ROOT}/../build-cache/mesa-aco/mesa_aco.mk" ]]; then
        MESA_ACO_MK="${ROOT}/../build-cache/mesa-aco/mesa_aco.mk"
    fi
fi

# Detect whether the compiler ships libclang_rt.fuzzer_osx.a or needs fuzzer-no-link + builtin driver.
FUZZ_ENGINE="${FUZZ_ENGINE:-auto}"
if [[ "${FUZZ_ENGINE}" == "auto" ]]; then
    PROBE_SRC="${OBJ_DIR}/_fuzzer_probe.c"
    PROBE_BIN="${OBJ_DIR}/_fuzzer_probe"
    echo 'int LLVMFuzzerTestOneInput(const unsigned char *d, unsigned long s){(void)d;(void)s;return 0;}' > "${PROBE_SRC}"
    if "${FUZZ_CC}" -arch x86_64 -mmacosx-version-min=15.0 -fsanitize=fuzzer,address,undefined "${PROBE_SRC}" -o "${PROBE_BIN}" >/dev/null 2>&1; then
        FUZZ_ENGINE="libfuzzer"
    else
        FUZZ_ENGINE="builtin"
    fi
    rm -f "${PROBE_SRC}" "${PROBE_BIN}"
fi

COMMON_WARN=(-Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers)
BASE_C=(-arch x86_64 -mmacosx-version-min=15.0 -std=c11 -O1 -g -fno-omit-frame-pointer "${COMMON_WARN[@]}")
BASE_CXX=(-arch x86_64 -mmacosx-version-min=15.0 -std=c++20 -O1 -g -fno-omit-frame-pointer "${COMMON_WARN[@]}")
SAN_COV_FLAGS=(-fsanitize=fuzzer-no-link,address,undefined)
LINK_SAN_FLAGS=(-fsanitize=address,undefined)
DRIVER_OBJ=""

if [[ "${FUZZ_ENGINE}" == "libfuzzer" ]]; then
    LINK_SAN_FLAGS=(-fsanitize=fuzzer,address,undefined)
    echo "=== Fuzz engine: native clang libFuzzer (-fsanitize=fuzzer,address,undefined) ==="
else
    echo "=== Fuzz engine: Apple CLT SanitizerCoverage (-fsanitize=fuzzer-no-link,address,undefined) + ninpia_fuzzer_main ==="
    DRIVER_OBJ="${OBJ_DIR}/ninpia_fuzzer_main.o"
    if [[ ! -f "${DRIVER_OBJ}" || "${FUZZ_SRC}/ninpia_fuzzer_main.cpp" -nt "${DRIVER_OBJ}" ]]; then
        "${FUZZ_CXX}" -arch x86_64 -mmacosx-version-min=15.0 -std=c++20 -O2 -g \
            "${COMMON_WARN[@]}" -c "${FUZZ_SRC}/ninpia_fuzzer_main.cpp" -o "${DRIVER_OBJ}"
    fi
fi

# Helper: incremental object build
compile_obj() {
    local compiler="$1" src="$2" obj="$3"
    shift 3
    if [[ ! -f "${obj}" || "${src}" -nt "${obj}" ]]; then
        echo "  [CC] $(basename "${src}")"
        "${compiler}" "$@" -c "${src}" -o "${obj}"
    fi
}

AIR_INCS=(-I"${AIR_ROOT}/include" -I"${AIR_ROOT}/src")
METAL_INCS=(-I"${METAL_DIR}/include")

# 1. Build shared instrumented SUT objects
compile_obj "${FUZZ_CXX}" "${AIR_ROOT}/src/mtlb_parser.cpp" "${OBJ_DIR}/mtlb_parser.o" \
    "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}" "${AIR_INCS[@]}"
compile_obj "${FUZZ_CXX}" "${AIR_ROOT}/src/bitcode_reader.cpp" "${OBJ_DIR}/bitcode_reader.o" \
    "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}" "${AIR_INCS[@]}"
compile_obj "${FUZZ_CXX}" "${AIR_ROOT}/src/air_metadata.cpp" "${OBJ_DIR}/air_metadata.o" \
    "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}" "${AIR_INCS[@]}"
compile_obj "${FUZZ_CC}" "${METAL_DIR}/src/pm4/gfx11_pm4.c" "${OBJ_DIR}/gfx11_pm4.o" \
    "${BASE_C[@]}" "${SAN_COV_FLAGS[@]}" "${METAL_INCS[@]}"
compile_obj "${FUZZ_CC}" "${METAL_DIR}/src/pm4/gfx11_gfx.c" "${OBJ_DIR}/gfx11_gfx.o" \
    "${BASE_C[@]}" "${SAN_COV_FLAGS[@]}" "${METAL_INCS[@]}"

# 2. Build fuzz_mtlb_parser, fuzz_bitcode_reader, fuzz_gfx11_pm4
compile_obj "${FUZZ_CXX}" "${FUZZ_SRC}/fuzz_mtlb_parser.cpp" "${OBJ_DIR}/fuzz_mtlb_parser.o" \
    "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}" "${AIR_INCS[@]}"
"${FUZZ_CXX}" -arch x86_64 -mmacosx-version-min=15.0 "${LINK_SAN_FLAGS[@]}" \
    "${OBJ_DIR}/fuzz_mtlb_parser.o" "${OBJ_DIR}/mtlb_parser.o" ${DRIVER_OBJ:+"${DRIVER_OBJ}"} \
    -o "${BIN_DIR}/fuzz_mtlb_parser"

compile_obj "${FUZZ_CXX}" "${FUZZ_SRC}/fuzz_bitcode_reader.cpp" "${OBJ_DIR}/fuzz_bitcode_reader.o" \
    "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}" "${AIR_INCS[@]}"
"${FUZZ_CXX}" -arch x86_64 -mmacosx-version-min=15.0 "${LINK_SAN_FLAGS[@]}" \
    "${OBJ_DIR}/fuzz_bitcode_reader.o" "${OBJ_DIR}/bitcode_reader.o" \
    "${OBJ_DIR}/air_metadata.o" "${OBJ_DIR}/mtlb_parser.o" ${DRIVER_OBJ:+"${DRIVER_OBJ}"} \
    -o "${BIN_DIR}/fuzz_bitcode_reader"

compile_obj "${FUZZ_CXX}" "${FUZZ_SRC}/fuzz_gfx11_pm4.cpp" "${OBJ_DIR}/fuzz_gfx11_pm4.o" \
    "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}" "${METAL_INCS[@]}"
"${FUZZ_CXX}" -arch x86_64 -mmacosx-version-min=15.0 "${LINK_SAN_FLAGS[@]}" \
    "${OBJ_DIR}/fuzz_gfx11_pm4.o" "${OBJ_DIR}/gfx11_pm4.o" "${OBJ_DIR}/gfx11_gfx.o" \
    ${DRIVER_OBJ:+"${DRIVER_OBJ}"} -pthread \
    -o "${BIN_DIR}/fuzz_gfx11_pm4"

# 3. Build fuzz_air_to_nir (requires static Mesa libnir)
HAS_AIR_TO_NIR=0
if [[ -n "${MESA_ACO_MK}" && -f "${MESA_ACO_MK}" ]]; then
    # Extract MESA_ACO_INCLUDES, MESA_ACO_CFLAGS, MESA_ACO_LIBS cleanly via make
    MESA_VARS_SCRIPT=$(make -s -f - <<EOF
include ${MESA_ACO_MK}
.PHONY: dump
dump:
	@printf 'MESA_INCLUDES_STR=%q\n' "\$(patsubst -I%,-isystem %,\$(MESA_ACO_INCLUDES))"
	@printf 'MESA_CFLAGS_STR=%q\n' "\$(MESA_ACO_CFLAGS)"
	@printf 'MESA_LIBS_STR=%q\n' "\$(MESA_ACO_LIBS)"
EOF
    )
    eval "${MESA_VARS_SCRIPT}"
    # shellcheck disable=SC2206
    MESA_INC_ARR=(${MESA_INCLUDES_STR})
    # shellcheck disable=SC2206
    MESA_CFLAGS_ARR=(${MESA_CFLAGS_STR})
    # shellcheck disable=SC2206
    MESA_LIBS_ARR=(${MESA_LIBS_STR})

    AIR_TO_NIR_FLAGS=(
        "${BASE_CXX[@]}" "${SAN_COV_FLAGS[@]}"
        -DNINPIA_AIR_TARGET_AMD_ACO -DNM_AIR_HAS_MESA
        "${MESA_CFLAGS_ARR[@]}" "${MESA_INC_ARR[@]}" "${METAL_INCS[@]}" "${AIR_INCS[@]}"
    )
    # Track .inc dependencies for air_to_nir.cpp
    if [[ ! -f "${OBJ_DIR}/air_to_nir.o" || \
          "${AIR_ROOT}/src/air_to_nir.cpp" -nt "${OBJ_DIR}/air_to_nir.o" || \
          "${AIR_ROOT}/src/air_imageblock.inc" -nt "${OBJ_DIR}/air_to_nir.o" || \
          "${AIR_ROOT}/src/air_raytracing.inc" -nt "${OBJ_DIR}/air_to_nir.o" ]]; then
        echo "  [CC] air_to_nir.cpp (19k LOC + SanCov + ASan+UBSan)"
        "${FUZZ_CXX}" "${AIR_TO_NIR_FLAGS[@]}" -c "${AIR_ROOT}/src/air_to_nir.cpp" -o "${OBJ_DIR}/air_to_nir.o"
    fi
    compile_obj "${FUZZ_CXX}" "${FUZZ_SRC}/fuzz_air_to_nir.cpp" "${OBJ_DIR}/fuzz_air_to_nir.o" \
        "${AIR_TO_NIR_FLAGS[@]}" -I"${METAL_DIR}/src"
    "${FUZZ_CXX}" -arch x86_64 -mmacosx-version-min=15.0 "${LINK_SAN_FLAGS[@]}" \
        "${OBJ_DIR}/fuzz_air_to_nir.o" "${OBJ_DIR}/air_to_nir.o" \
        "${OBJ_DIR}/bitcode_reader.o" "${OBJ_DIR}/air_metadata.o" "${OBJ_DIR}/mtlb_parser.o" \
        ${DRIVER_OBJ:+"${DRIVER_OBJ}"} "${MESA_LIBS_ARR[@]}" \
        -o "${BIN_DIR}/fuzz_air_to_nir"
    HAS_AIR_TO_NIR=1
else
    echo "ERROR: Mesa 26.2 static NIR/ACO build not found (run 'make deps' or set MESA_ACO_MK)." >&2
    exit 1
fi

# 4. Build and run seed corpus materializer
if [[ ! -f "${BIN_DIR}/gen_corpus" || "${FUZZ_SRC}/gen_corpus.cpp" -nt "${BIN_DIR}/gen_corpus" ]]; then
    echo "  [CC] gen_corpus.cpp"
    "${FUZZ_CXX}" -arch x86_64 -mmacosx-version-min=15.0 -std=c++20 -O2 -g \
        "${COMMON_WARN[@]}" "${AIR_INCS[@]}" -I"${METAL_DIR}/src" \
        "${FUZZ_SRC}/gen_corpus.cpp" "${AIR_ROOT}/src/mtlb_parser.cpp" \
        -o "${BIN_DIR}/gen_corpus"
fi

HOST_FLAG=()
if [[ "${FUZZ_USE_HOST_METALLIBS}" == "1" ]]; then
    HOST_FLAG=(--host-metallibs)
fi

ACTIVE_CORPUS_DIR="${CORPUS_DIR}"
if [[ "${MODE}" == "regress" ]]; then
    rm -rf "${REGRESS_CORPUS_DIR}"
    mkdir -p "${REGRESS_CORPUS_DIR}"
    ACTIVE_CORPUS_DIR="${REGRESS_CORPUS_DIR}"
fi
"${BIN_DIR}/gen_corpus" "${ACTIVE_CORPUS_DIR}" "${FUZZ_SRC}/corpus" "${HOST_FLAG[@]}"

if [[ "${MODE}" == "build-only" ]]; then
    echo "PASS: built all 4 fuzzers and materialized seed corpora in ${BUILD_DIR}"
    exit 0
fi

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1:allocator_may_return_null=1:symbolize=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

run_one_target() {
    local name="$1"
    local max_len="$2"
    local dict="$3"
    local runs="$4"
    local bin="${BIN_DIR}/fuzz_${name}"
    local cdir="${ACTIVE_CORPUS_DIR}/${name}"
    local apfx="${ARTIFACT_DIR}/${name}_"

    if [[ "${MODE}" == "regress" ]]; then
        echo "=== [REGRESS] fuzz_${name} (replaying all seeds & regressions under ASan+UBSan) ==="
        "${bin}" -runs=0 -max_len="${max_len}" -timeout="${FUZZ_TIMEOUT}" \
            -artifact_prefix="${apfx}" -print_final_stats=1 "${cdir}"
    else
        echo ""
        echo "=== [FUZZ] fuzz_${name} (runs=${runs} max_len=${max_len} timeout=${FUZZ_TIMEOUT}s) ==="
        local extra=()
        if [[ -n "${dict}" && -f "${dict}" ]]; then
            extra+=("-dict=${dict}")
        fi
        if [[ "${FUZZ_MAX_TIME}" != "0" ]]; then
            extra+=("-max_total_time=${FUZZ_MAX_TIME}")
        fi
        if [[ "${FUZZ_SEED}" != "0" ]]; then
            extra+=("-seed=${FUZZ_SEED}")
        fi
        "${bin}" -runs="${runs}" -max_len="${max_len}" -timeout="${FUZZ_TIMEOUT}" \
            -artifact_prefix="${apfx}" -print_final_stats=1 "${extra[@]}" "${cdir}"
    fi
}

case "${FUZZ_TARGET}" in
    mtlb_parser)
        run_one_target mtlb_parser 131072 "${FUZZ_SRC}/dicts/mtlb_parser.dict" "${FUZZ_RUNS}"
        ;;
    bitcode_reader)
        run_one_target bitcode_reader 65536 "${FUZZ_SRC}/dicts/bitcode_reader.dict" "${FUZZ_RUNS}"
        ;;
    air_to_nir)
        run_one_target air_to_nir 32768 "${FUZZ_SRC}/dicts/bitcode_reader.dict" "${FUZZ_RUNS}"
        ;;
    gfx11_pm4)
        run_one_target gfx11_pm4 4096 "${FUZZ_SRC}/dicts/gfx11_pm4.dict" "${FUZZ_RUNS}"
        ;;
    all)
        run_one_target mtlb_parser    131072 "${FUZZ_SRC}/dicts/mtlb_parser.dict"    "${FUZZ_RUNS}"
        run_one_target bitcode_reader  65536 "${FUZZ_SRC}/dicts/bitcode_reader.dict" "${FUZZ_RUNS}"
        run_one_target air_to_nir      32768 "${FUZZ_SRC}/dicts/bitcode_reader.dict" "${FUZZ_RUNS}"
        run_one_target gfx11_pm4        4096 "${FUZZ_SRC}/dicts/gfx11_pm4.dict"      "${FUZZ_RUNS}"
        ;;
    *)
        echo "ERROR: unknown FUZZ_TARGET=${FUZZ_TARGET} (expected all|mtlb_parser|bitcode_reader|air_to_nir|gfx11_pm4)" >&2
        exit 1
        ;;
esac

echo ""
echo "PASS: ninpia Metal Frontier Fuzz (${MODE}, target=${FUZZ_TARGET}) completed with 0 crashes/UB!"
