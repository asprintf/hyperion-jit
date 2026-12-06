#!/usr/bin/env python3
# hjit_inline9_gen.py - generates tests/hjit_inline9.tst (JIT stage 11:
# inline immediates AGHI CGHI MHI MGHI LGFI LLILF IILF IIHF NILF OILF XILF
# AFI AGFI ALFI ALGFI SLFI SLGFI CFI CGFI CLFI CLGFI MSFI MSGFI, register
# ops ALCR SLBR LLGTR LLGCR LLGHR LLCR LLHR LGBR LGHR LBR LHR, storage
# operands AL SL LLGT LLGC LLGH LLC LLH LGB LGH LB LHY, LAY, store
# immediate MVHHI MVHI MVGHI, shifts SLL SRL SLLK SRLK, LARL, BC, BALR).
#
#   python3 tests/hjit_inline9_gen.py > tests/hjit_inline9.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline9_gen.py interp.out > tests/hjit_inline9.tst
#       (expected values taken from an interpreter run's output)
#
# The expected values come from the interpreter (JIT off): the test checks
# that the compiled code gives exactly the same registers, condition codes,
# storage and links.
import re, sys

CODE  = 0x1000          # main program (several pages)
FAR   = 0x6000          # subroutines in another page
TALLY = 0x7000          # cc tallies
DATA  = 0x8000          # table of 80 entries (d0, d1)
RES   = 0x8800          # store-immediate results: R4 + X'800', 16 bytes per entry
OVF   = 0x8F00          # X'7FFFFFFFFFFFFFFF'
BAD   = 0xB000          # invalid page: page translation exception (0011)
LOW   = 0x0A00          # subroutine below 4K (BC to an absolute address)

prog = []               # [hex or fn(addr) -> hex, size, text, label]
far  = []               # same, laid out at FAR
cur  = prog
def I(h, t, label=None, size=None):
    cur.append([h, size if size else len(h) // 2, t, label])
labels = {}
def rel(label, addr):   # halfwords from addr to label
    return (labels[label] - addr) // 2

def rx(op, r1, x2, b2, d):   return "%02X%X%X%X%03X" % (op, r1, x2, b2, d)
def rs(op, r1, r3, b2, d):   return "%02X%X%X%X%03X" % (op, r1, r3, b2, d)
def rxy(op2, r1, x2, b2, d): return "E3%X%X%X%03X%02X%02X" % (r1, x2, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rsy(op2, r1, r3, b2, d): return "EB%X%X%X%03X%02X%02X" % (r1, r3, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rre(op2, r1, r2):        return "B9%02X00%X%X" % (op2, r1, r2)
def rr(op, r1, r2):          return "%02X%X%X" % (op, r1, r2)
def ri(r1, op4, i):          return "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i, op=0xC0): return "%02X%X%X%08X" % (op, r1, op4, i & 0xFFFFFFFF)
def sil(op2, b1, d1, i2):    return "E5%02X%X%03X%04X" % (op2, b1, d1, i2 & 0xFFFF)

def LGHI(r, i, label=None): I(ri(r, 9, i), "LGHI R%d,%d" % (r, i), label)
def AGHI(r, i, label=None): I(ri(r, 0xB, i), "AGHI R%d,%d" % (r, i), label)
def LGR(r1, r2, label=None): I(rre(0x04, r1, r2), "LGR  R%d,R%d" % (r1, r2), label)
def LGFI_L(r, lab, plus=0): # LGFI r,A(label)+plus
    I(lambda a, lab=lab, r=r, plus=plus: ril(r, 1, labels[lab] + plus),
      "LGFI R%d,A(%s)%+d" % (r, lab, plus), size=6)
def LARL(r, lab, label=None):
    I(lambda a, r=r, lab=lab: ril(r, 0, rel(lab, a)), "LARL R%d,%s" % (r, lab), label, 6)
def BRC(m, lab, label=None):
    I(lambda a, m=m, lab=lab: "A7%X4%04X" % (m, rel(lab, a) & 0xFFFF), "BRC  %d,%s" % (m, lab), label, 4)
def BRCL(m, lab, label=None):
    I(lambda a, m=m, lab=lab: "C0%X4%08X" % (m, rel(lab, a) & 0xFFFFFFFF), "BRCL %d,%s" % (m, lab), label, 6)
def BRCTG(r, lab):
    I(lambda a, r=r, lab=lab: "A7%X7%04X" % (r, rel(lab, a) & 0xFFFF), "BRCTG R%d,%s" % (r, lab), None, 4)
def BCR(m, r, label=None):  I("07%X%X" % (m, r), "BCR  %d,R%d" % (m, r), label)
def BC(m, x, b, d, label=None): I(rx(0x47, m, x, b, d), "BC   %d,%d(R%d,R%d)" % (m, d, x, b), label)
def BALR(r1, r2, label=None): I("05%X%X" % (r1, r2), "BALR R%d,R%d" % (r1, r2), label)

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
def setcc(n):
    I(ri(1, 8, n << 12),     "LHI  R1,X'%X'" % (n << 12))
    I("89100010",            "SLL  R1,16")
    I("0410",                "SPM  R1           cc %d" % n)

nlab = [0]
def new(p="T"):
    nlab[0] += 1
    return "%s%d" % (p, nlab[0])

def far_sub(name, add, ret_reg=None, back=None):
    """A subroutine in the FAR page: AGHI R10,add; then BR ret_reg or BRCL 15,back"""
    global cur
    save, cur = cur, far
    AGHI(10, add, name)
    if ret_reg is not None: BCR(15, ret_reg)
    else:                   BRCL(15, back)
    cur = save

I16 = [0, 1, -1, 0x7FFF, -0x8000, 5, -3]
I32 = [0, 1, -1, 0x7FFFFFFF, -0x80000000, 0x12345678, -0x5A5A5A5B, 0x80000001 - (1 << 32)]

# --- setup
LGHI(6, 24);  prog[-1][2] += "   passes over the table (most run compiled)"
LGHI(14, 0); LGHI(10, 0); LGHI(11, 0)
LGHI(13, 8);  prog[-1][2] += "    index register"
LGHI(2, 80, "PASS")
I(ril(4, 1, DATA - 16), "LGFI R4,X'%X'" % (DATA - 16))
AGHI(4, 16, "LOOP")
I(rxy(0x04, 7, 0, 4, 0), "LG   R7,0(,R4)")
I(rxy(0x04, 8, 0, 4, 8), "LG   R8,8(,R4)")

# --- immediates on R9 = R7 (high half of R9 must stay for 32-bit ops)
def imm_op(h, txt, cc, j):
    LGR(9, 7); I(h, txt)
    if cc: tally(txt)
    fold(9)
for j, i in enumerate(I16):
    imm_op(ri(9, 0xB, i), "AGHI R9,%d" % i, True, j)
    I(ri(7, 0xF, i), "CGHI R7,%d" % i); tally("CGHI R7,%d" % i)
    imm_op(ri(9, 0xC, i), "MHI  R9,%d" % i, False, j)
    imm_op(ri(9, 0xD, i), "MGHI R9,%d" % i, False, j)
for j, i in enumerate(I32):
    for op, op4, nm, cc in [(0xC0, 1, "LGFI", False), (0xC0, 0xF, "LLILF", False), (0xC0, 9, "IILF", False),
                            (0xC0, 8, "IIHF", False), (0xC0, 0xB, "NILF", True), (0xC0, 0xD, "OILF", True),
                            (0xC0, 7, "XILF", True), (0xC2, 9, "AFI", True), (0xC2, 8, "AGFI", True),
                            (0xC2, 0xB, "ALFI", True), (0xC2, 0xA, "ALGFI", True), (0xC2, 5, "SLFI", True),
                            (0xC2, 4, "SLGFI", True), (0xC2, 1, "MSFI", False), (0xC2, 0, "MSGFI", False)]:
        if not cc and j % 2 and nm not in ("LGFI", "LLILF"):
            continue                    # (fewer tallies / folds of the plain ones)
        imm_op(ril(9, op4, i, op), "%-5s R9,X'%08X'" % (nm, i & 0xFFFFFFFF), cc and j < 5, j)
    for op4, nm in [(0xD, "CFI"), (0xC, "CGFI"), (0xF, "CLFI"), (0xE, "CLGFI")]:
        I(ril(7, op4, i, 0xC2), "%-5s R7,X'%08X'" % (nm, i & 0xFFFFFFFF))
        if j < 5: tally(nm + " %X" % (i & 0xFFFFFFFF))
        else:     fold(7)               # (cc only seen by the next tally)
# cc of an immediate op overwritten unseen (dead), then live
LGR(9, 8)
I(ril(9, 9, 0x7FFFFFFF, 0xC2), "AFI  R9,X'7FFFFFFF' (cc dead)")
I(ri(9, 0xB, -2), "AGHI R9,-2        (cc dead)")
I(ril(9, 0xD, 0x00F0F0F0), "OILF R9,X'00F0F0F0'"); tally("AFI AGHI OILF"); fold(9)

# --- RRE ops: R9 = R7, second operand R8
for op2, nm in [(0x17, "LLGTR"), (0x84, "LLGCR"), (0x85, "LLGHR"), (0x94, "LLCR"), (0x95, "LLHR"),
                (0x06, "LGBR"), (0x07, "LGHR"), (0x26, "LBR"), (0x27, "LHR")]:
    LGR(9, 7); I(rre(op2, 9, 8), "%-5s R9,R8" % nm); fold(9)
    LGR(9, 8); I(rre(op2, 9, 9), "%-5s R9,R9      (same register)" % nm); fold(9)
for c in range(4):                      # ALCR / SLBR with every carry-in
    setcc(c)
    LGR(9, 7); I(rre(0x98, 9, 8), "ALCR R9,R8"); tally("ALCR cc%d" % c); fold(9)
    setcc(c)
    LGR(9, 7); I(rre(0x99, 9, 8), "SLBR R9,R8"); tally("SLBR cc%d" % c); fold(9)
LGR(9, 7); LGR(12, 8)                   # a 64-bit add / subtract on 32-bit halves
I(rr(0x1E, 12, 7), "ALR  R12,R7       low"); I(rre(0x98, 9, 8), "ALCR R9,R8       high")
tally("ALR+ALCR"); fold(9); fold(12)
I(rr(0x1F, 12, 8), "SLR  R12,R8       low"); I(rre(0x99, 9, 7), "SLBR R9,R7       high")
tally("SLR+SLBR"); fold(9); fold(12)

# --- storage operands (entry at R4, R13 = 8)
for op, nm, x, d in [(0x5E, "AL", 0, 4), (0x5F, "SL", 0, 12), (0x5E, "AL", 13, 0), (0x5F, "SL", 13, 4)]:
    LGR(9, 7); I(rx(op, 9, x, 4, d), "%-4s R9,%d(R%d,R4)" % (nm, d, x)); tally(nm); fold(9)
for op2, nm, offs in [(0x17, "LLGT", (0, 4, 9)), (0x90, "LLGC", (0, 7, 8, 15)), (0x91, "LLGH", (0, 7, 14)),
                      (0x94, "LLC", (1, 8, 15)), (0x95, "LLH", (2, 9, 13)), (0x77, "LGB", (0, 3, 8, 12)),
                      (0x15, "LGH", (0, 5, 14)), (0x76, "LB", (2, 8, 15)), (0x78, "LHY", (0, 11, 14))]:
    for d in offs:
        LGR(9, 7)
        if d >= 8 and d % 2:
            I(rxy(op2, 9, 13, 4, d - 8), "%-4s R9,%d(R13,R4)" % (nm, d - 8))
        else:
            I(rxy(op2, 9, 0, 4, d), "%-4s R9,%d(,R4)" % (nm, d))
        fold(9)
I(ri(12, 9, 0x40), "LGHI R12,X'40'"); I(rre(0x08, 12, 4), "AGR  R12,R4       R12 = R4 + X'40'")
I(rxy(0x90, 9, 0, 12, -0x40 + 15), "LLGC R9,-49(,R12) (negative displacement)"); fold(9)
I(rxy(0x78, 9, 13, 12, -0x40), "LHY  R9,-64(R13,R12)"); fold(9)
# LAY
I(rxy(0x71, 9, 13, 4, -0x10), "LAY  R9,-16(R13,R4)"); fold(9)
I(rxy(0x71, 9, 0, 0, 0x7FFFF), "LAY  R9,X'7FFFF'"); fold(9)
I(rxy(0x71, 9, 7, 8, -1), "LAY  R9,-1(R7,R8)"); fold(9)
# store immediate into the result slot (R4 + X'800')
R = RES - DATA
I(sil(0x48, 4, R + 0, -2), "MVGHI X'%X'(R4),-2" % R)
I(sil(0x4C, 4, R + 8, 0x7FFF), "MVHI X'%X'(R4),X'7FFF'" % (R + 8))
I(sil(0x44, 4, R + 12, -0x8000), "MVHHI X'%X'(R4),X'8000'" % (R + 12))
I(sil(0x44, 4, R + 15, 0x1234), "MVHHI X'%X'(R4),X'1234' (into the next slot)" % (R + 15))
I(rxy(0x04, 9, 0, 4, R), "LG   R9,X'%X'(,R4)" % R); fold(9)
I(rxy(0x04, 9, 0, 4, R + 8), "LG   R9,X'%X'(,R4)" % (R + 8)); fold(9)
I(sil(0x4C, 4, R + 4, -0x7F00), "MVHI X'%X'(R4),X'8100'" % (R + 4))
I(sil(0x48, 4, R + 8, 0x5A5A), "MVGHI X'%X'(R4),X'5A5A'" % (R + 8))
I(rxy(0x04, 9, 0, 4, R), "LG   R9,X'%X'(,R4)" % R); fold(9)

# --- shifts: SLL / SRL (source r1), SLLK / SRLK (source r3)
LGR(12, 7)
for op, op2, nm in [(0x89, 0xDF, "SLL"), (0x88, 0xDE, "SRL")]:
    for b, d in [(12, 0), (12, -3), (0, 0), (0, 1), (0, 31), (0, 32), (0, 33), (0, 63), (0, 64 + 5)]:
        if d >= 0 or b:
            LGR(9, 8); I(rs(op, 9, 0, b, d & 0xFFF), "%-4s R9,%d(R%d)" % (nm, d & 0xFFF, b)); fold(9)
        LGR(9, 7); I(rsy(op2, 9, 8, b, d), "%-4sK R9,R8,%d(R%d)" % (nm, d, b)); fold(9)
    LGR(9, 8); I(rsy(op2, 9, 9, 0, 4), "%-4sK R9,R9,4   (r1 = r3)" % nm); fold(9)
    LGR(9, 8); I(rs(op, 9, 7, 0, 4), "%-4s R9,4       (r3 field set: ignored)" % nm); fold(9)

# --- LARL backward, forward, to the other page
LARL(9, "LOOP"); fold(9)
t = new("LA")
LARL(9, t); fold(9)
I(rre(0x04, 0, 0), "LGR  R0,R0", t)
LARL(9, "FSUB"); fold(9)

# --- BC on the cc of CGR R7,R8, every kind of address: base, index + base,
# displacement + base; same page and another page
for i, m in enumerate((8, 4, 2, 6, 0xA, 1, 0xF, 0)):
    t = new()
    form = i % 3
    LGFI_L(3, t, [0, -8, -12][form])
    LGHI(9, 0)
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    BC(m, [0, 13, 0][form], 3, [0, 0, 12][form])
    AGHI(9, 1)
    AGHI(9, 2, t)
    fold(9)
for m in (4, 0xA, 0xF):
    f, back = new("FB"), new("BACK")
    far_sub(f, 9, back=back)
    LGFI_L(3, f, -8)
    LGHI(9, 0)
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    BC(m, 13, 3, 0)
    AGHI(9, 1)
    AGHI(9, 2, back)
    fold(9); fold(10)
back = new("BACK")                      # BC to an absolute address below 4K
LGFI_L(5, back)
BC(15, 0, 0, LOW)
I(rre(0x04, 0, 0), "LGR  R0,R0", back); fold(10)
# --- BALR: same page, other page, r1 = r2
s, skip = new("LSUB"), new("SKIP")
BRC(15, skip)
AGHI(10, 3, s)
BCR(15, 5)
I(rre(0x04, 0, 0), "LGR  R0,R0", skip)
LGFI_L(3, s)
BALR(5, 3); fold(5)
BALR(3, 3); fold(3)                     # r1 = r2: target read first
far_sub("FSUB", 5, ret_reg=5)
LGFI_L(3, "FSUB")
BALR(5, 3); fold(5); fold(10)
far_sub("FSUB3", 7, ret_reg=3)
LGFI_L(3, "FSUB3")
BALR(3, 3); fold(3); fold(10)
BALR(5, 0); fold(5)                     # (no branch: handler)
# --- 31- and 24-bit mode: LARL, LAY, BALR links (high halves must stay),
# BALR 24 (ilc, cc, program mask in the link: the handler)
for mode, sam in (("31", "010D"), ("24", "010C")):
    I(sam, "SAM" + mode)
    LGR(9, 7); LARL(9, "FSUB"); fold(9)
    LGR(9, 7); I(rxy(0x71, 9, 13, 4, -0x10), "LAY  R9,-16(R13,R4)"); fold(9)
    LGR(9, 8); I(rxy(0x71, 9, 7, 8, -1), "LAY  R9,-1(R7,R8)"); fold(9)
    I(rre(0x04, 5, 7), "LGR  R5,R7")
    LGFI_L(3, s)
    setcc(2)
    BALR(5, 3); fold(5)
    I(rre(0x04, 5, 8), "LGR  R5,R8")
    LGFI_L(3, "FSUB")
    setcc(1)
    BALR(5, 3); fold(5); fold(10)
    t = new()
    LGFI_L(3, t)
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    BC(0xA, 0, 3, 0)
    AGHI(9, 1)
    AGHI(9, 2, t)
    fold(9)
I("010E", "SAM64")

BRCTG(2, "LOOP")
BRCTG(6, "PASS")

# --- page crossing (to the handler): operands at 8FFC..9003 (8FF8: known data)
I(ril(12, 1, 0x8000), "LGFI R12,X'8000'")
I(rxy(0x91, 9, 0, 12, 0xFFF), "LLGH R9,X'FFF'(,R12) crosses into page 9"); fold(9)
I(rxy(0x17, 9, 0, 12, 0xFFE), "LLGT R9,X'FFE'(,R12) crosses"); fold(9)
I(rxy(0x15, 9, 0, 12, 0xFFF), "LGH  R9,X'FFF'(,R12) crosses"); fold(9)
I(rx(0x5E, 9, 0, 12, 0xFFD), "AL   R9,X'FFD'(,R12)  crosses"); fold(9)
I(sil(0x4C, 12, 0xFFE, -0x1234), "MVHI X'FFE'(R12),-X'1234'  crosses")
I(sil(0x48, 12, 0xFFB, 0x4321), "MVGHI X'FFB'(R12),X'4321'  crosses")
I(sil(0x44, 12, 0xFFF, -2), "MVHHI X'FFF'(R12),-2  crosses")
# --- invalid page (page translation 0011: nullified, the handler skips the
# instruction) and overflow with the FO mask on (0008: completed)
I(ril(1, 1, 0x08000000), "LGFI R1,X'08000000'")
I("0410", "SPM  R1           FO mask on")
I(ril(12, 1, BAD), "LGFI R12,X'%X'    invalid page" % BAD)
LGHI(2, 20)
I(ril(13, 1, 0x7FFFFFFF), "LGFI R13,X'7FFFFFFF'", "LP")
I(ril(13, 9, 1, 0xC2), "AFI  R13,1        pgm check 0008"); fold(13)
I(ri(13, 0xB, -0x8000), "AGHI R13,-X'8000'"); fold(13)
I(rxy(0x04, 13, 0, 0, OVF), "LG   R13,X'%X'   X'7FFFFFFFFFFFFFFF'" % OVF)
I(ri(13, 0xB, 1), "AGHI R13,1        pgm check 0008"); fold(13)
I(rxy(0x04, 13, 0, 0, OVF), "LG   R13,X'%X'" % OVF)
I(ril(13, 8, 0x10, 0xC2), "AGFI R13,X'10'    pgm check 0008"); fold(13)
I(ril(13, 0xB, -1, 0xC2), "ALFI R13,-1       (logical: no overflow)"); fold(13)
I(sil(0x4C, 12, 0x10, 7), "MVHI X'10'(R12),7  invalid page")
I(rxy(0x90, 9, 0, 12, 0x20), "LLGC R9,X'20'(,R12)  invalid page"); fold(9)
I(rx(0x5E, 9, 0, 12, 0x30), "AL   R9,X'30'(,R12)  invalid page"); fold(9)
I(sil(0x48, 12, 0x40, -1), "MVGHI X'40'(R12),-1  invalid page")
I(ri(13, 0xF, 0), "CGHI R13,0")
BRCTG(2, "LP")
I(ri(1, 8, 0), "LHI  R1,0")
I("0410", "SPM  R1")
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

# data table: 80 entries of two doublewords (d0, d1); bytes and halfwords
# with the sign bit set or not at every offset
M = 0xFFFFFFFFFFFFFFFF
edge = [(0, 0), (1, 1), (M, 1), (1, M), (0x7F, 0x80), (0x80, 0x7F), (0xFF, 0xFF),
        (0xFFFFFFFFFFFFFF80, 0xFFFFFFFFFFFFFF80), (0x7FFFFFFFFFFFFFFF, 0x8000000000000000),
        (0x00000001FFFFFFFF, 0xFFFFFFFF00000001), (0xFFFFFFFF00000000, 0x0000000100000000),
        (0x80000000, 0x7FFFFFFF), (0x00000000FFFFFFFF, 0x00000000000000FF),
        (0x123456789ABCDEF0, 0x123456789ABCDEF0), (0x8000800080008000, 0x7FFF7FFF7FFF7FFF),
        (0x80FF017F00807FFF, 0xFF80807F7F8001FE), (0x7FFFFFFF, 0x7FFFFFFF), (0x80000000, 0x80000000),
        (0x000000000000001F, 0x0000000000000020), (0x000000000000003F, 0xFFFFFFFFFFFFFFC1)]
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

# program check handler: R11 += interruption code; page translation
# (nullified): skip the instruction (ILC: byte X'8D' & 6 = its length)
HANDLER = [("4AB0008E", "AH   R11,X'8E'     program check handler: + interruption code"),
           ("9511008F", "CLI  X'8F',X'11'   page translation?"),
           ("A7740010", "BRC  7,X'828'"),
           ("E30001580004", "LG   R0,X'158'"),
           ("A7F90000", "LGHI R15,0"),
           ("43F0008D", "IC   R15,X'8D'"),
           ("A5F70006", "NILL R15,6         instruction length"),
           ("B908000F", "AGR  R0,R15"),
           ("E30001580024", "STG  R0,X'158'"),
           ("B2B20150", "LPSWE X'150'      resume")]
a = 0x800; hl = []
for h, t in HANDLER:
    hl.append("#  %04X  %-12s %s" % (a, h, t)); a += len(h) // 2
assert "".join(h for h, t in HANDLER).find("B2B20150") // 2 == 0x28

lines = ["*Testcase hjit_inline9: immediates, 1/2-byte loads, AL/SL, LAY, MVHI, SLL/SRL, LARL, BC, BALR (JIT stage 11)",
"#",
"# Generated by hjit_inline9_gen.py. 24 passes over a table of 80 entries",
"# (edge values, then pseudo-random ones) run every stage 11 instruction:",
"# results are folded into R14, cc tallied at %X + 16*n, subroutine" % TALLY,
"# visits counted in R10, store-immediate results at %X + 16*n. LARL, LAY" % RES,
"# and BALR also in 31- and 24-bit mode (BALR 24: the handler). Then",
"# page-crossing operands, an invalid page (page translation, nullified)",
"# and overflow with the FO mask on (program checks: the codes summed in",
"# R11). Expected values: the interpreter's. DAT on (pages 0-F 1:1, page",
"# B invalid); code at %X, subroutines at %X and %X." % (CODE, FAR, LOW),
"#"]
for p in prog + far:
    lines.append("#  %04X  %-12s %-6s %s" % (p[4], p[0], p[3] or "", p[2]))
lines += ["#  %04X  A7AB0011     AGHI R10,17       subroutine below 4K" % LOW,
          "#  %04X  07F5         BR   R5" % (LOW + 4)]
lines += hl
lines += ["#",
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
lines += rcmds(FAR, "".join(p[0] for p in far))
lines += rcmds(DATA, data)
lines += ["r    %X=7FFFFFFFFFFFFFFF" % OVF,
          "r    8FF0=0123456789ABCDEFFEDCBA98765432100011223344556677",
          "r    %X=A7AB001107F5" % LOW]
lines += rcmds(0x800, "".join(h for h, t in HANDLER))
lines += ["r    900=00020001800000000000000000000000",
          "# page translation exceptions (invalid page B) and fixed-point",
          "# overflows, handled by the test",
          "*Program 0011",
          "*Program 0008",
          "runtest 30.0"]

checks = [("gpr", None)] + [("r %X.10" % (TALLY + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)] + \
         [("r %X.10" % RES, "results 1"), ("r %X.10" % (RES + 0x4F0), "results 80"),
          ("r %X.10" % (RES + 0x500), "results end"),
          ("r 8FF0.10", "page cross 1"), ("r 9000.10", "page cross 2")]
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
        v = re.findall(r"R:0*%X +([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8})" % a, ref)[-1]
        lines.append('*Want "%s" %s' % (what, " ".join(v)))
lines.append("*Done")
print("\n".join(lines))
