#!/bin/sh
# Golden tests for `xo lex`.
#
# Each tests/golden/lex/<name>.xo is lexed with the debug binary. Stdout must match
# tests/golden/lex/<name>.tokens exactly. Diagnostics are not compared byte for byte:
# a non-empty stderr must come with a non-zero exit status, and a clean file
# must exit 0. Tokens are still required when the lexer reports errors.
# When tests/golden/lex/<name>.stderr exists, stderr must also match it exactly
# (and, being non-empty, still requires a non-zero exit status).

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0
found=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -f "$tmp_out" "$tmp_err"' EXIT

for src in tests/golden/lex/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/golden/lex/${name}.tokens"
    expected_err="tests/golden/lex/${name}.stderr"

    if [ ! -f "$expected" ]; then
        printf 'FAIL %s: missing %s\n' "$name" "$expected" >&2
        failures=$((failures + 1))
        continue
    fi

    "$BIN" lex "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    ok=1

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

if [ "$found" -eq 0 ]; then
    printf 'no lexer golden tests found\n' >&2
    exit 1
fi

if [ "$failures" -ne 0 ]; then
    printf '%d lexer golden test(s) failed\n' "$failures" >&2
    exit 1
fi

printf '%d lexer golden tests passed\n' "$passed"
