#!/bin/sh
# End-to-end AOT tests for `xo build`.
#
# Builds native executables with the debug `xo` binary (so the compiler runs
# under ASan/UBSan/LSan while the emitted user binaries link the standalone
# PIC runtime object build/runtime/xo_rt.o), executes them, and verifies
# their stdout and exit status match both the `.stdout` goldens and `xo run`.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0

tmp_dir=$(mktemp -d)
tmp_out=$(mktemp)
tmp_run=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -rf "$tmp_dir" "$tmp_out" "$tmp_run" "$tmp_err"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

build_and_compare() {
    label=$1
    src=$2
    expected=$3
    out_bin="$tmp_dir/${label}"

    "$BIN" build "$src" -o "$out_bin" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -ne 0 ] || [ -s "$tmp_out" ] || [ -s "$tmp_err" ]; then
        fail "build/$label: build failed (exit $rc) out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
        return
    fi

    "$out_bin" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    ok=1
    if [ "$rc" -ne 0 ]; then
        printf 'FAIL build/%s: binary exited %s\n' "$label" "$rc" >&2
        ok=0
    fi
    if [ -s "$tmp_err" ]; then
        printf 'FAIL build/%s: unexpected binary stderr: %s\n' "$label" "$(cat "$tmp_err")" >&2
        ok=0
    fi
    if ! diff -u "$expected" "$tmp_out" >&2; then
        printf 'FAIL build/%s: stdout mismatch vs golden\n' "$label" >&2
        ok=0
    fi

    "$BIN" run "$src" >"$tmp_run" 2>"$tmp_err"
    run_rc=$?
    if [ "$run_rc" -ne 0 ] || ! diff -u "$tmp_run" "$tmp_out" >&2; then
        printf 'FAIL build/%s: stdout mismatch vs xo run (exit %s)\n' "$label" "$run_rc" >&2
        ok=0
    fi

    if [ "$ok" -eq 1 ]; then
        pass "build/$label"
    else
        failures=$((failures + 1))
    fi
}

# Build and run examples/fib.xo using the default output name (stem in cwd).
fib_bin="$tmp_dir/fib"
(
    cd "$tmp_dir" || exit 1
    "$OLDPWD/$BIN" build "$OLDPWD/examples/fib.xo"
) >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 0 ] && [ -x "$fib_bin" ] && [ ! -s "$tmp_err" ] &&
    [ "$("$fib_bin")" = "55" ]; then
    pass build/default_output_example_fib
else
    fail "build/default_output_example_fib: exit $rc err=$(cat "$tmp_err")"
fi

# Representative suite covering types, control flow, specialization,
# saturating float casts, NaN inequality, constants, and unit output.
for name in \
    fib \
    recursion \
    specialize \
    signed_unsigned \
    casts \
    fp_to_int_sat \
    nan_eq \
    loops \
    match \
    constants \
    negative_literals \
    short_circuit \
    ret_i8 \
    ret_ui8 \
    ret_f32 \
    return_in_loop_match \
    bool_false \
    ui64_max \
    float_roundtrip \
    unit \
    shape_point \
    shape_loop \
    shape_large \
    shape_specialize \
    shape_recurse \
    shape_copy \
    shape_return \
    shape_empty \
    strings \
    str_match \
    str_shapes \
    str_return \
    print_builtin \
    print_and_return \
    print_and_return_bool; do
    build_and_compare "$name" "tests/run/${name}.xo" "tests/run/${name}.stdout"
done

# Check error: prints diagnostics with notes, exits 1, creates no output binary.
bad_bin="$tmp_dir/should_not_exist"
"$BIN" build tests/run/check_error.xo -o "$bad_bin" >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && [ ! -e "$bad_bin" ] && [ ! -s "$tmp_out" ] &&
    diff -u tests/run/check_error.stderr "$tmp_err" >&2; then
    pass build/check_error
else
    fail "build/check_error: exit $rc exists=$([ -e "$bad_bin" ] && echo yes || echo no) err=$(cat "$tmp_err")"
fi

# Wrong arguments must exit 2.
for case in \
    "no_args|" \
    "two_files|a b" \
    "missing_out_arg|examples/fib.xo -o" \
    "duplicate_out|examples/fib.xo -o a -o b" \
    "unknown_flag|--bogus examples/fib.xo"; do
    label=${case%%|*}
    args=${case#*|}
    # shellcheck disable=SC2086
    "$BIN" build $args >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -eq 2 ]; then
        pass "build/$label"
    else
        fail "build/$label: expected exit 2, got $rc"
    fi
done

if [ "$failures" -ne 0 ]; then
    printf '%d build test(s) failed\n' "$failures" >&2
    exit 1
fi

printf '%d build tests passed\n' "$passed"
