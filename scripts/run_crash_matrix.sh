#!/usr/bin/env bash
set -euo pipefail

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
build_dir=${WAL_KV_FAILPOINT_BUILD_DIR:-${TMPDIR:-/tmp}/wal-kv-failpoint-build}

cmake -S "$project_dir" -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Debug \
  -DWAL_KV_ENABLE_FAILPOINTS=ON \
  -DWAL_KV_BUILD_BENCHMARKS=OFF
cmake --build "$build_dir" -j"$(nproc)"
ctest --test-dir "$build_dir" \
  -R '^wal-kv-crash-recovery$' \
  --output-on-failure
