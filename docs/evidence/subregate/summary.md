# --substitute time-to-solve deciding pass — summary (wave 47 SUBREGATE)

- Verdict: **KILL** • runs 10/10 • generated 2026-12-11T05:00:43.935551-07:00

- exe: `C:\Users\Carson\Downloads\synsat\build\synsat.exe` • exe git stamp: `1b514e6acdd46321fc28009ee0b42bd5a08b9e15` • repo HEAD: `1b514e6acdd46321fc28009ee0b42bd5a08b9e15` • require_head=True

- manifest (read-only): `C:\Users\Carson\Downloads\synsat\tools\frozen30\manifest.json`

- SYNSAT_SATSUMA (explicit, inert for plain arms): `C:\Users\Carson\Downloads\synsat-bench\bin\satsuma.exe` • SYNSAT_PROGRESS=off


## Pre-registered GO/KILL evaluation

Rule: GO iff complete AND no expected-verdict/model mismatch AND zero solve->timeout flips on controls ('sdp', 'mrpp') AND (clause 1 OR clause 2).

- clause 1 new solve (B solves, A does not): False — instances none

- clause 2 median primary time ratio B/A: 0.9280 (bar <= 0.8) — pairs {'gus': 0.8085, 'factorize': 1.0474} — fired: False

- control flips (solve->timeout on ('sdp', 'mrpp')): none (veto if non-empty)

- primary flips (solve->timeout on ('gus', 'factorize')): none (reported; not a veto)

- all both-solve time ratios B/A: {'gus': 0.8085, 'factorize': 1.0474, 'mrpp': 1.1192} • primary conflict ratios (diagnostic only): {'gus': 0.6825, 'factorize': 1.1236}


## Per-instance (A --inprocess | B --inprocess --substitute)

| key | instance | role | exp | cap | A | B | time B/A | flags/notes |
|---|---|---|---|---|---|---|---|---|
| gus | `gus-md5-08` | primary | UNSAT | 120 | UNSAT 79.605s conf=29953 subst=0 elim=44025 | UNSAT 64.359s conf=20442 subst=5520 elim=38580 | 0.8085 | — |
| factorize | `factorize-1022117` | primary | UNSAT | 120 | UNSAT 33.257s conf=601624 subst=0 elim=1740 | UNSAT 34.834s conf=675960 subst=143 elim=1634 | 1.0474 | — |
| sdp | `SDP_106_15_2616` | control | SAT | 120 | UNKNOWN 120.386s conf=218427 subst=0 elim=35834 | UNKNOWN 120.053s conf=457345 subst=0 elim=36375 | — | sha256 != manifest (recorded WARN; see README provenance); sha256 differs from manifest decompressed sha (known encoding difference for SDP/schooltt; see README); armB substituted_variables=0 - substitute inert on this trajectory (cf. FLAG-ABL: 0 on SDP); sha256 differs from manifest decompressed sha (known encoding difference for SDP/schooltt; see README) |
| mrpp | `mrpp_8x8_20_14` | control | SAT | 30 | SAT 25.831s conf=764963 subst=0 elim=6145 | SAT 28.911s conf=838963 subst=227 elim=5993 | 1.1192 | — |
| schooltt | `schooltt-5-7-11` | secondary | SAT | 120 | UNKNOWN 120.078s conf=252672 subst=0 elim=7959 | UNKNOWN 120.202s conf=205697 subst=71 elim=7961 | — | sha256 != manifest (recorded WARN; see README provenance); sha256 differs from manifest decompressed sha (known encoding difference for SDP/schooltt; see README); sha256 differs from manifest decompressed sha (known encoding difference for SDP/schooltt; see README) |

## Instance provenance (bytes actually run)

| key | path | sha256[:16] | manifest sha match | header vars/clauses |
|---|---|---|---|---|
| gus | `C:\Users\Carson\AppData\Local\Temp\opencode\bench\instances\0aea4286a11d91ee8fa356d5db046373-gus-md5-08.cnf` | `a71e882a9608b974` | True | 69397/226300 |
| factorize | `C:\Users\Carson\AppData\Local\Temp\opencode\bench\instances\factorize-1022117.cnf` | `5938907fdbabbb91` | True | 2520/8297 |
| sdp | `C:\Users\Carson\AppData\Local\Temp\opencode\bench\instances\SDP_106_15_2616.cnf` | `84363bc35ad5f153` | False | 52675/78594 |
| mrpp | `C:\Users\Carson\AppData\Local\Temp\opencode\bench\instances\09637d3bd641b4d733666a862e8918ea-mrpp_8x8_20_14.cnf` | `f10b86d44b3f37c4` | True | 12662/102387 |
| schooltt | `C:\Users\Carson\AppData\Local\Temp\opencode\failure1\schooltt-5-7-11.cnf` | `6e13632c0797e593` | False | 70581/1424854 |

Notes: single trajectory per arm, fixed A->B order per instance, sequential plain search (not competitive). Wall times are contention-sensitive; conflicts-to-solve is the diagnostic column. WSL-resident kissat is invisible to the tasklist contention guard. See README.md.

