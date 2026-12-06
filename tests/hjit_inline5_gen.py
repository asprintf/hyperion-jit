#!/usr/bin/env python3
# hjit_inline5_gen.py - generates tests/hjit_inline5.tst (JIT stage 8:
# inline compare-and-branch CRJ CGRJ CLRJ CLGRJ CIJ CGIJ CLIJ CLGIJ,
# calls BRAS BRASL BASR and register branches BCR).
#
#   python3 tests/hjit_inline5_gen.py > tests/hjit_inline5.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline5_gen.py interp.out > tests/hjit_inline5.tst
#       (expected values taken from an interpreter run's output)
#
# The expected values come from the interpreter (JIT off): the test checks
# that the compiled code gives exactly the same registers, condition codes,
# link addresses and BEAR.
import re, sys

CODE = 0x1000           # main program (several pages)
FAR  = 0x6000           # subroutines in another page
DATA = 0x8000           # table of 80 entries (d0, d1)
BEAR = 0x9000           # STBEAR result
TALLY = 0x7000          # cc tallies

prog = []               # [hex or fn(addr) -> hex, size, text, label]
far  = []               # same, laid out at FAR
cur  = prog
def I(h, t, label=None, size=None):
    cur.append([h, size if size else len(h) // 2, t, label])
labels = {}
def rel(label, addr):   # halfwords from addr to label
    return (labels[label] - addr) // 2

def rx(op, r1, x2, b2, d):   return "%02X%X%X%X%03X" % (op, r1, x2, b2, d)
def rxy(op2, r1, x2, b2, d): return "E3%X%X%X%03X%02X%02X" % (r1, x2, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rre(op2, r1, r2):        return "B9%02X00%X%X" % (op2, r1, r2)
def ri(r1, op4, i):          return "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i):         return "C0%X%X%08X" % (r1, op4, i & 0xFFFFFFFF)

def LGHI(r, i, label=None): I(ri(r, 9, i), "LGHI R%d,%d" % (r, i), label)
def AGHI(r, i, label=None): I(ri(r, 0xB, i), "AGHI R%d,%d" % (r, i), label)
def LGFI_L(r, lab, plus=0): # LGFI r,A(label)+plus
    I(lambda a, lab=lab, r=r, plus=plus: ril(r, 1, labels[lab] + plus),
      "LGFI R%d,A(%s)%s" % (r, lab, "+%d" % plus if plus else ""), size=6)
def BRC(m, lab, label=None):
    I(lambda a, m=m, lab=lab: "A7%X4%04X" % (m, rel(lab, a) & 0xFFFF), "BRC  %d,%s" % (m, lab), label, 4)
def BRCL(m, lab, label=None):
    I(lambda a, m=m, lab=lab: "C0%X4%08X" % (m, rel(lab, a) & 0xFFFFFFFF), "BRCL %d,%s" % (m, lab), label, 6)
def BRCTG(r, lab):
    I(lambda a, r=r, lab=lab: "A7%X7%04X" % (r, rel(lab, a) & 0xFFFF), "BRCTG R%d,%s" % (r, lab), None, 4)
def BRAS(r, lab, label=None):
    I(lambda a, r=r, lab=lab: "A7%X5%04X" % (r, rel(lab, a) & 0xFFFF), "BRAS R%d,%s" % (r, lab), label, 4)
def BRASL(r, lab, label=None):
    I(lambda a, r=r, lab=lab: "C0%X5%08X" % (r, rel(lab, a) & 0xFFFFFFFF), "BRASL R%d,%s" % (r, lab), label, 6)
def BCR(m, r, label=None):  I("07%X%X" % (m, r), "BCR  %d,R%d" % (m, r), label)
def BASR(r1, r2, label=None): I("0D%X%X" % (r1, r2), "BASR R%d,R%d" % (r1, r2), label)
def RIEB(op2, nm, r1, r2, m3, lab, label=None):
    I(lambda a, op2=op2, r1=r1, r2=r2, m3=m3, lab=lab:
      "EC%X%X%04X%X0%02X" % (r1, r2, rel(lab, a) & 0xFFFF, m3, op2),
      "%-5s R%d,R%d,%d,%s" % (nm, r1, r2, m3, lab), label, 6)
def RIEC(op2, nm, r1, i2, m3, lab, label=None):
    I(lambda a, op2=op2, r1=r1, i2=i2, m3=m3, lab=lab:
      "EC%X%X%04X%02X%02X" % (r1, m3, rel(lab, a) & 0xFFFF, i2, op2),
      "%-5s R%d,%d,%d,%s" % (nm, r1, i2, m3, lab), label, 6)

tallies = []
def tally(what):
    slot = len(tallies); tallies.append(what)
    a = TALLY + 16 * slot
    assert a < TALLY + 0xFF0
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
def setcc(n):
    I(ri(1, 8, n << 12),     "LHI  R1,X'%X'" % (n << 12))
    I("89100010",            "SLL  R1,16")
    I("0410",                "SPM  R1           cc %d" % n)

nlab = [0]
def new(p="T"):
    nlab[0] += 1
    return "%s%d" % (p, nlab[0])

CMPS = [(0x76, "CRJ", True), (0x64, "CGRJ", True), (0x77, "CLRJ", True), (0x65, "CLGRJ", True),
        (0x7E, "CIJ", False), (0x7C, "CGIJ", False), (0x7F, "CLIJ", False), (0x7D, "CLGIJ", False)]
IMMS = [0x00, 0x01, 0x7F, 0x80, 0xFF]

def far_sub(name, add, ret_reg=None, back=None):
    """A subroutine in the FAR page: AGHI R10,add; then BR ret_reg or BRCL 15,back"""
    global cur
    save, cur = cur, far
    AGHI(10, add, name)
    if ret_reg is not None: BCR(15, ret_reg)
    else:                   BRCL(15, back)
    cur = save

# --- setup
LGHI(6, 24, None);  prog[-1][2] += "   passes over the table (most run compiled)"
LGHI(14, 0); LGHI(10, 0); LGHI(11, 0)
LGHI(2, 80, "PASS")
I(ri(4, 9, DATA - 16), "LGHI R4,X'%X'" % (DATA - 16))
AGHI(4, 16, "LOOP")
I(rxy(0x04, 7, 0, 4, 0), "LG   R7,0(,R4)")
I(rxy(0x04, 8, 0, 4, 8), "LG   R8,8(,R4)")

# --- compare and branch, every mask, forward in-page targets
for i, (op2, nm, isreg) in enumerate(CMPS):
    for j, m3 in enumerate([0, 2, 4, 6, 8, 0xA, 0xC, 0xE, 1, 0xF]):
        t = new()
        LGHI(9, 0)
        if isreg:
            r2 = 7 if j == 9 else 8             # (one r1 = r2 case)
            RIEB(op2, nm, 7, r2, m3, t)
        else:
            RIEC(op2, nm, 7, IMMS[(i + j) % len(IMMS)], m3, t)
        AGHI(9, 1)
        AGHI(9, 2, t)
        fold(9)
    # cc must be unchanged
    setcc(3)
    t = new()
    if isreg: RIEB(op2, nm, 7, 8, 0xA, t)
    else:     RIEC(op2, nm, 8, 0x80, 0x4, t)
    I(rre(0x04, 0, 0), "LGR  R0,R0        (no cc change)")
    I("0700", "BCR  0,R0         (nop)", t)
    tally(nm + " keeps cc")

# --- backward compare-and-branch loop (to the top of its block and mid-block)
LGHI(12, 7)
t = new("BK")
AGHI(12, -1, t)
AGHI(9, 3)
RIEC(0x7C, "CGIJ", 12, 0, 2, t)              # while R12 > 0
fold(9); fold(12)
LGHI(12, 5)
t = new("BK")
AGHI(12, -1, t)
RIEB(0x65, "CLGRJ", 12, 11, 2, t)            # while R12 > R11 (= 0)
fold(12)

# --- compare and branch to another page and back
for op2, nm, isreg, m3, i2 in [(0x64, "CGRJ", True, 4, 0), (0x77, "CLRJ", True, 0xA, 0),
                               (0x7E, "CIJ", False, 8, 0), (0x7D, "CLGIJ", False, 0x2, 0x80)]:
    f, back = new("FC"), new("BACK")
    far_sub(f, 1, back=back)
    LGHI(9, 0)
    if isreg: RIEB(op2, nm, 7, 8, m3, f)
    else:     RIEC(op2, nm, 7, i2, m3, f)
    AGHI(9, 1)
    AGHI(9, 2, back)
    fold(9); fold(10)

# --- calls: BRAS / BRASL / BASR to the same page and to another page
s, skip = new("LSUB"), new("SKIP")
BRC(15, skip)
AGHI(10, 3, s)
BCR(15, 5)                                      # BR R5, same page
BRAS(5, s, skip)
fold(5)
BRASL(5, s); fold(5)
LGFI_L(3, s)
BASR(5, 3); fold(5)
BASR(3, 3); fold(3)                             # r1 = r2: target read first
far_sub("FSUB", 5, ret_reg=5)
BRAS(5, "FSUB"); fold(5); fold(10)
BRASL(5, "FSUB"); fold(5)
LGFI_L(3, "FSUB")
BASR(5, 3); fold(5); fold(10)
far_sub("FSUB3", 7, ret_reg=3)
LGFI_L(3, "FSUB3")
BASR(3, 3); fold(3); fold(10)
BASR(5, 0); fold(5)                             # (no branch: handler)
BCR(15, 0)                                      # (serialization: handler)

# --- conditional BCR (same page, other page), cc from CGR R7,R8
for m in (8, 4, 2, 6, 0xA, 1, 0):
    t = new()
    LGFI_L(3, t)
    LGHI(9, 0)
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    BCR(m, 3)
    AGHI(9, 1)
    AGHI(9, 2, t)
    fold(9)
for m in (4, 0xA):
    f, back = new("FB"), new("BACK")
    far_sub(f, 9, back=back)
    LGFI_L(3, f)
    LGHI(9, 0)
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    BCR(m, 3)
    AGHI(9, 1)
    AGHI(9, 2, back)
    fold(9); fold(10)

# --- odd targets: specification exception (program check 0006). The
# old PSW then holds target + 2 (the branch's ilc) and the handler clears
# its low bit: it resumes at target + 1 = label + 2, after a 2-byte nop:
# in t, or in FODD, which returns to t via R5
save, cur = cur, far
I("0700", "BCR  0,R0         (odd target - 1)", "FODD")
AGHI(10, 13)
BCR(15, 5)
cur = save
for kind in ("BCR", "BASR"):
    for where in ("same", "far"):
        t = new("ODD")
        o = new("ODDT")
        LGFI_L(3, o if where == "same" else "FODD", 1)
        if kind == "BCR":
            LGFI_L(5, t)
            BCR(15, 3)
        else:
            BASR(5, 3)                          # (link: o or t)
        if where == "same":
            I("0700", "BCR  0,R0         (odd target - 1)", o)
        I(rre(0x04, 0, 0), "LGR  R0,R0", t)
        fold(11); fold(5); fold(10)

# --- links in 31- and 24-bit mode (high half of R5 must stay)
I(rre(0x04, 5, 7), "LGR  R5,R7")
I("010D", "SAM31")
BRAS(5, s); fold(5)
I(rre(0x04, 5, 8), "LGR  R5,R8")
LGFI_L(3, "FSUB")
BASR(5, 3); fold(5)
BRASL(5, "FSUB"); fold(5)
I("010C", "SAM24")
I(rre(0x04, 5, 7), "LGR  R5,R7")
BRAS(5, s); fold(5)
BASR(5, 3); fold(5)
BRASL(5, "FSUB"); fold(5)
I("010E", "SAM64")

BRCTG(2, "LOOP")
BRCTG(6, "PASS")

# --- BEAR: the last branch is the BR in BSUB
far_sub("BSUB", 11, ret_reg=5)
I(ril(13, 1, BEAR), "LGFI R13,X'%X'" % BEAR)
BRAS(5, "BSUB")
I("B201D000", "STBEAR 0(R13)")
I("B2B20900", "LPSWE X'900'      done")

# layout, then labels resolved
def layout(lst, base):
    addr = base
    for p in lst:
        p.append(addr)
        if p[3]: labels[p[3]] = addr
        addr += p[1]
    return addr
end = layout(prog, CODE)
assert end < FAR, hex(end)
assert layout(far, FAR) < TALLY
for p in prog + far:
    if callable(p[0]):
        p[0] = p[0](p[4])
    assert re.match(r"^[0-9A-F]+$", p[0]) and len(p[0]) == 2 * p[1], p

# data table: 80 entries of two doublewords (d0, d1)
M = 0xFFFFFFFFFFFFFFFF
edge = [(0, 0), (1, 1), (M, 1), (1, M), (0x7F, 0x80), (0x80, 0x7F), (0xFF, 0xFF),
        (0xFFFFFFFFFFFFFF80, 0xFFFFFFFFFFFFFF80), (0x7FFFFFFFFFFFFFFF, 0x8000000000000000),
        (0x00000001FFFFFFFF, 0xFFFFFFFF00000001), (0xFFFFFFFF00000000, 0x0000000100000000),
        (0x80000000, 0x7FFFFFFF), (0x00000000FFFFFFFF, 0x00000000000000FF),
        (0x123456789ABCDEF0, 0x123456789ABCDEF0), (0xFFFFFFFF00000001, 1), (0x100000000, 0)]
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
        if k % 3 == 0: d0 &= 0xFF
        if k % 11 == 0: d0 = (d0 | 0xFFFFFFFFFFFFFF00)
    dws.append("%016X%016X" % (d0, d1))
data = "".join(dws)

def rcmds(base, hexs):
    out = []
    for i in range(0, len(hexs), 64):
        out.append("r    %X=%s" % (base + i // 2, hexs[i:i+64]))
    return out

lines = ["*Testcase hjit_inline5: compare-and-branch, BRAS/BRASL/BASR/BCR (JIT stage 8)",
"#",
"# Generated by hjit_inline5_gen.py. 24 passes over a table of 80 entries",
"# (edge values, then pseudo-random ones) run every compare-and-branch",
"# with every mask (forward, backward, to another page), calls to the",
"# same and another page (BRAS, BRASL, BASR, also r1 = r2), conditional",
"# BCR, odd register targets (specification exceptions) and links in",
"# 64-, 31- and 24-bit mode; results are folded into R14, subroutine",
"# visits counted in R10, program interruption codes summed in R11, cc",
"# tallied at %X + 16*n." % TALLY,
"# STBEAR at the end checks BEAR. Expected values: the interpreter's.",
"# DAT on (pages 0-F 1:1); code at %X, subroutines at %X." % (CODE, FAR),
"#"]
for p in prog + far:
    lines.append("#  %04X  %-12s %-6s %s" % (p[4], p[0], p[3] or "", p[2]))
lines += ["#  0800  4AB0008E     AH   R11,X'8E'     program check handler: + interruption code",
          "#  0804  94FE015F     NI   X'15F',X'FE' (odd target: resume at even)",
          "#  0808  B2B20150     LPSWE X'150'      resume",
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
lines += rcmds(CODE, "".join(p[0] for p in prog))
lines += rcmds(FAR, "".join(p[0] for p in far))
lines += rcmds(DATA, data)
lines += ["r    800=4AB0008E94FE015FB2B20150",
          "r    900=00020001800000000000000000000000",
          "# 4 specification exceptions per pass (odd branch targets), handled",
          "*Program 0006",
          "runtest 20.0"]

checks = [("gpr", None)] + [("r %X.10" % (TALLY + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)] + \
         [("r %X.8" % BEAR, "BEAR")]
lines.append("*Compare")
ref = open(sys.argv[1]).read() if len(sys.argv) > 1 else None
for cmd, what in checks:
    lines.append(cmd)
    if not ref:
        continue
    if cmd == "gpr":
        for r in (2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14):
            v = re.findall(r"\bR%X=([0-9A-F]{16})" % r, ref)[-1]     # (last: the final gpr)
            lines.append("*Gpr %d %s" % (r, v))
    else:
        a = int(cmd.split()[1].split(".")[0], 16)
        n = int(cmd.split(".")[1], 16) // 4
        v = re.findall(r"R:0*%X +((?:[0-9A-F]{8} ?){%d})" % (a, n), ref)[-1].split()
        lines.append('*Want "%s" %s' % (what, " ".join(v)))
lines.append("*Done")
print("\n".join(lines))
