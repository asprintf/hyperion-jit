#!/usr/bin/env bash
# hjit_bench.sh - time a hjit_bench_*.tst with the JIT off and on.
# Run from the build directory:  ../tests/hjit_bench.sh ../tests/hjit_bench_dat.tst [reps]
# Prints wall seconds per run and the result registers (must match).
# Env: OUT=dir for the per-run logs (default: a fresh mktemp dir under $TMPDIR)
set -u
TST=$1; REPS=${2:-3}
OUT=${OUT:-$(mktemp -d)}
[ -x ./hercules ] || { echo "run me from the build directory"; exit 1; }
{ cat "$TST"; echo; echo 'cfall off'; echo exit; } > "$OUT/bench.testin"
for rep in $(seq 1 "$REPS"); do
  for j in 0 1; do
    t0=$(date +%s.%N)
    HERCULES_JIT=$j ./hercules -p .libs -t2.0 -f ../tests/tests.conf \
        -r "$OUT/bench.testin" -d </dev/null > "$OUT/bench$j.out" 2>&1
    t1=$(date +%s.%N)
    regs=$(grep -oE 'R[1-5]=[0-9A-F]{16}' "$OUT/bench$j.out" | sed -n '1p;3p;4p;5p' | tr '\n' ' ')
    wait=$(grep -oE 'PSW=[0-9A-F]{16} [0-9A-F]{16}' "$OUT/bench$j.out" | tail -1)
    printf 'rep %s  JIT=%s  %6.2f s   %s %s\n' "$rep" "$j" "$(echo "$t1 - $t0" | bc)" "$regs" "$wait"
  done
done
echo "logs: $OUT"
