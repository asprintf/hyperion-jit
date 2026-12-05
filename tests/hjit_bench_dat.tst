# hjit_bench_dat.tst - the hjit_bench_loop.tst loop, but with DAT ON
# (not part of the graded suite: no *Compare section on purpose).
#
# z/OS runs with dynamic address translation on, so every load/store goes
# through the TLB (maddr_l hit path). hjit_bench_loop.tst runs in real mode,
# which takes a different path. This one measures what z/OS actually pays.
#
# Translation tables (z/Architecture, 4K pages, 1M segments):
#   CR1 = 10000          ASCE: segment table at 10000, DT=00 (segment), TL=0
#   10000 = 11000        segment 0 -> page table at 11000
#   11000..1107F         pages 0-F mapped 1:1 (V=R), everything we touch
#
#  200  C02105F5E100  LGFI  R2,100000000     loop count
#  206  A7180000      LHI   R1,0
#  20A  A7380000      LHI   R3,0
#  20E  A7480000      LHI   R4,0
#  212  A7683000      LHI   R6,X'3000'      work area (page 3)
#  216  1A31    LOOP  AR    R3,R1
#  218  41440001      LA    R4,1(R4)
#  21C  50306000      ST    R3,0(R6)
#  220  58506000      L     R5,0(R6)
#  224  A71A0001      AHI   R1,1
#  228  A726FFF7      BRCT  R2,LOOP
#  22C  B2B20240      LPSWE X'240'          disabled wait = done
#
# Expected: same as hjit_bench_loop.tst: R1 = R4 = 05F5E100,
# R3 = R5 = 34E58F80. "psw" must show DAT (byte 0 = 04) in the wait PSW.
#
sysclear
archlvl z
r    10000=0000000000011000
r    11000=0000000000000000000000000000100000000000000020000000000000003000
r    11020=0000000000004000000000000000500000000000000060000000000000007000
r    11040=00000000000080000000000000009000000000000000A000000000000000B000
r    11060=000000000000C000000000000000D000000000000000E000000000000000F000
cr   1=0000000000010000
# restart new PSW: DAT on (byte 0 = 04), 64-bit, IA 200
r    1A0=04000001800000000000000000000200
r    200=C02105F5E100A7180000A7380000A748
r    210=0000A76830001A314144000150306000
r    220=58506000A71A0001A726FFF7B2B20240
# wait PSW keeps DAT on so "psw" proves translation was active
r    240=0402000180000000000000000000BEEF
runtest 300
gpr
psw
r 3000.4
