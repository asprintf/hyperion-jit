# hjit_bench_loop.tst - simple-instruction loop for timing the JIT
# (not part of the graded suite: no *Compare section on purpose).
#
#  200  C02105F5E100  LGFI  R2,100000000     loop count
#  206  A7180000      LHI   R1,0
#  20A  A7380000      LHI   R3,0
#  20E  A7480000      LHI   R4,0
#  212  A7683000      LHI   R6,X'3000'      work area outside the PSA
#  216  1A31    LOOP  AR    R3,R1
#  218  41440001      LA    R4,1(R4)
#  21C  50306000      ST    R3,0(R6)
#  220  58506000      L     R5,0(R6)
#  224  A71A0001      AHI   R1,1
#  228  A726FFF7      BRCT  R2,LOOP
#  22C  B2B20240      LPSWE X'240'          disabled wait = done
#
# Expected: R1 = R4 = 05F5E100, R3 = R5 = low 32 bits of sum(0..99999999)
#
sysclear
archlvl z
r    1A0=00000001800000000000000000000200
r    200=C02105F5E100A7180000A7380000A748
r    210=0000A76830001A314144000150306000
r    220=58506000A71A0001A726FFF7B2B20240
r    240=0002000180000000000000000000BEEF
runtest 300
gpr
r 3000.4
