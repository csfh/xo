#!/bin/sh
# Golden tests for `xo run` and `xo llvm`.
#
# Each tests/golden/run/<name>.xo is executed with `xo run` using the debug binary.
# Stdout must match tests/golden/run/<name>.stdout. When tests/golden/run/<name>.stderr
# exists, stderr must match it and the exit status must be 1. Otherwise stderr
# must be empty and the exit status must match tests/golden/run/<name>.exit (default 0).
#
# Each tests/golden/emit/<name>.xo is compiled with `xo llvm`. Stdout must match
# tests/golden/emit/<name>.ll, stderr must be empty, and exit status must be 0.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0
found=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
tmp_cache=$(mktemp -d)
export XO_CACHE_DIR="$tmp_cache"
trap 'rm -rf "$tmp_out" "$tmp_err" "$tmp_cache"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

for src in tests/golden/run/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/golden/run/${name}.stdout"
    expected_err="tests/golden/run/${name}.stderr"
    expected_exit_file="tests/golden/run/${name}.exit"
    expected_exit=0
    if [ -f "$expected_exit_file" ]; then
        expected_exit=$(cat "$expected_exit_file")
    fi
    ok=1

    if [ ! -f "$expected" ]; then
        printf 'FAIL run/%s: missing %s\n' "$name" "$expected" >&2
        failures=$((failures + 1))
        continue
    fi

    "$BIN" run "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?

    if ! diff -u "$expected" "$tmp_out" >&2; then
        printf 'FAIL run/%s: stdout mismatch\n' "$name" >&2
        ok=0
    fi

    if [ -f "$expected_err" ]; then
        if ! diff -u "$expected_err" "$tmp_err" >&2; then
            printf 'FAIL run/%s: stderr mismatch\n' "$name" >&2
            ok=0
        fi
        if [ "$rc" -ne 1 ]; then
            printf 'FAIL run/%s: expected exit 1, got %s\n' "$name" "$rc" >&2
            ok=0
        fi
    else
        if [ -s "$tmp_err" ]; then
            printf 'FAIL run/%s: unexpected stderr:\n' "$name" >&2
            cat "$tmp_err" >&2
            ok=0
        fi
        if [ "$rc" -ne "$expected_exit" ]; then
            printf 'FAIL run/%s: expected exit %s, got %s\n' "$name" "$expected_exit" "$rc" >&2
            ok=0
        fi
    fi

    if [ "$ok" -eq 1 ]; then
        pass "run/$name"
    else
        failures=$((failures + 1))
    fi
done

# The example program must execute cleanly and print 55.
"$BIN" run examples/fib.xo >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 0 ] && [ ! -s "$tmp_err" ] && [ "$(cat "$tmp_out")" = "55" ]; then
    pass run_example_fib
else
    fail "run_example_fib: exit $rc out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

for src in tests/golden/emit/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/golden/emit/${name}.ll"
    ok=1

    if [ ! -f "$expected" ]; then
        printf 'FAIL emit/%s: missing %s\n' "$name" "$expected" >&2
        failures=$((failures + 1))
        continue
    fi

    "$BIN" llvm "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?

    if ! diff -u "$expected" "$tmp_out" >&2; then
        printf 'FAIL emit/%s: stdout mismatch\n' "$name" >&2
        ok=0
    fi
    if [ -s "$tmp_err" ]; then
        printf 'FAIL emit/%s: unexpected stderr:\n' "$name" >&2
        cat "$tmp_err" >&2
        ok=0
    fi
    if [ "$rc" -ne 0 ]; then
        printf 'FAIL emit/%s: expected exit 0, got %s\n' "$name" "$rc" >&2
        ok=0
    fi

    if [ "$ok" -eq 1 ]; then
        pass "emit/$name"
    else
        failures=$((failures + 1))
    fi
done

# Argument and missing-file errors for `xo run` and `xo llvm`.
for cmd in run llvm; do
    "$BIN" "$cmd" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -eq 2 ]; then
        pass "${cmd}_no_file"
    else
        fail "${cmd}_no_file: expected exit 2, got $rc"
    fi

    "$BIN" "$cmd" a b >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -eq 2 ]; then
        pass "${cmd}_two_files"
    else
        fail "${cmd}_two_files: expected exit 2, got $rc"
    fi

    "$BIN" "$cmd" tests/golden/run/no-such-file.xo >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -eq 1 ] && grep -q "cannot open" "$tmp_err"; then
        pass "${cmd}_missing"
    else
        fail "${cmd}_missing: exit $rc: $(cat "$tmp_err")"
    fi
done

if [ "$found" -eq 0 ]; then
    printf 'no run or emit golden tests found\n' >&2
    exit 1
fi

if [ "$failures" -ne 0 ]; then
    printf '%d run/emit test(s) failed\n' "$failures" >&2
    exit 1
fi

printf '%d run/emit tests passed\n' "$passed"
