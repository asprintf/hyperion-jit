#!/usr/bin/env python3
# hjit_inline4_gen.py - generates tests/hjit_inline4.tst (JIT stage 7:
# inline 64-bit register ops, RXY arithmetic, SRLG/SLLG/SRAG, STFH/LFH
# and the RISBG family).
#
#   python3 tests/hjit_inline4_gen.py > tests/hjit_inline4.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline4_gen.py interp.out > tests/hjit_inline4.tst
#       (expected values taken from an interpreter run's output)
#
# The expected values come from the interpreter (JIT off): the test checks
# that the compiled code gives exactly the same registers, condition codes
# and storage.
import re, sys

prog = []                       # [hex, text, label]
def I(h, t, label=None): prog.append([h, t, label])

def rx(op, r1, x2, b2, d):   return "%02X%X%X%X%03X" % (op, r1, x2, b2, d)
def rxy(op2, r1, x2, b2, d): return "E3%X%X%X%03X%02X%02X" % (r1, x2, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rsy(op2, r1, r3, b2, d): return "EB%X%X%X%03X%02X%02X" % (r1, r3, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rre(op2, r1, r2):        return "B9%02X00%X%X" % (op2, r1, r2)
def rr(op, r1, r2):          return "%02X%X%X" % (op, r1, r2)
def rief(op2, r1, r2, i3, i4, i5): return "EC%X%X%02X%02X%02X%02X" % (r1, r2, i3, i4, i5, op2)
def ri(r1, op4, i):          # (i = a label: branch, fixed up after layout)
    return "A7%X%X%s" % (r1, op4, i) if isinstance(i, str) else "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i):         return "C0%X%X%08X" % (r1, op4, i & 0xFFFFFFFF)

tallies = []
def tally(what):
    slot = len(tallies); tallies.append(what)
    a = 0x7000 + 16 * slot
    assert a < 0x7FF0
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
def setcc(n):                # cc = n (0..3) via SPM
    I(ri(1, 8, n << 12),     "LHI  R1,X'%X'" % (n << 12))
    I("89100010",            "SLL  R1,16")
    I("0410",                "SPM  R1           cc %d" % n)

# --- setup
I(ri(6, 9, 24),     "LGHI R6,24        passes over the table (most run compiled)")
I(ri(14, 9, 0),     "LGHI R14,0        checksum")
I(ri(11, 9, 0),     "LGHI R11,0        program checks seen")
I(ri(13, 9, 8),     "LGHI R13,8        index register")
I(ri(2, 9, 80),     "LGHI R2,80        entries", "PASS")
I(ri(4, 9, 0x3FF0), "LGHI R4,X'3FF0'   -> data table entry (16 bytes)")
I(ri(3, 9, 0x5FF0), "LGHI R3,X'5FF0'   -> result slot (16 bytes)")
# --- loop over the table: R7 = d0, R8 = d1
I(ri(4, 0xB, 16), "AGHI R4,16", "LOOP")
I(ri(3, 0xB, 16), "AGHI R3,16")
I(rxy(0x04, 7, 0, 4, 0), "LG   R7,0(,R4)")
I(rxy(0x04, 8, 0, 4, 8), "LG   R8,8(,R4)")
# RR 32-bit (high half of R9 = R7's, must stay)
for op, nm, cc in [(0x1B, "SR", 1), (0x14, "NR", 1), (0x16, "OR", 1), (0x17, "XR", 1),
                   (0x1E, "ALR", 1), (0x1F, "SLR", 1)]:
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rr(op, 9, 8), "%-4s R9,R8" % nm); tally(nm); fold(9)
I(rre(0x04, 9, 7), "LGR  R9,R7")
I(rr(0x1F, 9, 9), "SLR  R9,R9        (same register)"); tally("SLR same"); fold(9)
# RRE
I(rre(0x04, 9, 8), "LGR  R9,R8"); fold(9)
I(rre(0x02, 9, 8), "LTGR R9,R8"); tally("LTGR"); fold(9)
I(rre(0x14, 9, 8), "LGFR R9,R8"); fold(9)
I(rre(0x16, 9, 7), "LLGFR R9,R7"); fold(9)
for op2, nm in [(0x08, "AGR"), (0x09, "SGR"), (0x0A, "ALGR"), (0x0B, "SLGR"), (0x0C, "MSGR"),
                (0x80, "NGR"), (0x81, "OGR"), (0x82, "XGR"), (0x18, "AGFR")]:
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rre(op2, 9, 8), "%-4s R9,R8" % nm)
    if nm != "MSGR": tally(nm)
    fold(9)
I(rre(0x20, 7, 8), "CGR  R7,R8");  tally("CGR")
I(rre(0x21, 7, 8), "CLGR R7,R8");  tally("CLGR")
I(rre(0x20, 8, 8), "CGR  R8,R8");  tally("CGR same")
# ALCGR / SLBGR with every carry-in (cc 0..3 set by SPM)
for c in range(4):
    setcc(c)
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rre(0x88, 9, 8), "ALCGR R9,R8"); tally("ALCGR cc%d" % c); fold(9)
    setcc(c)
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rre(0x89, 9, 8), "SLBGR R9,R8"); tally("SLBGR cc%d" % c); fold(9)
# a 128-bit add / subtract chain (as big-number code does)
I(rre(0x04, 9, 7),  "LGR  R9,R7")
I(rre(0x04, 10, 8), "LGR  R10,R8")
I(rre(0x0A, 10, 7), "ALGR R10,R7      low")
I(rre(0x88, 9, 8),  "ALCGR R9,R8      high"); tally("ALGR+ALCGR"); fold(9); fold(10)
I(rre(0x0B, 10, 8), "SLGR R10,R8      low")
I(rre(0x89, 9, 7),  "SLBGR R9,R7      high"); tally("SLGR+SLBGR"); fold(9); fold(10)
# Shifts: count from a register (R7 & 63 + d), and constant counts
I(rre(0x04, 12, 7), "LGR  R12,R7")
for op2, nm in [(0x0C, "SRLG"), (0x0D, "SLLG"), (0x0A, "SRAG")]:
    I(rsy(op2, 9, 8, 12, 0), "%-4s R9,R8,0(R12)" % nm); fold(9)
    I(rsy(op2, 9, 8, 12, -3), "%-4s R9,R8,-3(R12)" % nm); fold(9)
    if nm == "SRAG": tally("SRAG")
    for n in (0, 1, 31, 32, 62, 63, 64 + 5):
        I(rsy(op2, 9, 8, 0, n), "%-4s R9,R8,%d" % (nm, n)); fold(9)
        if nm == "SRAG": tally("SRAG %d" % n)
I(rsy(0x0D, 8, 8, 0, 4), "SLLG R8,R8,4     (r1 = r3)"); fold(8)
I(rxy(0x04, 8, 0, 4, 8), "LG   R8,8(,R4)")
# RXY 4-byte into GR_L (high half kept)
for op2, nm, d in [(0x5A, "AY", 4), (0x5B, "SY", 12), (0x5E, "ALY", 4), (0x5F, "SLY", 12),
                   (0x58, "LY", 12), (0x59, "CY", 4), (0x55, "CLY", 4),
                   (0x54, "NY", 12), (0x56, "OY", 4), (0x57, "XY", 12)]:
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rxy(op2, 9, 0, 4, d), "%-4s R9,%d(,R4)" % (nm, d))
    if nm != "LY": tally(nm)
    fold(9)
# RXY 8-byte into GR_G, one with an index register, one with a negative displacement
I(ri(12, 9, 0), "LGHI R12,0")
I(rxy(0x08, 12, 4, 0, 0), "AG   R12,0(R4)    (index only)"); fold(12)
I(ri(12, 9, 0x40), "LGHI R12,X'40'")
I(rre(0x08, 12, 4), "AGR  R12,R4       R12 = R4 + X'40'")
for op2, nm, x, b, d in [(0x08, "AG", 13, 4, 0), (0x09, "SG", 0, 12, -0x38), (0x0A, "ALG", 0, 4, 8),
                         (0x0B, "SLG", 13, 4, 0), (0x20, "CG", 0, 4, 8), (0x21, "CLG", 0, 12, -0x40),
                         (0x80, "NG", 0, 4, 8), (0x81, "OG", 0, 4, 8), (0x82, "XG", 13, 4, -8)]:
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rxy(op2, 9, x, b, d), "%-4s R9,%d(R%d,R%d)" % (nm, d, x, b)); tally(nm); fold(9)
# RXY 4-byte extended into GR_G
for op2, nm, d in [(0x18, "AGF", 12), (0x19, "SGF", 4), (0x1A, "ALGF", 12), (0x1B, "SLGF", 4)]:
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rxy(op2, 9, 0, 4, d), "%-4s R9,%d(,R4)" % (nm, d)); tally(nm); fold(9)
# Stores
I(rxy(0x50, 7, 0, 3, 0), "STY  R7,0(,R3)")
I(rxy(0xCB, 8, 0, 3, 4), "STFH R8,4(,R3)")
I(rxy(0x50, 8, 13, 3, 0), "STY  R8,0(R13,R3)  (index: offset 8)")
I(rre(0x04, 9, 7), "LGR  R9,R7")
I(rxy(0xCA, 9, 0, 4, 12), "LFH  R9,12(,R4)  (low half kept)"); fold(9)
# RISBG family: (op2, i3, i4, i5, name)
for op2, i3, i4, i5, nm in [
        (0x55, 0, 63, 0, "RISBG all"), (0x55, 40, 0x80 | 47, 8, "RISBG z"), (0x55, 0, 31, 32, "RISBG hi"),
        (0x55, 60, 3, 13, "RISBG wrap"), (0x55, 48, 0x80 | 63, 0, "RISBG z low16"),
        (0x59, 8, 55, 61, "RISBGN"), (0x59, 33, 0x80 | 33, 1, "RISBGN z 1 bit"),
        (0x5D, 0, 0x80 | 31, 32, "RISBHG z"), (0x5D, 4, 27, 0, "RISBHG"),
        (0x51, 0, 0x80 | 31, 0, "RISBLG z"), (0x51, 8, 23, 40, "RISBLG"),
        (0x54, 0, 63, 3, "RNSBG"), (0x54, 0x80 | 16, 47, 0, "RNSBG test"),
        (0x56, 32, 63, 32, "ROSBG"), (0x56, 0x80 | 0, 15, 7, "ROSBG test"),
        (0x57, 10, 50, 60, "RXSBG"), (0x57, 0x80 | 62, 1, 9, "RXSBG test wrap")]:
    I(rre(0x04, 9, 7), "LGR  R9,R7")
    I(rief(op2, 9, 8, i3, i4, i5), "%-8s R9,R8,%d,%d,%d" % (nm.split()[0], i3, i4, i5))
    if op2 in (0x55, 0x54, 0x56, 0x57): tally(nm)
    else: setcc(3)              # (cc unchanged by RISBGN/HG/LG: set a known one)
    fold(9)
I(rief(0x55, 9, 9, 0, 0x80 | 63, 1), "RISBG R9,R9,0,X'BF',1  (r1 = r2)"); tally("RISBG same"); fold(9)
I(ri(2, 7, "LOOP"), "BRCTG R2,LOOP")
I(ri(6, 7, "PASS"), "BRCTG R6,PASS")
# --- page crossing (to the handler): operands at 8FFC..9003
I(ril(12, 1, 0x8000), "LGFI R12,X'8000'")
I(rre(0x04, 9, 7), "LGR  R9,R7")
I(rxy(0x08, 9, 0, 12, 0xFFC), "AG   R9,X'FFC'(,R12)  crosses into page 9"); fold(9)
I(rxy(0x5A, 9, 0, 12, 0xFFE), "AY   R9,X'FFE'(,R12)  crosses"); fold(9)
I(rxy(0x50, 7, 0, 12, 0xFFD), "STY  R7,X'FFD'(,R12)  crosses")
I(rxy(0xCB, 7, 0, 12, 0x7FF), "STFH R7,X'7FF'(,R12)")
# --- overflow with the fixed-point-overflow mask on: program check 8
I(ril(1, 1, 0x08000000), "LGFI R1,X'08000000'")
I("0410", "SPM  R1           FO mask on")
I(ri(2, 9, 20), "LGHI R2,20")
I(ril(12, 1, 0x8100), "LGFI R12,X'8100'  (8100: X'7FFFFFFFFFFFFFFF' x2, 8110: 1)")
I(ril(13, 1, 0x7FFFFFFF), "LGFI R13,X'7FFFFFFF'", "LP")
I(rxy(0x5A, 13, 0, 12, 0x10), "AY   R13,X'10'(,R12)  +1: pgm check 0008")
I(rxy(0x04, 13, 0, 12, 8), "LG   R13,8(,R12)")
I(rre(0x08, 13, 13), "AGR  R13,R13      pgm check 0008")
I(rxy(0x04, 13, 0, 12, 8), "LG   R13,8(,R12)")
I(rxy(0x08, 13, 0, 12, 8), "AG   R13,8(,R12)  pgm check 0008")
I(ri(13, 9, -2), "LGHI R13,-2")
I(rxy(0x09, 13, 0, 12, 8), "SG   R13,8(,R12)  pgm check 0008")
I(rxy(0x04, 13, 0, 12, 8), "LG   R13,8(,R12)")
I(rxy(0x18, 13, 0, 12, 0x10), "AGF  R13,X'10'(,R12)  pgm check 0008")
I(ril(13, 1, 0x80000000), "LGFI R13,X'80000000'")
I(rr(0x1B, 13, 12), "SR   R13,R12      (R12 low half X'8100' > 0): pgm check 0008")
I(ri(2, 7, "LP"), "BRCTG R2,LP")
I(ri(1, 8, 0), "LHI  R1,0")
I("0410", "SPM  R1")
I("B2B20900", "LPSWE X'900'      done")

# layout and branch offsets
CODE = 0x1000
addr = CODE; labels = {}
for p in prog:
    p.append(addr)
    if p[2]: labels[p[2]] = addr
    addr += len(p[0]) // 2 if re.match(r"^[0-9A-F]+$", p[0]) else 4   # (branch to a label)
assert addr < 0x3FF0, hex(addr)
for p in prog:
    h = p[0]
    m = re.match(r"A7([0-9A-F])7(\w+)$", h) if not re.match(r"^[0-9A-F]+$", h) else None
    if m:
        rel = (labels[m.group(2)] - p[3]) // 2
        assert -32768 <= rel < 0
        p[0] = "A7%s7%04X" % (m.group(1), rel & 0xFFFF)
    assert re.match(r"^[0-9A-F]+$", p[0]) and len(p[0]) in (4, 8, 12), p

# data table: 81 entries of two doublewords (d0, d1) from 4000
M = 0xFFFFFFFFFFFFFFFF
edge = [(0, 0), (1, 1), (M, 1), (1, M), (0x7FFFFFFFFFFFFFFF, 1), (0x8000000000000000, M),
        (0x8000000000000000, 0x8000000000000000), (0x7FFFFFFF, 1), (0xFFFFFFFF80000000, 0xFFFFFFFF),
        (0x00000000FFFFFFFF, 0x0000000000000001), (0x123456789ABCDEF0, 0x123456789ABCDEF0),
        (0x0000000100000000, 0xFFFFFFFF00000000), (0xFFFFFFFFFFFFFFC0, 0x8000000080000000),
        (0x000000000000003F, 0x7FFFFFFF7FFFFFFF), (0x8000000000000001, 0x8000000000000001),
        (0x00000000FFFFFFFF, 0x00000000FFFFFFFF)]
x = 0x2545F4914F6CDD1D
dws = []
for k in range(81):
    if k < len(edge):
        d0, d1 = edge[k]
    else:
        x = (x * 6364136223846793005 + 1442695040888963407) & M; d0 = x
        x = (x * 6364136223846793005 + 1442695040888963407) & M; d1 = x
        if k % 5 == 0: d1 = d0
        if k % 7 == 0: d1 = (d1 & 0xFFFFFFFF) | (d0 & 0xFFFFFFFF00000000)
        if k % 11 == 0: d0 &= 0xFFFFFFFF
    dws.append("%016X%016X" % (d0, d1))
data = "".join(dws)

def rcmds(base, hexs):
    out = []
    for i in range(0, len(hexs), 64):
        out.append("r    %X=%s" % (base + i // 2, hexs[i:i+64]))
    return out

code = "".join(p[0] for p in prog)
lines = ["*Testcase hjit_inline4: 64-bit / RXY ops, shifts, RISBG (JIT stage 7)",
"#",
"# Generated by hjit_inline4_gen.py. 24 passes over a table of 80 entries",
"# (edge values, then pseudo-random ones) run every stage 7 instruction,",
"# tally its condition code at 7000 + 16*n and fold its result into R14.",
"# Then page-crossing operands and overflow with the FO mask on (program",
"# checks, counted in R11 by the handler at 800). Expected values: the",
"# interpreter's. DAT on (pages 0-F 1:1), 64-bit addressing; code at 1000.",
"#"]
for p in prog:
    lines.append("#  %04X  %-12s %-4s %s" % (p[3], p[0], p[2] or "", p[1]))
lines += ["#  0800  A7BB0001     AGHI R11,1        program check handler",
          "#  0804  B2B20150     LPSWE X'150'      resume",
          "#",
          "sysclear", "archlvl z",
          "r    10000=0000000000011000",
          "r    11000=0000000000000000000000000000100000000000000020000000000000003000",
          "r    11020=0000000000004000000000000000500000000000000060000000000000007000",
          "r    11040=00000000000080000000000000009000000000000000A000000000000000B000",
          "r    11060=000000000000C000000000000000D000000000000000E000000000000000F000",
          "cr   1=0000000000010000",
          "r    1A0=%s" % ("0400000180000000%016X" % CODE),
          "r    1D0=04000001800000000000000000000800"]
lines += rcmds(CODE, code)
lines += rcmds(0x4000, data)
lines += ["r    8FF8=0123456789ABCDEFFEDCBA9876543210",
          "r    8100=7FFFFFFFFFFFFFFF7FFFFFFFFFFFFFFF0000000100000000",
          "r    800=A7BB0001B2B20150",
          "r    900=00020001800000000000000000000000",
          "# 120 fixed-point overflow exceptions, handled by the test",
          "*Program 0008",
          "runtest 10.0"]

# expected values
checks = [("gpr", None)] + [("r %X.10" % (0x7000 + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)] + \
         [("r 6000.10", "results 1"), ("r 64F0.10", "results 80"), ("r 8FF0.10", "page cross 1"),
          ("r 9000.10", "page cross 2"), ("r 87F0.10", "STFH 1"), ("r 8800.10", "STFH 2")]
lines.append("*Compare")
ref = open(sys.argv[1]).read() if len(sys.argv) > 1 else None
for cmd, what in checks:
    lines.append(cmd)
    if not ref:
        continue
    if cmd == "gpr":
        for r in (2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14):
            v = re.findall(r"\bR%X=([0-9A-F]{16})" % r, ref)[-1]     # (last: the final gpr)
            lines.append("*Gpr %d %s" % (r, v))
    else:
        a = int(cmd.split()[1].split(".")[0], 16)
        v = re.findall(r"R:0*%X +([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8})" % a, ref)[-1]
        lines.append('*Want "%s" %s' % (what, " ".join(v)))
lines.append("*Done")
print("\n".join(lines))
