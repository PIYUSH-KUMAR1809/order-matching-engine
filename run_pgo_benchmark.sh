#!/usr/bin/env bash
set -euo pipefail

PROFDATA_BIN="$(xcrun -find llvm-profdata 2>/dev/null || which llvm-profdata || true)"
if [[ -z "${PROFDATA_BIN}" ]]; then
  echo "llvm-profdata not found; install LLVM/Xcode Command Line Tools for PGO."
  exit 1
fi

echo "=== Step 1: Build PGO-instrumented binary ==="
cmake -B build-pgo-gen -DCMAKE_BUILD_TYPE=Release -DENABLE_PGO_GEN=ON
cmake --build build-pgo-gen -j --target benchmark

echo "=== Step 2: Collect hot-path profile ==="
rm -f build-pgo-gen/ome-*.profraw build-pgo-gen/ome.profdata
LLVM_PROFILE_FILE="build-pgo-gen/ome-%p.profraw" ./build-pgo-gen/src/benchmark --direct

echo "=== Step 3: Merge profile data ==="
"${PROFDATA_BIN}" merge -output=build-pgo-gen/ome.profdata build-pgo-gen/ome-*.profraw

echo "=== Step 4: Build & run PGO-optimized binary ==="
cmake -B build-pgo -DCMAKE_BUILD_TYPE=Release -DPGO_PROFILE_FILE="$(pwd)/build-pgo-gen/ome.profdata"
cmake --build build-pgo -j --target benchmark
./build-pgo/src/benchmark --direct
./build-pgo/src/benchmark --ilp4
