#!/bin/sh
# End-to-end tests for the per-function BLAKE3 compile cache and `xo hash`.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0

tmp_root=$(mktemp -d)
tmp_out=$(mktemp)
tmp_err=$(mktemp)
trap 'rm -rf "$tmp_root" "$tmp_out" "$tmp_err"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

file_stamp() {
    stat -c '%i:%Y:%s' "$1"
}

snapshot_cache() {
    dir=$1
    find "$dir" -name '*.o' -type f | sort | while IFS= read -r f; do
        printf '%s %s\n' "$f" "$(file_stamp "$f")"
    done
}

# 1. Cold run populates one .o per reachable function; warm run, bench, and build are full hits.
c1="$tmp_root/c1"
mkdir -p "$c1"
XO_CACHE_DIR="$c1" "$BIN" run -p --json examples/fib.xo >"$tmp_out" 2>"$tmp_err"
rc=$?
n_objs=$(find "$c1" -path '*/v12/fn/*' -name '*.o' | wc -l | tr -d ' ')
if [ "$rc" -eq 0 ] && [ "$(cat "$tmp_out")" = "55" ] && [ "$n_objs" -ge 2 ] &&
    grep -q '"cache_hit":false' "$tmp_err" &&
    grep -Eq '"hash":"[0-9a-f]{64}"' "$tmp_err" &&
    grep -q "\"cache_misses\":$n_objs" "$tmp_err"; then
    pass cache_cold_populates_per_fn_objs
else
    fail "cache_cold_populates_per_fn_objs: rc=$rc n_objs=$n_objs err=$(cat "$tmp_err")"
fi

snap1=$(snapshot_cache "$c1")
XO_CACHE_DIR="$c1" "$BIN" run -p --json examples/fib.xo >"$tmp_out" 2>"$tmp_err"
snap2=$(snapshot_cache "$c1")
if [ "$snap1" = "$snap2" ] && grep -q '"cache_hit":true' "$tmp_err" &&
    grep -q "\"cache_hits\":$n_objs,\"cache_misses\":0" "$tmp_err"; then
    pass cache_warm_run_hit_preserves_inode_mtime
else
    fail "cache_warm_run_hit_preserves_inode_mtime: err=$(cat "$tmp_err")"
fi

XO_CACHE_DIR="$c1" "$BIN" bench -n 5 --json examples/fib.xo >"$tmp_out" 2>"$tmp_err"
if grep -q '"cache_hit":true' "$tmp_out" && [ "$snap1" = "$(snapshot_cache "$c1")" ]; then
    pass cache_run_reused_by_bench
else
    fail "cache_run_reused_by_bench: out=$(cat "$tmp_out")"
fi

fib_bin="$tmp_root/fib_bin"
XO_CACHE_DIR="$c1" "$BIN" build -p --json -o "$fib_bin" examples/fib.xo >"$tmp_out" 2>"$tmp_err"
if [ -x "$fib_bin" ] && [ "$("$fib_bin")" = "55" ] &&
    grep -q '"cache_hit":true' "$tmp_err" && [ "$snap1" = "$(snapshot_cache "$c1")" ]; then
    pass cache_run_reused_by_build
else
    fail "cache_run_reused_by_build: err=$(cat "$tmp_err")"
fi

# 2. Reverse direction: objects produced by `xo build` are reused by `xo run`.
c2="$tmp_root/c2"
mkdir -p "$c2"
XO_CACHE_DIR="$c2" "$BIN" build -p --json -o "$fib_bin" examples/fib.xo >"$tmp_out" 2>"$tmp_err"
snap_b=$(snapshot_cache "$c2")
XO_CACHE_DIR="$c2" "$BIN" run -p --json examples/fib.xo >"$tmp_out" 2>"$tmp_err"
if [ "$(cat "$tmp_out")" = "55" ] && grep -q '"cache_hit":true' "$tmp_err" &&
    [ "$snap_b" = "$(snapshot_cache "$c2")" ]; then
    pass cache_build_reused_by_run
else
    fail "cache_build_reused_by_run: err=$(cat "$tmp_err")"
fi

# 3. Editing one function misses only that function and its transitive callers;
#    unrelated functions and imported std/io stay hits.
c3="$tmp_root/c3"
s3="$tmp_root/s3"
mkdir -p "$c3" "$s3"
cat <<'EOF' >"$s3/prog.xo"
/ std/io
$ untouched = (x) {
  ? x > 0 {
    ^ x + 10
  }
  ^ x
}
$ edited = (x) {
  ? x > 0 {
    ^ x + 1
  }
  ^ x
}
io.print(untouched(5) + edited(5))
EOF
XO_CACHE_DIR="$c3" "$BIN" hash "$s3/prog.xo" >"$tmp_root/h1.txt" 2>"$tmp_err"
XO_CACHE_DIR="$c3" "$BIN" run -p --json "$s3/prog.xo" >"$tmp_out" 2>"$tmp_err"
h_untouched_1=$(awk '$3=="untouched"{print $4}' "$tmp_root/h1.txt")
h_edited_1=$(awk '$3=="edited"{print $4}' "$tmp_root/h1.txt")
h_main_1=$(awk '$3=="<main>"{print $4}' "$tmp_root/h1.txt")
untouched_obj="$c3/v12/fn/$(printf '%.2s' "$h_untouched_1")/${h_untouched_1}.o"
untouched_stamp=$(file_stamp "$untouched_obj")

# Make sure mtime would advance if rewritten.
sleep 1
sed -i 's/x + 1$/x + 2/' "$s3/prog.xo"
XO_CACHE_DIR="$c3" "$BIN" hash "$s3/prog.xo" >"$tmp_root/h2.txt" 2>"$tmp_err"
h_untouched_2=$(awk '$3=="untouched"{print $4}' "$tmp_root/h2.txt")
h_edited_2=$(awk '$3=="edited"{print $4}' "$tmp_root/h2.txt")
h_main_2=$(awk '$3=="<main>"{print $4}' "$tmp_root/h2.txt")

XO_CACHE_DIR="$c3" "$BIN" run -p --json "$s3/prog.xo" >"$tmp_out" 2>"$tmp_err"
if [ "$(cat "$tmp_out")" = "22" ] &&
    [ "$h_untouched_1" = "$h_untouched_2" ] &&
    [ "$h_edited_1" != "$h_edited_2" ] &&
    [ "$h_main_1" != "$h_main_2" ] &&
    [ "$untouched_stamp" = "$(file_stamp "$untouched_obj")" ] &&
    grep -Eq '"cache_hits":[1-9][0-9]*,"cache_misses":2' "$tmp_err"; then
    pass cache_partial_invalidation_and_caller_propagation
else
    fail "cache_partial_invalidation_and_caller_propagation: out=$(cat "$tmp_out") err=$(cat "$tmp_err") h1=$(cat "$tmp_root/h1.txt") h2=$(cat "$tmp_root/h2.txt")"
fi

# 4. Renaming functions/locals and moving the file keep all hits.
mv_dir="$tmp_root/moved"
mkdir -p "$mv_dir"
cat <<'EOF' >"$mv_dir/different_name.xo"
; comment
/ std/io
$ keep_me = (a) {
  ? a > 0 {
    ^ a + 10
  }
  ^ a
}
$ changed = (b) {
  ? b > 0 {
    ^ b + 2
  }
  ^ b
}
io.print(keep_me(5) + changed(5))
EOF
XO_CACHE_DIR="$c3" "$BIN" run -p --json "$mv_dir/different_name.xo" >"$tmp_out" 2>"$tmp_err"
if [ "$(cat "$tmp_out")" = "22" ] && grep -q '"cache_hit":true' "$tmp_err"; then
    pass cache_rename_and_move_all_hits
else
    fail "cache_rename_and_move_all_hits: err=$(cat "$tmp_err")"
fi

# 5. Corrupt or truncated .o falls back to miss, succeeds, and rewrites cleanly.
corrupt_obj=$(find "$c3" -name '*.o' | head -n 1)
printf 'corrupt' >"$corrupt_obj"
XO_CACHE_DIR="$c3" "$BIN" run -p --json "$mv_dir/different_name.xo" >"$tmp_out" 2>"$tmp_err"
if [ "$(cat "$tmp_out")" = "22" ] && grep -q '"cache_misses":1' "$tmp_err"; then
    pass cache_corrupt_obj_recovers
else
    fail "cache_corrupt_obj_recovers: err=$(cat "$tmp_err")"
fi
XO_CACHE_DIR="$c3" "$BIN" run -p --json "$mv_dir/different_name.xo" >"$tmp_out" 2>"$tmp_err"
if [ "$(cat "$tmp_out")" = "22" ] && grep -q '"cache_hit":true' "$tmp_err"; then
    pass cache_corrupt_obj_rewritten
else
    fail "cache_corrupt_obj_rewritten: err=$(cat "$tmp_err")"
fi

# 6. Unwritable XO_CACHE_DIR still runs and builds cleanly.
ro_parent="$tmp_root/ro_parent"
mkdir -p "$ro_parent"
chmod 555 "$ro_parent"
XO_CACHE_DIR="$ro_parent/sub" "$BIN" run examples/fib.xo >"$tmp_out" 2>"$tmp_err"
rc_run=$?
ro_bin="$tmp_root/ro_fib"
XO_CACHE_DIR="$ro_parent/sub" "$BIN" build -o "$ro_bin" examples/fib.xo >"$tmp_out" 2>"$tmp_err"
rc_build=$?
chmod 755 "$ro_parent"
if [ "$rc_run" -eq 0 ] && [ "$rc_build" -eq 0 ] && [ "$("$ro_bin")" = "55" ]; then
    pass cache_unwritable_dir_fallback
else
    fail "cache_unwritable_dir_fallback: rc_run=$rc_run rc_build=$rc_build err=$(cat "$tmp_err")"
fi

# 7. --no-cache and XO_NO_CACHE=1 neither read nor write the cache.
c4="$tmp_root/c4"
mkdir -p "$c4"
XO_CACHE_DIR="$c4" "$BIN" run --no-cache examples/fib.xo >"$tmp_out" 2>"$tmp_err"
XO_CACHE_DIR="$c4" XO_NO_CACHE=1 "$BIN" run examples/fib.xo >"$tmp_out" 2>"$tmp_err"
if [ "$(find "$c4" -name '*.o' | wc -l | tr -d ' ')" = "0" ]; then
    pass cache_bypass_writes_nothing
else
    fail "cache_bypass_writes_nothing"
fi

# 8. `xo hash` format and error exit codes.
"$BIN" hash examples/fib.xo >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 0 ] && grep -Eq '^fn 0 <main> [0-9a-f]{64}$' "$tmp_out"; then
    pass hash_cmd_format
else
    fail "hash_cmd_format: rc=$rc out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi
"$BIN" hash >"$tmp_out" 2>"$tmp_err"
rc_noarg=$?
"$BIN" hash "$tmp_root/missing.xo" >"$tmp_out" 2>"$tmp_err"
rc_missing=$?
if [ "$rc_noarg" -eq 2 ] && [ "$rc_missing" -eq 1 ]; then
    pass hash_cmd_errors
else
    fail "hash_cmd_errors: noarg=$rc_noarg missing=$rc_missing"
fi

# 9. Legacy v1/*.xoc files and orphaned .tmp.<pid> files handled by stats/clear.
mkdir -p "$c3/v1/ab" "$c3/v12/fn/ab"
printf 'legacy' >"$c3/v1/ab/0123456789abcdef.xoc"
printf 'partial' >"$c3/v12/fn/ab/orphan.o.tmp.99999"
XO_CACHE_DIR="$c3" "$BIN" cache stats >"$tmp_out" 2>"$tmp_err"
if grep -q 'entries  [1-9]' "$tmp_out" && grep -q 'legacy   1 ' "$tmp_out"; then
    pass cache_stats_reports_legacy
else
    fail "cache_stats_reports_legacy: out=$(cat "$tmp_out")"
fi
XO_CACHE_DIR="$c3" "$BIN" cache clear >"$tmp_out" 2>"$tmp_err"
rem_files=$(find "$c3" \( -name '*.o' -o -name '*.xoc' -o -name '*.tmp.*' \) | wc -l | tr -d ' ')
if [ "$rem_files" -eq 0 ]; then
    pass cache_clear_removes_new_and_legacy
else
    fail "cache_clear_removes_new_and_legacy: remaining=$rem_files"
fi

# 10. Cold, warm, and --no-cache produce identical stdout, stderr, and exit codes.
c5="$tmp_root/c5"
mkdir -p "$c5"
cat <<'EOF' >"$tmp_root/exit_interp.xo"
/ std/io
$ xs = [10, 20, 30]
io.print("len={xs.len} first={xs[0]}")
^ 7
EOF
for prog in examples/fib.xo examples/sieve.xo examples/quicksort.xo examples/gradebook.xo "$tmp_root/exit_interp.xo"; do
    XO_CACHE_DIR="$c5" "$BIN" run "$prog" >"$tmp_root/o_cold" 2>"$tmp_root/e_cold"
    rc_cold=$?
    XO_CACHE_DIR="$c5" "$BIN" run "$prog" >"$tmp_root/o_warm" 2>"$tmp_root/e_warm"
    rc_warm=$?
    XO_CACHE_DIR="$c5" "$BIN" run --no-cache "$prog" >"$tmp_root/o_noc" 2>"$tmp_root/e_noc"
    rc_noc=$?
    if [ "$rc_cold" -eq "$rc_warm" ] && [ "$rc_cold" -eq "$rc_noc" ] &&
        diff -u "$tmp_root/o_cold" "$tmp_root/o_warm" &&
        diff -u "$tmp_root/o_cold" "$tmp_root/o_noc" &&
        diff -u "$tmp_root/e_cold" "$tmp_root/e_warm" &&
        diff -u "$tmp_root/e_cold" "$tmp_root/e_noc"; then
        pass "cache_equiv_$(basename "$prog" .xo)"
    else
        fail "cache_equiv_$(basename "$prog" .xo): rc=$rc_cold/$rc_warm/$rc_noc"
    fi
done

# 11. Modules: imported std/io and local module functions cached individually.
c6="$tmp_root/c6"
md="$tmp_root/md"
mkdir -p "$c6" "$md"
cat <<'EOF' >"$md/lib.xo"
$ keep = (x) {
  ? x > 0 {
    ^ x + 5
  }
  ^ x
}
$ change = (x) {
  ? x > 0 {
    ^ x + 1
  }
  ^ x
}
\ keep, change
EOF
cat <<'EOF' >"$md/app.xo"
/ std/io
/ ./lib
io.print(lib.keep(3) + lib.change(3))
EOF
XO_CACHE_DIR="$c6" "$BIN" hash "$md/app.xo" >"$tmp_root/mh1.txt"
XO_CACHE_DIR="$c6" "$BIN" run -p --json "$md/app.xo" >"$tmp_out" 2>"$tmp_err"
mk_1=$(awk '$3=="keep"{print $4}' "$tmp_root/mh1.txt")
mc_1=$(awk '$3=="change"{print $4}' "$tmp_root/mh1.txt")
sleep 1
sed -i 's/x + 1/x + 9/' "$md/lib.xo"
XO_CACHE_DIR="$c6" "$BIN" hash "$md/app.xo" >"$tmp_root/mh2.txt"
mk_2=$(awk '$3=="keep"{print $4}' "$tmp_root/mh2.txt")
mc_2=$(awk '$3=="change"{print $4}' "$tmp_root/mh2.txt")
XO_CACHE_DIR="$c6" "$BIN" run -p --json "$md/app.xo" >"$tmp_out" 2>"$tmp_err"
if [ "$(cat "$tmp_out")" = "20" ] && [ "$mk_1" = "$mk_2" ] && [ "$mc_1" != "$mc_2" ] &&
    grep -Eq '"cache_hits":[1-9][0-9]*,"cache_misses":2' "$tmp_err"; then
    pass cache_module_per_fn_invalidation
else
    fail "cache_module_per_fn_invalidation: out=$(cat "$tmp_out") err=$(cat "$tmp_err")"
fi

if [ "$failures" -ne 0 ]; then
    printf '%d cache test(s) failed\n' "$failures" >&2
    exit 1
fi
printf '%d cache tests passed\n' "$passed"
