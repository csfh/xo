#!/bin/sh
# Unit and parity smoke tests for the cross-language benchmark harness.

set -eu

BIN="${1:-./build/xo}"

if ! command -v python3 >/dev/null 2>&1; then
    echo "  skip benchmarks (python3 not found)"
    exit 0
fi

tmp_build=$(mktemp -d)
trap 'rm -rf "$tmp_build"' EXIT

PYTHONPATH=benchmarks python3 -B -m unittest benchmarks/test_run.py

# Verify all discovered benchmarks build and run cleanly with xo-aot and
# match C/Python reference output when gcc or clang is available.
impls="xo-aot"
if command -v clang >/dev/null 2>&1; then
    impls="$impls,clang-o2"
elif command -v gcc >/dev/null 2>&1; then
    impls="$impls,gcc-o2"
fi

python3 benchmarks/run.py \
    --xo "$BIN" \
    --build-dir "$tmp_build" \
    --check-only \
    --impl "$impls"
