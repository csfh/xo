#!/bin/sh
# Golden tests for `xo lex`.
#
# Each tests/lex/<name>.xo is lexed with the debug binary. Stdout must match
# tests/lex/<name>.tokens exactly. Diagnostics are not compared byte for byte:
# a non-empty stderr must come with a non-zero exit status, and a clean file
# must exit 0. Tokens are still required when the lexer reports errors.
# When tests/lex/<name>.stderr exists, stderr must also match it exactly
# (and, being non-empty, still requires a non-zero exit status).

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0
found=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -f "$tmp_out" "$tmp_err"' EXIT

for src in tests/lex/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/lex/${name}.tokens"
    expected_err="tests/lex/${name}.stderr"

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

    if [ -f "$expected_err" ] && ! diff -u "$expected_err" "$tmp_err" >&2; then
        printf 'FAIL %s: stderr mismatch\n' "$name" >&2
        ok=0
    fi

    if [ -s "$tmp_err" ]; then
        if [ "$rc" -eq 0 ]; then
            printf 'FAIL %s: diagnostics on stderr but exit 0\n' "$name" >&2
            ok=0
        fi
    elif [ "$rc" -ne 0 ]; then
        printf 'FAIL %s: exit %s with no diagnostics\n' "$name" "$rc" >&2
        ok=0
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
