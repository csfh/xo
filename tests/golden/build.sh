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
tmp_cache=$(mktemp -d)
export XO_CACHE_DIR="$tmp_cache"
trap 'rm -rf "$tmp_dir" "$tmp_out" "$tmp_run" "$tmp_err" "$tmp_cache"' EXIT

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
    expected_exit_file="tests/golden/run/${label}.exit"
    expected_exit=0
    if [ -f "$expected_exit_file" ]; then
        expected_exit=$(cat "$expected_exit_file")
    fi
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
    if [ "$rc" -ne "$expected_exit" ]; then
        printf 'FAIL build/%s: binary exited %s (expected %s)\n' "$label" "$rc" "$expected_exit" >&2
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
    if [ "$run_rc" -ne "$expected_exit" ] || ! diff -u "$tmp_run" "$tmp_out" >&2; then
        printf 'FAIL build/%s: mismatch vs xo run (run_rc=%s expected=%s)\n' "$label" "$run_rc" "$expected_exit" >&2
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
    shapes_eq_const \
    assign_paths \
    objects \
    bytes_dur_loc \
    strings \
    str_match \
    str_shapes \
    str_return \
    print_builtin \
    print_and_return \
    print_and_return_bool \
    lists \
    lists_shapes \
    lists_region_rc \
    lists_rc_edges \
    rc_borrow_edges \
    for_in \
    interp \
    closures \
    closures_dynamic \
    closures_rc \
    closure_result \
    results \
    unions \
    option \
    map \
    str_ops \
    sums_rc \
    effects \
    effects_rc \
    contracts \
    tasks \
    tasks_stress \
    tasks_detached_nonzero; do
    build_and_compare "$name" "tests/golden/run/${name}.xo" "tests/golden/run/${name}.stdout"
done

# Bounds checks on list.get / list.set must trap in both `xo run` and `xo build`.
# Run expected-trap processes under ptrace so SIGILL is intercepted cleanly
# without invoking systemd-coredump (which fires desktop crash notifications).
# shellcheck source=../run_trap.sh
. "$(dirname "$0")/../run_trap.sh"

for case in \
    "trap_oob_read|\$ xs = [1, 2, 3]
^ xs[3]" \
    "trap_oob_write|~ xs = [1, 2, 3]
~ xs[3] = 9
^ 0" \
    "trap_neg_read|\$ xs = [1, 2, 3]
^ xs[-1]" \
    "trap_neg_write|~ xs = [1, 2, 3]
~ xs[-1] = 9
^ 0" \
    "trap_str_oob|\$ s = 'abc'
^ s[3]" \
    "trap_str_neg|\$ s = 'abc'
^ s[-1]"; do
    label=${case%%|*}
    src=${case#*|}
    trap_xo="$tmp_dir/${label}.xo"
    trap_bin="$tmp_dir/${label}"
    printf '%s\n' "$src" >"$trap_xo"
    run_trap "$BIN" run "$trap_xo" >"$tmp_out" 2>"$tmp_err"
    run_rc=$?
    "$BIN" build "$trap_xo" -o "$trap_bin" >"$tmp_out" 2>"$tmp_err"
    build_rc=$?
    bin_rc=0
    if [ "$build_rc" -eq 0 ] && [ -x "$trap_bin" ]; then
        run_trap "$trap_bin" >"$tmp_out" 2>"$tmp_err"
        bin_rc=$?
    fi
    if [ "$run_rc" -gt 128 ] && [ "$build_rc" -eq 0 ] && [ "$bin_rc" -gt 128 ]; then
        pass "build/$label"
    else
        fail "build/$label: run_rc=$run_rc build_rc=$build_rc bin_rc=$bin_rc"
    fi
done

# Top-level `^` never auto-prints; it infers the process exit code:
# unit -> 0, int -> value (low 8 bits), anything else -> 1 (with RC release).
for case in \
    "exit_implicit_unit|0||\$ x = 1" \
    "exit_bare_return|0||^" \
    "exit_int_0|0||^ 0" \
    "exit_int_42|42||^ 42" \
    "exit_ui8_255|255||^ <ui8> 255" \
    "exit_i8_neg1|255||^ <i8> -1" \
    "exit_i64_wrap|44||^ <i64> 300" \
    "exit_bool_true|1||^ |" \
    "exit_bool_false|1||^ _" \
    "exit_float|1||^ 1.5" \
    "exit_str_lit|1||^ 'oops'" \
    "exit_str_rc|1||\$ n = 42
^ \"interp {n}\"" \
    "exit_list_rc|1||^ [1, 2, 3]" \
    "exit_shape|1||% pt {
  ~ x = 1
}
^ pt{}" \
    "exit_print_and_7|7|hi|/ std/io
io.print('hi')
^ 7"; do
    label=${case%%|*}
    rest=${case#*|}
    want_rc=${rest%%|*}
    rest=${rest#*|}
    want_out=${rest%%|*}
    src=${rest#*|}
    ex_xo="$tmp_dir/${label}.xo"
    ex_bin="$tmp_dir/${label}"
    printf '%s\n' "$src" >"$ex_xo"
    "$BIN" run "$ex_xo" >"$tmp_run" 2>"$tmp_err"
    run_rc=$?
    "$BIN" build "$ex_xo" -o "$ex_bin" >"$tmp_out" 2>"$tmp_err"
    build_rc=$?
    bin_rc=999
    if [ "$build_rc" -eq 0 ] && [ -x "$ex_bin" ]; then
        "$ex_bin" >"$tmp_out" 2>"$tmp_err"
        bin_rc=$?
    fi
    if [ "$run_rc" -eq "$want_rc" ] && [ "$build_rc" -eq 0 ] && [ "$bin_rc" -eq "$want_rc" ] &&
        [ "$(cat "$tmp_run")" = "$want_out" ] && [ "$(cat "$tmp_out")" = "$want_out" ]; then
        pass "build/$label"
    else
        fail "build/$label: want_rc=$want_rc run_rc=$run_rc bin_rc=$bin_rc build_rc=$build_rc run_out=$(cat "$tmp_run") bin_out=$(cat "$tmp_out")"
    fi
done

# Contracts that fail trap the same way from `xo run` and from a built binary,
# and leave nothing behind: the binaries are linked with ASan, UBSan and LSan,
# whose reports would land on stderr.
asan_cc="$tmp_dir/asan-cc"
printf '#!/bin/sh\nexec %s -fsanitize=address,undefined "$@"\n' "${CC:-cc}" >"$asan_cc"
chmod +x "$asan_cc"
for name in \
    contracts \
    contract_pre \
    contract_post \
    contract_err \
    contract_shape \
    contract_field \
    contract_loop \
    contract_loop_entry \
    contract_method \
    contract_leak \
    effects \
    effects_rc \
    effects_top_err \
    closures_rc \
    shapes_eq_const \
    assign_paths \
    objects \
    bytes_dur_loc \
    closure_result \
    option \
    map \
    str_ops \
    top_err \
    tasks \
    tasks_stress \
    tasks_top_err \
    tasks_detached_err \
    tasks_double_join; do
    src="tests/golden/run/${name}.xo"
    expected="tests/golden/run/${name}.stdout"
    expected_err="tests/golden/run/${name}.stderr"
    want_rc=0
    if [ -f "$expected_err" ]; then
        want_rc=1
    else
        expected_err=/dev/null
    fi
    out_bin="$tmp_dir/${name}_asan"
    if ! CC="$asan_cc" "$BIN" build "$src" -o "$out_bin" >"$tmp_out" 2>"$tmp_err"; then
        fail "build/asan_$name: build failed: $(cat "$tmp_err")"
        continue
    fi
    # Ignoring stacks and registers, a leak report does not depend on what
    # happens to be left in them when the program ends.
    LSAN_OPTIONS=use_stacks=0:use_registers=0 "$out_bin" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -eq "$want_rc" ] && diff -u "$expected" "$tmp_out" >&2 &&
        diff -u "$expected_err" "$tmp_err" >&2; then
        pass "build/asan_$name"
    else
        fail "build/asan_$name: exit $rc (expected $want_rc)"
    fi
done

# Check error: prints diagnostics with notes, exits 1, creates no output binary.
bad_bin="$tmp_dir/should_not_exist"
"$BIN" build tests/golden/run/check_error.xo -o "$bad_bin" >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && [ ! -e "$bad_bin" ] && [ ! -s "$tmp_out" ] &&
    diff -u tests/golden/run/check_error.stderr "$tmp_err" >&2; then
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
