#!/usr/bin/env python3
# hjit_alet_gen.py - writes hjit_alet.tst: AR-mode access through an
# ALET that needs ART, for the ALET cache (feature.h AEA_AR_ALB).
#
# Two spaces B and C map virtual page X'50' to different frames
# (X'61' holds BBBBBBBB, X'62' CCCCCCCC; the primary space maps it to
# X'50': AAAAAAAA). ALET 2 selects ASTE B through the DUCT access list
# (CR2 = DUCT1) or ASTE C (CR2 = DUCT2). In a loop (200 passes, so the
# JIT compiles it) the program reloads AR2 (LAM: SET_AEA_AR), changes
# the mode (LPSWE: SET_AEA_MODE), changes CR2 and the ALE (with PALB)
# and loads through AR2 after each step. A cache that ignored CR2 or
# survived PALB would load BBBBBBBB where CCCCCCCC is expected.
#
#   python3 hjit_alet_gen.py > hjit_alet.tst
import sys

out = []
w = out.append
w("*Testcase hjit_alet: ART results reused only while the ALET, CR2, CR5, CR8 match")
w("#")
for line in open(__file__).read().splitlines()[1:12]:
    w(line)
w("#")
w("sysclear")
w("archlvl z")

def rbytes(addr, data):
    for i in range(0, len(data), 32):
        w("r    %X=%s" % (addr + i, data[i:i+32].hex().upper()))

def dw(v): return v.to_bytes(8, "big")
def fw(v): return v.to_bytes(4, "big")

# Page tables (256 entries, 1 MB), segment tables (entry 0 only)
def ptab(addr, remap):
    data = b"".join(dw(remap.get(i, i) << 12) for i in range(256))
    rbytes(addr, data)
rbytes(0x10000, dw(0x11000)); ptab(0x11000, {})            # primary
rbytes(0x12000, dw(0x13000)); ptab(0x13000, {0x50: 0x61})  # space B
rbytes(0x14000, dw(0x15000)); ptab(0x15000, {0x50: 0x62})  # space C

# DUCTs (ALD at +16), access lists (ALE 2), ASTEs (ASCE at +8, ASTESN +20)
rbytes(0x16000, bytes(16) + fw(0x17000) + bytes(12))   # DUCT1 -> list 1
rbytes(0x16100, bytes(16) + fw(0x17100) + bytes(12))   # DUCT2 -> list 2
rbytes(0x17020, fw(0) + fw(0) + fw(0x18000) + fw(0))   # list 1 ALE 2 -> B
rbytes(0x17120, fw(0) + fw(0) + fw(0x18040) + fw(0))   # list 2 ALE 2 -> C
rbytes(0x18000, bytes(8) + dw(0x12000) + bytes(48))    # ASTE B
rbytes(0x18040, bytes(8) + dw(0x14000) + bytes(48))    # ASTE C

# Data
rbytes(0x50000, bytes.fromhex("AAAAAAAAAAAAAAAA"))
rbytes(0x61000, bytes.fromhex("BBBBBBBBBBBBBBBB"))
rbytes(0x62000, bytes.fromhex("CCCCCCCCCCCCCCCC"))

# PSWs and constants
AR  = 0x0400400180000000          # DAT, AR mode, 64-bit
PRI = 0x0400000180000000          # DAT, primary space mode
code = bytes.fromhex(
    "58200908"          # 200 L     R2,X'908'      X'50000'
    "58A0090C"          # 204 L     R10,X'90C'     list 1
    "58900914"          # 208 L     R9,X'914'      ASTE B
    "A7B800C8"          # 20C LHI   R11,200
                        #   LOOP
    "5090A028"          # 210 ST    R9,X'28'(R10)  ALE 2 -> ASTE B
    "EB220918002F"      # 214 LCTLG C2,C2,X'918'   DUCT1
    "B2480000"          # 21A PALB
    "A7F40002"          # 21E J     *+4            (block start: the
                        #                           LAMs below run as
                        #                           compiled code too)
    "9A220900"          # 222 LAM   A2,A2,X'900'   ALET 2 (ART)
    "58302000"          # 226 L     R3,0(R2)       B
    "9A220900"          # 22A LAM   A2,A2,X'900'   same ALET again
    "58402000"          # 22E L     R4,0(R2)       B
    "B2B20890"          # 232 LPSWE X'890'         -> primary at 236
    "B2B208A0"          # 236 LPSWE X'8A0'         -> AR mode at 23A
    "58802000"          # 23A L     R8,0(R2)       B
    "EB220920002F"      # 23E LCTLG C2,C2,X'920'   DUCT2
    "A7F40002"          # 244 J     *+4
    "9A220900"          # 248 LAM   A2,A2,X'900'
    "58502000"          # 24C L     R5,0(R2)       C (other CR2)
    "EB220918002F"      # 250 LCTLG C2,C2,X'918'   DUCT1
    "A7F40002"          # 256 J     *+4
    "9A220900"          # 25A LAM   A2,A2,X'900'
    "58602000"          # 25E L     R6,0(R2)       B
    "58C00928"          # 262 L     R12,X'928'     ASTE C
    "50C0A028"          # 266 ST    R12,X'28'(R10) ALE 2 -> ASTE C
    "B2480000"          # 26A PALB
    "A7F40002"          # 26E J     *+4
    "9A220900"          # 272 LAM   A2,A2,X'900'
    "58702000"          # 276 L     R7,0(R2)       C (after PALB)
    "A7B6FFCB"          # 27A BRCT  R11,LOOP
    "B2B208B0"          # 27E LPSWE X'8B0'         done
)
assert len(code) == 0x282 - 0x200
# BRCT offset: LOOP 210 - 27A = -0x6A bytes = -53 halfwords = FFCB
rbytes(0x200, code)
rbytes(0x880, dw(AR)  + dw(0x200))
rbytes(0x890, dw(PRI) + dw(0x236))
rbytes(0x8A0, dw(AR)  + dw(0x23A))
rbytes(0x8B0, dw(0x0002000180000000) + dw(0))
rbytes(0x900, fw(2) + bytes(4) + fw(0x50000) + fw(0x17000) + bytes(4)
              + fw(0x18000) + dw(0x16000) + dw(0x16100) + fw(0x18040))
w("cr   1=0000000000010000")
w("cr   2=0000000000016000")
w("cr   7=0000000000010000")
w("cr   13=0000000000010000")
w("r    1A0=%016X%016X" % (AR, 0x200))
w("runtest 2.0")
w("*Compare")
w("gpr")
for r, v in ((3, "B"), (4, "B"), (8, "B"), (5, "C"), (6, "B"), (7, "C")):
    w("*Gpr %d %s" % (r, "00000000" + v * 8))
w("*Gpr 11 0000000000000000")
w("*Done")
sys.stdout.write("\n".join(out) + "\n")
