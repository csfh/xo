#!/bin/sh
# Tests examples/ripgrep: builds it and compares what it prints for a tree of
# files with tests/ripgrep.expected, which is what ripgrep 16 gives but for
# patterns, which are in the syntax of Perl.
#
#   ./tests/ripgrep.sh [xo]            run the tests
#   ./tests/ripgrep.sh xo program      print what a program (such as rg) gives

set -u

BIN="${1:-./build/debug/xo}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
rg="${2:-$work/rg}"
root=$PWD

if [ "$#" -lt 2 ]; then
    XO_CACHE_DIR="$work/cache" "$BIN" build examples/ripgrep/main.xo -o "$rg" >"$work/log" 2>&1 || {
        cat "$work/log" >&2
        printf 'FAIL ripgrep: build\n' >&2
        exit 1
    }
fi

# No settings of the user's own: git's ignore file lives under HOME.
mkdir -p "$work/home" "$work/t/.git/info" "$work/t/src/gen" "$work/t/docs/api" "$work/t/.hid"
export HOME="$work/home" XDG_CONFIG_HOME="$work/home"
cd "$work/t" || exit 1
printf '*.log\n/build\n!keep.log\ndocs/**/tmp\n' >.gitignore
printf 'secret.txt\n' >.git/info/exclude
printf 'skipped.txt\n' >.ignore
printf 'gen/\n*.o\n' >src/.gitignore
printf 'fn main() {\n    let foo = Foo::new();\n    foo.bar(foo);\n}\n\n// the end of foo' >src/main.rs
printf 'def foo(x):\n\treturn x\n\n\n\n\nfoo(1)\n' >src/a.py
printf 'na\303\257ve caf\303\251 foo\n\346\227\245\346\234\254 FOO\nfoo\303\251\n' >docs/uni.txt
printf 'foo\n' | tee src/gen/x.rs x.log keep.log build secret.txt skipped.txt .hid/h.txt docs/api/tmp src/m.o >/dev/null
printf 'foo\0bar\nfoo\n' >bin.dat
printf 'foo\r\nbar\r\n' >crlf.txt
: >empty
printf '\377\376f\000o\000o\000\351\000\n\000' >utf16.txt
printf 'foo caf\351\n' >latin1.txt
printf 'packed foo\n' | gzip >packed.gz
printf 'x\naa foo bb foo cc\n\n' >"with space.txt"

run() {
    printf '$ rg'
    printf ' %s' "$@"
    printf '\n'
    # Times differ between runs, and paths in links.
    "$rg" --sort path "$@" 2>&1 </dev/null | tr '\000\033' '0E' | sed \
        -e 's/"human":"[^"]*"/"human":""/g' -e 's/"\(secs\|nanos\)":[0-9]*/"\1":0/g' \
        -e 's/^[0-9.]* seconds/T seconds/' -e "s|$work||g"
    "$rg" --sort path "$@" >/dev/null 2>&1 </dev/null
    printf '[%s]\n' "$?"
}

{
    run foo
    run --files
    run --files --hidden -g '!.git'
    run --files --no-ignore
    run --files -uu -t rust -t py
    run --files -T rust
    run --files -g '*.{rs,py}' -g '!a*'
    run --files -d 1
    run --files src
    run -n -C 1 foo
    run -n -A 1 -m 1 --heading foo
    run --color always -n --column foo src
    run --color always -o -r '<$1>' '(f)oo' src
    run -c foo
    run --count-matches foo
    run -c --include-zero foo
    run -l foo
    run --files-without-match foo
    run -v foo src/a.py
    run -i FOO docs
    run -S Foo
    run -w foo docs
    run -x foo
    run -F 'foo(' src
    run -e 'let' -e 'def'
    run -o -b '\w+' docs
    run --vimgrep foo src
    run -r '${a}-$b$$' '(?P<a>\w+)\.(?P<b>\w+)' src
    run --trim -M 14 foo src
    run --passthru return src/a.py
    run -0 -l foo
    run -a -c foo bin.dat
    run foo bin.dat
    run 'foo$' crlf.txt
    run '^$' src
    run -n --column 'x*' src/a.py
    run '\bfoo\b|[^\W\d]{5,}?|(?i:FOO)' -o docs src
    run 'a{2,1}'
    run 'a('
    run --bogus x
    run -t nope x
    run foo missing docs
    run -U -n 'x\n\n+foo|foo\);\n\s+foo' src
    run -U -o -r '<$0>' 'let.*\n' src
    run -P -o '(?<=let )\w+|(\w)\1' src
    run '(?=a)'
    # Large enough to be searched in parts.
    awk 'BEGIN { for (i = 1; i <= 400000; i++) print "line " i " of a large file" }' >big.log
    run -n 'line \d*(00000|99999) ' big.log
    run -c '7 of' big.log
    rm big.log
    run --json foo src docs
    run --json -C 1 caf latin1.txt
    run --stats foo src
    run -E latin1 'caf\w' latin1.txt
    run '\p{Lu}\p{Ll}+' src
    run 'foo\w' utf16.txt
    run -z packed packed.gz
    run --pre cat --pre-glob '*.gz' foo src
    run --sortr path -l foo
    run -M 12 --max-columns-preview foo src 'with space.txt'
    run --color always --colors 'match:bg:0,128,255' --colors 'highlight:style:underline' foo src
    run --color always --hyperlink-format vscode -n foo 'with space.txt'
    run -n -B 1 --context-separator '==' --field-context-separator ' ' foo src
    run --crlf -o 'foo$' crlf.txt
    run --null-data -c . bin.dat
    run --max-count 1 --stats foo src
    run --glob '[' x
    run --colr x
    run -q foo
    run -q nothing-here
    run nothing-here
} >"$work/out"

if [ "$#" -ge 2 ]; then
    cat "$work/out"
    exit 0
fi

printf 'foo\nbar\n' | "$rg" -n foo >"$work/stdin"
if [ "$(cat "$work/stdin")" != '1:foo' ]; then
    printf 'FAIL ripgrep: stdin\n' >&2
    exit 1
fi
# Lines show as they come, and a search that is done does not wait for the rest.
if [ "$(yes foo | timeout 10 "$rg" -m 2 -b foo | tr '\n' ' ')" != '0:foo 4:foo ' ]; then
    printf 'FAIL ripgrep: endless stdin\n' >&2
    exit 1
fi
if ! diff -u "$root/tests/ripgrep.expected" "$work/out" >&2; then
    printf 'FAIL ripgrep: output mismatch\n' >&2
    exit 1
fi
printf '%s ripgrep commands passed\n' "$(grep -c '^\$ rg' "$work/out")"
