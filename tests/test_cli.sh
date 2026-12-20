#!/bin/sh
# Smoke tests for the `xo` CLI binary.

set -u

BIN="${1:-./build/debug/xo}"
failures=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -f "$tmp_out" "$tmp_err"' EXIT

check_case() {
    name=$1
    expected_rc=$2
    out_pat=$3
    err_pat=$4
    shift 4

    "$BIN" "$@" >"$tmp_out" 2>"$tmp_err"
    rc=$?

    ok=1
    if [ "$rc" -ne "$expected_rc" ]; then
        printf 'FAIL %s: expected exit %s, got %s\n' "$name" "$expected_rc" "$rc" >&2
        ok=0
    fi

    if [ -z "$out_pat" ]; then
        if [ -s "$tmp_out" ]; then
            printf 'FAIL %s: expected empty stdout, got: %s\n' "$name" "$(cat "$tmp_out")" >&2
            ok=0
        fi
    elif ! grep -Eq "$out_pat" "$tmp_out"; then
        printf 'FAIL %s: stdout did not match /%s/: %s\n' "$name" "$out_pat" "$(cat "$tmp_out")" >&2
        ok=0
    fi

    if [ -z "$err_pat" ]; then
        if [ -s "$tmp_err" ]; then
            printf 'FAIL %s: expected empty stderr, got: %s\n' "$name" "$(cat "$tmp_err")" >&2
            ok=0
        fi
    elif ! grep -Eq "$err_pat" "$tmp_err"; then
        printf 'FAIL %s: stderr did not match /%s/: %s\n' "$name" "$err_pat" "$(cat "$tmp_err")" >&2
        ok=0
    fi

    if [ "$ok" -eq 1 ]; then
        printf '  ok   %s\n' "$name"
    else
        failures=$((failures + 1))
    fi
}

check_case "version"       0 '^xo 0\.1\.0 \(LLVM [0-9]+\.[0-9]+\.[0-9]+\)$' '' version
check_case "run_missing"   1 '' "xo run: cannot open 'tests/run/no-such-file.xo'" run tests/run/no-such-file.xo
check_case "emit_missing"  1 '' "xo emit-ir: cannot open 'tests/emit/no-such-file.xo'" emit-ir tests/emit/no-such-file.xo
check_case "build_missing" 1 '' "xo build: cannot open 'tests/run/no-such-file.xo'" build tests/run/no-such-file.xo
check_case "ir_missing"    1 '' "xo ir: cannot open 'tests/ir/no-such-file.xo'" ir tests/ir/no-such-file.xo
check_case "help"          0 'usage: xo <command> \[args\]' '' help
check_case "help_lists"    0 '  help[[:space:]]+show this help message' '' help
check_case "flag_h"        0 'usage: xo <command> \[args\]' '' -h
check_case "flag_help"     0 'usage: xo <command> \[args\]' '' --help
check_case "no_args"       2 '' 'usage: xo <command> \[args\]'
check_case "run_no_file"   2 '' 'xo run: expected exactly one <file>' run
check_case "ir_no_file"    2 '' 'xo ir: expected exactly one <file>' ir
check_case "ir_two_files"  2 '' 'xo ir: expected exactly one <file>' ir a b
check_case "build_no_file" 2 '' 'xo build: expected exactly one <file>' build
check_case "build_bad_opt" 2 '' "xo build: unknown option '-x'" build -x examples/fib.xo
check_case "run_two_files" 2 '' 'xo run: expected exactly one <file>' run a b
check_case "lex_no_file"   2 '' 'xo lex: expected exactly one <file>' lex
check_case "lex_two_files" 2 '' 'xo lex: expected exactly one <file>' lex a b
check_case "lex_missing"   1 '' "xo lex: cannot open 'tests/lex/no-such-file.xo'" lex tests/lex/no-such-file.xo
check_case "unknown_cmd"   2 '' "xo: unknown command 'bogus'" bogus
check_case "lex_dir"       1 '' "xo lex: cannot read 'tests/lex'" lex tests/lex
check_case "parse_dir"     1 '' "xo parse: cannot read 'tests/parse'" parse tests/parse
check_case "check_dir"     1 '' "xo check: cannot read 'tests/check'" check tests/check
check_case "help_check"    0 '  check <file>[[:space:]]+infer types' '' help
check_case "help_ir"       0 '  ir <file>[[:space:]]+print verified typed xo IR' '' help
check_case "help_emit_ir"  0 '  emit-ir <file>[[:space:]]+print verified LLVM IR' '' help
check_case "emit_no_file"  2 '' 'xo emit-ir: expected exactly one <file>' emit-ir
check_case "emit_two"      2 '' 'xo emit-ir: expected exactly one <file>' emit-ir a b
check_case "run_dir"       1 '' "xo run: cannot read 'tests/run'" run tests/run
check_case "emit_dir"      1 '' "xo emit-ir: cannot read 'tests/emit'" emit-ir tests/emit

# A directory opens and seeks like a file but cannot be read. It must be a
# read error, never a giant allocation reported as "out of memory".
for cmd in lex parse check; do
    "$BIN" "$cmd" tests >"$tmp_out" 2>"$tmp_err"
    if grep -q "out of memory" "$tmp_err"; then
        printf 'FAIL %s_dir_not_oom: %s\n' "$cmd" "$(cat "$tmp_err")" >&2
        failures=$((failures + 1))
    else
        printf '  ok   %s_dir_not_oom\n' "$cmd"
    fi
done

# A pipe cannot be seeked, but its bytes must still be read.
printf '~ x = 1\n' | "$BIN" parse /dev/stdin >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 0 ] && [ ! -s "$tmp_err" ] && grep -q '(ident #3 1:3 "x")' "$tmp_out"; then
    printf '  ok   parse_pipe\n'
else
    printf 'FAIL parse_pipe: exit %s: %s\n' "$rc" "$(cat "$tmp_err")" >&2
    failures=$((failures + 1))
fi

# Past TOKEN_COL_MAX columns saturate, so the driver orders diagnostics by
# byte offset: the parser's "missing separator" comes before the lexer's
# "unexpected character" later on the same line.
long_line=$(mktemp)
{ head -c 16777214 /dev/zero | tr '\0' ' '; printf '$x `\n'; } >"$long_line"
"$BIN" parse "$long_line" >"$tmp_out" 2>"$tmp_err"
first=$(sed -n 1p "$tmp_err")
second=$(sed -n 2p "$tmp_err")
rm -f "$long_line"
case "$first|$second" in
*"missing separator after leader"*"|"*"unexpected character"*)
    printf '  ok   parse_long_line_diag_order\n' ;;
*)
    printf 'FAIL parse_long_line_diag_order: %s\n' "$(cat "$tmp_err")" >&2
    failures=$((failures + 1)) ;;
esac

# Profiling flags (-p / --profile / --json) and `xo bench`.
check_case "run_profile_short"  0 '^55$' 'profile: examples/fib\.xo' run -p examples/fib.xo
check_case "run_profile_exec"   0 '^55$' '^  exec ' run -p examples/fib.xo
check_case "run_profile_alloc"  0 '^55$' '^  alloc:' run -p examples/fib.xo
check_case "run_profile_long"   0 '^55$' 'profile: examples/fib\.xo' run --profile examples/fib.xo
check_case "run_profile_json"   0 '^55$' '\{"mode":"run-profile","file":"examples/fib\.xo","compile_ns":\{.*"exec_ns":[0-9]+,"total_ns":[0-9]+,"alloc":\{.*\}\}$' run -p --json examples/fib.xo
check_case "run_json_no_prof"   2 '' "xo run: '--json' requires '-p' or '--profile'" run --json examples/fib.xo
check_case "run_bad_opt"        2 '' "xo run: unknown option '--bogus'" run --bogus examples/fib.xo

check_case "bench_fib"          0 '^55$' 'bench: examples/fib\.xo \(50 iters, batch 1, warmup' bench -n 50 examples/fib.xo
check_case "bench_sieve_json"   0 '\{"mode":"bench","file":"examples/sieve\.xo","iters":20,.*"rc_allocs":[1-9][0-9]*.*"rc_frees":[1-9][0-9]*' '' bench --iters=20 --json examples/sieve.xo
check_case "bench_quicksort"    0 'sorted: \|' 'bench: examples/quicksort\.xo \(20 iters' bench -n 20 examples/quicksort.xo
check_case "bench_gradebook"    0 '^Ada$' 'bench: examples/gradebook\.xo \(20 iters' bench -n 20 examples/gradebook.xo
check_case "bench_no_file"      2 '' 'xo bench: expected exactly one <file>' bench
check_case "bench_bad_n_zero"   2 '' "xo bench: '-n' requires a positive integer count" bench -n 0 examples/fib.xo
check_case "bench_bad_iters"    2 '' "xo bench: invalid iteration count 'nope'" bench --iters=nope examples/fib.xo
check_case "bench_bad_warmup"   2 '' "xo bench: invalid warmup count 'bad'" bench --warmup=bad examples/fib.xo
check_case "bench_bad_opt"      2 '' "xo bench: unknown option '--bogus'" bench --bogus examples/fib.xo

prof_bin=$(mktemp)
check_case "build_profile"      0 '' 'profile: examples/fib\.xo' build -p -o "$prof_bin" examples/fib.xo
check_case "build_profile_link" 0 '' '^  link ' build -p -o "$prof_bin" examples/fib.xo
check_case "build_profile_json" 0 '' '\{"mode":"build-profile","file":"examples/fib\.xo","compile_ns":\{.*"codegen_ns":[0-9]+,"link_ns":[0-9]+,"total_ns":[0-9]+\}$' build -p --json -o "$prof_bin" examples/fib.xo
check_case "build_json_no_prof" 2 '' "xo build: '--json' requires '-p' or '--profile'" build --json -o "$prof_bin" examples/fib.xo
if [ -x "$prof_bin" ] && [ "$("$prof_bin")" = "55" ]; then
    printf '  ok   build_profile_bin_runs\n'
else
    printf 'FAIL build_profile_bin_runs\n' >&2
    failures=$((failures + 1))
fi
rm -f "$prof_bin"

if [ "$failures" -ne 0 ]; then
    printf '%d CLI check(s) failed\n' "$failures" >&2
    exit 1
fi
