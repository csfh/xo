#!/bin/sh
# Tests of programs that call C libraries, where the library or its header is missing, or changes
# between two runs. What the calls themselves do is in tests/golden/run/c_*.xo.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0

tmp_dir=$(mktemp -d)
tmp_out=$(mktemp)
tmp_err=$(mktemp)
export AXON_CACHE_DIR="$tmp_dir/cache"
trap 'rm -rf "$tmp_dir" "$tmp_out" "$tmp_err"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s: out=%s err=%s\n' "$1" "$(cat "$tmp_out")" "$(cat "$tmp_err")" >&2
    failures=$((failures + 1))
}

# expect <name> <exit status> <stdout> <part of stderr, or none> <arguments of Axon>...
expect() {
    name=$1
    status=$2
    out=$3
    err=$4
    shift 4
    "$BIN" "$@" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ -n "$err" ]; then
        grep -qF "$err" "$tmp_err"
    else
        [ ! -s "$tmp_err" ]
    fi
    if [ $? -eq 0 ] && [ "$rc" -eq "$status" ] && [ "$(cat "$tmp_out")" = "$out" ]; then
        pass "$name"
    else
        fail "$name"
    fi
}

# Waits until the file $2 has $1, for a minute. Only what is broken takes that long.
wait_in() {
    waited=0
    while ! grep -q "$1" "$2" 2>/dev/null; do
        waited=$((waited + 1))
        [ "$waited" -lt 1200 ] || return 1
        sleep 0.05
    done
}

# Waits until $tmp_out has a line that starts with $1.
wait_for() {
    wait_in "^$1" "$tmp_out"
}

# The examples, if their libraries are here. The game is only checked, since it takes a player.
root=$(pwd)
case $BIN in
/*) axon=$BIN ;;
*) axon=$root/$BIN ;;
esac
if pkg-config --exists sqlite3 2>/dev/null; then
    notes=$root/examples/c/notes.xo
    if (cd "$tmp_dir" && "$axon" run "$notes" -- add "buy milk" && "$axon" run "$notes" -- add tea &&
        "$axon" run "$notes" -- done 2 && "$axon" run "$notes") >"$tmp_out" 2>"$tmp_err" &&
        [ "$(cat "$tmp_out")" = "[ ] 1 buy milk
[x] 2 tea" ]; then
        pass example_notes
    else
        fail example_notes
    fi
else
    printf '  skip example_notes: no sqlite3\n'
fi
if pkg-config --exists sdl3 2>/dev/null; then
    if "$BIN" check examples/c/game.xo >"$tmp_out" 2>"$tmp_err"; then
        pass example_game
    else
        fail example_game
    fi
else
    printf '  skip example_game: no sdl3\n'
fi

lib="$tmp_dir/lib"
mkdir "$lib"
export PKG_CONFIG_PATH="$lib"
prog="$tmp_dir/prog.xo"

# library <header> <source>: makes the library `gizmo` anew.
library() {
    printf '%s\n' "$1" >"$lib/gizmo.h"
    printf '%s\n' "$2" >"$tmp_dir/gizmo.c"
    ${CC:-cc} -shared -fPIC -o "$lib/new.so" "$tmp_dir/gizmo.c" && mv "$lib/new.so" "$lib/libgizmo.so"
}
printf 'Name: gizmo\nDescription: gizmo\nVersion: 1\nCflags: -I%s\nLibs: -L%s -lgizmo\n' \
    "$lib" "$lib" >"$lib/gizmo.pc"

cat <<'EOF' >"$prog"
/ std/io
/ c/gizmo

$ show = (n) {
  io.print("{gizmo.turn(n)}")
}
show(gizmo.START)
EOF

# ---- A header that changes ----

library '#define GIZMO_START 300
int gizmo_turn(int by);' 'int gizmo_turn(int by) { return by + 1; }'
expect run 0 301 '' run "$prog"
expect run_from_cache 0 301 '' run "$prog"
expect build 0 '' '' build "$prog" -o "$tmp_dir/prog"
if "$tmp_dir/prog" >"$tmp_out" 2>"$tmp_err" && [ "$(cat "$tmp_out")" = 301 ]; then
    pass built_program
else
    fail built_program
fi

library '#define GIZMO_START 4.5
double gizmo_turn(double by);' 'double gizmo_turn(double by) { return by * 2; }'
expect run_with_other_types 0 9 '' run "$prog"

library '#define GIZMO_START 7
#define gizmo_turn gizmo_turn_2
long gizmo_turn_2(int by);' 'long gizmo_turn_2(int by) { return by * 1000000000000l; }'
expect run_with_other_symbol 0 7000000000000 '' run "$prog"

# ---- What is missing ----

library '#define GIZMO_START 1
int gizmo_turn(int by);' 'int gizmo_other(int by) { return by; }'
expect no_such_function 1 '' "cannot call 'gizmo_turn' of c/gizmo: its library does not have it" \
    run "$prog"

mv "$lib/libgizmo.so" "$lib/away.so"
expect no_library 1 '' 'cannot open the library of c/gizmo: libgizmo.so' run "$prog"
"$BIN" build "$prog" -o "$tmp_dir/none" >"$tmp_out" 2>"$tmp_err"
if [ $? -ne 0 ] && grep -q 'gizmo' "$tmp_err" && [ ! -e "$tmp_dir/none" ]; then
    pass build_without_library
else
    fail build_without_library
fi

# A function that is not called is not needed.
cat <<'EOF' >"$tmp_dir/unused.xo"
/ std/io
/ c/gizmo
io.print("{gizmo.START}")
EOF
expect constants_need_no_library 0 1 '' run "$tmp_dir/unused.xo"

mv "$lib/gizmo.pc" "$lib/away.pc"
expect no_package 1 '' "cannot find the C header 'gizmo.h'" run "$prog"
mv "$lib/away.pc" "$lib/gizmo.pc"

# ---- Watch mode ----

library 'typedef struct gizmo gizmo;
gizmo *gizmo_new(void);
int gizmo_turn(gizmo *g);
int gizmo_back(gizmo *g);' 'typedef struct gizmo gizmo;
static int turns;
gizmo *gizmo_new(void) { return (gizmo *)&turns; }
int gizmo_turn(gizmo *g) { return ++*(int *)g; }
int gizmo_back(gizmo *g) { return --*(int *)g; }'
live() {
    cat <<EOF >"$tmp_dir/new.xo"
/ std/io
/ std/time
/ c/gizmo

\$ step = (g) {
  ^ "$1 {gizmo.$2(g)}"
}
& {
  \$ g = gizmo.new()
  * {
    io.print(step(g))
    time.sleep_ms(20)
  }
}
EOF
    mv "$tmp_dir/new.xo" "$tmp_dir/live.xo"
}
live up turn
"$BIN" run --watch "$tmp_dir/live.xo" >"$tmp_out" 2>"$tmp_err" &
pid=$!
if wait_for 'up 3$' && live down back && wait_for 'down -2$' &&
    wait_in 'swapped 1 (step)' "$tmp_err"; then
    pass watch_calls_another_function
else
    fail watch_calls_another_function
fi
live gone away
if wait_in "has no 'away'" "$tmp_err" && kill -0 "$pid" 2>/dev/null; then
    pass watch_survives_missing_function
else
    fail watch_survives_missing_function
fi
kill -TERM "$pid" 2>/dev/null
if wait "$pid" && ! grep -q 'Sanitizer' "$tmp_err"; then
    pass watch_ends
else
    fail watch_ends
fi

# ---- Functions that C calls ----

library 'void gizmo_keep(int (*fn)(int));
int gizmo_call(int by);' 'static int (*kept)(int);
void gizmo_keep(int (*fn)(int)) { kept = fn; }
int gizmo_call(int by) { return kept(by); }'
calls() {
    cat <<EOF >"$tmp_dir/new.xo"
/ std/io
/ std/time
/ c/gizmo

~ count = <i32> 0
\$ up = (by) {
  ~ count = count + 1
  ^ count * by * $1
}
gizmo.keep(up)
* _: 1..$2 {
  io.print("got {gizmo.call(2)}")
  time.sleep_ms(20)
}
EOF
    mv "$tmp_dir/new.xo" "$tmp_dir/live.xo"
}
calls 1 2
expect build_callback 0 '' '' build "$tmp_dir/live.xo" -o "$tmp_dir/prog"
"$tmp_dir/prog" >"$tmp_out" 2>&1
if [ "$(cat "$tmp_out")" = "$(printf 'got 2\ngot 4')" ]; then
    pass built_callback
else
    fail built_callback
fi
calls 1 100000
"$BIN" run --watch "$tmp_dir/live.xo" >"$tmp_out" 2>"$tmp_err" &
pid=$!
if wait_for 'got 6$' && calls -1 100000 && wait_for 'got -'; then
    pass watch_swaps_callback
else
    fail watch_swaps_callback
fi
kill -TERM "$pid" 2>/dev/null
if wait "$pid" && ! grep -q 'Sanitizer' "$tmp_err"; then
    pass watch_ends_with_callback
else
    fail watch_ends_with_callback
fi

if [ "$failures" -ne 0 ]; then
    printf '%d test(s) of C libraries failed\n' "$failures" >&2
    exit 1
fi
printf '%d tests of C libraries passed\n' "$passed"
