# Synthesis replay bundle: PARITY4 (optimum 9, above its starting bound 8)

One small four-input synthesis instance whose minimum AIG size is one gate
**above** its starting (already proved) lower bound, replayed end-to-end with
independently checked certificates. The `test_synthesis_bundle_bound` /
`_k9` / `_k8` CTests (`tests/synthesis_bundle.cmake`) run exactly the
commands below from a clean working directory and add the two negative
controls; everything here can also be replayed by hand.

## Instance

File: `parity4.table` (the `--table-file` format: `row value` pairs, row
bits are the inputs, input *i* is bit *i* of the row).

- `n = 4`, function = XOR of all four inputs (PARITY4), full care mask.
- Hex truth table: `0x6996` = 27030 (bit *r* is the value at row *r*);
  equivalent CLI spelling: `--n 4 --tt 6996`.
- Rows: `0,1,1,0, 1,0,0,1, 1,0,0,1, 0,1,1,0`.

## What is proved, and where the numbers come from

AIG model (as emitted by `synsat_synth`): gate = `[truth_table, fanin0,
fanin1]` over node numbers (inputs are nodes 0..3, gate *i* (0-based) drives
node `4+i`); `truth_table` bit `a | (b<<1)` is the output for fanin values
`a, b` (so 8 = AND, 2 = `a & ~b`, 4 = `~a & b`, 14 = OR; input/output
negations are free). The result JSON adds `"out":[node, inverted]`.

| claim | value | provenance (in-repo, no archived bounds) |
| --- | --- | --- |
| starting lower bound | **8** | `synsat_synth --bound-only` (no `--trust-archived-bounds`) reports `lower_bound 8`. The same 8 is certified by a `SYNSAT-AIG-BOUND-1` math certificate (root `fanout` rule over parity-3 `small 6` cofactors) checked by the standalone `math_certificate` binary; `tests/test_math_certificate.cpp` asserts this generated bound is 8 for `0x6996`, and that the `small4` enumeration rule proves 5 but not 6. `synthesis/enumerated_bounds4.hpp` (exhaustive through six gates; 7 means ≥7) also lower-bounds this function by 7. |
| upper bound | **9** | A 9-gate recipe for tt 27030 is already in `synthesis/supplemental_witnesses.hpp`. The bundle re-derives a witness itself (step 3 below) and the test evaluates its gates against the truth table row by row. |
| optimum | **9 = 8 + 1** | SAT at k=9 (checked witness, step 3) **and** proof-checked UNSAT at k=8 = optimum−1 (step 4): the k=8 LRUP proof is checked inside the CLI (`--check-proofs`, `"proof_checked":true`) and again, independently, by the standalone `lrup_check` binary (step 5). No `--trust-archived-bounds` anywhere; `--bound-only` reports `"archived_bounds_enabled":false`. |

So the optimum (9) sits strictly above the starting bound (8): the cheap
bounds do **not** close this instance; closing it needs the budget-8
refutation plus the budget-9 witness.

## Encoding identity (pinned)

Both searches use single-worker, non-CEGAR encoding so the CNF is structural
and reproducible: `--no-cegar --cubes 0 --seed 0` (all other options at the
build's defaults). Pinned identities, asserted by the test:

- k=9: `variables 1205`, `clauses 29398`.
- k=8: `variables 995`, `clauses 21559`, CNF SHA-256
  `3d1aa3273f478a783422b516a474978d7716bf95545a54d1a1b62769593119cc`
  (LF bytes; `write_cnf` opens binary mode so the hash is platform-identical)
  (file `unsat8.k8.cnf` written by `--lrup-prefix`).

If an upstream encoding change alters these, the test fails loudly; update
the pins only after verifying the new encoding is the intended one.

## Manual replay

Configure/build first (`build.ps1` or CMake+Ninja, Release). Then, from any
clean working directory (PowerShell, Windows):

```powershell
$Build    = "C:\path\to\build"                     # contains synsat_synth.exe etc.
$Instance = "C:\path\to\src\examples\synthesis_bundle\parity4.table"
$Synth    = "$Build\synsat_synth.exe"
$LrupCheck = "$Build\lrup_check.exe"
$MathCheck = "$Build\math_certificate.exe"
$Work = New-Item -ItemType Directory -Force "$env:TEMP\synthesis-bundle-replay"
Set-Location $Work

# 1. Starting bound (no trust in archived bounds):
& $Synth --n 4 --table-file $Instance --bound-only
#    expect: {"lower_bound":8,...,"archived_bounds_enabled":false}

# 2. Same bound as an independently checked math certificate:
& $Synth --n 4 --table-file $Instance --bound-only --math-certificate "$Work\parity4.mathcert"
& $MathCheck "$Work\parity4.mathcert"
#    expect: {"verified":true,...,"truth":"6996","care":"ffff","lower_bound":8}

# 3. Optimum witness at k=9 (evaluate "gates"/"out" against the table;
#    --aiger-out also writes the same witness as ASCII AIGER, see below):
& $Synth --n 4 --table-file $Instance --start 9 --max 9 --no-cegar --cubes 0 --seed 0 `
    --aiger-out "$Work\parity4.aag"
#    expect final line: {"final":"SAT","steps":9,...,"aiger_out":"...parity4.aag"}

# 4. Optimum-1 refutation at k=8, LRUP proof written and checked in-CLI:
& $Synth --n 4 --table-file $Instance --start 8 --max 8 --no-cegar --cubes 0 --seed 0 `
    --lrup-prefix "$Work\unsat8" --check-proofs
#    expect: "status":"UNSAT", ... "proof_checked":true, "proof_cnf":...k8.cnf,
#            "proof_lrat":...k8.lrat, then {"final":"UNSAT_WITHIN_RANGE",...}

# 5. Independent re-check of the k=8 proof:
& $LrupCheck "$Work\unsat8.k8.cnf" "$Work\unsat8.k8.lrat"
#    expect: {"ok":true,"refuted":true,"clauses":21559,...}  (exit code 0)
```

POSIX shells: same commands with `$SYNTH`/`$LRUP_CHECK`/`$MATH_CHECK` set to
`build/synsat_synth` etc. (no `.exe`, no backtick continuation).

Runtime on the reference Windows/MSVC build: step 3 ≈ 7 s, step 4 ≈ 4 s
(including the in-CLI check), step 5 ≈ 1.5 s; the full CTest (all steps plus
negative controls) is well under the 60 s budget.

## AIGER export (.aag)

Step 3's `--aiger-out "$Work\parity4.aag"` writes the k=9 witness as an
ASCII AIGER circuit alongside the JSON. Mapping: synsat input *i* (node *i*)
is AAG variable *i+1* (symbol `in<i>`, literal `2*(i+1)`), so the inputs are
the literals `2 4 6 8`; internal gate *j* becomes AND variable(s) starting at
variable 5 in gate order, with fanin negations carried in the odd/even
literals; the single output (symbol `out`) is the `"out":[node,inverted]`
literal. For the pinned witness the file starts `aag 13 4 0 1 9` (9 ANDs, no
latches). Constants use AAG literals `0` (false) / `1` (true); an XOR/XNOR
gate (truth tables 6/9) expands to three ANDs, and copy/constant gates emit
no AND. `--aiger-out` writes a file only when a witness is found (SAT /
construct-only); UNSAT, UNKNOWN and `--bound-only` runs create no file, and
the multi-output mode does not accept the flag.

Replay by hand (PowerShell; regenerate first if step 3 was not just run):

```powershell
& $Synth --n 4 --table-file $Instance --start 9 --max 9 --no-cegar --cubes 0 --seed 0 `
    --aiger-out "$Work\parity4.aag"
Get-Content "$Work\parity4.aag" -TotalCount 8   # expect: aag 13 4 0 1 9, then 2,4,6,8,...
# Feed $Work\parity4.aag to any .aag reader (inputs in0..in3, output out), or
# evaluate it against PARITY4 with only Python's standard library:
@'
import pathlib, sys
lines = [l.strip() for l in pathlib.Path(sys.argv[1]).read_text().splitlines() if l.strip()]
M, I, L, O, A = (int(x) for x in lines[0].split()[1:6])
ins, out = [int(x) for x in lines[1:1+I]], int(lines[1+I])
ands = [tuple(map(int, l.split())) for l in lines[2+I:2+I+A]]
want = [0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0]
def lit(v, x): return v[x//2] if x % 2 == 0 else 1 - v[x//2]
assert (I, L, O) == (4, 0, 1), lines[0]
rows = []
for r in range(16):
    v = {0: 0}
    for i, l in enumerate(ins): v[l//2] = (r >> i) & 1
    for lhs, a, b in ands: v[lhs//2] = lit(v, a) & lit(v, b)
    rows.append(lit(v, out))
print("parity4.aag matches PARITY4" if rows == want else f"MISMATCH {rows}")
'@ | python - "$Work\parity4.aag"
#    expect: parity4.aag matches PARITY4
```

The CTest does the same check automatically: `tests/synthesis_bundle.cmake`
parses the emitted `.aag` with its own evaluator and compares all 16 rows,
and `tests/test_aiger_export.cpp` unit-tests the writer (every two-input
truth table, constants, inverted outputs, malformed gates) with a separate
parser. Any pre-existing file at the `--aiger-out` path is overwritten only
on a witness-producing run.

## Negative controls (automatic in the CTest)

- **Tampered witness rejected:** the test evaluates the k=9 gates against all
  16 truth-table rows, then flips one truth-table bit of a witness gate
  (the first flip, in gate order, that changes the computed function) and
  requires the evaluator to report a mismatch.
- **Tampered AAG rejected:** the test likewise flips the low bit of one AND
  right-hand literal in the emitted `.aag` (first flip, in file order, that
  changes the function) and requires its independent AAG evaluator to
  report a mismatch against PARITY4.
- **Tampered proof rejected:** the test flips the first byte of
  `unsat8.k8.lrat` (first digit of the first lemma ID, `2`→`9`) and requires
  `lrup_check` to reject it (`"ok":false`, non-zero exit; on the reference
  build: "addition IDs must increase"). Manually, with Python available:
  `python -c "import pathlib; p=pathlib.Path('unsat8.k8.lrat'); b=bytearray(p.read_bytes()); b[0]=ord('9'); pathlib.Path('corrupt.lrat').write_bytes(b)"`
  then `lrup_check unsat8.k8.cnf corrupt.lrat` must fail.

## Scope / limits

This bundle proves minimality for this one instance only. It does not use
`--trust-archived-bounds`, cube-split packages, or the historical archived
bound table; the k=8 refutation is a single-solver LRUP proof over the
pinned CNF. Search-trajectory details (conflicts, seconds in the JSON) are
**not** pinned; only the encoding identity, the verdicts, the witness
semantics and the proof check are.
