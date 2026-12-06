#!/usr/bin/env bash
# hjit_fuzz_ss.sh - random MVC/CLC/XC: the JIT against the interpreter.
# Run from the build directory:  ../tests/hjit_fuzz_ss.sh [first] [count]
# For each seed, generates the test (hjit_inline7_gen.py --fuzz SEED),
# runs it with the JIT off and in 4 JIT modes (hot=1000, hot=2, both
# also with HERCULES_JIT_NOAVX=1) and compares the final registers and
# the cc tallies. Prints one line per seed; exit status 1 if any differ.
# Env: OUT=dir for the per-run files (default: a fresh mktemp dir)
set -u
FIRST=${1:-1}; COUNT=${2:-20}
OUT=${OUT:-$(mktemp -d)}
[ -x ./hercules ] || { echo "run me from the build directory"; exit 1; }
GEN=$(dirname "$0")/hjit_inline7_gen.py
MODES=("HERCULES_JIT=1" "HERCULES_JIT=1 HERCULES_JIT_HOT=2"
       "HERCULES_JIT=1 HERCULES_JIT_NOAVX=1" "HERCULES_JIT=1 HERCULES_JIT_HOT=2 HERCULES_JIT_NOAVX=1")
bad=0
# final registers and every "r 3xxx.10" tally line, without timestamps
result() { grep -E 'HHC02269I (R0|R4|R8|RC)=|R:0+3[0-9A-F]{3} ' "$1" | sed 's/^[0-9:]* //'; }
for seed in $(seq "$FIRST" $((FIRST + COUNT - 1))); do
  python3 "$GEN" --fuzz "$seed" > "$OUT/f$seed.tst" || { echo "seed $seed: generator failed"; exit 2; }
  { cat "$OUT/f$seed.tst"; echo; echo exit; } > "$OUT/f$seed.in"
  HERCULES_JIT=0 ./hercules -p .libs -t2.0 -f ../tests/tests.conf -r "$OUT/f$seed.in" -d \
      </dev/null > "$OUT/f$seed.m0" 2>&1
  result "$OUT/f$seed.m0" > "$OUT/f$seed.r0"
  [ "$(wc -l < "$OUT/f$seed.r0")" -gt 10 ] || { echo "seed $seed: no result from the interpreter"; bad=1; continue; }
  line="seed $seed:"
  m=1
  for mode in "${MODES[@]}"; do
    env $mode ./hercules -p .libs -t2.0 -f ../tests/tests.conf -r "$OUT/f$seed.in" -d \
        </dev/null > "$OUT/f$seed.m$m" 2>&1
    result "$OUT/f$seed.m$m" > "$OUT/f$seed.r$m"
    inl=$(grep -oE '[0-9]+ compiled inline, [0-9]+ inline fallbacks' "$OUT/f$seed.m$m" | head -1 |
          sed -E 's/ compiled inline, /\//; s/ inline fallbacks//')
    if cmp -s "$OUT/f$seed.r0" "$OUT/f$seed.r$m"; then
      line="$line ok($inl)"
    else
      line="$line DIFF[m$m]($inl)"; bad=1
    fi
    m=$((m + 1))
  done
  echo "$line"
done
echo "files: $OUT"
exit $bad
