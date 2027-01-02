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

PYTHONPATH=benchmarks python3 -B -m unittest benchmarks/test_run.py benchmarks/test_run_http.py

# Verify all discovered benchmarks build and run cleanly with axon-aot and
# match C reference output when clang or gcc is available. `CC` goes first.
family=""
if [ -n "${CC:-}" ]; then
    family=$(PYTHONPATH=benchmarks python3 -B -c \
        'import os, run; print(run.c_compiler_family(os.environ["CC"]) or "")')
fi
impls="axon-aot"
if [ -n "$family" ]; then
    impls="$impls,$family-o2"
elif command -v clang >/dev/null 2>&1; then
    impls="$impls,clang-o2"
elif command -v gcc >/dev/null 2>&1; then
    impls="$impls,gcc-o2"
fi

python3 benchmarks/run.py \
    --axon "$BIN" \
    --build-dir "$tmp_build" \
    --check-only \
    --impl "$impls"

# The servers for http.serve, but not those that need packages from the internet.
if [ "$impls" != "axon-aot" ] && [ "$(uname)" = Linux ]; then
    python3 -B benchmarks/run_http.py \
        --axon "$BIN" \
        --build-dir "$tmp_build" \
        --check-only \
        --server axon,c
fi
