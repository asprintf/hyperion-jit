#!/usr/bin/env bash
# hjit_difftest.sh - run the Hercules instruction test suite twice, with the
# experimental JIT off and on (HERCULES_JIT=0/1), and diff the two logs.
# Needs no REXX: it checks that the JIT changes nothing visible, rather than
# grading each test (use tests/runtest for that when rexx is installed).
#
# Usage: tests/hjit_difftest.sh <build dir> [<out dir>] [test glob]
#   e.g. tests/hjit_difftest.sh build /tmp/out '*.tst'
set -u

BUILD=$(cd "${1:?build dir}" && pwd)
OUT=${2:-$BUILD/hjit-difftest}
GLOB=${3:-*.tst}
TESTS=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"

# Same composite input file that tests/runtest builds
{
    echo "defsym testpath $TESTS"
    for f in "$TESTS"/$GLOB; do
        echo '*'
        echo "* Start of test file $f"
        echo '*'
        cat "$f"
    done
    echo
    echo 'cfall off'
    echo 'exit'
} > "$OUT/all.testin"

run() {   # $1 = 0/1
    ( cd "$BUILD" && HERCULES_JIT=$1 timeout 1800 ./hercules -p .libs -t2.0 \
        -f "$TESTS/tests.conf" -r "$OUT/all.testin" -d </dev/null \
        > "$OUT/jit$1.out" 2>&1 )
    echo "JIT=$1: exit $?  ($(wc -l < "$OUT/jit$1.out") lines)"
}

run 0
run 1

# Drop lines that legitimately differ: timestamps, timings, rates, the
# JIT's own messages, host/process ids.
norm() {
    sed -E \
        -e 's/^[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]+)? //' \
        -e '/HJIT:/d' \
        -e '/HHC01417I|HHC01413I|HHC01414I|HHC01415I|HHC00100I|HHC00101I|HHC00102I|HHC00111I|HHC00150I|HHC00151I/d' \
        -e '/HHC02272I|HHC02273I|HHC02274I|HHC02275I|HHC02276I|HHC02277I|HHC02278I|HHC02279I/d' \
        -e '/MIPS|SIOS|elapsed|[Tt]ime|TOD|clock|tid=|pid=|thread/d' \
        "$1"
}

norm "$OUT/jit0.out" > "$OUT/jit0.norm"
norm "$OUT/jit1.out" > "$OUT/jit1.norm"

echo "JIT messages in JIT=1 log:"
grep 'HJIT:' "$OUT/jit1.out" | head -20

if diff -q "$OUT/jit0.norm" "$OUT/jit1.norm" > /dev/null; then
    echo "RESULT: logs identical after normalisation"
    exit 0
else
    echo "RESULT: logs DIFFER ($(diff "$OUT/jit0.norm" "$OUT/jit1.norm" | grep -c '^[<>]') lines); see:"
    echo "  diff $OUT/jit0.norm $OUT/jit1.norm"
    exit 1
fi
