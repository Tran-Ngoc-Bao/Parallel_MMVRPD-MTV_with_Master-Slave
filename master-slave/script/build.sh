#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="${SCRIPT_DIR}/.."
BUILD_DIR="${PROJECT_DIR}/build"

# Release build -> build/master_slave.
# PGO_GENERATE/PGO_USE are forced off so that a build folder configured
# with them earlier goes back to a plain release build.
#
# Usage:
#   ./build.sh

cmake -S "${PROJECT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release \
    -DPGO_GENERATE=OFF -DPGO_USE=OFF
cmake --build "${BUILD_DIR}"
