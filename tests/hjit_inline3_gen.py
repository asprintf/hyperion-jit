#!/usr/bin/env python3
# hjit_inline3_gen.py - generates tests/hjit_inline3.tst (JIT stage 5:
# inline storage-operand instructions IC STC LH STH C CL A S N O X LT LTG
# LGF LLGF MVI CLI TM NI OI XI).
#
#   python3 tests/hjit_inline3_gen.py > tests/hjit_inline3.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline3_gen.py interp.out > tests/hjit_inline3.tst
#       (expected values taken from an interpreter run's output)
#
# The expected values come from the interpreter (JIT off): the test checks
# that the compiled code gives exactly the same registers, condition codes
# and storage.
import re, sys

prog = []                       # [hex, text, label]
def I(h, t, label=None): prog.append([h, t, label])

def rx(op, r1, x2, b2, d):  return "%02X%X%X%X%03X" % (op, r1, x2, b2, d)
def rxy(op2, r1, x2, b2, d): return "E3%X%X%X%03X%02X%02X" % (r1, x2, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rsy(op2, r1, r3, b2, d): return "EB%X%X%X%03X%02X%02X" % (r1, r3, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def si(op, i2, b1, d1):     return "%02X%02X%X%03X" % (op, i2, b1, d1)
def rr(op, r1, r2):         return "%02X%X%X" % (op, r1, r2)
def ri(r1, op4, i):         # (i = a label: branch, fixed up after layout)
    return "A7%X%X%s" % (r1, op4, i) if isinstance(i, str) else "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i):        return "C0%X%X%08X" % (r1, op4, i & 0xFFFFFFFF)

def tally(slot, what):
    a = 0x7000 + 16 * slot
    I("B2220010",            "IPM  R1           tally cc of %s at %X" % (what, a))
    I("8810001C",            "SRL  R1,28")
    I("89100002",            "SLL  R1,2")
    I(ri(15, 9, a),          "LGHI R15,X'%X'" % a)
    I(rx(0x58, 0, 1, 15, 0), "L    R0,0(R1,R15)")
    I(ri(0, 0xA, 1),         "AHI  R0,1")
    I(rx(0x50, 0, 1, 15, 0), "ST   R0,0(R1,R15)")
def fold(r):
    I("EBEE0005001D",        "RLLG R14,R14,5    fold R%d into R14" % r)
    I("B98200E%X" % r,       "XGR  R14,R%d" % r)

# --- setup
I(ri(6, 9, 10),     "LGHI R6,10        passes over the table")
I(ri(5, 9, 0x6000), "LGHI R5,X'6000'   work bytes")
I(ri(14, 9, 0),     "LGHI R14,0        checksum")
I(ri(11, 9, 0),     "LGHI R11,0        program checks seen")
I(ri(2, 9, 100),    "LGHI R2,100       entries", "PASS")
I(ri(4, 9, 0x3FF8), "LGHI R4,X'3FF8'   -> data table entry (8 bytes)")
I(ri(3, 9, 0x4FF0), "LGHI R3,X'4FF0'   -> result slot (16 bytes)")
# --- loop over the table
I(ri(4, 0xB, 8),  "AGHI R4,8", "LOOP")
I(ri(3, 0xB, 16), "AGHI R3,16")
I(rx(0x58, 7, 0, 4, 0), "L    R7,0(,R4)    w0")
I(rx(0x59, 7, 0, 4, 4), "C    R7,4(,R4)");  tally(0, "C")
I(rx(0x55, 7, 0, 4, 4), "CL   R7,4(,R4)");  tally(1, "CL")
I(rr(0x18, 8, 7), "LR   R8,R7")
I(rx(0x5A, 8, 0, 4, 4), "A    R8,4(,R4)");  tally(2, "A");  fold(8)
I(rr(0x18, 8, 7), "LR   R8,R7")
I(rx(0x5B, 8, 0, 4, 4), "S    R8,4(,R4)");  tally(3, "S");  fold(8)
I(rr(0x18, 8, 7), "LR   R8,R7")
I(rx(0x54, 8, 0, 4, 4), "N    R8,4(,R4)");  tally(4, "N");  fold(8)
I(rx(0x56, 8, 0, 4, 4), "O    R8,4(,R4)");  tally(5, "O");  fold(8)
I(rx(0x57, 8, 0, 4, 0), "X    R8,0(,R4)");  tally(6, "X");  fold(8)
I(ril(9, 8, 0xDEADBEEF), "IIHF R9,X'DEADBEEF'")
I(rxy(0x12, 9, 0, 4, 0), "LT   R9,0(,R4)    (high half kept)"); tally(7, "LT");  fold(9)
I(rxy(0x02, 9, 0, 4, 0), "LTG  R9,0(,R4)");  tally(8, "LTG"); fold(9)
I(rxy(0x14, 10, 0, 4, 0), "LGF  R10,0(,R4)"); fold(10)
I(rxy(0x16, 10, 0, 4, 4), "LLGF R10,4(,R4)"); fold(10)
I(ril(12, 8, 0xCAFEBABE), "IIHF R12,X'CAFEBABE'")
I(ril(12, 9, 0x11223344), "IILF R12,X'11223344'")
I(rx(0x43, 12, 0, 4, 3), "IC   R12,3(,R4)   (other bytes kept)"); fold(12)
I(rx(0x48, 12, 0, 4, 2), "LH   R12,2(,R4)   (high half kept)");   fold(12)
I(rx(0x40, 12, 0, 3, 0), "STH  R12,0(,R3)")
I(rx(0x42, 7, 0, 3, 2),  "STC  R7,2(,R3)")
I(si(0x92, 0x5A, 3, 3),  "MVI  3(R3),X'5A'")
I(rx(0x50, 8, 0, 3, 4),  "ST   R8,4(,R3)")
I(rxy(0x04, 13, 0, 3, 0), "LG   R13,0(,R3)"); fold(13)
I(si(0x95, 0x80, 4, 1), "CLI  1(R4),X'80'");  tally(9, "CLI")
I(si(0x91, 0x81, 4, 1), "TM   1(R4),X'81'");  tally(10, "TM 81")
I(si(0x91, 0x00, 4, 1), "TM   1(R4),X'00'");  tally(11, "TM 00")
I(rx(0x43, 13, 0, 4, 5), "IC   R13,5(,R4)")
I(rx(0x42, 13, 0, 5, 0), "STC  R13,0(,R5)")
I(si(0x94, 0xF0, 5, 0), "NI   0(R5),X'F0'");  tally(12, "NI")
I(si(0x96, 0x0C, 5, 0), "OI   0(R5),X'0C'");  tally(13, "OI")
I(si(0x97, 0xFF, 5, 0), "XI   0(R5),X'FF'");  tally(14, "XI")
I(rx(0x43, 13, 0, 5, 0), "IC   R13,0(,R5)"); fold(13)
I(rx(0x48, 13, 0, 5, 0xFFF), "LH   R13,X'FFF'(,R5)  crosses into page 7"); fold(13)
I(rx(0x90, 7, 10, 5, 0x200), "STM  R7,R10,X'200'(R5)")
I(rx(0x98, 12, 13, 5, 0x204), "LM   R12,R13,X'204'(R5)"); fold(12); fold(13)
I(rsy(0x24, 7, 10, 5, 0x300), "STMG R7,R10,X'300'(R5)")
I(rsy(0x04, 12, 13, 5, 0x308), "LMG  R12,R13,X'308'(R5)"); fold(12); fold(13)
I(rx(0x90, 14, 1, 5, 0x400), "STM  R14,R1,X'400'(R5)   wraps: R14 R15 R0 R1")
I(rx(0x98, 12, 13, 5, 0x404), "LM   R12,R13,X'404'(R5)"); fold(12); fold(13)
I("B90400C5", "LGR  R12,R5")
I(rx(0x98, 12, 13, 12, 0x200), "LM   R12,R13,X'200'(R12)  loads its own base"); fold(12); fold(13)
I(rx(0x98, 12, 13, 5, 0xFFC), "LM   R12,R13,X'FFC'(R5)   crosses into page 7"); fold(12); fold(13)
I(ri(2, 7, "LOOP"), "BRCTG R2,LOOP")
I(ri(6, 7, "PASS"), "BRCTG R6,PASS")
# --- A / S overflow with the fixed-point-overflow mask on: program check 8
I(ril(1, 1, 0x08000000), "LGFI R1,X'08000000'")
I("0410", "SPM  R1           FO mask on")
I(ri(2, 9, 50), "LGHI R2,50")
I(ril(13, 1, 0x7FFFFFFF), "LGFI R13,X'7FFFFFFF'", "LP")
I(rx(0x5A, 13, 0, 5, 0x100), "A    R13,X'100'(,R5)   +1: pgm check 0008")
I(ril(12, 1, 0x80000000), "LGFI R12,X'80000000'")
I(rx(0x5B, 12, 0, 5, 0x100), "S    R12,X'100'(,R5)   -1: pgm check 0008")
I(ri(2, 7, "LP"), "BRCTG R2,LP")
I(ri(1, 8, 0), "LHI  R1,0")
I("0410", "SPM  R1")
I("B2B20900", "LPSWE X'900'      done")

# layout and branch offsets
addr = 0x200; labels = {}
for p in prog:
    p.append(addr)
    if p[2]: labels[p[2]] = addr
    addr += len(p[0]) // 2 if re.match(r"^[0-9A-F]+$", p[0]) else 4   # (branch to a label)
assert addr < 0x800, hex(addr)
for p in prog:
    h = p[0]
    m = re.match(r"A7([0-9A-F])7(\w+)$", h) if not re.match(r"^[0-9A-F]+$", h) else None
    if m:
        rel = (labels[m.group(2)] - p[3]) // 2
        assert -32768 <= rel < 0
        p[0] = "A7%s7%04X" % (m.group(1), rel & 0xFFFF)
    assert re.match(r"^[0-9A-F]+$", p[0]) and len(p[0]) in (4, 8, 12), p

# data table: 101 entries of two words (w0, w1) from 4000
edge = [(0, 0), (1, 1), (0x7FFFFFFF, 1), (0x80000000, 1), (0x80000000, 0x80000000),
        (0xFFFFFFFF, 1), (5, 0xFFFFFFFF), (0x7FFFFFF0, 0x20), (0x00810000, 0),
        (0x00800000, 0x00FF0000), (0x00010000, 0x00F00000), (0x007F8000, 0x0000FFFF),
        (0xFFFF7FFF, 0x12345678), (0x12345678, 0x12345678), (0x00008000, 0x80000000),
        (0x40000000, 0x40000000), (0xC0000000, 0x40000000)]
x = 0x2545F491
words = []
for k in range(101):
    if k < len(edge):
        w0, w1 = edge[k]
    else:
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF; w0 = x
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF; w1 = x
        if k % 5 == 0: w1 = w0
        if k % 7 == 0: w0 = (w0 & 0xFF00FFFF) | (0x81 << 16)
    words.append("%08X%08X" % (w0, w1))
data = "".join(words)

def rcmds(base, hexs):
    out = []
    for i in range(0, len(hexs), 64):
        out.append("r    %X=%s" % (base + i // 2, hexs[i:i+64]))
    return out

code = "".join(p[0] for p in prog)
lines = ["*Testcase hjit_inline3: storage-operand ops (JIT stage 5)",
"#",
"# Generated by hjit_inline3_gen.py. 10 passes over a table of 100 entries",
"# (STM/LM/STMG/LMG included)",
"# (edge values, then pseudo-random ones) run every stage 5 instruction,",
"# tallies its condition code at 7000 + 16*n and folds its result into",
"# R14. Then A / S overflow with the FO mask on (program checks, counted",
"# in R11 by the handler at 800). Expected values: the interpreter's.",
"# DAT on (pages 0-F 1:1) and 64-bit addressing, as in hjit_inline2.tst.",
"#"]
for p in prog:
    lines.append("#  %03X  %-12s %-4s %s" % (p[3], p[0], p[2] or "", p[1]))
lines += ["#  800  A7BB0001     AGHI R11,1        program check handler",
          "#  804  B2B20150     LPSWE X'150'      resume",
          "#",
          "sysclear", "archlvl z",
          "r    10000=0000000000011000",
          "r    11000=0000000000000000000000000000100000000000000020000000000000003000",
          "r    11020=0000000000004000000000000000500000000000000060000000000000007000",
          "r    11040=00000000000080000000000000009000000000000000A000000000000000B000",
          "r    11060=000000000000C000000000000000D000000000000000E000000000000000F000",
          "cr   1=0000000000010000",
          "r    1A0=04000001800000000000000000000200",
          "r    1D0=04000001800000000000000000000800"]
lines += rcmds(0x200, code)
lines += rcmds(0x4000, data)
lines += ["r    6100=00000001",
          "r    800=A7BB0001B2B20150",
          "r    900=00020001800000000000000000000000",
          "# 100 fixed-point overflow exceptions, handled by the test",
          "*Program 0008",
          "runtest 1.0"]

# expected values
checks = [("gpr", None)] + [("r %X.10" % (0x7000 + 16 * n), "cc 0-3 of " + w) for n, w in
          enumerate(["C", "CL", "A", "S", "N", "O", "X", "LT", "LTG", "CLI", "TM 81",
                     "TM 00", "NI", "OI", "XI"])] + \
         [("r 5000.10", "results 1"), ("r 5630.10", "results 100"), ("r 6000.10", "work byte"),
          ("r 6200.10", "STM"), ("r 6300.10", "STMG 1"), ("r 6310.10", "STMG 2"), ("r 6400.10", "STM wrap")]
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
