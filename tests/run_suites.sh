#!/bin/sh
# Runs test suites in parallel and reports them in order.
#
#   tests/run_suites.sh <suite command>...
#
# Each argument is one suite, a command line run by the shell. Every suite
# starts at once with its stdout and stderr going to its own log, so output
# never interleaves. As each suite finishes, one progress line ("ok" or
# "FAIL", the suite, and its time) is printed in the order they finish. Once
# all have finished, each log is printed whole under an "== <suite>" header,
# in argument order, followed by a summary. The exit status is 1 when any
# suite exited non-zero. Suites must not share fixed
# file paths; the golden and CLI scripts use mktemp(1) for scratch files.

set -u

logs=$(mktemp -d)
trap 'rm -rf "$logs"' EXIT

# Milliseconds since the epoch, or empty where date(1) has no %N.
now_ms() {
    ns=$(date +%s%N)
    case $ns in
    *[!0-9]*) ;;
    *) echo $((ns / 1000000)) ;;
    esac
}

echo "running $# test suites in parallel"

# Progress lines go to fd 3, the runner's stdout: each is one short write,
# so lines from suites finishing together do not mix.
exec 3>&1
i=0
for suite in "$@"; do
    i=$((i + 1))
    # The whole subshell writes to the log, so the shell's own notice of a
    # crash ("Segmentation fault") lands with the suite that crashed.
    (
        start=$(now_ms)
        sh -c "$suite"
        status=$?
        echo "$status" >"$logs/$i.status"
        end=$(now_ms)
        took=
        if [ -n "$start" ] && [ -n "$end" ]; then
            took=$(printf ' (%d.%02ds)' $(((end - start) / 1000)) $(((end - start) % 1000 / 10)))
        fi
        if [ "$status" -eq 0 ]; then
            printf '  ok    %s%s\n' "$suite" "$took" >&3
        else
            printf '  FAIL  %s%s\n' "$suite" "$took" >&3
        fi
    ) >"$logs/$i.log" 2>&1 &
done
wait
exec 3>&-

failed=0
i=0
for suite in "$@"; do
    i=$((i + 1))
    echo "== $suite"
    cat "$logs/$i.log"
    if [ "$(cat "$logs/$i.status")" -ne 0 ]; then
        failed=$((failed + 1))
    fi
done

if [ "$failed" -ne 0 ]; then
    echo "$failed test suite(s) failed"
    exit 1
fi
echo "all tests passed"
