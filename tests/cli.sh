#!/bin/sh
# Smoke tests for the `xo` CLI binary.

set -u

BIN="${1:-./build/debug/xo}"
failures=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
tmp_cache=$(mktemp -d)
export XO_CACHE_DIR="$tmp_cache"
trap 'rm -rf "$tmp_out" "$tmp_err" "$tmp_cache"' EXIT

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
check_case "run_missing"   1 '' "xo run: cannot open 'tests/golden/run/no-such-file.xo'" run tests/golden/run/no-such-file.xo
check_case "llvm_missing"  1 '' "xo llvm: cannot open 'tests/golden/emit/no-such-file.xo'" llvm tests/golden/emit/no-such-file.xo
check_case "build_missing" 1 '' "xo build: cannot open 'tests/golden/run/no-such-file.xo'" build tests/golden/run/no-such-file.xo
check_case "ir_missing"    1 '' "xo ir: cannot open 'tests/golden/ir/no-such-file.xo'" ir tests/golden/ir/no-such-file.xo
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
check_case "lex_missing"   1 '' "xo lex: cannot open 'tests/golden/lex/no-such-file.xo'" lex tests/golden/lex/no-such-file.xo
check_case "unknown_cmd"   2 '' "xo: unknown command 'bogus'" bogus
check_case "lex_dir"       1 '' "xo lex: cannot read 'tests/golden/lex'" lex tests/golden/lex
check_case "parse_dir"     1 '' "xo parse: cannot read 'tests/golden/parse'" parse tests/golden/parse
check_case "check_dir"     1 '' "xo check: cannot read 'tests/golden/check'" check tests/golden/check
check_case "help_check"    0 '  check <file>[[:space:]]+infer types' '' help
check_case "help_ir"       0 '  ir <file>[[:space:]]+print verified typed xo IR' '' help
check_case "help_llvm"     0 '  llvm <file>[[:space:]]+print verified LLVM IR' '' help
check_case "llvm_no_file"  2 '' 'xo llvm: expected exactly one <file>' llvm
check_case "llvm_two"      2 '' 'xo llvm: expected exactly one <file>' llvm a b
check_case "run_dir"       1 '' "xo run: cannot read 'tests/golden/run'" run tests/golden/run
check_case "llvm_dir"      1 '' "xo llvm: cannot read 'tests/golden/emit'" llvm tests/golden/emit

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
check_case "run_profile_json"   0 '^55$' '\{"mode":"run-profile","file":"examples/fib\.xo","hash":"[0-9a-f]{64}","compile_ns":\{.*"cache_hit":(true|false),"cache_hits":[0-9]+,"cache_misses":[0-9]+,"exec_ns":[0-9]+,"total_ns":[0-9]+,"alloc":\{.*\}\}$' run -p --json examples/fib.xo
check_case "run_json_no_prof"   2 '' "xo run: '--json' requires '-p' or '--profile'" run --json examples/fib.xo
check_case "run_bad_opt"        2 '' "xo run: unknown option '--bogus'" run --bogus examples/fib.xo

check_case "bench_fib"          0 '^55$' 'bench: examples/fib\.xo \(50 iters, batch 1, warmup' bench -n 50 examples/fib.xo
check_case "bench_sieve_json"   0 '\{"mode":"bench","file":"examples/sieve\.xo","hash":"[0-9a-f]{64}","iters":20,.*"rc_allocs":[1-9][0-9]*.*"rc_frees":[1-9][0-9]*' '' bench --iters=20 --json examples/sieve.xo
check_case "bench_quicksort"    0 'sorted: \|' 'bench: examples/quicksort\.xo \(20 iters' bench -n 20 examples/quicksort.xo
check_case "bench_gradebook"    0 'top student:   Ada' 'bench: examples/gradebook\.xo \(20 iters' bench -n 20 examples/gradebook.xo
check_case "bench_no_file"      2 '' 'xo bench: expected exactly one <file>' bench
check_case "bench_bad_n_zero"   2 '' "xo bench: '-n' requires a positive integer count" bench -n 0 examples/fib.xo
check_case "bench_bad_iters"    2 '' "xo bench: invalid iteration count 'nope'" bench --iters=nope examples/fib.xo
check_case "bench_bad_warmup"   2 '' "xo bench: invalid warmup count 'bad'" bench --warmup=bad examples/fib.xo
check_case "bench_bad_opt"      2 '' "xo bench: unknown option '--bogus'" bench --bogus examples/fib.xo

prof_bin=$(mktemp)
check_case "build_profile"      0 '' 'profile: examples/fib\.xo' build -p -o "$prof_bin" examples/fib.xo
check_case "build_profile_link" 0 '' '^  link ' build -p -o "$prof_bin" examples/fib.xo
check_case "build_profile_json" 0 '' '\{"mode":"build-profile","file":"examples/fib\.xo","hash":"[0-9a-f]{64}","compile_ns":\{.*"cache_hit":(true|false),"cache_hits":[0-9]+,"cache_misses":[0-9]+,"codegen_ns":[0-9]+,"link_ns":[0-9]+,"total_ns":[0-9]+\}$' build -p --json -o "$prof_bin" examples/fib.xo
check_case "build_json_no_prof" 2 '' "xo build: '--json' requires '-p' or '--profile'" build --json -o "$prof_bin" examples/fib.xo
if [ -x "$prof_bin" ] && [ "$("$prof_bin")" = "55" ]; then
    printf '  ok   build_profile_bin_runs\n'
else
    printf 'FAIL build_profile_bin_runs\n' >&2
    failures=$((failures + 1))
fi
rm -f "$prof_bin"

# Content-addressed BLAKE3 compile cache tests (isolated in $tmp_cache).
cache_dir=$(mktemp -d)
src_dir=$(mktemp -d)
bin_a=$(mktemp)
bin_b=$(mktemp)

XO_CACHE_DIR="$cache_dir" "$BIN" cache clear >"$tmp_out" 2>"$tmp_err"
check_case "cache_no_arg"       2 '' "xo cache: expected 'stats' or 'clear'" cache
check_case "cache_bad_subcmd"   2 '' "xo cache: unknown subcommand 'nope'" cache nope

# Cold miss -> warm hit across run, bench, and build.
XO_CACHE_DIR="$cache_dir" check_case "cache_run_miss" 0 '^55$' '"cache_hit":false' run -p --json examples/fib.xo
XO_CACHE_DIR="$cache_dir" check_case "cache_run_hit"  0 '^55$' '"cache_hit":true'  run -p --json examples/fib.xo
XO_CACHE_DIR="$cache_dir" check_case "cache_run_text_hit" 0 '^55$' '^  cache[[:space:]]+[1-9][0-9]* hit, 0 miss ' run -p examples/fib.xo

# `xo bench` and `xo build` share the exact same per-function `.o` files as `xo run`.
XO_CACHE_DIR="$cache_dir" check_case "cache_bench_hit"  0 '"cache_hit":true'  '' bench -n 10 --json examples/fib.xo
XO_CACHE_DIR="$cache_dir" check_case "cache_build_hit"  0 '' '"cache_hit":true'  build -p --json -o "$bin_a" examples/fib.xo
XO_CACHE_DIR="$cache_dir" check_case "cache_build_hit2" 0 '' '"cache_hit":true'  build -p --json -o "$bin_b" examples/fib.xo
if [ -x "$bin_a" ] && [ -x "$bin_b" ] && [ "$("$bin_a")" = "55" ] && [ "$("$bin_b")" = "55" ]; then
    printf '  ok   cache_build_bins_match\n'
else
    printf 'FAIL cache_build_bins_match\n' >&2
    failures=$((failures + 1))
fi

# Renaming locals/params/functions, adding comments, and moving the file still hit.
cat <<'EOF' >"$src_dir/a.xo"
/ std/io
$ helper = (n) {
    $ out = n + 1
    ^ out
}
io.print(helper(41))
EOF
cat <<'EOF' >"$src_dir/moved_b.xo"
; leading comment and different formatting
/ std/io
$ rename_me = (val) {
    $ result = val + 1   ; inline comment
    ^ result
}

io.print(rename_me(41))
EOF
XO_CACHE_DIR="$cache_dir" check_case "cache_canon_seed" 0 '^42$' '"cache_hit":false' run -p --json "$src_dir/a.xo"
XO_CACHE_DIR="$cache_dir" check_case "cache_canon_hit"  0 '^42$' '"cache_hit":true'  run -p --json "$src_dir/moved_b.xo"

# Changing literal value, string literal, or shape field name must miss.
cat <<'EOF' >"$src_dir/c_lit.xo"
/ std/io
$ helper = (n) {
    $ out = n + 2
    ^ out
}
io.print(helper(41))
EOF
XO_CACHE_DIR="$cache_dir" check_case "cache_lit_miss" 0 '^43$' '"cache_hit":false' run -p --json "$src_dir/c_lit.xo"

cat <<'EOF' >"$src_dir/s1.xo"
/ std/io
io.print("hello")
EOF
cat <<'EOF' >"$src_dir/s2.xo"
/ std/io
io.print("world")
EOF
XO_CACHE_DIR="$cache_dir" check_case "cache_str_seed" 0 '^hello$' '"cache_hit":false' run -p --json "$src_dir/s1.xo"
XO_CACHE_DIR="$cache_dir" check_case "cache_str_miss" 0 '^world$' '"cache_hit":false' run -p --json "$src_dir/s2.xo"

cat <<'EOF' >"$src_dir/sh1.xo"
/ std/io
% pt {
    ~ x = 1
}
io.print(pt{})
EOF
cat <<'EOF' >"$src_dir/sh2.xo"
/ std/io
% pt {
    ~ y = 1
}
io.print(pt{})
EOF
XO_CACHE_DIR="$cache_dir" check_case "cache_shape_seed" 0 '^pt\{ x: 1 \}$' '"cache_hit":false' run -p --json "$src_dir/sh1.xo"
XO_CACHE_DIR="$cache_dir" check_case "cache_shape_miss" 0 '^pt\{ y: 1 \}$' '"cache_hit":false' run -p --json "$src_dir/sh2.xo"

# --no-cache and XO_NO_CACHE=1 bypass the cache.
XO_CACHE_DIR="$cache_dir" check_case "cache_flag_bypass" 0 '^42$' '"cache_hit":false' run -p --json --no-cache "$src_dir/moved_b.xo"
XO_CACHE_DIR="$cache_dir" XO_NO_CACHE=1 check_case "cache_env_bypass" 0 '^42$' '"cache_hit":false' run -p --json "$src_dir/moved_b.xo"
XO_CACHE_DIR="$cache_dir" "$BIN" run -p --no-cache "$src_dir/moved_b.xo" >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 0 ] && [ "$(cat "$tmp_out")" = "42" ] && ! grep -q '^  cache ' "$tmp_err"; then
    printf '  ok   cache_flag_hides_line\n'
else
    printf 'FAIL cache_flag_hides_line: rc=%s out=%s err=%s\n' "$rc" "$(cat "$tmp_out")" "$(cat "$tmp_err")" >&2
    failures=$((failures + 1))
fi

# Warm cache hits on complex programs (lists, regions, RC, shapes, strings).
for ex in examples/sieve.xo examples/quicksort.xo examples/gradebook.xo; do
    XO_CACHE_DIR="$cache_dir" "$BIN" run "$ex" >"$tmp_out" 2>"$tmp_err"
    ex_out=$(cat "$tmp_out")
    XO_CACHE_DIR="$cache_dir" "$BIN" run -p --json "$ex" >"$tmp_out" 2>"$tmp_err"
    if [ "$(cat "$tmp_out")" = "$ex_out" ] && grep -q '"cache_hit":true' "$tmp_err"; then
        printf '  ok   cache_hit_%s\n' "$(basename "$ex" .xo)"
    else
        printf 'FAIL cache_hit_%s: %s\n' "$(basename "$ex" .xo)" "$(cat "$tmp_err")" >&2
        failures=$((failures + 1))
    fi
done

# Corrupt .o degrades gracefully to a miss and recovers.
XO_CACHE_DIR="$cache_dir" "$BIN" cache stats >"$tmp_out" 2>"$tmp_err"
if grep -q 'entries  [1-9]' "$tmp_out"; then
    printf '  ok   cache_stats_populated\n'
else
    printf 'FAIL cache_stats_populated: %s\n' "$(cat "$tmp_out")" >&2
    failures=$((failures + 1))
fi

XO_CACHE_DIR="$cache_dir" "$BIN" cache clear >"$tmp_out" 2>"$tmp_err"
XO_CACHE_DIR="$cache_dir" check_case "cache_corrupt_seed" 0 '^42$' '"cache_hit":false' run -p --json "$src_dir/a.xo"
corrupt_file=$(find "$cache_dir" -name '*.o' | head -n 1)
printf 'not-a-valid-obj' >"$corrupt_file"
XO_CACHE_DIR="$cache_dir" check_case "cache_corrupt_recovers" 0 '^42$' '"cache_hit":false' run -p --json "$src_dir/a.xo"
XO_CACHE_DIR="$cache_dir" check_case "cache_corrupt_rewritten" 0 '^42$' '"cache_hit":true' run -p --json "$src_dir/a.xo"

# Clear removes entries and stats drops to 0.
XO_CACHE_DIR="$cache_dir" check_case "cache_clear" 0 '^removed [1-9][0-9]* cached entr' '' cache clear
XO_CACHE_DIR="$cache_dir" check_case "cache_stats_empty" 0 'entries  0$' '' cache stats
XO_NO_CACHE=1 check_case "cache_stats_disabled" 0 '^cache: disabled$' '' cache stats

# Module system, embedded stdlib (`std/io`, `std/str`), privileged `/ runtime`,
# and cross-module cache invalidation.
mod_dir=$(mktemp -d)
mkdir -p "$mod_dir/pkg" "$mod_dir/sub"
cat <<'EOF' >"$mod_dir/math.xo"
% vec {
    ~ x = 0
    ~ y = 0
}
$ secret = 99
$ add = (a, b) {
    ^ a + b
}
# ANSWER = 42
$ msg = "from math"
\ add, ANSWER, msg, vec
EOF
cat <<'EOF' >"$mod_dir/pkg/a.xo"
$ from_a = () {
    ^ 10
}
\ from_a
EOF
cat <<'EOF' >"$mod_dir/pkg/b.xo"
$ from_b = () {
    ^ 20
}
\ from_b
EOF
cat <<'EOF' >"$mod_dir/app.xo"
/ std/io
/ std/str
/ ./math
/ ./pkg
% vec {
    ~ z = 7
}
io.print("sum={math.add(2, 3)} ans={math.ANSWER} s={str.from(9)}")
io.print(math.msg)
io.print(math.vec{ x: 1, y: 2 })
io.print(vec{})
io.print(pkg.from_a() + pkg.from_b())
EOF
XO_CACHE_DIR="$cache_dir" "$BIN" run -p --json "$mod_dir/app.xo" >"$tmp_out" 2>"$tmp_err"
if [ $? -eq 0 ] && [ "$(sed -n '1p' "$tmp_out")" = "sum=5 ans=42 s=9" ] &&
    [ "$(sed -n '5p' "$tmp_out")" = "30" ] && grep -q '"cache_hit":false' "$tmp_err"; then
    printf '  ok   mod_app_run_miss\n'
else
    printf 'FAIL mod_app_run_miss: out=%s err=%s\n' "$(cat "$tmp_out")" "$(cat "$tmp_err")" >&2
    failures=$((failures + 1))
fi
XO_CACHE_DIR="$cache_dir" check_case "mod_app_run_hit" 0 '^30$' '"cache_hit":true' run -p --json "$mod_dir/app.xo"
XO_CACHE_DIR="$cache_dir" "$BIN" build -o "$mod_dir/app_bin" "$mod_dir/app.xo" >"$tmp_out" 2>"$tmp_err"
if [ $? -eq 0 ] && [ -x "$mod_dir/app_bin" ] && [ "$(sed -n '5p' <<EOF
$("$mod_dir/app_bin")
EOF
)" = "30" ]; then
    printf '  ok   mod_app_build\n'
else
    printf 'FAIL mod_app_build: %s\n' "$(cat "$tmp_err")" >&2
    failures=$((failures + 1))
fi

# Editing an imported module must invalidate the BLAKE3 cache.
sed -i 's/a + b/a + b + 100/' "$mod_dir/math.xo"
XO_CACHE_DIR="$cache_dir" "$BIN" run -p --json "$mod_dir/app.xo" >"$tmp_out" 2>"$tmp_err"
if [ $? -eq 0 ] && [ "$(sed -n '1p' "$tmp_out")" = "sum=105 ans=42 s=9" ] &&
    grep -q '"cache_hit":false' "$tmp_err"; then
    printf '  ok   mod_cache_invalidation\n'
else
    printf 'FAIL mod_cache_invalidation: out=%s err=%s\n' "$(cat "$tmp_out")" "$(cat "$tmp_err")" >&2
    failures=$((failures + 1))
fi

# Privacy, privilege, free print removal, cycles, and scope restrictions.
printf '/ ./math\nmath.secret\n' >"$mod_dir/priv.xo"
check_case "mod_private_rejected" 1 '' "module 'math' does not export 'secret'" run "$mod_dir/priv.xo"

printf '/ ./math\n~ math.msg = "no"\n' >"$mod_dir/assign.xo"
check_case "mod_assign_rejected" 1 '' "cannot assign to exported binding of module 'math'" run "$mod_dir/assign.xo"

printf '/ runtime\nruntime.print_value(1)\n' >"$mod_dir/rt.xo"
check_case "mod_runtime_denied" 1 '' "importing 'runtime' is only allowed in std sources" run "$mod_dir/rt.xo"

printf 'print(1)\n' >"$mod_dir/free_print.xo"
check_case "mod_no_free_print" 1 '' "undefined name 'print'" run "$mod_dir/free_print.xo"

printf '/ ./cyc_b\n' >"$mod_dir/cyc_a.xo"
printf '/ ./cyc_a\n' >"$mod_dir/cyc_b.xo"
check_case "mod_cycle_rejected" 1 '' "cyclic import involving" run "$mod_dir/cyc_a.xo"

printf '$ f = () {\n  / std/io\n}\nf()\n' >"$mod_dir/nested_imp.xo"
check_case "mod_import_in_fn" 1 '' "imports are only allowed at file scope" run "$mod_dir/nested_imp.xo"

printf '$ f = () {\n  $ x = 1\n  \\ x\n}\nf()\n' >"$mod_dir/nested_exp.xo"
check_case "mod_export_in_fn" 1 '' "exports are only allowed at file scope" run "$mod_dir/nested_exp.xo"

# XO_STD_DIR override loads std/io from disk instead of #embed.
mkdir -p "$mod_dir/std"
cat <<'EOF' >"$mod_dir/std/io.xo"
/ runtime
$ print = (x) {
    runtime.print_value("OVERRIDE:{x}")
}
\ print
EOF
printf '/ std/io\nio.print(7)\n' >"$mod_dir/override_use.xo"
XO_STD_DIR="$mod_dir/std" XO_CACHE_DIR="$cache_dir" check_case "mod_std_dir_override" 0 '^OVERRIDE:7$' '' run "$mod_dir/override_use.xo"

# Arguments after `--` reach the program, in `xo run` and in a built binary.
printf '/ std/io\n/ std/os\nio.print(os.args())\n' >"$mod_dir/args.xo"
check_case "run_args" 0 '^\["-n", "b c", "--"\]$' '' run "$mod_dir/args.xo" -- -n 'b c' --
check_case "run_no_args" 0 '^\[\]$' '' run "$mod_dir/args.xo"
check_case "build_args" 0 '' '' build "$mod_dir/args.xo" -o "$mod_dir/args"
if [ "$("$mod_dir/args" -n 'b c' --)" = '["-n", "b c", "--"]' ]; then
    printf '  ok   built_args\n'
else
    printf 'FAIL built_args\n' >&2
    failures=$((failures + 1))
fi

rm -rf "$mod_dir"
rm -rf "$cache_dir" "$src_dir" "$bin_a" "$bin_b"

if [ "$failures" -ne 0 ]; then
    printf '%d CLI check(s) failed\n' "$failures" >&2
    exit 1
fi
