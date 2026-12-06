#!/usr/bin/env python3
# hjit_bench_branch_gen.py - generates tests/hjit_bench_branch.tst: a loop
# shaped like compiled code (JIT stage 8): compare-and-branch, calls by
# BRASL (another page), BASR (through a register) and BRAS (same page),
# returns by BR R14. Not part of the graded suite (no *Compare).
#
#   python3 tests/hjit_bench_branch_gen.py > tests/hjit_bench_branch.tst
#   cd build && ../tests/hjit_bench.sh ../tests/hjit_bench_branch.tst 3
import re

N = 4000000                     # loop count
prog = {}                       # base -> [ [hex or fn, size, text, label] ]
labels = {}
cur = None
def org(base):
    global cur
    cur = prog.setdefault(base, [])
def I(h, t, label=None, size=None):
    cur.append([h, size or len(h) // 2, t, label])
def rel(lab, a): return (labels[lab] - a) // 2
def ri(r1, op4, i):  return "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i): return "C0%X%X%08X" % (r1, op4, i & 0xFFFFFFFF)
def J(fmt, text, lab, size, label=None):
    I(lambda a: fmt(rel(lab, a)), text, label, size)

org(0x2000)
I(ril(2, 1, N),          "LGFI  R2,%d        loop count" % N)
I(ri(3, 9, 0),           "LGHI  R3,0")
I(ri(4, 9, 0),           "LGHI  R4,0")
I(ri(5, 9, 7),           "LGHI  R5,7")
I(ri(15, 9, 0x1100),     "LGHI  R15,X'1100'  -> FUNC2")
I(ri(3, 0xB, 1),         "AGHI  R3,1", "LOOP")
J(lambda d: "EC35%04X4064" % (d & 0xFFFF), "CGRJ  R3,R5,4,SKIP  (R3 < R5)", "SKIP", 6)
I(ri(4, 0xB, 1),         "AGHI  R4,1")
J(lambda d: "C0E5%08X" % (d & 0xFFFFFFFF), "BRASL R14,FUNC1    (other page)", "FUNC1", 6, "SKIP")
I("0DEF",                "BASR  R14,R15      FUNC2 (same page as FUNC1)")
J(lambda d: "A7E5%04X" % (d & 0xFFFF), "BRAS  R14,FUNC3    (same page)", "FUNC3", 4)
J(lambda d: "A727%04X" % (d & 0xFFFF), "BRCTG R2,LOOP", "LOOP", 4)
I("B2B20900",            "LPSWE X'900'       done")
I(ri(4, 0xB, 3),         "AGHI  R4,3", "FUNC3")
J(lambda d: "EC4%X%04X0A7F" % (8, d & 0xFFFF), "CLIJ  R4,10,8,F3X  (R4 = 10)", "F3X", 6)
I("07FE",                "BR    R14")
I(ri(4, 9, 0),           "LGHI  R4,0", "F3X")
I("07FE",                "BR    R14")

org(0x1000)
I(ri(6, 0xB, 1),         "AGHI  R6,1", "FUNC1")
J(lambda d: "EC6%X%04X647D" % (2, d & 0xFFFF), "CLGIJ R6,100,2,F1X (R6 > 100)", "F1X", 6)
I("07FE",                "BR    R14")
I(ri(6, 9, 0),           "LGHI  R6,0", "F1X")
I("07FE",                "BR    R14")
org(0x1100)
I(ri(7, 0xB, 1),         "AGHI  R7,1", "FUNC2")
J(lambda d: "EC76%04X8065" % (d & 0xFFFF), "CLGRJ R7,R6,8,F2X  (R7 = R6)", "F2X", 6)
I("07FE",                "BR    R14")
I(ri(7, 9, 0),           "LGHI  R7,0", "F2X")
I("07FE",                "BR    R14")

for base, lst in prog.items():
    a = base
    for p in lst:
        p.append(a)
        if p[3]: labels[p[3]] = a
        a += p[1]
for lst in prog.values():
    for p in lst:
        if callable(p[0]): p[0] = p[0](p[4])
        assert re.match(r"^[0-9A-F]+$", p[0]) and len(p[0]) == 2 * p[1], p

out = ["# hjit_bench_branch.tst - compare-and-branch and calls, DAT ON (generated",
       "# by hjit_bench_branch_gen.py; not part of the graded suite: no *Compare).",
       "# Translation tables as in hjit_bench_dat.tst (pages 0-F 1:1).",
       "#"]
for base, lst in prog.items():
    for p in lst:
        out.append("# %4X  %-12s %-6s %s" % (p[4], p[0], p[3] or "", p[2]))
out += ["#", "sysclear", "archlvl z",
        "r    10000=0000000000011000",
        "r    11000=0000000000000000000000000000100000000000000020000000000000003000",
        "r    11020=0000000000004000000000000000500000000000000060000000000000007000",
        "r    11040=00000000000080000000000000009000000000000000A000000000000000B000",
        "r    11060=000000000000C000000000000000D000000000000000E000000000000000F000",
        "cr   1=0000000000010000",
        "r    1A0=04000001800000000000000000002000",
        "r    900=00020001800000000000000000000000"]
for base, lst in prog.items():
    h = "".join(p[0] for p in lst)
    for i in range(0, len(h), 64):
        out.append("r    %X=%s" % (base + i // 2, h[i:i+64]))
out += ["runtest 60", "gpr"]
print("\n".join(out))
