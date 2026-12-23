#!/bin/sh
# Golden tests for `xo check`.
#
# Each tests/golden/check/<name>.xo is checked with the debug binary. Stdout must
# match tests/golden/check/<name>.check. When tests/golden/check/<name>.stderr exists,
# stderr must match it and the exit status must be 1. Otherwise stderr must
# be empty and the exit status must be 0. The instance dump is still
# required when the checker reports errors. Generated cases check the
# depth and instance limits without storing long files, and the last cases
# check the argument errors.

set -u

BIN="${1:-./build/debug/xo}"
failures=0
passed=0
found=0

tmp_out=$(mktemp)
tmp_err=$(mktemp)
tmp_src=$(mktemp)
trap 'rm -f "$tmp_out" "$tmp_err" "$tmp_src"' EXIT

pass() {
    printf '  ok   %s\n' "$1"
    passed=$((passed + 1))
}

fail() {
    printf 'FAIL %s\n' "$1" >&2
    failures=$((failures + 1))
}

for src in tests/golden/check/*.xo; do
    [ -f "$src" ] || continue
    found=$((found + 1))
    name=$(basename "$src" .xo)
    expected="tests/golden/check/${name}.check"
    expected_err="tests/golden/check/${name}.stderr"
    ok=1

    if [ ! -f "$expected" ]; then
        printf 'FAIL %s: missing %s\n' "$name" "$expected" >&2
        failures=$((failures + 1))
        continue
    fi

    "$BIN" check "$src" >"$tmp_out" 2>"$tmp_err"
    rc=$?

    if ! diff -u "$expected" "$tmp_out" >&2; then
        printf 'FAIL %s: stdout mismatch\n' "$name" >&2
        ok=0
    fi

    if [ -f "$expected_err" ]; then
        if ! diff -u "$expected_err" "$tmp_err" >&2; then
            printf 'FAIL %s: stderr mismatch\n' "$name" >&2
            ok=0
        fi
        if [ "$rc" -ne 1 ]; then
            printf 'FAIL %s: expected exit 1, got %s\n' "$name" "$rc" >&2
            ok=0
        fi
    else
        if [ -s "$tmp_err" ]; then
            printf 'FAIL %s: unexpected stderr:\n' "$name" >&2
            cat "$tmp_err" >&2
            ok=0
        fi
        if [ "$rc" -ne 0 ]; then
            printf 'FAIL %s: expected exit 0, got %s\n' "$name" "$rc" >&2
            ok=0
        fi
    fi

    if [ "$ok" -eq 1 ]; then
        pass "$name"
    else
        failures=$((failures + 1))
    fi
done

# The example program must check cleanly, exactly as its copy in tests/check.
if "$BIN" check examples/fib.xo >"$tmp_out" 2>"$tmp_err" && [ ! -s "$tmp_err" ] &&
    cmp -s "$tmp_out" tests/golden/check/fib.check; then
    pass check_example_fib
else
    fail "check_example_fib: $(cat "$tmp_err")"
fi

# A left-folded chain is as deep as it is long. 5000 terms pass the resolve
# pass's depth limit: one diagnostic, no crash, and a dump.
{
    printf '$ x = 1'
    i=0
    while [ "$i" -lt 5000 ]; do
        printf ' + 1'
        i=$((i + 1))
    done
    printf '\n^ x\n'
} >"$tmp_src"
"$BIN" check "$tmp_src" >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && [ "$(grep -c 'nesting too deep to check' "$tmp_err")" -eq 1 ] &&
    [ "$(wc -l <"$tmp_err")" -eq 1 ] && grep -q '^instance 0 <main>() -> ' "$tmp_out"; then
    pass check_deep_chain
else
    fail "check_deep_chain: exit $rc: $(cat "$tmp_err")"
fi

# A chain of 2500 calls passes the checker's depth limit. Wherever the
# limit lands (the parentheses around the first call move it from a call
# to a `^` statement), it gives one diagnostic, and the cut-off functions
# get an error return type rather than unit, so nothing cascades. The
# diagnostic's notes show the chain of calls to it, capped at 8 lines, the
# last of which says how many calls it leaves out.
for wrap in 'f0(1)' '(f0(1))' '((f0(1)))'; do
    {
        i=0
        while [ "$i" -lt 2500 ]; do
            printf '$ f%d = (n) {\n  ^ f%d(n)\n}\n' "$i" "$((i + 1))"
            i=$((i + 1))
        done
        printf '$ f2500 = (n) {\n  ^ n\n}\n$ r = %s\n' "$wrap"
    } >"$tmp_src"
    "$BIN" check "$tmp_src" >"$tmp_out" 2>"$tmp_err"
    rc=$?
    if [ "$rc" -eq 1 ] && [ "$(grep -c 'calls nest too deeply to check' "$tmp_err")" -eq 1 ] &&
        [ "$(grep -vc ': note: ' "$tmp_err")" -eq 1 ] &&
        [ "$(grep -c ': note: ' "$tmp_err")" -eq 8 ] &&
        [ "$(tail -1 "$tmp_err" | grep -c 'calls in between are not shown$')" -eq 1 ] &&
        [ "$(grep -c ') -> unit$' "$tmp_out")" -eq 1 ]; then
        pass "check_deep_calls $wrap"
    else
        fail "check_deep_calls $wrap: exit $rc: $(head -3 "$tmp_err")"
    fi
done

# Below a construct the check does not support nothing is resolved, so a
# deep chain there is never cut at the depth limit, and every later walk
# must stay out of it: a call through an expression, a `..` range, and a
# typed match arm in a function and in the script (whose blocks are only
# searched for a `^`), each over a left-folded chain of 400000 terms. One
# diagnostic about each construct, and no crash.
for shape in range; do
    awk -v shape="$shape" 'BEGIN {
        chain = "1"
        for (i = 0; i < 400000; i++) chain = chain " + 1"
        if (shape == "arm") {
            printf "$ f = (n) {\n  | n {\n    $ v {\n      ^ %s\n    }\n  }\n}\nf(1)\n", chain
            printf "| 1 {\n  $ v {\n    ^ %s\n  }\n}\n", chain
            exit
        }
        printf "$ f = () {\n  ^ "
        if (shape == "call") printf "(f)("
        printf "%s", chain
        if (shape == "call") printf ")"; else printf " .. f()"
        printf "\n}\nf()\n"
    }' >"$tmp_src"
    "$BIN" check "$tmp_src" >/dev/null 2>"$tmp_err"
    rc=$?
    want=1
    pat='not supported yet'
    [ "$shape" = range ] && pat='only supported as a for-in iterable'
    [ "$shape" = arm ] && want=2
    if [ "$rc" -eq 1 ] && [ "$(grep -c "$pat" "$tmp_err")" -eq "$want" ] &&
        [ "$(grep -c ': error: ' "$tmp_err")" -eq "$want" ]; then
        pass "check_deep_unsupported $shape"
    else
        fail "check_deep_unsupported $shape: exit $rc: $(head -3 "$tmp_err")"
    fi
done

# A function literal deep in a left-folded chain (`g(() { ... }) + 1 + 1
# ...`) is cut at the depth limit somewhere in its body, at a point that
# depends on the chain's length. Every path through it returns 1 or loops
# forever, so it is not option-shaped: what the walk did not enter only
# counts as able to reach the end, which is no reason to report one. Each
# length that reaches the limit must give "nesting too deep" alone.
deep_bad=""
for n in $(seq 1995 2010); do
    awk -v n="$n" 'BEGIN {
        printf "$ g = (f) {\n  ^ 0\n}\ng(() {\n  ? _ {\n    ^ 1\n  }\n  : {\n"
        printf "    | _ {\n      : {\n        * {\n        }\n      }\n    }\n  }\n})"
        for (i = 0; i < n; i++) printf "+1"
        printf "\n"
    }' >"$tmp_src"
    "$BIN" check "$tmp_src" >/dev/null 2>"$tmp_err"
    rc=$?
    if [ "$rc" -ne 1 ] || [ "$(grep -c ': error: ' "$tmp_err")" -ne 1 ] ||
        [ "$(grep -c 'nesting too deep to check' "$tmp_err")" -ne 1 ]; then
        deep_bad="$deep_bad $n"
    fi
done
if [ -z "$deep_bad" ]; then
    pass check_deep_option
else
    fail "check_deep_option: wrong report at chain lengths$deep_bad"
fi

# A function whose only live `^` waits on its own result, and whose body
# the depth limit cuts, here in a chain of 2100 terms after it: the check
# does not enter what the walk did not, so the return type is unknown and
# an error without a message ("nesting too deep" alone, not "cannot
# infer" as well). The same chain in unreachable code, after a `^`, cuts
# nothing that matters and is not reported, so the function, which can
# reach its end, is reported as option-shaped beside the unreachable code.
for where in live dead; do
    awk -v where="$where" 'BEGIN {
        printf "$ f = (n) {\n  ? _ {\n    ^ f(n)\n  }\n"
        if (where == "dead") printf "  ? _ {\n    ^ 0\n    $ x = 1"
        else printf "  $ x = 1"
        for (i = 0; i < 2100; i++) printf " + 1"
        if (where == "dead") printf "\n  }"
        printf "\n}\nf(1)\n"
    }' >"$tmp_src"
    "$BIN" check "$tmp_src" >/dev/null 2>"$tmp_err"
    rc=$?
    if [ "$where" = live ]; then
        ok=$([ "$(grep -c ': error: ' "$tmp_err")" -eq 1 ] &&
            [ "$(grep -c 'nesting too deep to check' "$tmp_err")" -eq 1 ] && echo y)
    else
        ok=$([ "$(grep -c ': error: ' "$tmp_err")" -eq 2 ] &&
            [ "$(grep -c "return type mismatch: this '\\^' returns option(i64)" "$tmp_err")" -eq 1 ] &&
            [ "$(grep -c 'unreachable code' "$tmp_err")" -eq 1 ] && echo y)
    fi
    if [ "$rc" -eq 1 ] && [ "$ok" = y ]; then
        pass "check_deep_cut $where"
    else
        fail "check_deep_cut $where: exit $rc: $(head -3 "$tmp_err")"
    fi
done

# A function that recurses with its arguments rotated and retagged reaches
# millions of argument-type tuples. The instance limit must stop it quickly
# with one diagnostic; its 29 MB dump is not stored.
{
    printf '$ f = (p0, p1, p2, p3, p4, p5, p6, p7) {\n'
    for tag in i8 i16 i32 ui8 ui16 ui32 ui64 f32 f64; do
        printf '  f(p1, p2, p3, p4, p5, p6, p7, <%s> p0)\n' "$tag"
    done
    printf '}\nf(1, 1, 1, 1, 1, 1, 1, 1)\n'
} >"$tmp_src"
"$BIN" check "$tmp_src" >/dev/null 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] &&
    [ "$(grep -c 'too many specializations to check (more than 10000)' "$tmp_err")" -eq 1 ]; then
    pass check_instance_limit
else
    fail "check_instance_limit: exit $rc: $(head -5 "$tmp_err")"
fi

"$BIN" check >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 2 ]; then
    pass check_no_file
else
    fail "check_no_file: expected exit 2, got $rc"
fi

"$BIN" check a b >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 2 ]; then
    pass check_two_files
else
    fail "check_two_files: expected exit 2, got $rc"
fi

"$BIN" check tests/golden/check/no-such-file.xo >"$tmp_out" 2>"$tmp_err"
rc=$?
if [ "$rc" -eq 1 ] && grep -q "cannot open" "$tmp_err"; then
    pass check_missing
else
    fail "check_missing: exit $rc: $(cat "$tmp_err")"
fi

if [ "$found" -eq 0 ]; then
    printf 'no check golden tests found\n' >&2
    exit 1
fi

if [ "$failures" -ne 0 ]; then
    printf '%d check test(s) failed\n' "$failures" >&2
    exit 1
fi

printf '%d check tests passed\n' "$passed"
