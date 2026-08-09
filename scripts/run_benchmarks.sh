#!/usr/bin/env bash
set -euo pipefail

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
build_dir=${WAL_KV_BENCH_BUILD_DIR:-${TMPDIR:-/tmp}/wal-kv-release-build}

if [[ -n ${WAL_KV_BENCH_DB_ROOT:-} ]]; then
  database_root=$WAL_KV_BENCH_DB_ROOT
  cleanup=0
else
  database_root=$(mktemp -d "${TMPDIR:-/tmp}/wal-kv-bench.XXXXXX")
  cleanup=1
fi

finish() {
  if [[ $cleanup -eq 1 ]]; then
    rm -rf -- "$database_root"
  fi
}
trap finish EXIT

cmake -S "$project_dir" -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Release \
  -DWAL_KV_BUILD_TESTS=OFF \
  -DWAL_KV_BUILD_DEMOS=OFF \
  -DWAL_KV_BUILD_BENCHMARKS=ON
cmake --build "$build_dir" -j"$(nproc)"

"$build_dir/benchmarks/wal-kv-bench" \
  --db-root "$database_root" \
  "$@"
