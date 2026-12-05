#!/usr/bin/env python3
# hjit_inline2_gen.py - prints the program listing and the "r" commands used
# in hjit_inline2.tst (run: python3 tests/hjit_inline2_gen.py).
# Generates tests/hjit_inline2.tst: lays out instructions sequentially and
# checks every label/branch address so the hand-assembled hex is consistent.
TALLY = [("B2220060","IPM  R6"),("8860001C","SRL  R6,28"),("89600002","SLL  R6,2"),
         ("58769000","L    R7,0(R6,R9)"),("A77A0001","AHI  R7,1"),("50769000","ST   R7,0(R6,R9)")]
prog = []   # (hex, text, label)
def I(h, t, label=None): prog.append([h, t, label])
def tally(base_hex, base_txt):
    I("A799"+base_hex, "LGHI R9,X'%s'   tally cc at %s" % (base_txt, base_txt))
    for h,t in TALLY: I(h,t)
# --- F: condition codes and branches, 100 passes (i = 1..100)
I("A7F90000","LGHI R15,0"); I("A7290064","LGHI R2,100"); I("A7490000","LGHI R4,0")
I("A7B9001E","LGHI R11,30")
I("A74A0001","AHI  R4,1         i","LF"); I("1854","LR   R5,R4"); I("A75AFFCE","AHI  R5,-50       x = i-50")
I("1255","LTR  R5,R5"); tally("3000","3000")
I("194B","CR   R4,R11"); tally("3020","3020")
I("155B","CLR  R5,R11"); tally("3040","3040")
I("A75EFFF6","CHI  R5,-10"); tally("3060","3060")
I("18D4","LR   R13,R4"); I("89D00018","SLL  R13,24"); I("1ADD","AR   R13,R13      overflow if i>=64"); tally("3080","3080")
I("C0D17FFFFF9B","LGFI R13,X'7FFFFF9B'"); I("1AD4","AR   R13,R4"); I("A7DA0032","AHI  R13,50       overflow if i>50"); tally("30A0","30A0")
I("1255","LTR  R5,R5")
I("A744@LOW","BRC  4,LOW"); I("A724@HIGH","BRC  2,HIGH"); I("A73A03E8","AHI  R3,1000      x = 0")
I("C0F4@@NEXT","BRCL 15,NEXT")
I("A73A0001","AHI  R3,1         x < 0","LOW"); I("A7F4@NEXT","BRC  15,NEXT")
I("A73A0064","AHI  R3,100       x > 0","HIGH")
I("A727@LF","BRCTG R2,LF","NEXT")
# --- G: LA in 24/31/64-bit mode, loop that jumps back to its own start
I("A7290064","LGHI R2,100"); I("A7693100","LGHI R6,X'3100'")
I("C08812345678","IIHF R8,X'12345678'"); I("C0899ABCDEF0","IILF R8,X'9ABCDEF0'")
I("C078AAAAAAAA","IIHF R7,X'AAAAAAAA'","LG"); I("C079BBBBBBBB","IILF R7,X'BBBBBBBB'")
I("B90400A7","LGR  R10,R7"); I("B90400B7","LGR  R11,R7")
I("010C","SAM24"); I("41708001","LA   R7,1(,R8)")
I("010D","SAM31"); I("41A08001","LA   R10,1(,R8)")
I("010E","SAM64"); I("41B88010","LA   R11,X'10'(R8,R8)")
I("E37060000024","STG  R7,0(,R6)"); I("E3A060080024","STG  R10,8(,R6)"); I("E3B060100024","STG  R11,16(,R6)")
I("A726@LG","BRCT R2,LG")
# --- H: AHI overflow with the fixed-point-overflow mask ON: program check 8
I("C01108000000","LGFI R1,X'08000000'"); I("0410","SPM  R1           FO mask on")
I("A7290064","LGHI R2,100")
I("C0D17FFFFFFF","LGFI R13,X'7FFFFFFF'","LH"); I("A7DA0001","AHI  R13,1        pgm check 0008")
I("A727@LH","BRCTG R2,LH       (BEAR at the last check)"); I("A7180000","LHI  R1,0"); I("0410","SPM  R1")
# --- I: branch to another page
I("C0F4@@FAR","BRCL 15,FAR")
far = [["B2B20900","LPSWE X'900'      done","FAR"]]

# layout
addr = 0x200; labels = {}
for p in prog:
    h = p[0]; n = (len(h.replace("@@","00000000").replace("@","0000"))//2) if "@" in h else len(h)//2
    if "@@" in h: n = 6
    elif "@" in h: n = 4
    p.append(addr); p.append(n)
    if p[2]: labels[p[2]] = addr
    addr += n
labels["FAR"] = 0x2000
out = []
for p in prog:
    h, t, lab, a, n = p
    if "@@" in h:
        op, l = h.split("@@"); rel = (labels[l]-a)//2; h = op + "%08X" % (rel & 0xFFFFFFFF)
    elif "@" in h:
        op, l = h.split("@"); rel = (labels[l]-a)//2; assert -32768 <= rel < 32768; h = op + "%04X" % (rel & 0xFFFF)
    assert len(h)//2 == n, (h, n)
    p[0] = h
lines = []
for p in prog:
    h, t, lab, a, n = p
    lines.append("#  %03X  %-12s %-4s %s" % (a, h, (lab or ""), t))
lines.append("#  2000 B2B20900     FAR  LPSWE X'900'      done")
# r commands, <= 32 bytes each, contiguous runs
rcmds = []; cur_a = None; cur = ""
for p in prog:
    h, a = p[0], p[3]
    if cur_a is None: cur_a, cur = a, h
    elif len(cur)//2 + len(h)//2 > 32: rcmds.append((cur_a, cur)); cur_a, cur = a, h
    else: cur += h
rcmds.append((cur_a, cur)); rcmds.append((0x2000, "B2B20900"))
print("\n".join(lines))
print("RCMDS")
for a, h in rcmds: print("r    %X=%s" % (a, h))
print("LABELS", {k: hex(v) for k, v in labels.items()})
