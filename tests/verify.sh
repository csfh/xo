#!/bin/sh
# Tests for `xo verify`.
#
# The `--emit-smt` cases always run. The rest needs z3 in PATH and is skipped
# without it.
#
#   tests/golden/verify/<name>.xo      verified; output must match <name>.verify,
#                                      counterexample values aside (versions
#                                      of z3 differ in which they pick)
#   tests/golden/verify/traps/*.xo     fail at run time, so must not be proven
#   tests/golden/run/contract_*.xo     likewise
#
# For the last two, traps/<name>.verdicts says of each function whether it is
# proven ("ok") or not ("unproven"): another function being unproven must not
# hide that the one which fails came out "ok".

set -u

# shellcheck source=run_trap.sh
. "$(dirname "$0")/run_trap.sh"

BIN="${1:-./build/debug/xo}"
dir=tests/golden/verify
failures=0
passed=0

tmp_dir=$(mktemp -d)
tmp_out=$(mktemp)
tmp_err=$(mktemp)
tmp_cache=$(mktemp -d)
export XO_CACHE_DIR="$tmp_cache"
unset XO_NO_CACHE
trap 'rm -rf "$tmp_dir" "$tmp_out" "$tmp_err" "$tmp_cache"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

summary() {
    if [ "$failures" -ne 0 ]; then
        printf '%d verify test(s) failed\n' "$failures" >&2
        exit 1
    fi
    printf '%d verify tests passed\n' "$passed"
    exit 0
}

# ---- Without z3 ----

mkdir "$tmp_dir/empty"

PATH="$tmp_dir/empty" "$BIN" verify --emit-smt "$dir/clamp.xo" >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 0 ] && [ ! -s "$tmp_err" ] && diff -u "$dir/clamp.smt2" "$tmp_out" >&2; then
    pass verify/emit_smt_golden
else
    fail "verify/emit_smt_golden: exit $rc err=$(cat "$tmp_err")"
fi

emitted=1
for src in "$dir"/*.xo "$dir"/traps/*.xo; do
    PATH="$tmp_dir/empty" "$BIN" verify --emit-smt "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -ne 0 ] || [ -s "$tmp_err" ] || ! grep -q '^(check-sat)$' "$tmp_out"; then
        fail "verify/emit_smt $src: exit $rc err=$(cat "$tmp_err")"
        emitted=0
    fi
done
[ "$emitted" -eq 1 ] && pass verify/emit_smt_every_program

PATH="$tmp_dir/empty" "$BIN" verify "$dir/clamp.xo" >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && [ ! -s "$tmp_out" ] && grep -q 'install z3' "$tmp_err"; then
    pass verify/no_solver
else
    fail "verify/no_solver: exit $rc err=$(cat "$tmp_err")"
fi

# ---- With z3 ----

z3=$(command -v z3)
if [ -z "$z3" ]; then
    echo "  skip verify with z3: not in PATH"
    summary
fi

# Verifies $1 afresh; stdout in $tmp_out, stderr in $tmp_err.
prove() {
    "$BIN" verify --no-cache --timeout 30000 "$1" >"$tmp_out" 2>"$tmp_err"
}

# The verdicts in $tmp_out, one function a line.
verdicts() {
    sed -n -E 's/^(FAIL|unknown) +([^:]*).*/unproven \2/p; s/^ok +([^:]*):.*/ok \1/p' "$tmp_out"
}

for src in "$dir"/*.xo; do
    name=$(basename "$src" .xo)
    expected="$dir/${name}.verify"
    want_rc=1
    tail -n 1 "$expected" | grep -q ' 0 failed, 0 unknown$' && want_rc=0
    prove "$src"
    rc=$?
    sed 's/counterexample: .*/counterexample: <values>/' "$tmp_out" >"$tmp_dir/got"
    if [ "$rc" -eq "$want_rc" ] && [ ! -s "$tmp_err" ] &&
        diff -u "$expected" "$tmp_dir/got" >&2; then
        pass "verify/$name"
    else
        fail "verify/$name: exit $rc (expected $want_rc) err=$(cat "$tmp_err")"
    fi
done

for src in "$dir"/traps/*.xo tests/golden/run/contract_*.xo; do
    name=$(basename "$src" .xo)
    run_trap "$BIN" run "$src" >"$tmp_out" 2>"$tmp_err"
    run_rc=$?
    prove "$src"
    rc=$?
    verdicts >"$tmp_dir/got"
    if [ "$run_rc" -ne 0 ] && [ "$rc" -eq 1 ] && [ ! -s "$tmp_err" ] &&
        diff -u "$dir/traps/${name}.verdicts" "$tmp_dir/got" >&2; then
        pass "verify/not_proven_$name"
    else
        fail "verify/not_proven_$name: run=$run_rc verify=$rc out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
    fi
done

# However many questions a run asks, z3 is started once.
mkdir "$tmp_dir/bin"
printf '#!/bin/sh\necho started >>"%s"\nexec "%s" "$@"\n' "$tmp_dir/starts" "$z3" >"$tmp_dir/bin/z3"
chmod +x "$tmp_dir/bin/z3"
PATH="$tmp_dir/bin:$PATH" "$BIN" verify --no-cache --timeout 30000 "$dir/bugs.xo" >"$tmp_out" 2>"$tmp_err"
starts=$(wc -l <"$tmp_dir/starts")
if [ "$starts" -eq 1 ] && grep -q ' failed, ' "$tmp_out"; then
    pass verify/one_z3_process
else
    fail "verify/one_z3_process: started $starts times, out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

# Proofs are cached, failures are not, and a changed function is proven again.
rm -rf "$tmp_cache"
mkdir "$tmp_cache"
edit="$tmp_dir/clamp.xo"

# $1 = label, then pairs of "yes"/"no" and a line that must or must not show.
cached_case() {
    label=$1
    shift
    "$BIN" verify --timeout 30000 "$edit" >"$tmp_out" 2>"$tmp_err"
    ok=1
    while [ "$#" -gt 0 ]; do
        if grep -qxF "$2" "$tmp_out"; then found=yes; else found=no; fi
        [ "$found" = "$1" ] || ok=0
        shift 2
    done
    if [ "$ok" -eq 1 ] && [ ! -s "$tmp_err" ]; then
        pass "verify/cache_$label"
    else
        fail "verify/cache_$label: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
    fi
}

cp "$dir/clamp.xo" "$edit"
cached_case first \
    yes 'ok      main: 1 obligation' \
    yes 'ok      clamp(i64, i64, i64): 3 obligations'
cached_case second \
    yes 'ok      main: 1 obligation (cached)' \
    yes 'ok      clamp(i64, i64, i64): 3 obligations (cached)'
sed 's/clamp(5, 0, 10)/clamp(6, 0, 10)/' "$dir/clamp.xo" >"$edit"
cached_case changed_caller \
    yes 'ok      main: 1 obligation' \
    yes 'ok      clamp(i64, i64, i64): 3 obligations (cached)'
sed 's/^  ^ x$/  ^ lo/' "$dir/clamp.xo" >"$edit"
cached_case changed_body \
    yes 'ok      clamp(i64, i64, i64): 3 obligations'
cp "$dir/bugs.xo" "$edit"
cached_case failing_once \
    yes 'ok      half(i64): 2 obligations' \
    yes 'FAIL    div(i64, i64)'
cached_case failing_again \
    yes 'ok      half(i64): 2 obligations (cached)' \
    yes 'FAIL    div(i64, i64)'

summary
