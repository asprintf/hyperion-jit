*Testcase hjit_twolevel: E3/EB handlers looked up by byte 5 at compile time
#
# The JIT resolves the handler of E3/E6/E7/EB/EC/ED instructions from
# byte 5 when it compiles a block (cpu.c hjit_handler), so it must also
# guard byte 5. Here AG (E3..08) is changed into SG (E3..09) and RLLG
# (EB..1D) into SLLG (EB..0D) by the program itself, half way through
# a loop that runs compiled code.
#
#  200  A72900C8      LGHI  R2,200
#  204  A7390000      LGHI  R3,0
#  208  A7491000      LGHI  R4,X'1000'      -> 1
#  20C  A7590001      LGHI  R5,1
#  210  E33040000008  LOOP AG    R3,0(,R4)  becomes SG at R2 = 100
#  216  EB550001001D       RLLG  R5,R5,1    becomes SLLG
#  21C  A72E0064           CHI   R2,100
#  220  A7740006           BRC   7,SKIP
#  224  92090215           MVI   X'215',X'09'
#  228  920D021B           MVI   X'21B',X'0D'
#  22C  A727FFF2      SKIP BRCTG R2,LOOP
#  230  B2B20900           LPSWE X'900'
#
# AG 101 times, SG 99 times: R3 = 2. R5: rotated 101 times (left 37
# mod 64), then shifted left 99 times: 0.
sysclear
archlvl z
r    1A0=00000001800000000000000000000200
r    200=A72900C8A7390000A7491000A7590001E33040000008EB550001001DA72E0064
r    220=A774000692090215920D021BA727FFF2B2B20900
r    1000=0000000000000001
r    900=00020001800000000000000000000000
runtest 1.0
*Compare
gpr
*Gpr 2 0000000000000000
*Gpr 3 0000000000000002
*Gpr 5 0000000000000000
r 210.10
*Want "patched code" E3304000 0009EB55 0001000D A72E0064
*Done
