#!/bin/bash
# ── Run tests with AddressSanitizer + UndefinedBehaviorSanitizer ──
#
# Builds all CORM targets with ASan and UBSan enabled, then runs the
# full test suite. Exits non-zero on any failure.
#
# Usage:
#   ./scripts/run-sanitizers.sh              # default: clang debug
#   CC=gcc ./scripts/run-sanitizers.sh        # use gcc
#   BUILD_TYPE=Release ./scripts/run...       # override build type
#
# Requirements: cmake, a C compiler (gcc or clang), libsqlite3-dev.

set -euo pipefail

: "${CC:=clang}"
: "${BUILD_TYPE:=Debug}"
: "${BUILD_DIR:=build-san}"
: "${JOBS:=$(nproc)}"

echo "── Sanitizer build ────────────────────────────────────────────"
echo "  Compiler:    ${CC}"
echo "  Build type:  ${BUILD_TYPE}"
echo "  Build dir:   ${BUILD_DIR}"
echo "  Parallel:    ${JOBS}"
echo "───────────────────────────────────────────────────────────────"

cmake -B "${BUILD_DIR}" \
    -DCMAKE_C_COMPILER="${CC}" \
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
    -DCORM_WITH_SQLITE3=ON \
    -DCORM_WITH_MYSQL=OFF \
    -DCORM_WITH_POSTGRES=OFF \
    -DCORM_WITH_MONGODB=OFF \
    -DCORM_WITH_ORACLE=OFF \
    -DCORM_WITH_REDIS=OFF \
    -DCORM_BUILD_TESTS=ON \
    -DCORM_BUILD_EXAMPLES=ON \
    -DCORM_ENABLE_ASAN=ON \
    -DCORM_ENABLE_UBSAN=ON

cmake --build "${BUILD_DIR}" --parallel "${JOBS}"

echo ""
echo "── Running tests ──────────────────────────────────────────────"
cd "${BUILD_DIR}" && ctest --output-on-failure --timeout 30
