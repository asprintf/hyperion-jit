#!/usr/bin/env python3
# hjit_inline6_gen.py - generates tests/hjit_inline6.tst (JIT stage 9:
# condition-code liveness: a cc that a later instruction of the block
# overwrites unseen is not computed).
#
#   python3 tests/hjit_inline6_gen.py > tests/hjit_inline6.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline6_gen.py interp.out > tests/hjit_inline6.tst
#       (expected values taken from an interpreter run's output)
#
# Every cc-setting inline instruction W1 is followed by: another cc setter
# W2 directly or after register-only ops (W1's cc dead), or something that
# sees W1's cc first: a cc reader (ALCGR, BRC), a storage operand on an
# invalid page (the program check handler adds the old PSW's cc to R11),
# a signed add overflowing with the FO mask on (handler: cc 3). The
# interpreter's results are the expected values.
import re, sys

CODE  = 0x1000
DATA  = 0x8000
TALLY = 0x7000
BAD   = 0xB000          # invalid page: page translation exception (0011)

prog = []
labels = {}
def I(h, t, label=None, size=None):
    prog.append([h, size or len(h) // 2, t, label])
def rel(label, addr): return (labels[label] - addr) // 2
def rx(op, r1, x2, b2, d):   return "%02X%X%X%X%03X" % (op, r1, x2, b2, d)
def rxy(op2, r1, x2, b2, d): return "E3%X%X%X%03X%02X%02X" % (r1, x2, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rsy(op2, r1, r3, b2, d): return "EB%X%X%X%03X%02X%02X" % (r1, r3, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rre(op2, r1, r2):        return "B9%02X00%X%X" % (op2, r1, r2)
def rr(op, r1, r2):          return "%02X%X%X" % (op, r1, r2)
def ri(r1, op4, i):          return "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i):         return "C0%X%X%08X" % (r1, op4, i & 0xFFFFFFFF)
def rief(op2, r1, r2, i3, i4, i5): return "EC%X%X%02X%02X%02X%02X" % (r1, r2, i3, i4, i5, op2)
def BRC(m, lab, label=None):
    I(lambda a, m=m, lab=lab: "A7%X4%04X" % (m, rel(lab, a) & 0xFFFF), "BRC  %d,%s" % (m, lab), label, 4)
def BRCTG(r, lab):
    I(lambda a, r=r, lab=lab: "A7%X7%04X" % (r, rel(lab, a) & 0xFFFF), "BRCTG R%d,%s" % (r, lab), None, 4)

tallies = []
def tally(what):
    slot = len(tallies); tallies.append(what)
    a = TALLY + 16 * slot
    assert a < TALLY + 0xFF0, what
    I("B2220010",            "IPM  R1           tally cc of %s at %X" % (what, a))
    I("8810001C",            "SRL  R1,28")
    I("89100002",            "SLL  R1,2")
    I(ri(15, 9, a),          "LGHI R15,X'%X'" % a)
    I(rx(0x58, 0, 1, 15, 0), "L    R0,0(R1,R15)")
    I(ri(0, 0xA, 1),         "AHI  R0,1")
    I(rx(0x50, 0, 1, 15, 0), "ST   R0,0(R1,R15)")
def fold(r):
    I("EBEE0005001C",        "RLLG R14,R14,5    fold R%d into R14" % r)
    I("B98200E%X" % r,       "XGR  R14,R%d" % r)
nlab = [0]
def new(p="T"):
    nlab[0] += 1
    return "%s%d" % (p, nlab[0])

# cc setters W1 (on R9 = copy of R7, second operand R8 / storage at R4)
W1 = [
    (rr(0x19, 7, 8), "CR   R7,R8"), (rr(0x15, 7, 8), "CLR  R7,R8"),
    (ri(7, 0xE, 5), "CHI  R7,5"), (rr(0x12, 9, 8), "LTR  R9,R8"),
    (rr(0x1A, 9, 8), "AR   R9,R8"), (ri(9, 0xA, -7), "AHI  R9,-7"),
    (rr(0x1B, 9, 8), "SR   R9,R8"), (rr(0x14, 9, 8), "NR   R9,R8"),
    (rr(0x17, 9, 8), "XR   R9,R8"), (rr(0x1E, 9, 8), "ALR  R9,R8"),
    (rr(0x1F, 9, 8), "SLR  R9,R8"), (rre(0x20, 7, 8), "CGR  R7,R8"),
    (rre(0x21, 7, 8), "CLGR R7,R8"), (rre(0x02, 9, 8), "LTGR R9,R8"),
    (rre(0x08, 9, 8), "AGR  R9,R8"), (rre(0x0B, 9, 8), "SLGR R9,R8"),
    (rre(0x80, 9, 8), "NGR  R9,R8"), (rre(0x0A, 9, 8), "ALGR R9,R8"),
    (rief(0x55, 9, 8, 0, 63, 3), "RISBG R9,R8,0,63,3"),
    (rief(0x54, 9, 8, 8, 40, 0), "RNSBG R9,R8,8,40,0"),
    (rsy(0x0A, 9, 8, 0, 3), "SRAG R9,R8,3"),
    (rx(0x59, 7, 0, 4, 8), "C    R7,8(,R4)"), (rx(0x55, 7, 0, 4, 8), "CL   R7,8(,R4)"),
    (rx(0x5A, 9, 0, 4, 12), "A    R9,12(,R4)"), (rx(0x54, 9, 0, 4, 12), "N    R9,12(,R4)"),
    ("91C3400F", "TM   15(R4),X'C3'"), ("95404008", "CLI  8(R4),X'40'"),
    (rxy(0x12, 9, 0, 4, 12), "LT   R9,12(,R4)"), (rxy(0x59, 7, 0, 4, 12), "CY   R7,12(,R4)"),
    (rxy(0x21, 7, 0, 4, 8), "CLG  R7,8(,R4)"), (rxy(0x80, 9, 0, 4, 8), "NG   R9,8(,R4)"),
]
# W2: overwrites the cc (register only)
W2 = [(rr(0x1A, 10, 8), "AR   R10,R8"), (rre(0x21, 8, 7), "CLGR R8,R7"),
      (rre(0x82, 10, 7), "XGR  R10,R7"), (rief(0x57, 10, 7, 4, 50, 9), "RXSBG R10,R7,4,50,9")]
# register-only ops that leave the cc alone
MID = [(rr(0x18, 11, 9), "LR   R11,R9"), ("41B09010", "LA   R11,16(,R9)"),
       (rre(0x04, 11, 9), "LGR  R11,R9"), (rre(0x0C, 11, 8), "MSGR R11,R8"),
       (rsy(0x0C, 11, 9, 0, 5), "SRLG R11,R9,5"), (rief(0x59, 11, 8, 32, 63, 4), "RISBGN R11,R8,32,63,4")]

def w1(i):
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rre(0x04, 10, 7), "LGR  R10,R7")
    I(*W1[i])

# --- setup
I(ri(6, 9, 24), "LGHI R6,24        passes over the table (most run compiled)")
I(ri(14, 9, 0), "LGHI R14,0        checksum")
I(ri(12, 9, 0), "LGHI R12,0        program check cc sum")
I(ril(13, 1, BAD), "LGFI R13,X'%X'    invalid page" % BAD)
I(ri(2, 9, 80), "LGHI R2,80        entries", "PASS")
I(ril(4, 1, DATA - 16), "LGFI R4,X'%X'" % (DATA - 16))
I(ri(4, 0xB, 16), "AGHI R4,16", "LOOP")
I(rxy(0x04, 7, 0, 4, 0), "LG   R7,0(,R4)")
I(rxy(0x04, 8, 0, 4, 8), "LG   R8,8(,R4)")

for i in range(len(W1)):
    nm = W1[i][1].split()[0]
    # a) W1 W2: dead
    w1(i); I(*W2[i % len(W2)]); tally(nm + " W2"); fold(9); fold(10)
    # b) W1, register-only ops, W2: dead
    w1(i); I(*MID[i % len(MID)]); I(*MID[(i + 3) % len(MID)]); I(*W2[(i + 1) % len(W2)])
    tally(nm + " mid W2"); fold(9); fold(10); fold(11)
    # c) W1, ALCGR (reads W1's cc, sets its own): live
    w1(i); I(rre(0x88, 10, 8), "ALCGR R10,R8"); tally(nm + " ALCGR"); fold(9); fold(10)
    # d) W1, BRC on it, then W2 on both paths: live
    t = new()
    w1(i); I(ri(11, 9, 0), "LGHI R11,0"); BRC(0xA, t); I(ri(11, 9, 1), "LGHI R11,1")
    I(*W2[(i + 2) % len(W2)], label=t); tally(nm + " BRC"); fold(11)
    # e) W1, storage operand on the invalid page (handler adds the old
    #    PSW's cc to R12), then W2: live
    w1(i); I(rx(0x58, 11, 0, 13, 0x40), "L    R11,X'40'(,R13)  invalid page")
    I(*W2[(i + 3) % len(W2)]); tally(nm + " fault"); fold(12)
# f) overflow with the FO mask on between two cc setters (handler: cc 3)
I(ril(1, 1, 0x08000000), "LGFI R1,X'08000000'")
I("0410", "SPM  R1           FO mask on")
I(ril(9, 1, 0x7FFFFFFF), "LGFI R9,X'7FFFFFFF'")
I(rr(0x19, 7, 8), "CR   R7,R8        (dead: AHI sets the cc)")
I(ri(9, 0xA, 1), "AHI  R9,1         overflow: program check 0008")
I(rre(0x21, 7, 8), "CLGR R7,R8"); tally("FO"); fold(9)
I(ri(1, 8, 0), "LHI  R1,0")
I("0410", "SPM  R1           FO mask off")
# g) overflow with the FO mask off in a dead AR / AGR (cc 3 not stored)
I(ril(9, 1, 0x7FFFFFFF), "LGFI R9,X'7FFFFFFF'")
I(rr(0x1A, 9, 9), "AR   R9,R9        overflow, cc dead")
I(rr(0x15, 7, 8), "CLR  R7,R8"); tally("ovf dead"); fold(9)
BRCTG(2, "LOOP")
BRCTG(6, "PASS")
I("B2B20900", "LPSWE X'900'      done")

# layout, labels
addr = CODE
for p in prog:
    p.append(addr)
    if p[3]: labels[p[3]] = addr
    addr += p[1]
assert addr < TALLY, hex(addr)
for p in prog:
    if callable(p[0]): p[0] = p[0](p[4])
    assert re.match(r"^[0-9A-F]+$", p[0]) and len(p[0]) == 2 * p[1], p

M = 0xFFFFFFFFFFFFFFFF
edge = [(0, 0), (1, 1), (M, 1), (1, M), (0x7FFFFFFF, 1), (0x80000000, 0x80000000),
        (0x7FFFFFFFFFFFFFFF, 1), (0x8000000000000000, M), (0xFFFFFFFF, 1),
        (0x123456789ABCDEF0, 0x123456789ABCDEF0), (0x40, 0xC3C3C3C3C3C3C3C3)]
x = 0x2545F4914F6CDD1D
dws = []
for k in range(80):
    if k < len(edge):
        d0, d1 = edge[k]
    else:
        x = (x * 6364136223846793005 + 1442695040888963407) & M; d0 = x
        x = (x * 6364136223846793005 + 1442695040888963407) & M; d1 = x
        if k % 5 == 0: d1 = d0
        if k % 7 == 0: d1 = (d1 & 0xFFFFFFFF) | (d0 & 0xFFFFFFFF00000000)
    dws.append("%016X%016X" % (d0, d1))
data = "".join(dws)

def rcmds(base, hexs):
    return ["r    %X=%s" % (base + i // 2, hexs[i:i+64]) for i in range(0, len(hexs), 64)]

lines = ["*Testcase hjit_inline6: condition-code liveness (JIT stage 9)",
"#",
"# Generated by hjit_inline6_gen.py. 24 passes over 80 value pairs: every",
"# inline cc setter followed by another cc setter (directly or after",
"# register-only ops: its cc is dead), or by something that sees its cc:",
"# ALCGR, BRC, a storage operand on an invalid page (page translation",
"# exception: the handler at 800 adds the old PSW's cc to R12 and skips",
"# the 4-byte instruction), a signed add overflow with the FO mask on.",
"# cc tallied at %X + 16*n, results folded into R14. Expected values:" % TALLY,
"# the interpreter's. DAT on (pages 0-F 1:1, page B invalid).",
"#"]
for p in prog:
    lines.append("#  %04X  %-12s %-6s %s" % (p[4], p[0], p[3] or "", p[2]))
lines += ["#  0800  E30001580004 LG   R0,X'158'     program check handler:",
          "#  0806  A70B0004     AGHI R0,4         skip the 4-byte instruction",
          "#  080A  E30001580024 STG  R0,X'158'      (page translation: nullified;",
          "#  0810  A7F90000     LGHI R15,0          overflow: completed, so the",
          "#  0814  43F00152     IC   R15,X'152'     next one is skipped too:",
          "#  0818  88F00004     SRL  R15,4          both cases are the same in",
          "#  081C  B90800CF     AGR  R12,R15        every run)",
          "#  0820  B2B20150     LPSWE X'150'",
          "#",
          "sysclear", "archlvl z",
          "r    10000=0000000000011000",
          "r    11000=0000000000000000000000000000100000000000000020000000000000003000",
          "r    11020=0000000000004000000000000000500000000000000060000000000000007000",
          "r    11040=00000000000080000000000000009000000000000000A0000000000000000400",
          "r    11060=000000000000C000000000000000D000000000000000E000000000000000F000",
          "cr   1=0000000000010000",
          "r    1A0=%s" % ("0400000180000000%016X" % CODE),
          "r    1D0=04000001800000000000000000000800"]
lines += rcmds(CODE, "".join(p[0] for p in prog))
lines += rcmds(DATA, data)
lines += ["r    800=E30001580004A70B0004E30001580024A7F9000043F0015288F00004B90800CF",
          "r    820=B2B20150",
          "r    900=00020001800000000000000000000000",
          "# page translation exceptions (invalid page B) and fixed-point",
          "# overflows, handled by the test",
          "*Program 0011",
          "*Program 0008",
          "runtest 30.0"]
checks = [("gpr", None)] + [("r %X.10" % (TALLY + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)]
lines.append("*Compare")
ref = open(sys.argv[1]).read() if len(sys.argv) > 1 else None
for cmd, what in checks:
    lines.append(cmd)
    if not ref:
        continue
    if cmd == "gpr":
        for r in (2, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14):
            v = re.findall(r"\bR%X=([0-9A-F]{16})" % r, ref)[-1]
            lines.append("*Gpr %d %s" % (r, v))
    else:
        a = int(cmd.split()[1].split(".")[0], 16)
        v = re.findall(r"R:0*%X +([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8})" % a, ref)[-1]
        lines.append('*Want "%s" %s' % (what, " ".join(v)))
lines.append("*Done")
print("\n".join(lines))
