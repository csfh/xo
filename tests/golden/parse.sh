#!/bin/sh
# Golden tests for `xo parse`.
#
# Each tests/golden/parse/<name>.xo is parsed with the debug binary. Stdout must
# match tests/golden/parse/<name>.ast. When tests/golden/parse/<name>.stderr exists, stderr
# must match it and the exit status must be 1. Otherwise stderr must be empty
# and the exit status must be 0. The tree is still required when the parser
# reports errors.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0
found=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -f "$tmp_out" "$tmp_err"' EXIT

for src in tests/golden/parse/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/golden/parse/${name}.ast"
    expected_err="tests/golden/parse/${name}.stderr"
    ok=1

    # 1001 nested parens dump to about 2MB of indentation. Check the
    # diagnostic and that a tree was printed, instead of storing that dump.
    if [ "$name" = "nest_deep" ]; then
        "$BIN" parse "$src" >"$tmp_out" 2>"$tmp_err"
        rc=$?
        if [ "$rc" -ne 1 ]; then
            printf 'FAIL %s: expected exit 1, got %s\n' "$name" "$rc" >&2
            ok=0
        fi
        if ! grep -q "nesting too deep" "$tmp_err"; then
            printf 'FAIL %s: missing nesting diagnostic\n' "$name" >&2
            cat "$tmp_err" >&2
            ok=0
        fi
        if [ -f "$expected_err" ] && ! diff -u "$expected_err" "$tmp_err" >&2; then
            printf 'FAIL %s: stderr mismatch\n' "$name" >&2
            ok=0
        fi
        if ! grep -q "^(file " "$tmp_out"; then
            printf 'FAIL %s: expected a tree on stdout\n' "$name" >&2
            ok=0
        fi
        if [ "$ok" -eq 1 ]; then
            printf '  ok   %s\n' "$name"
            passed=$((passed + 1))
        else
            failures=$((failures + 1))
        fi
        continue
    fi

    if [ ! -f "$expected" ]; then
        printf 'FAIL %s: missing %s\n' "$name" "$expected" >&2
        failures=$((failures + 1))
        continue
    fi

    "$BIN" parse "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?

    if ! diff -u "$expected" "$tmp_out" >&2; then
        printf 'FAIL %s: stdout mismatch\n' "$name" >&2
        ok=0
    fi

    if [ -f "$expected_err" ]; then
        if ! diff -u "$expected_err" "$tmp_err" >&2; then
            printf 'FAIL %s: stderr mismatch\n' "$name" >&2
            ok=0
        fi
        if [ "$rc" -ne 1 ]; then
            printf 'FAIL %s: expected exit 1, got %s\n' "$name" "$rc" >&2
            ok=0
        fi
    else
        if [ -s "$tmp_err" ]; then
            printf 'FAIL %s: unexpected stderr:\n' "$name" >&2
            cat "$tmp_err" >&2
            ok=0
        fi
        if [ "$rc" -ne 0 ]; then
            printf 'FAIL %s: expected exit 0, got %s\n' "$name" "$rc" >&2
            ok=0
        fi
    fi

    if [ "$ok" -eq 1 ]; then
        printf '  ok   %s\n' "$name"
        passed=$((passed + 1))
    else
        failures=$((failures + 1))
    fi
done

"$BIN" parse >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 2 ]; then
    printf '  ok   parse_no_file\n'
    passed=$((passed + 1))
else
    printf 'FAIL parse_no_file: expected exit 2, got %s\n' "$rc" >&2
    failures=$((failures + 1))
fi

"$BIN" parse a b >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 2 ]; then
    printf '  ok   parse_two_files\n'
    passed=$((passed + 1))
else
    printf 'FAIL parse_two_files: expected exit 2, got %s\n' "$rc" >&2
    failures=$((failures + 1))
fi

"$BIN" parse tests/golden/parse/no-such-file.xo >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && grep -q "cannot open" "$tmp_err"; then
    printf '  ok   parse_missing\n'
    passed=$((passed + 1))
else
    printf 'FAIL parse_missing: exit %s\n' "$rc" >&2
    cat "$tmp_err" >&2
    failures=$((failures + 1))
fi

if [ "$found" -eq 0 ]; then
    printf 'no parser golden tests found\n' >&2
    exit 1
fi

if [ "$failures" -ne 0 ]; then
    printf '%d parser test(s) failed\n' "$failures" >&2
    exit 1
fi

printf '%d parser tests passed\n' "$passed"
