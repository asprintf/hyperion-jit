#!/usr/bin/env python3
# hjit_bench_ss_gen.py - generates tests/hjit_bench_ss.tst: a loop of
# storage-to-storage ops as z/OS code uses them (JIT stage 10 benchmark).
#   python3 tests/hjit_bench_ss_gen.py > tests/hjit_bench_ss.tst
# Run: cd build && ../tests/hjit_bench.sh ../tests/hjit_bench_ss.tst 3
import random

CODE, DATA, WORK, N = 0x1000, 0x3000, 0x4000, 1000000
prog = []
def I(h, t): prog.append((h, t))
def ss(op, l, b1, d1, b2, d2, t): I("%02X%02X%X%03X%X%03X" % (op, l - 1, b1, d1, b2, d2), t)

I("C021%08X" % N,  "LGFI  R2,%d   passes" % N)
I("A7493000",      "LGHI  R4,X'3000'  source data")
I("A7594000",      "LGHI  R5,X'4000'  work area")
I("A7690000",      "LGHI  R6,0        CLC unequal count")
I("A7790000",      "LGHI  R7,0        CLC equal count")
I("A7390000",      "LGHI  R3,0        checksum")
loop = sum(len(h) // 2 for h, _ in prog) + CODE
ss(0xD2, 8, 5, 0, 4, 0,         "MVC   0(8,R5),0(R4)       LOOP: 8-byte name")
ss(0xD5, 8, 5, 0, 4, 8,         "CLC   0(8,R5),8(R4)       name compare (unequal)")
I("A7840004",                   "BRC   8,*+8")
I("A76B0001",                   "AGHI  R6,1")
ss(0xD2, 64, 5, 16, 4, 64,      "MVC   16(64,R5),64(R4)    control block copy")
ss(0xD5, 64, 5, 16, 4, 64,      "CLC   16(64,R5),64(R4)    (equal)")
I("A7740004",                   "BRC   7,*+8")
I("A77B0001",                   "AGHI  R7,1")
ss(0xD7, 32, 5, 128, 5, 128,    "XC    128(32,R5),128(R5)  clear")
ss(0xD2, 256, 5, 256, 4, 512,   "MVC   256(256,R5),512(R4) buffer move")
I("92405200",                   "MVI   512(R5),C' '")
ss(0xD2, 79, 5, 513, 5, 512,    "MVC   513(79,R5),512(R5)  blank a line (propagate)")
ss(0xD7, 4, 5, 0, 4, 4,         "XC    0(4,R5),4(R4)")
ss(0xD5, 3, 5, 0, 4, 0,         "CLC   0(3,R5),0(R4)")
I("A7840004",                   "BRC   8,*+8")
I("A76B0001",                   "AGHI  R6,1")
I("E31050000004",               "LG    R1,0(,R5)")
I("B90A0031",                   "ALGR  R3,R1       checksum")
here = sum(len(h) // 2 for h, _ in prog) + CODE
I("A727%04X" % ((loop - here) // 2 & 0xFFFF), "BRCTG R2,LOOP")
I("B9040016",                   "LGR   R1,R6")
I("B9080017",                   "AGR   R1,R7       R1 = CLCs counted")
I("B2B20300",                   "LPSWE X'300'")

code = "".join(h for h, _ in prog)
rnd = random.Random(7)
data = bytes(rnd.randrange(256) for _ in range(1024)).hex().upper()
def rcmds(base, hexs):
    return ["r    %X=%s" % (base + i // 2, hexs[i:i+32]) for i in range(0, len(hexs), 32)]

out = ["*Testcase hjit_bench_ss: MVC / CLC / XC loop (benchmark)",
"#",
"# %d passes of 8/64/256-byte MVC, 8/64/3-byte CLC, XC clear and xor," % N,
"# MVI + MVC propagation (blank fill), as z/OS code uses them (stage 10).",
"# Run: cd build && ../tests/hjit_bench.sh ../tests/hjit_bench_ss.tst 3",
"# Results in R1 R3 (same for every build). DAT on, 64-bit.",
"#"]
a = CODE
for h, t in prog:
    out.append("#  %04X  %-12s %s" % (a, h, t)); a += len(h) // 2
out += ["sysclear", "archlvl z",
"r    10000=0000000000011000",
"r    11000=0000000000000000000000000000100000000000000020000000000000003000",
"r    11020=0000000000004000000000000000500000000000000060000000000000007000",
"r    11040=00000000000080000000000000009000000000000000A000000000000000B000",
"r    11060=000000000000C000000000000000D000000000000000E000000000000000F000",
"cr   1=0000000000010000",
"r    1A0=04000001800000000000000000001000"]
out += rcmds(CODE, code) + rcmds(DATA, data)
out += ["r    300=0402000180000000000000000000BEEF", "gpr", "runtest 300", "gpr", "psw"]
print("\n".join(out))
