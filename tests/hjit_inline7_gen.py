#!/usr/bin/env python3
# hjit_inline7_gen.py - generates tests/hjit_inline7.tst (JIT stage 10:
# inline MVC, CLC, XC).
#
#   python3 tests/hjit_inline7_gen.py > tests/hjit_inline7.tst          (no
#       expected values: run it with HERCULES_JIT=0 to get them)
#   python3 tests/hjit_inline7_gen.py interp.out > tests/hjit_inline7.tst
#       (expected values taken from an interpreter run's output)
#   python3 tests/hjit_inline7_gen.py --fuzz SEED [interp.out]
#       random cases instead (tests/hjit_fuzz_ss.sh runs many seeds and
#       compares the JIT with the interpreter; tests/hjit_fuzz_ss.tst is
#       seed 1 with expected values)
#
# Each pass resets a 16K work area from a pristine copy (MVCL: never
# inlined), runs the cases below, tallies every cc and folds a checksum of
# the whole work area into R14. Cases: MVC/XC/CLC of lengths 1-256 (all
# AVX2 / 8-4-2-1 piece mixes), MVC overlaps both ways (1(n,R),0(R)
# propagation), XC same address (clear) and overlapping, CLC equal and
# unequal at chosen bytes (in and across vector pieces, X'80' vs X'7F'),
# operands crossing a page, operands on an invalid page (handler at 800
# adds the old PSW's cc to R12, skips the 6-byte instruction), an MVC
# that changes a later instruction of its own block, CLC/XC whose cc
# is dead, and the storage key of one page (SSKE clears reference and
# change before the cases, ISKE after them). The interpreter's results are the expected values.
import re, sys, random

args = sys.argv[1:]
FUZZ = None
if args[:1] == ["--fuzz"]:
    FUZZ = int(args[1]); args = args[2:]

CODE  = 0x1000
TALLY = 0x3000
PRIS  = 0x20000         # pristine copy of the work area (32K)
WORK  = 0x4000          # work area 4000-BFFF, one base register per page
BAD   = 0xC000          # invalid page right after it (exception 0011)
WLEN  = 0x8000
PASSES = 1500
BASES = {0: 4, 1: 5, 2: 10, 3: 11, 4: 6, 5: 7, 6: 8, 7: 9}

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
def BRCTG(r, lab):
    I(lambda a, r=r, lab=lab: "A7%X7%04X" % (r, rel(lab, a) & 0xFFFF), "BRCTG R%d,%s" % (r, lab), None, 4)

def bd(addr):
    """base register and displacement of a work-area or BAD address"""
    if BAD <= addr < BAD + 0x1000:
        return 13, addr - BAD
    o = addr - WORK
    assert 0 <= o < WLEN, hex(addr)
    return BASES[o >> 12], o & 0xFFF
NAMES = {0xD2: "MVC", 0xD5: "CLC", 0xD7: "XC"}
def ss(op, a1, l, a2):
    b1, d1 = bd(a1); b2, d2 = bd(a2)
    I("%02X%02X%X%03X%X%03X" % (op, l - 1, b1, d1, b2, d2),
      "%-4s X'%X'(%d,R%d),X'%X'(R%d)" % (NAMES[op], d1, l, b1, d2, b2))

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
def setcc(n):
    """cc = n before an MVC (which must leave it alone)"""
    I(ri(0, 8, n), "LHI  R0,%d" % n)
    I(ri(0, 0xE, 1), "CHI  R0,1         cc %d" % (0 if n == 1 else 1 if n < 1 else 2))

# --- the pristine work area and its allocator
rnd = random.Random(10)
mem = bytearray(rnd.randrange(256) for _ in range(WLEN))
if FUZZ is not None:
    # second half = first half with a few bytes changed (X'80' / X'7F'
    # among them), so that CLC of mirrored operands is mostly equal
    frnd = random.Random(FUZZ)
    H = WLEN // 2
    mem[H:] = mem[:H]
    for _ in range(H // 128):
        o = frnd.randrange(H)
        mem[H + o] = frnd.choice([0x7F, 0x80, mem[o] ^ 1, frnd.randrange(256)])
        if mem[H + o] in (0x7F, 0x80): mem[o] = mem[H + o] ^ 0xFF
cur = [0]
# crossing regions: a 128-byte window at each inner page boundary, kept
# free of the other regions
windows = [b for b in range(0x1000, WLEN, 0x1000)]
taken = [(b - 64, b + 64) for b in windows]
def alloc(n, cross=False, skew=None):
    """address of n fresh bytes; cross: straddle a page boundary"""
    s = rnd.randrange(8) if skew is None else skew
    if cross:
        assert n // 2 + s <= 64 and n - n // 2 <= 64
        return WORK + windows.pop(0) - n // 2 - s
    o = cur[0] + s
    while True:
        if (o >> 12) != ((o + n - 1) >> 12):
            o = ((o >> 12) + 1 << 12) + s
        hit = [t for t in taken if o < t[1] and t[0] < o + n]
        if not hit:
            break
        o = hit[0][1] + s
    assert o + n <= WLEN, "work area full"
    cur[0] = o + n
    return WORK + o
def put(addr, data): mem[addr - WORK: addr - WORK + len(data)] = data
def get(addr, n):    return bytes(mem[addr - WORK: addr - WORK + n])

LENS = [1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 15, 16, 17, 24, 31, 32, 33, 47, 48, 63, 64, 65,
        100, 128, 200, 255, 256]

def cases():
    # MVC, no overlap (cc must survive: set before, tallied after)
    for i, n in enumerate(LENS):
        s = alloc(n); d = alloc(n)
        setcc(i % 3); ss(0xD2, d, n, s)
        if i % 4 == 0: tally("MVC %d" % n)
    # MVC overlap, destination to the right (byte-serial propagation)
    for n, dd in [(2, 1), (3, 1), (7, 1), (8, 1), (9, 1), (16, 1), (17, 1), (40, 1),
                  (48, 1), (100, 1), (255, 1), (256, 1), (16, 3), (64, 7), (64, 8),
                  (64, 9), (100, 16), (100, 31), (100, 32), (100, 33), (256, 200), (33, 32)]:
        s = alloc(n + dd); ss(0xD2, s + dd, n, s)
    # MVC overlap, destination to the left; same address
    for n, dd in [(16, 1), (64, 5), (64, 31), (100, 40), (256, 255)]:
        d = alloc(n + dd); ss(0xD2, d, n, d + dd)
    s = alloc(50); ss(0xD2, s, 50, s)
    # MVC across a page: source, destination, both
    s = alloc(40, cross=True); d = alloc(40); ss(0xD2, d, 40, s)
    s = alloc(40); d = alloc(40, cross=True); ss(0xD2, d, 40, s)
    s = alloc(77, cross=True); d = alloc(77, cross=True); ss(0xD2, d, 77, s)
    # MVC with an operand on the invalid page (nothing stored)
    s = alloc(20); setcc(2); ss(0xD2, BAD + 0x100, 20, s); tally("MVC fault d")
    d = alloc(20); setcc(1); ss(0xD2, d, 20, BAD + 0x200); tally("MVC fault s")

    # XC same address: clear
    for n in [1, 7, 16, 33, 64, 256]:
        d = alloc(n); ss(0xD7, d, n, d); tally("XC clear %d" % n)
    # XC different operands
    for n in LENS:
        s = alloc(n); d = alloc(n); ss(0xD7, d, n, s); tally("XC %d" % n)
    # XC equal operands: result 0, cc 0
    for n in [1, 8, 32, 100]:
        s = alloc(n); d = alloc(n); put(d, get(s, n)); ss(0xD7, d, n, s); tally("XC eq %d" % n)
    # XC equal except one byte at the end (cc 1 from the last piece)
    for n in [40, 255]:
        s = alloc(n); d = alloc(n); put(d, get(s, n - 1) + bytes([mem[s - WORK + n - 1] ^ 4]))
        ss(0xD7, d, n, s); tally("XC eq-1 %d" % n)
    # XC overlapping (handler)
    s = alloc(17); ss(0xD7, s + 1, 16, s); tally("XC ovl +1")
    d = alloc(43); ss(0xD7, d, 40, d + 3); tally("XC ovl -3")
    # XC across a page; on the invalid page
    s = alloc(60, cross=True); d = alloc(60); ss(0xD7, d, 60, s); tally("XC cross")
    s = alloc(10); ss(0xD7, BAD + 0x300, 10, s); tally("XC fault")

    # CLC equal
    for n in [1, 2, 3, 4, 5, 8, 16, 31, 32, 33, 64, 256]:
        s = alloc(n); d = alloc(n); put(d, get(s, n)); ss(0xD5, d, n, s); tally("CLC eq %d" % n)
    # CLC unequal at byte p, operand 1 low and high (one source per length)
    srcs = {}
    for n, p in [(1, 0), (2, 1), (3, 0), (3, 2), (5, 4), (8, 7), (12, 9), (16, 0), (16, 15),
                 (31, 30), (32, 17), (40, 39), (40, 35), (64, 63), (100, 48), (256, 0),
                 (256, 31), (256, 32), (256, 200), (256, 255)]:
        if n not in srcs:
            srcs[n] = alloc(n)
            put(srcs[n], bytes(min(max(x, 1), 254) for x in get(srcs[n], n)))
        s = srcs[n]
        for hi in (0, 1):
            d = alloc(n); b = bytearray(get(s, n))
            b[p] += 1 if hi else -1
            put(d, bytes(b)); ss(0xD5, d, n, s); tally("CLC %d@%d %s" % (n, p, "hi" if hi else "lo"))
    # X'80' against X'7F' (unsigned), in a GPR and a vector piece
    # (also at the top byte of a 4/8-byte piece: a signed compare differs)
    for n, p in [(4, 1), (48, 20), (4, 0), (8, 0), (12, 8), (40, 32)]:
        s = alloc(n); d = alloc(n); b = bytearray(get(s, n)); b[p] = 0x7F; put(s, bytes(b))
        b[p] = 0x80; put(d, bytes(b)); ss(0xD5, d, n, s); tally("CLC 80:7F %d" % n)
    # CLC across a page; on the invalid page; overlapping operands
    s = alloc(70, cross=True); d = alloc(70); put(d, get(s, 70)); ss(0xD5, d, 70, s); tally("CLC cross")
    s = alloc(9); ss(0xD5, s, 9, BAD + 0x400); tally("CLC fault")
    s = alloc(80); ss(0xD5, s + 3, 64, s); tally("CLC ovl")

    # cc dead: CLC / XC followed by a register compare
    s = alloc(16); d = alloc(16); ss(0xD5, d, 16, s); I(rre(0x21, 3, 4), "CLGR R3,R4  (CLC cc dead)")
    tally("CLC dead")
    s = alloc(40); d = alloc(40); ss(0xD7, d, 40, s); I(rre(0x21, 4, 3), "CLGR R4,R3  (XC cc dead)")
    tally("XC dead")
    s = alloc(5); d = alloc(5); ss(0xD7, d, 5, s); I(rre(0x21, 3, 3), "CLGR R3,R3  (XC cc dead)")
    tally("XC5 dead")

def fuzz_cases(seed):
    """random MVC/CLC/XC: lengths, overlaps (both ways, d=1, same
    address), page crossings, the invalid page, mirrored CLC operands,
    cc set before / tallied after / dead, SSKE clearing reference and
    change of a work page in between (the inline key check)"""
    r = random.Random(seed)
    END = WORK + WLEN
    def length():
        k = r.random()
        return r.randint(1, 16) if k < .5 else r.randint(17, 64) if k < .75 else r.randint(65, 256)
    def addr(n):
        k = r.random()
        if k < .03: return BAD + r.randrange(0x1000 - n + 1)     # invalid page
        if k < .10: return END - r.randint(1, n)                 # into it
        if k < .25:                                              # page crossing
            b = WORK + 0x1000 * r.randint(1, WLEN // 0x1000 - 1)
            return b - r.randint(1, n - 1) if n > 1 else b
        return WORK + r.randrange(WLEN - n + 1)
    def clamp(a, n):
        if BAD <= a < BAD + 0x1000: return a
        return min(max(a, WORK), END - 1)
    for i in range(180):
        op = r.choices([0xD2, 0xD7, 0xD5], [45, 25, 30])[0]
        n = length()
        a1 = addr(n)
        k = r.random()
        if k < .25 and not (BAD <= a1 < END + 0x1000 and a1 >= END):
            a2 = clamp(a1 + r.choice([0, 1, -1, 2, -2, r.randint(-n - 1, n + 1)]), n)
        elif k < .45 and op == 0xD5 and WORK <= a1 < END:
            h = WLEN // 2
            a2 = clamp(a1 + h if a1 < WORK + h else a1 - h, n)
        else:
            a2 = addr(n)
        if r.random() < .3: setcc(r.randrange(3))
        if r.random() < .05:
            k = r.randrange(WLEN // 0x1000)
            I(ri(0, 9, 0), "LGHI R0,0")
            I("B22B000%X" % BASES[k], "SSKE R0,R%d        page %X: reference/change off" % (BASES[k], WORK + 0x1000 * k))
        ss(op, a1, n, a2)
        if r.random() < .1:
            I(rre(0x21, 3, 4), "CLGR R3,R4        (cc dead)")
        if len(tallies) < 250 and r.random() < .6:
            tally("%s %d %X,%X" % (NAMES[op], n, a1, a2))

# --- setup
I(ril(3, 1, PASSES), "LGFI R3,%d     passes" % PASSES)
I(ri(14, 9, 0), "LGHI R14,0        checksum")
I(ri(12, 9, 0), "LGHI R12,0        program check cc sum")
for k in (0, 1, 2, 3):
    I(ril(BASES[k], 1, WORK + 0x1000 * k), "LGFI R%d,X'%X'" % (BASES[k], WORK + 0x1000 * k))
I(ril(13, 1, BAD), "LGFI R13,X'%X'    invalid page" % BAD)
# pass: reset the work area
I(rre(0x04, 6, 4), "LGR  R6,R4        reset the work area (MVCL)", "PASS")
I(ril(7, 1, WLEN), "LGFI R7,X'%X'" % WLEN)
I(ril(8, 1, PRIS), "LGFI R8,X'%X'" % PRIS)
I(rre(0x04, 9, 7), "LGR  R9,R7")
I("0E68", "MVCL R6,R8")
for k in (4, 5, 6, 7):
    I(ril(BASES[k], 1, WORK + 0x1000 * k), "LGFI R%d,X'%X'   (bases until the next MVCL)" % (BASES[k], WORK + 0x1000 * k))
I(ri(0, 9, 0), "LGHI R0,0")
I("B22B000B", "SSKE R0,R11       page %X: key 0, reference/change off" % (WORK + 0x3000))
if FUZZ is None:
    cases()
    I("B229000B", "ISKE R0,R11       its key now (R/C set by the cases)")
    I(rre(0x0A, 14, 0), "ALGR R14,R0")
else:
    fuzz_cases(FUZZ)
    for k in range(WLEN // 0x1000):
        I("B229000%X" % BASES[k], "ISKE R0,R%d        key of page %X" % (BASES[k], WORK + 0x1000 * k))
        I(rsy(0x1C, 14, 14, 0, 3), "RLLG R14,R14,3")
        I(rre(0x0A, 14, 0), "ALGR R14,R0")
# The handler of an MVC / XC whose operand 1 crosses into the invalid page
# makes the TLB entry of the first page (WRITE_SKP: reference/change not
# set) and then takes the exception before its key update: the next MVC /
# XC on that page hits the entry but must still set reference and change.
last = WORK + WLEN - 0x1000             # (base R9)
for op, nm in ((0xD2, "MVC"), (0xD7, "XC")):
    s1 = alloc(16); s2 = alloc(16)
    I(ri(0, 9, 0), "LGHI R0,0")
    I("B22B0009", "SSKE R0,R9        page %X: key 0, reference/change off" % last)
    ss(op, last + 0xFF8, 16, s1); I("0700", "NOPR 0            (%s crosses into page %X: exception)" % (nm, BAD))
    ss(op, last + 0x100 + (op & 0xF0), 16, s2)
    I("B2290009", "ISKE R0,R9        R/C must be on now")
    I(rre(0x0A, 14, 0), "ALGR R14,R0")
# MVC into this block's own code: LGHI R9,i2 gets i2 = pass count (low half)
I(rx(0x40, 3, 0, 4, 0xFF0), "STH  R3,X'FF0'(,R4)  pass count")
I(lambda a: "C02%X%08X" % (0, ((labels["SMC"] + 2) - a) // 2 & 0xFFFFFFFF), "LARL R2,SMC+2", None, 6)
I("D201%X%03X%X%03X" % (2, 0, 4, 0xFF0), "MVC  0(2,R2),X'FF0'(R4)  into the LGHI below")
I(ri(9, 9, 0x1234), "LGHI R9,X'1234'   (patched)", "SMC")
I(rre(0x82, 14, 9), "XGR  R14,R9")
# checksum of the work area
I(ri(1, 9, WLEN // 8), "LGHI R1,%d       checksum the work area" % (WLEN // 8))
I(rre(0x04, 2, 4), "LGR  R2,R4")
I(rxy(0x04, 0, 0, 2, 0), "LG   R0,0(,R2)", "SUM")
I(rsy(0x1C, 14, 14, 0, 5), "RLLG R14,R14,5")
I(rre(0x0A, 14, 0), "ALGR R14,R0       (add: XOR would cancel over passes)")
I("41202008", "LA   R2,8(,R2)")
BRCTG(1, "SUM")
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

ptes = "".join("%016X" % ((k << 12) | (0x400 if k == BAD >> 12 else 0)) for k in range(0x30))
TITLE = ("hjit_inline7: inline MVC, CLC, XC (JIT stage 10)" if FUZZ is None else
         "hjit_fuzz_ss: random MVC, CLC, XC, seed %d (JIT stage 10)" % FUZZ)
lines = ["*Testcase " + TITLE,
"#",
"# Generated by hjit_inline7_gen.py%s. %d passes; each resets the work area" % (
    "" if FUZZ is None else " --fuzz %d" % FUZZ, PASSES),
"# %X-%X from %X (MVCL), runs MVC/CLC/XC cases (lengths 1-256," % (WORK, WORK + WLEN - 1, PRIS),
"# overlaps, same address, page crossing, invalid page %X, an MVC into" % BAD,
"# its own block's code, dead cc), tallies each cc at %X + 16*n and" % TALLY,
"# folds a checksum of the work area into R14. Program checks (page",
"# translation): the handler at 800 adds the old PSW's cc to R12 and skips",
"# the 6-byte instruction. Expected values: the interpreter's. DAT on",
"# (pages 0-2F 1:1, page %X invalid)." % (BAD >> 12),
"#"]
for p in prog:
    lines.append("#  %04X  %-12s %-6s %s" % (p[4], p[0], p[3] or "", p[2]))
lines += ["#  0800  E30001580004 LG   R0,X'158'     program check handler:",
          "#  0806  A70B0006     AGHI R0,6         skip the 6-byte instruction",
          "#  080A  E30001580024 STG  R0,X'158'",
          "#  0810  A7F90000     LGHI R15,0",
          "#  0814  43F00152     IC   R15,X'152'",
          "#  0818  88F00004     SRL  R15,4",
          "#  081C  B90800CF     AGR  R12,R15",
          "#  0820  B2B20150     LPSWE X'150'",
          "#",
          "sysclear", "archlvl z",
          "r    10000=0000000000011000"]
lines += rcmds(0x11000, ptes)
lines += ["cr   1=0000000000010000",
          "r    1A0=%s" % ("0400000180000000%016X" % CODE),
          "r    1D0=04000001800000000000000000000800"]
lines += rcmds(CODE, "".join(p[0] for p in prog))
lines += rcmds(PRIS, mem.hex().upper())
lines += ["r    800=E30001580004A70B0006E30001580024A7F9000043F0015288F00004B90800CF",
          "r    820=B2B20150",
          "r    900=00020001800000000000000000000000",
          "# page translation exceptions (invalid page %X) are handled by the" % (BAD >> 12),
          "# test and not logged (so no *Program order); R12 shows they happened",
          "runtest 60.0"]
checks = [("gpr", None)] + [("r %X.10" % (TALLY + 16 * n), "cc 0-3 of " + w) for n, w in enumerate(tallies)]
lines.append("*Compare")
ref = open(args[0]).read() if args else None
for cmd, what in checks:
    lines.append(cmd)
    if not ref:
        continue
    if cmd == "gpr":
        for r in (3, 9, 12, 14):
            v = re.findall(r"\bR%X=([0-9A-F]{16})" % r, ref)[-1]
            lines.append("*Gpr %d %s" % (r, v))
    else:
        a = int(cmd.split()[1].split(".")[0], 16)
        v = re.findall(r"R:0*%X +([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8}) ([0-9A-F]{8})" % a, ref)[-1]
        lines.append('*Want "%s" %s' % (what, " ".join(v)))
lines.append("*Done")
print("\n".join(lines))
