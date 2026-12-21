#!/bin/sh
# End-to-end test for `xo run --watch` live code swapping and clean SIGTERM exit.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0

tmp_dir=$(mktemp -d)
tmp_cache=$(mktemp -d)
tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -rf "$tmp_dir" "$tmp_cache" "$tmp_out" "$tmp_err"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

prog="$tmp_dir/live.xo"
cat <<'EOF' >"$prog"
/ std/io
/ std/time

$ step = (i) {
  ^ "v1 i={i}"
}

~ i = 0
* {
  io.print(step(i))
  ~ i = i + 1
  time.sleep_ms(30)
}
EOF

XO_CACHE_DIR="$tmp_cache" "$BIN" run --watch "$prog" >"$tmp_out" 2>"$tmp_err" &
wpid=$!

# Wait for initial v1 output.
waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^v1 i=' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^v1 i=' "$tmp_out"; then
    pass watch_starts_v1
else
    fail "watch_starts_v1: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

# Atomically replace step() with v2 (matching editor save via rename).
cat <<'EOF' >"$tmp_dir/live.xo.new"
/ std/io
/ std/time

$ step = (i) {
  ^ "v2 i={i}"
}

~ i = 0
* {
  io.print(step(i))
  ~ i = i + 1
  time.sleep_ms(30)
}
EOF
mv "$tmp_dir/live.xo.new" "$prog"

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^v2 i=' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^v2 i=' "$tmp_out" && grep -q '\[watch\] gen 1: swapped 1 (step)' "$tmp_err"; then
    pass watch_swaps_step_only
else
    fail "watch_swaps_step_only: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

# Verify loop counter did NOT reset when transitioning from v1 -> v2.
last_v1=$(grep '^v1 i=' "$tmp_out" | tail -n 1 | sed 's/^v1 i=//')
first_v2=$(grep '^v2 i=' "$tmp_out" | head -n 1 | sed 's/^v2 i=//')
if [ -n "$last_v1" ] && [ -n "$first_v2" ] && [ "$first_v2" -gt "$last_v1" ]; then
    pass watch_preserves_counter
else
    fail "watch_preserves_counter: last_v1=${last_v1:-none} first_v2=${first_v2:-none}"
fi

# Introduce a syntax error; process must log failure and keep running v2.
printf '$ step = (i) { ^ }\n' >"$tmp_dir/live.xo.bad"
mv "$tmp_dir/live.xo.bad" "$prog"
waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '\[watch\] reload failed (keeping gen 1):' "$tmp_err" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '\[watch\] reload failed (keeping gen 1):' "$tmp_err" && kill -0 "$wpid" 2>/dev/null; then
    pass watch_survives_invalid_edit
else
    fail "watch_survives_invalid_edit: err=$(cat "$tmp_err")"
fi

# Clean SIGTERM shutdown under ASan+LSan (no leaks, prompt exit).
kill -TERM "$wpid" 2>/dev/null
wait "$wpid"
rc=$?
if [ "$rc" -eq 0 ] && ! grep -q 'LeakSanitizer\|ERROR: AddressSanitizer' "$tmp_err"; then
    pass watch_clean_sigterm_exit
else
    fail "watch_clean_sigterm_exit: rc=$rc err=$(cat "$tmp_err")"
fi

# Verify v10/hs/ cache entries exist and `xo cache stats` / `clear` account for them.
hs_count=$(find "$tmp_cache" -path '*/v10/hs/*' -name '*.o' | wc -l | tr -d ' ')
XO_CACHE_DIR="$tmp_cache" "$BIN" cache stats >"$tmp_out" 2>"$tmp_err"
stats_ok=0
if [ "$hs_count" -ge 3 ] && grep -q "entries  $hs_count" "$tmp_out"; then
    stats_ok=1
fi
XO_CACHE_DIR="$tmp_cache" "$BIN" cache clear >"$tmp_out" 2>"$tmp_err"
rem=$(find "$tmp_cache" -name '*.o' | wc -l | tr -d ' ')
if [ "$stats_ok" -eq 1 ] && [ "$rem" -eq 0 ]; then
    pass watch_hs_cache_stats_and_clear
else
    fail "watch_hs_cache_stats_and_clear: hs_count=$hs_count rem=$rem"
fi

# Tight loop without time.sleep_ms() must still exit promptly on SIGTERM (not hang).
busy="$tmp_dir/busy.xo"
cat <<'EOF' >"$busy"
~ x = 0
* {
  ~ x = x + 1
}
EOF
XO_CACHE_DIR="$tmp_cache" "$BIN" run --watch "$busy" >"$tmp_out" 2>"$tmp_err" &
bpid=$!
waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '\[watch\] gen 0:' "$tmp_err" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
kill -TERM "$bpid" 2>/dev/null
wait "$bpid"
brc=$?
if [ "$brc" -eq 143 ]; then
    pass watch_busy_loop_sigterm_exits
else
    fail "watch_busy_loop_sigterm_exits: rc=$brc err=$(cat "$tmp_err")"
fi

if [ "$failures" -ne 0 ]; then
    printf '%d watch test(s) failed\n' "$failures" >&2
    exit 1
fi
printf '%d watch tests passed\n' "$passed"
