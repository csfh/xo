#!/bin/sh
# Golden tests for `xo ir`.
#
# Each tests/golden/ir/<name>.xo is lowered, verified, and dumped with the debug
# binary. Stdout must match tests/golden/ir/<name>.ir, stderr must be empty, and the
# exit status must be 0. The last cases check CLI error handling.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0
found=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -f "$tmp_out" "$tmp_err"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

for src in tests/golden/ir/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/golden/ir/${name}.ir"
    ok=1

    if [ ! -f "$expected" ]; then
        printf 'FAIL %s: missing %s\n' "$name" "$expected" >&2
        failures=$((failures + 1))
        continue
    fi

    "$BIN" ir "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?

    if ! diff -u "$expected" "$tmp_out" >&2; then
        printf 'FAIL %s: stdout mismatch\n' "$name" >&2
        ok=0
    fi
    if [ -s "$tmp_err" ]; then
        printf 'FAIL %s: unexpected stderr:\n' "$name" >&2
        cat "$tmp_err" >&2
        ok=0
    fi
    if [ "$rc" -ne 0 ]; then
        printf 'FAIL %s: expected exit 0, got %s\n' "$name" "$rc" >&2
        ok=0
    fi

    if [ "$ok" -eq 1 ]; then
        pass "$name"
    else
        failures=$((failures + 1))
    fi
done

"$BIN" ir >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 2 ]; then
    pass ir_no_file
else
    fail "ir_no_file: expected exit 2, got $rc"
fi

"$BIN" ir a b >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 2 ]; then
    pass ir_two_files
else
    fail "ir_two_files: expected exit 2, got $rc"
fi

"$BIN" ir tests/golden/ir/no-such-file.xo >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && grep -q "cannot open" "$tmp_err"; then
    pass ir_missing
else
    fail "ir_missing: exit $rc: $(cat "$tmp_err")"
fi

if [ "$found" -eq 0 ]; then
    printf 'no ir golden tests found\n' >&2
    exit 1
fi

if [ "$failures" -ne 0 ]; then
    printf '%d ir test(s) failed\n' "$failures" >&2
    exit 1
fi

printf '%d ir tests passed\n' "$passed"
