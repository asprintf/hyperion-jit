#!/usr/bin/env python3
# hjit_inline8_gen.py - generates tests/hjit_inline8.tst (JIT stage 10:
# MVC / CLC / XC edge cases around protection, PER and transactions).
#
#   python3 tests/hjit_inline8_gen.py > tests/hjit_inline8.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline8_gen.py interp.out > tests/hjit_inline8.tst
#       (expected values taken from an interpreter run's output)
#
# Each pass (DAT on, 64-bit) runs:
#  - storage keys, PSW key 8 (SPKA): pages of key 0, key 0 fetch-protected,
#    key 8, key 9; MVC / XC / CLC reading and storing them (protection
#    exception 0004 or not; a key-0 page is read through the TLB's
#    "fetch allowed" shortcut), then key 9 with the store-protection
#    override in CR0 off and on
#  - low-address protection (CR0): MVC / XC into 1000-11FF (and across
#    1200), with it on and off; stores into pages 0-1 never get a TLB
#    write entry
#  - one real page seen at two virtual addresses (A000 -> real 1000)
#  - PER storage alteration (CR9/10/11, STOSM/STNSM): stores in and out
#    of the range 8100-81FF, the page's TLB entry made writable before PER
#    is turned on, PER turned on inside a block
#  - transactions (TBEGIN with MVC / XC / CLC, then TABORT or TEND)
# then folds a checksum of the pages and their keys into R14. Program
# checks: the handler at 800 folds the interruption code and PER code into
# R12 (skips the instruction for page translation only). The
# interpreter's results are the expected values.
import re, sys

CODE  = 0x2000
TALLY = 0x3000
CTL   = 0x3F00          # CR save / PER CRs / mask byte
PASSES = 1500
K0, K0F, K8, K9, PERP, TXP, LOW, ALIAS = 0x4000, 0x5000, 0x6000, 0x7000, 0x8000, 0x9000, 0x1000, 0xA000
BASE = {K0: 4, K0F: 5, K8: 6, K9: 7, PERP: 8, TXP: 9, LOW: 10, ALIAS: 11}
KEYS = {K0: 0x00, K0F: 0x08, K8: 0x80, K9: 0x90, PERP: 0x00, TXP: 0x00,
        TALLY: 0x80}            # (tallies are stored under PSW key 8 too)

prog = []
labels = {}
def I(h, t, label=None, size=None):
    prog.append([h, size or len(h) // 2, t, label])
def rel(label, addr): return (labels[label] - addr) // 2
def rx(op, r1, x2, b2, d):   return "%02X%X%X%X%03X" % (op, r1, x2, b2, d)
def rxy(op2, r1, x2, b2, d): return "E3%X%X%X%03X%02X%02X" % (r1, x2, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rsy(op2, r1, r3, b2, d): return "EB%X%X%X%03X%02X%02X" % (r1, r3, b2, d & 0xFFF, (d >> 12) & 0xFF, op2)
def rre(op2, r1, r2):        return "B9%02X00%X%X" % (op2, r1, r2)
def ri(r1, op4, i):          return "A7%X%X%04X" % (r1, op4, i & 0xFFFF)
def ril(r1, op4, i):         return "C0%X%X%08X" % (r1, op4, i & 0xFFFFFFFF)
def BRC(m, lab):
    I(lambda a, m=m, lab=lab: "A7%X4%04X" % (m, rel(lab, a) & 0xFFFF), "BRC  %d,%s" % (m, lab), None, 4)
def BRCTG(r, lab):
    I(lambda a, r=r, lab=lab: "A7%X7%04X" % (r, rel(lab, a) & 0xFFFF), "BRCTG R%d,%s" % (r, lab), None, 4)

NAMES = {0xD2: "MVC", 0xD5: "CLC", 0xD7: "XC"}
def bd(a):
    page = a & ~0xFFF
    return BASE[page], a & 0xFFF
def ss(op, a1, l, a2, note=""):
    b1, d1 = bd(a1); b2, d2 = bd(a2)
    I("%02X%02X%X%03X%X%03X" % (op, l - 1, b1, d1, b2, d2),
      "%-4s X'%X'(%d,R%d),X'%X'(R%d)  %s" % (NAMES[op], d1, l, b1, d2, b2, note))

tallies = []
def tally(what):
    slot = len(tallies); tallies.append(what)
    a = TALLY + 16 * slot
    assert a + 16 <= CTL, what
    I("B2220010",            "IPM  R1           tally cc of %s at %X" % (what, a))
    I("8810001C",            "SRL  R1,28")
    I("89100002",            "SLL  R1,2")
    I(ri(15, 9, a),          "LGHI R15,X'%X'" % a)
    I(rx(0x58, 0, 1, 15, 0), "L    R0,0(R1,R15)")
    I(ri(0, 0xA, 1),         "AHI  R0,1")
    I(rx(0x50, 0, 1, 15, 0), "ST   R0,0(R1,R15)")
def case(op, a1, l, a2, what):
    ss(op, a1, l, a2, what); tally(what)

def cr0(byte, bit, on, what):
    """set/clear one bit of CR0 (via the doubleword at CTL)"""
    I(rsy(0x25, 0, 0, 2, 0), "STCTG R0,R0,0(R2)  CR0")
    if on: I("96%02X2%03X" % (bit, byte), "OI   %d(R2),X'%02X'   %s on" % (byte, bit, what))
    else:  I("94%02X2%03X" % (0xFF ^ bit, byte), "NI   %d(R2),X'%02X'   %s off" % (byte, 0xFF ^ bit, what))
    I(rsy(0x2F, 0, 0, 2, 0), "LCTLG R0,R0,0(R2)")
def spka(k): I("B20A%04X" % (k << 4), "SPKA X'%X'       PSW key %d" % (k << 4, k))

# --- setup
I(ril(3, 1, PASSES), "LGFI R3,%d     passes" % PASSES)
I(ri(14, 9, 0), "LGHI R14,0        checksum")
I(ri(12, 9, 0), "LGHI R12,0        program check fold")
I(ri(2, 9, CTL), "LGHI R2,X'%X'    control area" % CTL)
for page, r in sorted(BASE.items(), key=lambda x: x[1]):
    I(ril(r, 1, page), "LGFI R%d,X'%X'" % (r, page))
for page, key in KEYS.items():
    I(ri(0, 9, key), "LGHI R0,X'%02X'" % key)
    I("B22B00%X%X" % (0, BASE.get(page, 2)), "SSKE R0,R%d        page %X key %02X" % (BASE.get(page, 2), page, key))
cr0(1, 0x80, True, "TXF control (bit 8)")
I(rsy(0x2F, 9, 11, 2, 8), "LCTLG R9,R11,8(R2)  PER: storage alteration %X-%X" % (PERP + 0x100, PERP + 0x1FF))

I("0700", "NOPR 0            pass", "PASS")
# --- keys: key-0 stores first (the pages' TLB entries become writable,
# with key 0: a key-8 store must still miss them), then PSW key 8
case(0xD2, K0 + 0x800, 16, K0 + 0x900,   "MVC k0 by key 0")
case(0xD2, K0F + 0x800, 16, K0F + 0x900, "MVC k0F by key 0")
case(0xD2, K9 + 0x800, 16, K9 + 0x900,   "MVC k9 by key 0")
spka(8)
case(0xD2, K8 + 0x10, 16, K0 + 0x10,   "MVC k8<-k0")
case(0xD2, K8 + 0x40, 40, K0F + 0x40,  "MVC k8<-k0 fetch-prot")
case(0xD2, K0 + 0x100, 8, K8 + 0x100,  "MVC k0<-k8")
case(0xD2, K0 + 0x200, 1, K8,          "MVC 1 k0<-k8")
case(0xD2, K8 + 0x200, 1, K0F,         "MVC 1 k8<-k0F")
case(0xD7, K0 + 0x300, 32, K0 + 0x300, "XC clear k0")
case(0xD7, K8 + 0x300, 32, K8 + 0x400, "XC k8")
case(0xD7, K8 + 0x500, 64, K8 + 0x500, "XC clear k8")
case(0xD5, K0 + 0x500, 64, K8 + 0x500, "CLC k0,k8")
case(0xD5, K0F + 0x500, 16, K0 + 0x500, "CLC k0F,k0")
case(0xD5, K8 + 0x600, 3, K0F + 0x600, "CLC k8,k0F")
case(0xD2, K9 + 0x10, 16, K8,          "MVC k9 no override")
case(0xD2, K8 + 0x700, 33, K9 + 0x700, "MVC k8<-k9")
spka(0)
cr0(4, 0x01, True, "store-protection override (bit 39)")
spka(8)
case(0xD2, K9 + 0x10, 16, K8,          "MVC k9 override")
case(0xD2, K9 + 0x100, 1, K8 + 0x20,   "MVC 1 k9 override")
case(0xD7, K9 + 0x200, 48, K9 + 0x200, "XC k9 override")
spka(0)
cr0(4, 0x01, False, "store-protection override")
spka(8)
case(0xD2, K9 + 0x30, 16, K8,          "MVC k9 override off again")
spka(0)

# --- low-address protection (key 0)
for on in (True, False):
    cr0(4, 0x10, on, "low-address protection (bit 35)")
    w = "LAP " + ("on" if on else "off")
    case(0xD2, LOW + 0x100, 16, K0,          "MVC 1100 " + w)
    case(0xD2, LOW + 0x1F8, 16, K0 + 0x20,   "MVC 11F8 " + w)
    case(0xD2, LOW + 0x200, 16, K0 + 0x40,   "MVC 1200 " + w)
    case(0xD2, LOW + 0x10, 1, K0 + 0x50,     "MVC 1 1010 " + w)
    case(0xD7, LOW, 8, LOW,                  "XC 1000 " + w)
    case(0xD7, LOW + 0x400, 32, K0,          "XC 1400 " + w)
    case(0xD5, LOW + 0x100, 16, K0,          "CLC 1100 " + w)
    # the same real page through virtual A000 (not low-address protected)
    case(0xD2, ALIAS + 0x180, 24, K8 + 0x30, "MVC alias 1180 " + w)
    case(0xD5, ALIAS + 0x180, 24, LOW + 0x180, "CLC alias " + w)
cr0(4, 0x10, True, "low-address protection")

# --- PER storage alteration 8100-81FF
case(0xD2, PERP + 0x100, 16, K0,        "MVC per page before PER")
I("AD40%X%03X" % (2, 0x20), "STOSM X'20'(R2),X'40'  PER on")
case(0xD2, PERP + 0x100, 16, K0 + 0x60, "MVC in range")
case(0xD2, PERP + 0x300, 16, K0,        "MVC out of range")
case(0xD7, PERP + 0x1F8, 16, PERP + 0x1F8, "XC across range end")
case(0xD5, PERP + 0x100, 16, K0,        "CLC in range")
case(0xD2, PERP + 0x1FF, 1, K0 + 0x70,  "MVC 1 in range")
case(0xD2, PERP + 0x0F0, 16, K0,        "MVC up to range start")
case(0xD2, PERP + 0x0F1, 16, K0,        "MVC into range start")
I("ACBF%X%03X" % (2, 0x20), "STNSM X'20'(R2),X'BF'  PER off")
case(0xD2, PERP + 0x100, 16, K8,        "MVC after PER")

# --- transactions
I("E560%X%03X%04X" % (0, 0, 0xFF00), "TBEGIN 0,X'FF00'  (no TDB)")
BRC(7, "TXA")
ss(0xD2, TXP + 0x10, 16, K0 + 0x80, "in tx")
ss(0xD7, TXP + 0x100, 32, TXP + 0x100, "in tx")
ss(0xD7, TXP + 0x200, 40, K8 + 0x200, "in tx")
ss(0xD5, TXP + 0x300, 8, K0, "in tx")
I("B2FC0100", "TABORT X'100'")
I("0700", "NOPR 0", "TXA"); tally("TBEGIN/TABORT")
I("E560%X%03X%04X" % (0, 0, 0xFF00), "TBEGIN 0,X'FF00'")
BRC(7, "TXB")
ss(0xD2, TXP + 0x20, 16, K0 + 0x90, "in tx")
ss(0xD7, TXP + 0x400, 32, TXP + 0x400, "in tx")
ss(0xD7, TXP + 0x500, 40, K8 + 0x300, "in tx")
ss(0xD2, TXP + 0x601, 100, TXP + 0x600, "in tx (propagate)")
I("B2F80000", "TEND")
I("0700", "NOPR 0", "TXB"); tally("TBEGIN/TEND")

# --- checksum of the pages and their keys
for page in (LOW, K0, K0F, K8, K9, PERP, TXP):
    lab = "S%X" % page
    I(ri(1, 9, 512), "LGHI R1,512       checksum page %X" % page)
    I(rre(0x04, 13, BASE[page]), "LGR  R13,R%d" % BASE[page])
    I(rxy(0x04, 0, 0, 13, 0), "LG   R0,0(,R13)", lab)
    I(rsy(0x1C, 14, 14, 0, 5), "RLLG R14,R14,5")
    I(rre(0x0A, 14, 0), "ALGR R14,R0")
    I("41D0D008", "LA   R13,8(,R13)")
    BRCTG(1, lab)
    I("B22900%X%X" % (0, BASE[page]), "ISKE R0,R%d" % BASE[page])
    I(rsy(0x1C, 14, 14, 0, 3), "RLLG R14,R14,3")
    I(rre(0x0A, 14, 0), "ALGR R14,R0")
BRCTG(3, "PASS")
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

def rcmds(base, hexs):
    return ["r    %X=%s" % (base + i // 2, hexs[i:i+64]) for i in range(0, len(hexs), 64)]

# program check handler at 800
HANDLER = [
    (rxy(0x91, 15, 0, 0, 0x8E),  "LLGH R15,X'8E'    interruption code"),
    (rsy(0x1C, 12, 12, 0, 3),    "RLLG R12,R12,3"),
    (rre(0x0A, 12, 15),          "ALGR R12,R15"),
    (rxy(0x91, 0, 0, 0, 0x96),   "LLGH R0,X'96'     PER code, ATMID"),
    (rsy(0x1C, 12, 12, 0, 3),    "RLLG R12,R12,3"),
    (rre(0x0A, 12, 0),           "ALGR R12,R0"),
    ("A5F7007F",                 "NILL R15,X'7F'    without PER"),
    ("88F00001",                 "SRL  R15,1"),
    (ri(15, 0xE, 8),             "CHI  R15,8        10/11: page/segment translation"),
    ("A774000C",                 "BRC  7,*+24       others: PSW is past the instruction"),
    (rxy(0x04, 0, 0, 0, 0x158),  "LG   R0,X'158'"),
    (ri(0, 0xB, 6),              "AGHI R0,6         skip the 6-byte instruction"),
    (rxy(0x24, 0, 0, 0, 0x158),  "STG  R0,X'158'"),
    ("A7F40002",                 "BRC  15,*+4"),
    ("B2B20150",                 "LPSWE X'150'"),
]
hhex = "".join(h for h, _ in HANDLER)
# check the BRC 7 target (LPSWE)
off = 0; offs = []
for h, _ in HANDLER: offs.append(off); off += len(h) // 2
assert offs[9] + 0x18 == offs[14], (offs[9], offs[14])

ptes = "".join("%016X" % ((0x1000 if k == ALIAS >> 12 else k << 12)) for k in range(0x30))
lines = ["*Testcase hjit_inline8: MVC, CLC, XC: keys, LAP, PER, TX (JIT stage 10)",
"#",
"# Generated by hjit_inline8_gen.py. %d passes of: storage keys (PSW key 8;" % PASSES,
"# pages key 0, key 0 fetch-protected, key 8, key 9 with/without the store",
"# override), low-address protection on/off, page %X seen at %X, PER" % (LOW, ALIAS),
"# storage alteration, transactions (TABORT, TEND); a checksum of the pages",
"# and keys in R14. Program checks: the handler at 800 folds the codes into",
"# R12. Expected values: the interpreter's. DAT on, pages 0-2F 1:1 but",
"# virtual %X -> real %X." % (ALIAS, LOW),
"#"]
for p in prog:
    lines.append("#  %04X  %-12s %-6s %s" % (p[4], p[0], p[3] or "", p[2]))
o = 0x800
for h, t in HANDLER:
    lines.append("#  %04X  %-12s        %s" % (o, h, t)); o += len(h) // 2
lines += ["#", "ostailor quiet", "sysclear", "archlvl z",
          "r    10000=0000000000011000"]
lines += rcmds(0x11000, ptes)
lines += ["cr   1=0000000000010000",
          "r    1A0=%s" % ("0400000180000000%016X" % CODE),
          "r    1D0=04000001800000000000000000000800"]
lines += rcmds(CODE, "".join(p[0] for p in prog))
# CR9 storage alteration, CR10/CR11 range
lines += rcmds(CTL + 8, "%016X%016X%016X" % (0x20000000, PERP + 0x100, PERP + 0x1FF))
# page contents: a simple pattern per page
for page in (LOW, K0, K0F, K8, K9, PERP, TXP):
    lines += rcmds(page, "".join("%02X" % ((i * 7 + (page >> 12) * 13) & 0xFF) for i in range(0x800)))
lines += rcmds(0x800, hhex)
lines += ["r    900=00020001800000000000000000000000",
          "# program checks are handled by the test (ostailor quiet: not logged,",
          "# so no *Program order); R12 shows which happened",
          "runtest 60.0"]
checks = [("gpr", None)] + [("r %X.10" % (TALLY + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)]
lines.append("*Compare")
ref = open(sys.argv[1]).read() if len(sys.argv) > 1 else None
for cmd, what in checks:
    lines.append(cmd)
    if not ref:
        continue
    if cmd == "gpr":
        for r in (3, 12, 14):
            v = re.findall(r"\bR%X=([0-9A-F]{16})" % r, ref)[-1]
            lines.append("*Gpr %d %s" % (r, v))
    else:
        a = int(cmd.split()[1].split(".")[0], 16)
        v = re.findall(r"R:0*%X +([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8})" % a, ref)[-1]
        lines.append('*Want "%s" %s' % (what, " ".join(v)))
lines.append("ostailor default")
lines.append("*Done")
print("\n".join(lines))
