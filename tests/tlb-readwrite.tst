* TLB: a read (or MVC-style check) fill may also allow later stores through the entry when the
* page's change bit is already on (dat.c). That must never let a store skip a key update or a
* protection check. Expected values follow the Principles of Operation, not Hercules. Every
* loop runs 100 times so the experimental JIT compiles it (HERCULES_JIT_HOT=2) and runs it.

*Testcase tlb-readwrite store after SSKE turned the change bit off sets it again
mainsize    1
numcpu      1
archlvl     ESA/390
sysclear

r 0=0008000080000200                        # Restart new PSW (EC mode, 31-bit)
r 68=000A00008000DEAD                       # Program new PSW: disabled wait

* DAT: segment table 10000 (64 segments), segment 0 -> page table 11000 (16 entries, identity).
r 10000=00011000
r 11000=0000000000001000000020000000300000004000000050000000600000007000
r 11020=00008000000090000000A0000000B0000000C0000000D0000000E0000000F000
r 1E8=00B000E0                              # CR0: ESA/390 translation format (1M segments, 4K pages)
r 1EC=00010000                              # CR1 = segment table designation
r 1F8=0488000080000300                       # PSW: DAT on, key 8, EC, 31-bit, IA 300
r 200=B70101E8              # LCTL 0,1,1E8
r 204=820001F8              # LPSW  1F8        (DAT on from here)
r 3F8=000A000080000000      # disabled wait PSW (normal end)
r 400=CAFEBABE
r 4000=12345678
r 300=A7584000              # LHI   5,x'4000'
r 304=A7680086              # LHI   6,x'86'       key 8, R=1, C=1
r 308=B22B0065              # SSKE  6,5
r 30C=A7F80064              # LHI   15,100
r 310=58305000              # L     3,0(0,5)      read fill (C on: may allow stores)
r 314=A7F6FFFE              # BRCT  15,x'310'
r 318=A7680084              # LHI   6,x'84'       key 8, R=1, C=0 (must purge the entry)
r 31C=B22B0065              # SSKE  6,5
r 320=A7F80064              # LHI   15,100
r 324=58305000              # L     3,0(0,5)      read fill again, C off: stores must not hit
r 328=A7F6FFFE              # BRCT  15,x'324'
r 32C=58900400              # L     9,x'400'
r 330=A7F80064              # LHI   15,100
r 334=50905000              # ST    9,0(0,5)      sets C
r 338=A7F6FFFE              # BRCT  15,x'334'
r 33C=A7780000              # LHI   7,0
r 340=B2290075              # ISKE  7,5
r 344=820003F8              # LPSW  3F8
runtest .5

*Compare
gpr
*Gpr 3 12345678
*Gpr 7 00000086
*Gpr 15 00000000
r 4000.4
*Want CAFEBABE
*Done

*Testcase tlb-readwrite key-8 store to a key-0 page after key-8 reads
mainsize    1
numcpu      1
archlvl     ESA/390
sysclear

r 0=0008000080000200                        # Restart new PSW (EC mode, 31-bit)
r 68=000A00008000DEAD                       # Program new PSW: disabled wait

* DAT: segment table 10000 (64 segments), segment 0 -> page table 11000 (16 entries, identity).
r 10000=00011000
r 11000=0000000000001000000020000000300000004000000050000000600000007000
r 11020=00008000000090000000A0000000B0000000C0000000D0000000E0000000F000
r 1E8=00B000E0                              # CR0: ESA/390 translation format (1M segments, 4K pages)
r 1EC=00010000                              # CR1 = segment table designation
r 1F8=0488000080000300                       # PSW: DAT on, key 8, EC, 31-bit, IA 300
r 200=B70101E8              # LCTL 0,1,1E8
r 204=820001F8              # LPSW  1F8        (DAT on from here)
r 3F8=000A000080000000      # disabled wait PSW (normal end)
r 4000=12345678
r 300=A7584000              # LHI   5,x'4000'
r 304=A7680006              # LHI   6,x'06'       key 0, F=0, R=1, C=1
r 308=B22B0065              # SSKE  6,5
r 30C=A7F80064              # LHI   15,100
r 310=58305000              # L     3,0(0,5)      key 8 reads a key-0 page: allowed
r 314=A7F6FFFE              # BRCT  15,x'310'
r 318=A798FFFF              # LHI   9,-1
r 31C=50905000              # ST    9,0(0,5)      protection exception
r 320=820003F8              # LPSW  (not reached)
*Program 4
runtest .5

*Compare
gpr
*Gpr 3 12345678
*Gpr 15 00000000
r 4000.4
*Want 12345678
*Done

*Testcase tlb-readwrite store to a page-protected page after reads
mainsize    1
numcpu      1
archlvl     ESA/390
sysclear

r 0=0008000080000200                        # Restart new PSW (EC mode, 31-bit)
r 68=000A00008000DEAD                       # Program new PSW: disabled wait

* DAT: segment table 10000 (64 segments), segment 0 -> page table 11000 (16 entries, identity).
r 10000=00011000
r 11000=0000000000001000000020000000300000004000000050000000600000007000
r 11020=00008000000090000000A0000000B0000000C0000000D0000000E0000000F000
r 1E8=00B000E0                              # CR0: ESA/390 translation format (1M segments, 4K pages)
r 1EC=00010000                              # CR1 = segment table designation
r 1F8=0488000080000300                       # PSW: DAT on, key 8, EC, 31-bit, IA 300
r 200=B70101E8              # LCTL 0,1,1E8
r 204=820001F8              # LPSW  1F8        (DAT on from here)
r 3F8=000A000080000000      # disabled wait PSW (normal end)
r 11014=00005200                            # page 5000: page-protection bit on
r 5000=12345678
r 300=A7585000              # LHI   5,x'5000'
r 304=A7680086              # LHI   6,x'86'       key 8, R=1, C=1
r 308=B22B0065              # SSKE  6,5
r 30C=A7F80064              # LHI   15,100
r 310=58305000              # L     3,0(0,5)      read: allowed
r 314=A7F6FFFE              # BRCT  15,x'310'
r 318=A798FFFF              # LHI   9,-1
r 31C=50905000              # ST    9,0(0,5)      protection exception
r 320=820003F8              # LPSW  (not reached)
*Program 4
runtest .5

*Compare
gpr
*Gpr 3 12345678
*Gpr 15 00000000
r 5000.4
*Want 12345678
*Done

*Testcase tlb-readwrite low-address protection after reads, then a store above 512 still works
mainsize    1
numcpu      1
archlvl     ESA/390
sysclear

r 0=0008000080000200                        # Restart new PSW (EC mode, 31-bit)
r 68=000A00008000DEAD                       # Program new PSW: disabled wait

* DAT: segment table 10000 (64 segments), segment 0 -> page table 11000 (16 entries, identity).
r 10000=00011000
r 11000=0000000000001000000020000000300000004000000050000000600000007000
r 11020=00008000000090000000A0000000B0000000C0000000D0000000E0000000F000
r 1E8=10B000E0                              # CR0: low-address protection on, ESA/390 translation format
r 1EC=00010000                              # CR1 = segment table designation
r 1F8=0408000080000300                       # PSW: DAT on, key 0, EC, 31-bit, IA 300
r 200=B70101E8              # LCTL 0,1,1E8
r 204=820001F8              # LPSW  1F8        (DAT on from here)
r 3F8=000A000080000000      # disabled wait PSW (normal end)
r 100=12345678
r 800=11111111
r 300=A7580800              # LHI   5,x'800'
r 304=A7F80064              # LHI   15,100
r 308=58305000              # L     3,0(0,5)      read page 0
r 30C=A7F6FFFE              # BRCT  15,x'308'
r 310=A798FFFF              # LHI   9,-1
r 314=A7F80064              # LHI   15,100
r 318=50905000              # ST    9,0(0,5)      x'800' is not low-address protected
r 31C=A7F6FFFE              # BRCT  15,x'318'
r 320=A7F80064              # LHI   15,100
r 324=58400100              # L     4,x'100'      read a protected location
r 328=A7F6FFFE              # BRCT  15,x'324'
r 32C=50900100              # ST    9,x'100'      protection exception (key 0 too)
r 330=820003F8              # LPSW  (not reached)
*Program 4
runtest .5

*Compare
gpr
*Gpr 3 11111111
*Gpr 4 12345678
*Gpr 15 00000000
r 800.4
*Want FFFFFFFF
r 100.4
*Want 12345678
*Done

