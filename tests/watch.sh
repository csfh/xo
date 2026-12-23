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

# Verify v15/hs/ cache entries exist and `xo cache stats` / `clear` account for them.
hs_count=$(find "$tmp_cache" -path '*/v15/hs/*' -name '*.o' | wc -l | tr -d ' ')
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

# Hot-swap a function using `&` effect blocks (bound result + unbound propagation)
# under `xo run --watch` with ASan+LSan, verifying both ok/err paths, preserved
# loop counter, selective swap of only the edited function, and leak-free exit.
eff_prog="$tmp_dir/effects_live.xo"
cat <<'EOF' >"$eff_prog"
/ std/io
/ std/time

$ div = (a, b) {
  ? b == 0 {
    ! 'div by zero'
  }
  ^ a / b
}

$ checked_div = (a, b) {
  ~ res = 0
  & {
    $ q = div(a, b)
    ~ res = q + 1
  }
  ^ res
}

$ step = (i) {
  & out = {
    $ v = checked_div(12, i % 2)
    ^ v
  }
  | out {
    $ v {
      ^ "eff-v1 ok={v} i={i}"
    }
    ! e {
      ^ "eff-v1 err={e} i={i}"
    }
  }
}

~ i = 0
* {
  io.print(step(i))
  ~ i = i + 1
  time.sleep_ms(25)
}
EOF

rm -f "$tmp_out" "$tmp_err"
XO_CACHE_DIR="$tmp_cache" "$BIN" run --watch "$eff_prog" >"$tmp_out" 2>"$tmp_err" &
epid=$!

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^eff-v1 ok=' "$tmp_out" 2>/dev/null &&
       grep -q '^eff-v1 err=div by zero' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^eff-v1 ok=' "$tmp_out" && grep -q '^eff-v1 err=div by zero' "$tmp_out"; then
    pass watch_effects_starts_v1
else
    fail "watch_effects_starts_v1: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

# Atomically replace step() with v2 while leaving div() and checked_div() unchanged.
cat <<'EOF' >"$tmp_dir/effects_live.xo.new"
/ std/io
/ std/time

$ div = (a, b) {
  ? b == 0 {
    ! 'div by zero'
  }
  ^ a / b
}

$ checked_div = (a, b) {
  ~ res = 0
  & {
    $ q = div(a, b)
    ~ res = q + 1
  }
  ^ res
}

$ step = (i) {
  & out = {
    $ v = checked_div(12, i % 2)
    ^ v * 10
  }
  | out {
    $ v {
      ^ "eff-v2 ok={v} i={i}"
    }
    ! e {
      ^ "eff-v2 err={e} i={i}"
    }
  }
}

~ i = 0
* {
  io.print(step(i))
  ~ i = i + 1
  time.sleep_ms(25)
}
EOF
mv "$tmp_dir/effects_live.xo.new" "$eff_prog"

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^eff-v2 ok=' "$tmp_out" 2>/dev/null &&
       grep -q '^eff-v2 err=div by zero' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^eff-v2 ok=130 ' "$tmp_out" &&
   grep -q '^eff-v2 err=div by zero' "$tmp_out" &&
   grep -q '\[watch\] gen 1: swapped 1 (step)' "$tmp_err"; then
    pass watch_effects_swaps_step_only
else
    fail "watch_effects_swaps_step_only: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

last_ev1=$(grep '^eff-v1 ' "$tmp_out" | tail -n 1 | sed 's/.* i=//')
first_ev2=$(grep '^eff-v2 ' "$tmp_out" | head -n 1 | sed 's/.* i=//')
if [ -n "$last_ev1" ] && [ -n "$first_ev2" ] && [ "$first_ev2" -gt "$last_ev1" ]; then
    pass watch_effects_preserves_counter
else
    fail "watch_effects_preserves_counter: last_ev1=${last_ev1:-none} first_ev2=${first_ev2:-none}"
fi

kill -TERM "$epid" 2>/dev/null
wait "$epid"
erc=$?
if [ "$erc" -eq 0 ] && ! grep -q 'LeakSanitizer\|ERROR: AddressSanitizer' "$tmp_err"; then
    pass watch_effects_clean_sigterm_exit
else
    fail "watch_effects_clean_sigterm_exit: rc=$erc err=$(cat "$tmp_err")"
fi

# Hot-swap a function called from a long-running spawned task under `xo run --watch`.
# The spawned worker loops calling step(i); editing step() swaps its dispatch slot
# so later calls from the already-running task execute the new code, and SIGTERM
# stops both the main thread and worker cleanly without hanging or leaking.
task_prog="$tmp_dir/task_live.xo"
cat <<'EOF' >"$task_prog"
/ std/io
/ std/time

$ step = (i) {
  ^ "task-v1 i={i}"
}

+ {
  ~ i = 0
  * {
    io.print(step(i))
    ~ i = i + 1
    time.sleep_ms(25)
  }
}

* {
  time.sleep_ms(25)
}
EOF

rm -f "$tmp_out" "$tmp_err"
XO_CACHE_DIR="$tmp_cache" "$BIN" run --watch "$task_prog" >"$tmp_out" 2>"$tmp_err" &
tpid=$!

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^task-v1 i=' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^task-v1 i=' "$tmp_out"; then
    pass watch_task_starts_v1
else
    fail "watch_task_starts_v1: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

cat <<'EOF' >"$tmp_dir/task_live.xo.new"
/ std/io
/ std/time

$ step = (i) {
  ^ "task-v2 i={i}"
}

+ {
  ~ i = 0
  * {
    io.print(step(i))
    ~ i = i + 1
    time.sleep_ms(25)
  }
}

* {
  time.sleep_ms(25)
}
EOF
mv "$tmp_dir/task_live.xo.new" "$task_prog"

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^task-v2 i=' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^task-v2 i=' "$tmp_out" && grep -q '\[watch\] gen 1: swapped 1 (step)' "$tmp_err"; then
    pass watch_task_swaps_step_only
else
    fail "watch_task_swaps_step_only: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

last_tv1=$(grep '^task-v1 i=' "$tmp_out" | tail -n 1 | sed 's/^task-v1 i=//')
first_tv2=$(grep '^task-v2 i=' "$tmp_out" | head -n 1 | sed 's/^task-v2 i=//')
if [ -n "$last_tv1" ] && [ -n "$first_tv2" ] && [ "$first_tv2" -gt "$last_tv1" ]; then
    pass watch_task_preserves_counter
else
    fail "watch_task_preserves_counter: last_tv1=${last_tv1:-none} first_tv2=${first_tv2:-none}"
fi

kill -TERM "$tpid" 2>/dev/null
wait "$tpid"
trc=$?
if [ "$trc" -eq 0 ] || [ "$trc" -eq 143 ]; then
    if ! grep -q 'LeakSanitizer\|ERROR: AddressSanitizer' "$tmp_err"; then
        pass watch_task_clean_sigterm_exit
    else
        fail "watch_task_clean_sigterm_exit: sanitizer err=$(cat "$tmp_err")"
    fi
else
    fail "watch_task_clean_sigterm_exit: rc=$trc err=$(cat "$tmp_err")"
fi

# Hot-swap a helper mutating and querying a map(str, i64) parameter under ASan+LSan.
map_prog="$tmp_dir/map_live.xo"
cat <<'EOF' >"$map_prog"
/ std/io
/ std/time
/ std/collections/map

$ step = (m, i) {
  m.put('ticks', i)
  | m.get('ticks') {
    $ v {
      ^ "map-v1 len={m.len()} ticks={v}"
    }
    : {
      ^ 'map-v1 miss'
    }
  }
}

$ run_tick = (i) {
  $ store = map.make()
  store.put('boot', 1)
  ^ step(store, i)
}

~ i = 0
* {
  io.print(run_tick(i))
  ~ i = i + 1
  time.sleep_ms(25)
}
EOF

rm -f "$tmp_out" "$tmp_err"
XO_CACHE_DIR="$tmp_cache" "$BIN" run --watch "$map_prog" >"$tmp_out" 2>"$tmp_err" &
mpid=$!

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^map-v1 len=2 ticks=' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^map-v1 len=2 ticks=' "$tmp_out"; then
    pass watch_map_starts_v1
else
    fail "watch_map_starts_v1: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

cat <<'EOF' >"$tmp_dir/map_live.xo.new"
/ std/io
/ std/time
/ std/collections/map

$ step = (m, i) {
  m.put('ticks', i)
  m.put('swapped', 1)
  | m.get('ticks') {
    $ v {
      ^ "map-v2 len={m.len()} ticks={v}"
    }
    : {
      ^ 'map-v2 miss'
    }
  }
}

$ run_tick = (i) {
  $ store = map.make()
  store.put('boot', 1)
  ^ step(store, i)
}

~ i = 0
* {
  io.print(run_tick(i))
  ~ i = i + 1
  time.sleep_ms(25)
}
EOF
mv "$tmp_dir/map_live.xo.new" "$map_prog"

waited=0
while [ "$waited" -lt 100 ]; do
    if grep -q '^map-v2 len=3 ticks=' "$tmp_out" 2>/dev/null; then
        break
    fi
    sleep 0.05
    waited=$((waited + 1))
done
if grep -q '^map-v2 len=3 ticks=' "$tmp_out" &&
   grep -q '\[watch\] gen 1: swapped 1 (step)' "$tmp_err"; then
    pass watch_map_swaps_and_preserves_state
else
    fail "watch_map_swaps_and_preserves_state: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

kill -TERM "$mpid" 2>/dev/null
wait "$mpid"
mrc=$?
if [ "$mrc" -eq 0 ] && ! grep -q 'LeakSanitizer\|ERROR: AddressSanitizer' "$tmp_err"; then
    pass watch_map_clean_sigterm_exit
else
    fail "watch_map_clean_sigterm_exit: rc=$mrc err=$(cat "$tmp_err")"
fi

if [ "$failures" -ne 0 ]; then
    printf '%d watch test(s) failed\n' "$failures" >&2
    exit 1
fi
printf '%d watch tests passed\n' "$passed"
