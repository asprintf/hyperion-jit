#!/usr/bin/env python3
# hjit_inline10_gen.py - generates tests/hjit_inline10.tst (JIT stage 12:
# ICM, TMLH TMLL TMHH TMHL, the A5 halfword immediates NIxx OIxx IIxx
# LLIxx, SRDL, SRA, MLR, the distinct-operand ops ARK SRK ALRK SLRK NRK
# ORK XRK AGRK SGRK ALGRK SLGRK NGRK OGRK XGRK AHIK AGHIK ALHSIK ALGHSIK,
# MS, LOCR LOCGR, CHHSI CLHHSI CHSI CLFHSI CGHSI CLGHSI, IPM, and the
# access-register ops CPYA SAR LAM STAM, also in AR mode).
#
#   python3 tests/hjit_inline10_gen.py > tests/hjit_inline10.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline10_gen.py interp.out > tests/hjit_inline10.tst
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
ZERO  = 0x8E00          # 64 zero bytes (LAM: all ARs back to 0)
ONE   = 0x8E40          # fullword 1 (LAM: ALET 1 = secondary space)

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
    I("B90A00E%X" % r,       "ALGR R14,R%d" % r)    # (add, not XOR: 216 folds rotate R14 by 56 a pass,
                                                    # so a constant error at one place XORed 1920 times cancels out)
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


def rre2(op, r1, r2):        return "B2%02X00%X%X" % (op, r1, r2)
def rrf(op2, r1, r2, r3):    return "B9%02X%X0%X%X" % (op2, r3, r1, r2)
def rie_d(op2, r1, r3, i):   return "EC%X%X%04X00%02X" % (r1, r3, i & 0xFFFF, op2)
def a5(r1, op4, i):          return "A5%X%X%04X" % (r1, op4, i & 0xFFFF)
H16 = [0, 1, 0x8000, 0xFFFF, 0x00F0, 0x8001, 0x7FFE, 0x1234]

# --- ICM: every interesting mask at several offsets of the entry
for m in (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xA, 0xC, 0xE, 0xF):
    for d in ((0, 5) if m in (7, 0xF, 1, 8) else (3,)):
        LGR(9, 7); I(rs(0xBF, 9, m, 4, d), "ICM  R9,%d,%d(R4)" % (m, d)); tally("ICM %d,%d" % (m, d)); fold(9)
LGR(9, 7); I(rs(0xBF, 9, 7, 4, 13), "ICM  R9,7,13(R4)  (cc dead)")
I(rs(0xBF, 9, 0xF, 4, 9), "ICM  R9,15,9(R4)"); tally("ICM ICM"); fold(9)

# --- TMxx on R7, every halfword
for op4, nm in ((0, "TMLH"), (1, "TMLL"), (2, "TMHH"), (3, "TMHL")):
    for i in H16:
        I(ri(7, op4, i), "%s R7,X'%04X'" % (nm, i)); tally("%s %X" % (nm, i))

# --- A5 halfword immediates on R9 = R8
for o in range(16):
    nm = ["IIHH", "IIHL", "IILH", "IILL", "NIHH", "NIHL", "NILH", "NILL",
          "OIHH", "OIHL", "OILH", "OILL", "LLIHH", "LLIHL", "LLILH", "LLILL"][o]
    for i in ((0, 0xFFFF, 0x8001, 0x0F0F) if 4 <= o < 12 else (0x8001, 0x7FFE)):
        LGR(9, 8); I(a5(9, o, i), "%-5s R9,X'%04X'" % (nm, i))
        if 4 <= o < 12: tally("%s %X" % (nm, i))
        fold(9)

# --- SRDL (pair R12:R13), SRA
for b, d in ((0, 0), (0, 1), (0, 31), (0, 32), (0, 33), (0, 63), (0, 69), (4, 3), (7, 0)):
    LGR(12, 7); LGR(13, 8)
    I(rs(0x8C, 12, 0, b, d), "SRDL R12,%d(R%d)" % (d, b)); fold(12); fold(13)
    LGR(9, 7); I(rs(0x8A, 9, 0, b, d), "SRA  R9,%d(R%d)" % (d, b)); tally("SRA %d %d" % (b, d)); fold(9)
# --- MLR: pair R12:R13
LGR(13, 7); I(rre(0x96, 12, 8), "MLR  R12,R8"); fold(12); fold(13)
LGR(13, 7); I(rre(0x96, 12, 13), "MLR  R12,R13     (r2 = r1 + 1)"); fold(12); fold(13)
LGR(12, 8); LGR(13, 7); I(rre(0x96, 12, 12), "MLR  R12,R12     (r2 = r1)"); fold(12); fold(13)
LGHI(13, 8)

# --- distinct operands: R9 = R7 op R8, also r1 = r2 / r1 = r3
for op2, nm, cc in ((0xF8, "ARK", 1), (0xF9, "SRK", 1), (0xFA, "ALRK", 1), (0xFB, "SLRK", 1),
                    (0xF4, "NRK", 1), (0xF6, "ORK", 1), (0xF7, "XRK", 1),
                    (0xE8, "AGRK", 1), (0xE9, "SGRK", 1), (0xEA, "ALGRK", 1), (0xEB, "SLGRK", 1),
                    (0xE4, "NGRK", 1), (0xE6, "OGRK", 1), (0xE7, "XGRK", 1)):
    LGR(9, 7); I(rrf(op2, 9, 7, 8), "%-5s R9,R7,R8" % nm); tally(nm); fold(9)
    LGR(9, 7); I(rrf(op2, 9, 9, 8), "%-5s R9,R9,R8" % nm); fold(9)
    LGR(9, 8); I(rrf(op2, 9, 7, 9), "%-5s R9,R7,R9" % nm); tally(nm + " r1=r3"); fold(9)
for op2, nm in ((0xD8, "AHIK"), (0xD9, "AGHIK"), (0xDA, "ALHSIK"), (0xDB, "ALGHSIK")):
    for i in I16:
        LGR(9, 8); I(rie_d(op2, 9, 7, i), "%-7s R9,R7,%d" % (nm, i)); tally("%s %d" % (nm, i)); fold(9)
    LGR(9, 7); I(rie_d(op2, 9, 9, -5), "%-7s R9,R9,-5" % nm); fold(9)

# --- MS
for x, d in ((0, 0), (0, 4), (13, 0), (13, 4)):
    LGR(9, 7); I(rx(0x71, 9, x, 4, d), "MS   R9,%d(R%d,R4)" % (d, x)); fold(9)

# --- LOCR / LOCGR on the cc of CGR R7,R8 (and cc 3)
for m in (8, 4, 2, 1, 0xA, 0xF, 0, 6):
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    LGR(9, 7); I(rrf(0xF2, 9, 8, m), "LOCR R9,R8,%d" % m); fold(9)
    I(rre(0x20, 7, 8), "CGR  R7,R8")
    LGR(9, 7); I(rrf(0xE2, 9, 8, m), "LOCGR R9,R8,%d" % m); fold(9)
for m in (1, 0xE, 3):
    setcc(3)
    LGR(9, 7); I(rrf(0xE2, 9, 8, m), "LOCGR R9,R8,%d  (cc 3)" % m); fold(9)

# --- CxHSI: storage of the entry against immediates
for op2, nm, ds in ((0x54, "CHHSI", (0, 6)), (0x55, "CLHHSI", (0, 2)), (0x5C, "CHSI", (0, 4, 8)),
                    (0x5D, "CLFHSI", (4, 8)), (0x58, "CGHSI", (0, 8)), (0x59, "CLGHSI", (0, 8))):
    for d in ds:
        for i in (0, 1, -1, 0x7FFF, -0x8000):
            I(sil(op2, 4, d, i), "%-6s %d(R4),%d" % (nm, d, i)); tally("%s %d %d" % (nm, d, i))

# --- IPM keeps bits 0-23... of R9 (R9 = R7), with the program mask
for c in range(4):
    for pm in (0, 7):                   # (program mask 7: no FO bit)
        I(ri(1, 8, (c << 12) | (pm << 8)), "LHI  R1,X'%X'" % ((c << 12) | (pm << 8)))
        I("89100010", "SLL  R1,16")
        I("0410", "SPM  R1           cc %d, program mask %d" % (c, pm))
        LGR(9, 7); I(rre2(0x22, 9, 0), "IPM  R9"); fold(9)
setcc(0)

# --- access registers (primary mode): SAR, CPYA, STAM, LAM (also wrapping)
R = RES - DATA
I(rre2(0x4E, 5, 7), "SAR  A5,R7"); I(rre2(0x4E, 6, 8), "SAR  A6,R8")
I(rre2(0x4D, 7, 6), "CPYA A7,A6"); I(rre2(0x4D, 0, 5), "CPYA A0,A5")
I(rs(0x9B, 5, 7, 4, R), "STAM A5,A7,X'%X'(R4)" % R)
I(rs(0x9B, 0, 0, 4, R + 12), "STAM A0,A0,X'%X'(R4)" % (R + 12))
I(rxy(0x04, 9, 0, 4, R), "LG   R9,X'%X'(,R4)" % R); fold(9)
I(rxy(0x04, 9, 0, 4, R + 8), "LG   R9,X'%X'(,R4)" % (R + 8)); fold(9)
I(rs(0x9A, 14, 1, 4, 0), "LAM  A14,A1,0(R4)  (wraps)")
I(rs(0x9B, 15, 0, 4, R), "STAM A15,A0,X'%X'(R4)" % R)
I(rxy(0x04, 9, 0, 4, R), "LG   R9,X'%X'(,R4)" % R); fold(9)
I("B24F0091", "EAR  R9,A1"); fold(9)
I("B24F009E", "EAR  R9,A14"); fold(9)
I(ril(12, 1, ZERO), "LGFI R12,X'%X'" % ZERO)
I(rs(0x9A, 0, 15, 12, 0), "LAM  A0,A15,0(R12)  all ARs 0")

# --- AR mode: base R12 with AR12 = ALET 1 reads the secondary space (page
# 8 there is page 9), ALET 0 the primary one; ALET 5 is set (AEA_AR 0) but
# never used for an access
LGR(12, 4)
I("B2790200", "SAC  512          AR mode")
I(ri(3, 9, 1), "LGHI R3,1")
I(rre2(0x4E, 12, 3), "SAR  A12,R3       secondary")
I(rx(0x58, 9, 0, 12, 0), "L    R9,0(,R12)"); fold(9)
I(rre2(0x4D, 12, 0), "CPYA A12,A0       primary")
I(rx(0x58, 9, 0, 12, 4), "L    R9,4(,R12)"); fold(9)
I(ril(3, 1, ONE), "LGFI R3,X'%X'" % ONE)
I(rs(0x9A, 12, 12, 3, 0), "LAM  A12,A12,0(R3)  secondary")
I(rx(0x58, 9, 0, 12, 8), "L    R9,8(,R12)"); fold(9)
I(ri(3, 9, 5), "LGHI R3,5")
I(rre2(0x4E, 12, 3), "SAR  A12,R3       ALET 5 (not used)")
I(rre2(0x4D, 12, 0), "CPYA A12,A0       primary")
I(rx(0x58, 9, 0, 12, 12), "L    R9,12(,R12)"); fold(9)
I(ri(3, 9, 1), "LGHI R3,1")
I(rre2(0x4E, 12, 3), "SAR  A12,R3       secondary")
I(rs(0x9B, 12, 12, 12, R), "STAM A12,A12,X'%X'(R12)  (into the secondary space)" % R)
I(rre2(0x4D, 12, 0), "CPYA A12,A0")
I("B2790000", "SAC  0            primary mode")
I(rx(0x58, 9, 0, 4, R), "L    R9,X'%X'(,R4)" % R); fold(9)
LGR(12, 4); AGHI(12, R + 0x1000)
I(rx(0x58, 9, 0, 12, 0), "L    R9,0(,R12)   (STAM above: secondary page 8 is page 9)"); fold(9)

BRCTG(2, "LOOP")
BRCTG(6, "PASS")

# --- page crossing (to the handler): operands at 8FFC..9003 (8FF8: known data)
I(ril(12, 1, 0x8000), "LGFI R12,X'8000'")
I(rs(0xBF, 9, 0xF, 12, 0xFFE), "ICM  R9,15,X'FFE'(R12)  crosses"); tally("ICM cross"); fold(9)
I(rs(0xBF, 9, 7, 12, 0xFFF), "ICM  R9,7,X'FFF'(R12)  crosses"); tally("ICM cross 2"); fold(9)
I(rs(0xBF, 9, 8, 12, 0xFFF), "ICM  R9,8,X'FFF'(R12)  (one byte: no crossing)"); fold(9)
I(sil(0x5C, 12, 0xFFE, -1), "CHSI X'FFE'(R12),-1  crosses"); tally("CHSI cross")
I(sil(0x59, 12, 0xFFC, 5), "CLGHSI X'FFC'(R12),5  crosses"); tally("CLGHSI cross")
I(sil(0x55, 12, 0xFFF, 0x4455), "CLHHSI X'FFF'(R12),X'4455'  crosses"); tally("CLHHSI cross")
I(rs(0x9A, 1, 2, 12, 0xFFC), "LAM  A1,A2,X'FFC'(R12)  crosses")
I(rs(0x9B, 1, 2, 12, 0xFF8), "STAM A1,A2,X'FF8'(R12)  (8FF8-8FFF)")
I(rs(0x9B, 2, 3, 12, 0xFFC), "STAM A2,A3,X'FFC'(R12)  crosses")
I("B24F0091", "EAR  R9,A1"); fold(9)
I(ril(3, 1, ZERO), "LGFI R3,X'%X'" % ZERO)
I(rs(0x9A, 0, 15, 3, 0), "LAM  A0,A15,0(R3)  all ARs 0")
# --- invalid page (page translation 0011: nullified, the handler skips the
# instruction), specification exceptions (0006: suppressed) and overflow
# with the FO mask on (0008: completed)
I(ril(1, 1, 0x08000000), "LGFI R1,X'08000000'")
I("0410", "SPM  R1           FO mask on")
I(ril(12, 1, BAD), "LGFI R12,X'%X'    invalid page" % BAD)
LGHI(2, 20)
I(ril(13, 1, 0x7FFFFFFF), "LGFI R13,X'7FFFFFFF'", "LP")
I(rrf(0xF8, 9, 13, 13), "ARK  R9,R13,R13  pgm check 0008"); fold(9)
I(rie_d(0xD8, 9, 13, 1), "AHIK R9,R13,1    pgm check 0008"); fold(9)
I(rie_d(0xDA, 9, 13, 1), "ALHSIK R9,R13,1  (logical: no overflow)"); tally("ALHSIK FO"); fold(9)
I(rxy(0x04, 3, 0, 0, OVF), "LG   R3,X'%X'   X'7FFFFFFFFFFFFFFF'" % OVF)
I(rie_d(0xD9, 9, 3, 1), "AGHIK R9,R3,1    pgm check 0008"); fold(9)
I(rrf(0xE9, 9, 13, 3), "SGRK R9,R13,R3"); tally("SGRK"); fold(9)
I(rs(0xBF, 9, 0xF, 12, 0x10), "ICM  R9,15,X'10'(R12)  invalid page"); fold(9)
I(rs(0xBF, 9, 0, 12, 0x14), "ICM  R9,0,X'14'(R12)  invalid page (mask 0 still fetches)"); fold(9)
I(sil(0x55, 12, 0x20, 1), "CLHHSI X'20'(R12),1  invalid page")
I(rs(0x9A, 1, 1, 12, 0x30), "LAM  A1,A1,X'30'(R12)  invalid page")
I(rs(0x9B, 1, 1, 12, 0x40), "STAM A1,A1,X'40'(R12)  invalid page")
I(rx(0x71, 9, 0, 12, 0x50), "MS   R9,X'50'(,R12)  invalid page"); fold(9)
I(ril(3, 1, DATA), "LGFI R3,X'%X'" % DATA)
I(rs(0x9A, 1, 1, 3, 2), "LAM  A1,A1,2(R3)   pgm check 0006 (not aligned)")
I(rs(0x9B, 1, 1, 3, 0x802), "STAM A1,A1,X'802'(R3) pgm check 0006")
I(rs(0x8C, 13, 0, 0, 1), "SRDL R13,1        pgm check 0006 (odd)"); fold(13)
I(rre(0x96, 13, 8), "MLR  R13,R8       pgm check 0006 (odd)"); fold(13)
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
print("code ends at %X" % end, file=sys.stderr)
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

lines = ["*Testcase hjit_inline10: ICM, TMxx, A5 immediates, SRDL/SRA/MLR, distinct ops, MS, LOCR, CxHSI, IPM, CPYA/SAR/LAM/STAM (JIT stage 12)",
"#",
"# Generated by hjit_inline10_gen.py. 24 passes over a table of 80 entries",
"# (edge values, then pseudo-random ones) run every stage 12 instruction:",
"# results are folded into R14, cc tallied at %X + 16*n, subroutine" % TALLY,
"# STAM results at %X + 16*n. CPYA SAR LAM STAM also in AR mode, where" % RES,
"# ALET 1 selects the secondary space (CR7: the same as the primary one,",
"# except that its page 8 is page 9). Then page-crossing operands, an",
"# invalid page (page translation, nullified), specification exceptions",
"# and overflow with the FO mask on (program checks: the codes summed in",
"# R11). Expected values: the interpreter's. DAT on (pages 0-F 1:1, page",
"# B invalid); code at %X." % CODE,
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
          "r    12000=0000000000013000",
          "r    13000=0000000000000000000000000000100000000000000020000000000000003000",
          "r    13020=0000000000004000000000000000500000000000000060000000000000007000",
          "r    13040=00000000000090000000000000009000000000000000A0000000000000000400",
          "r    13060=000000000000C000000000000000D000000000000000E000000000000000F000",
          "cr   7=0000000000012000",
          "cr   0=00000000040000E0",
          "r    1A0=%s" % ("0400000180000000%016X" % CODE),
          "r    1D0=04000001800000000000000000000800"]
lines += rcmds(CODE, "".join(p[0] for p in prog))
lines += rcmds(FAR, "".join(p[0] for p in far))
lines += rcmds(DATA, data)
lines += rcmds(DATA + 0x1000, "".join("%016X" % ((int(data[i:i+16], 16) ^ 0xA5A5A5A5A5A5A5A5) * 3 & 0xFFFFFFFFFFFFFFFF)
                                      for i in range(0, len(data), 16)))
lines += ["r    %X=7FFFFFFFFFFFFFFF" % OVF,
          "r    8FF0=0123456789ABCDEFFEDCBA98765432100011223344556677",
          "r    %X=A7AB001107F5" % LOW,
          "r    %X=00000001" % ONE]
lines += rcmds(0x800, "".join(h for h, t in HANDLER))
lines += ["r    900=00020001800000000000000000000000",
          "# page translation exceptions (invalid page B) and fixed-point",
          "# overflows, handled by the test",
          "*Program 0011",
          "*Program 0008",
          "*Program 0006",
          "runtest 30.0"]

checks = [("gpr", None)] + [("r %X.10" % (TALLY + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)] + \
         [("r %X.10" % RES, "results 1"), ("r %X.10" % (RES + 0x4F0), "results 80"),
          ("r %X.10" % (RES + 0x500), "results end"), ("r %X.10" % (RES + 0x1000), "secondary 1"),
          ("r %X.10" % (RES + 0x14F0), "secondary 80"),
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
