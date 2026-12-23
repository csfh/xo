#!/bin/sh
# Integration tests for runtime `--mem-limit`, `XO_MEM_LIMIT`, live-byte
# churn accounting, and non-ASan stack-overflow guards.
#
# Every allocation loop is strictly bounded (~3-4 MiB worst case) so even a
# broken limit check finishes in milliseconds without starving the host.

set -u

DEBUG_BIN="${1:-./build/debug/xo}"
REL_BIN="${2:-./build/xo}"
failures=0
passed=0

tmp_dir=$(mktemp -d)
tmp_out=$(mktemp)
tmp_err=$(mktemp)
tmp_cache=$(mktemp -d)
export XO_CACHE_DIR="$tmp_cache"
unset XO_MEM_LIMIT
trap 'rm -rf "$tmp_dir" "$tmp_out" "$tmp_err" "$tmp_cache"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

run_expect() {
    label=$1
    want_rc=$2
    err_pat=$3
    shift 3
    "$@" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -ne "$want_rc" ]; then
        fail "$label: expected exit $want_rc, got $rc (err: $(cat "$tmp_err"))"
        return
    fi
    if [ -n "$err_pat" ] && ! grep -Eq "$err_pat" "$tmp_err"; then
        fail "$label: stderr did not match /$err_pat/: $(cat "$tmp_err")"
        return
    fi
    if [ -z "$err_pat" ] && [ -s "$tmp_err" ]; then
        fail "$label: expected empty stderr, got: $(cat "$tmp_err")"
        return
    fi
    pass "$label"
}

# 1. Bounded list growth (~4 MiB peak): trips --mem-limit 1M, passes with 0.
list_xo="$tmp_dir/list_grow.xo"
cat >"$list_xo" <<'EOF'
~ xs = [0]
* i: 1..300000 {
  ~ xs[] = i
}
EOF

# 2. Bounded string concatenation doubling (~4 MiB peak): trips --mem-limit 1M.
str_xo="$tmp_dir/str_grow.xo"
cat >"$str_xo" <<'EOF'
~ s = 'abcd'
* i: 1..20 {
  ~ s = s + s
}
EOF

# 2b. Bounded std/str repeat (~3 MiB): trips --mem-limit 1M.
str_rep_xo="$tmp_dir/str_repeat.xo"
cat >"$str_rep_xo" <<'EOF'
/ std/str
$ big = str.repeat('abcd', 800000)
EOF

# 3. Bounded region allocation growth (~3 MiB in one region): trips --mem-limit 1M.
reg_xo="$tmp_dir/reg_grow.xo"
cat >"$reg_xo" <<'EOF'
$ hold = () {
  ~ acc = 0
  ~ a = [0]
  * i: 1..250000 {
    ~ a[] = i
    ~ acc = acc + 1
  }
  ^ acc
}
$ n = hold()
EOF

# 4. Live-byte churn: >12 MiB cumulative allocations, <256 KiB live at once.
churn_xo="$tmp_dir/churn.xo"
cat >"$churn_xo" <<'EOF'
$ work = (seed) {
  ~ xs = [seed]
  * i: 1..6000 {
    ~ xs[] = i
  }
  ^ xs[6000]
}
~ total = 0
* r: 1..250 {
  ~ total = total + work(r)
}
EOF

# 5. Deep non-tail recursion for stack-overflow guard (release + AOT).
stack_xo="$tmp_dir/stack_ovf.xo"
cat >"$stack_xo" <<'EOF'
$ dive = (n, k) {
  ? n <= 0 {
    ^ k
  }
  $ a = dive(n - 1, k + 1)
  ^ dive(0 - a, a)
}
$ r = dive(2000000, 1)
EOF

# 6. Memory limit exceeded inside a spawned task.
task_mem_xo="$tmp_dir/task_mem.xo"
cat >"$task_mem_xo" <<'EOF'
+ h = {
  ~ xs = [0]
  * i: 1..300000 {
    ~ xs[] = i
  }
  ^ xs[0]
}
- r = h
EOF

# 7. Stack overflow inside a spawned worker task (release + AOT).
task_stack_xo="$tmp_dir/task_stack_ovf.xo"
cat >"$task_stack_xo" <<'EOF'
$ dive = (n, k) {
  ? n <= 0 {
    ^ k
  }
  $ a = dive(n - 1, k + 1)
  ^ dive(0 - a, a)
}
+ h = dive(2000000, 1)
- r = h
EOF

for entry in "debug:$DEBUG_BIN" "release:$REL_BIN"; do
    tag=${entry%%:*}
    bin=${entry#*:}

    run_expect "${tag}_list_exceeds_1m" 1 "xo runtime: memory limit exceeded" \
        "$bin" run --mem-limit 1M "$list_xo"
    run_expect "${tag}_str_exceeds_1m" 1 "xo runtime: memory limit exceeded" \
        "$bin" run --mem-limit=1M "$str_xo"
    run_expect "${tag}_str_repeat_exceeds_1m" 1 "xo runtime: memory limit exceeded" \
        "$bin" run --mem-limit=1M "$str_rep_xo"
    run_expect "${tag}_region_exceeds_1m" 1 "xo runtime: memory limit exceeded" \
        "$bin" run --mem-limit 1M "$reg_xo"
    run_expect "${tag}_task_exceeds_1m" 1 "xo runtime: memory limit exceeded" \
        "$bin" run --mem-limit 1M "$task_mem_xo"
    run_expect "${tag}_churn_passes_under_2m" 0 "" \
        "$bin" run --mem-limit 2M "$churn_xo"
    run_expect "${tag}_unlimited_flag_passes" 0 "" \
        "$bin" run --mem-limit 0 "$list_xo"
done

# Env var precedence & invalid inputs.
XO_MEM_LIMIT=1M "$DEBUG_BIN" run "$list_xo" >"$tmp_out" 2>"$tmp_err"
if [ "$?" -eq 1 ] && grep -q "xo runtime: memory limit exceeded" "$tmp_err"; then
    pass "env_limit_enforced"
else
    fail "env_limit_enforced: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

XO_MEM_LIMIT=0 "$DEBUG_BIN" run "$list_xo" >"$tmp_out" 2>"$tmp_err"
if [ "$?" -eq 0 ] && [ ! -s "$tmp_err" ]; then
    pass "env_zero_disables_limit"
else
    fail "env_zero_disables_limit: err=$(cat "$tmp_err")"
fi

XO_MEM_LIMIT=1M "$DEBUG_BIN" run --mem-limit 0 "$list_xo" >"$tmp_out" 2>"$tmp_err"
if [ "$?" -eq 0 ] && [ ! -s "$tmp_err" ]; then
    pass "cli_flag_overrides_env"
else
    fail "cli_flag_overrides_env: err=$(cat "$tmp_err")"
fi

run_expect "bad_cli_limit_exits_2" 2 "invalid '--mem-limit'" \
    "$DEBUG_BIN" run --mem-limit nope "$churn_xo"
run_expect "bad_bench_limit_exits_2" 2 "invalid '--mem-limit'" \
    "$DEBUG_BIN" bench --mem-limit 0% "$churn_xo"

XO_MEM_LIMIT=bogus "$DEBUG_BIN" run "$churn_xo" >"$tmp_out" 2>"$tmp_err"
if [ "$?" -eq 2 ] && grep -q "invalid XO_MEM_LIMIT" "$tmp_err"; then
    pass "bad_env_limit_exits_2"
else
    fail "bad_env_limit_exits_2: err=$(cat "$tmp_err")"
fi

# AOT executable: unlimited by default, respects XO_MEM_LIMIT, exits 2 on bad env.
aot_list="$tmp_dir/aot_list"
if "$REL_BIN" build "$list_xo" -o "$aot_list" >"$tmp_out" 2>"$tmp_err"; then
    run_expect "aot_unlimited_by_default" 0 "" "$aot_list"

    XO_MEM_LIMIT=1M "$aot_list" >"$tmp_out" 2>"$tmp_err"
    if [ "$?" -eq 1 ] && grep -q "xo runtime: memory limit exceeded" "$tmp_err"; then
        pass "aot_env_limit_enforced"
    else
        fail "aot_env_limit_enforced: err=$(cat "$tmp_err")"
    fi

    XO_MEM_LIMIT=0 "$aot_list" >"$tmp_out" 2>"$tmp_err"
    if [ "$?" -eq 0 ] && [ ! -s "$tmp_err" ]; then
        pass "aot_env_zero_disables_limit"
    else
        fail "aot_env_zero_disables_limit: err=$(cat "$tmp_err")"
    fi

    XO_MEM_LIMIT=bad "$aot_list" >"$tmp_out" 2>"$tmp_err"
    if [ "$?" -eq 2 ] && grep -q "xo runtime: invalid XO_MEM_LIMIT" "$tmp_err"; then
        pass "aot_bad_env_exits_2"
    else
        fail "aot_bad_env_exits_2: err=$(cat "$tmp_err")"
    fi
else
    fail "aot_build_list: $(cat "$tmp_err")"
fi

# Stack-overflow guard on non-ASan release `xo run` and AOT binary (main + worker task).
run_expect "release_run_stack_overflow" 1 "xo runtime: stack overflow" \
    "$REL_BIN" run "$stack_xo"

aot_stack="$tmp_dir/aot_stack"
if "$REL_BIN" build "$stack_xo" -o "$aot_stack" >"$tmp_out" 2>"$tmp_err"; then
    run_expect "aot_stack_overflow" 1 "xo runtime: stack overflow" "$aot_stack"
else
    fail "aot_build_stack: $(cat "$tmp_err")"
fi

run_expect "release_run_task_stack_overflow" 1 "xo runtime: stack overflow" \
    "$REL_BIN" run "$task_stack_xo"

aot_task_stack="$tmp_dir/aot_task_stack"
if "$REL_BIN" build "$task_stack_xo" -o "$aot_task_stack" >"$tmp_out" 2>"$tmp_err"; then
    run_expect "aot_task_stack_overflow" 1 "xo runtime: stack overflow" "$aot_task_stack"
else
    fail "aot_build_task_stack: $(cat "$tmp_err")"
fi

aot_task_mem="$tmp_dir/aot_task_mem"
if "$REL_BIN" build "$task_mem_xo" -o "$aot_task_mem" >"$tmp_out" 2>"$tmp_err"; then
    XO_MEM_LIMIT=1M "$aot_task_mem" >"$tmp_out" 2>"$tmp_err"
    if [ "$?" -eq 1 ] && grep -q "xo runtime: memory limit exceeded" "$tmp_err"; then
        pass "aot_task_mem_limit_enforced"
    else
        fail "aot_task_mem_limit_enforced: err=$(cat "$tmp_err")"
    fi
else
    fail "aot_build_task_mem: $(cat "$tmp_err")"
fi

if [ "$failures" -ne 0 ]; then
    printf '%d mem_limit test(s) failed\n' "$failures" >&2
    exit 1
fi
printf '%d mem_limit tests passed\n' "$passed"
exit 0
