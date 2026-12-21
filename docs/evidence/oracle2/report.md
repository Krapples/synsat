# Provenance investigation — 2 frozen30 self-oracle cells

- Repo: `C:\Users\Carson\Downloads\synsat`, HEAD `af3b9d2`
- Date: 2026-12-11
- Mode: **read-only**. No builds, no solver runs. Only local Python
  (`lzma`) parsing of the two `.cnf.xz` files, set-equality checks against
  explicitly predicted clause sets, graph extraction, and a pure-Python
  clique verification / branch-and-bound. No repo files were modified.
- Prior solver context (not used as evidence here): the earlier oracle
  attempt (`%LOCALAPPDATA%\Temp\opencode\oracle\report.md`, 2026-12-11) ran
  Kissat and synsat variants at 300 s caps; every attempt timed out for both
  instances, hence "UNRESOLVED" there. The structural proofs below are
  solver-independent and supersede that status.

## Executive verdicts

| Cell | File | Verdict from this investigation | Basis |
|---|---|---|---|
| `rphp_p25_r25` | `e430acf720b63044e5c825a00a76b0eb-rphp_p25_r25.cnf.xz` | **SETTLED-UNSAT-by-construction** | Clause set is *exactly* (set equality, 0 missing / 0 extra) a chained/relativized pigeonhole construction; elementary counting contradiction (§1). |
| `adv_gc_n50_k14_UNSAT_s42` | `117b99ffa16d21cb4ccb1c66829b0c7e-adv_gc_n50_k14_UNSAT_s42.sanitized.cnf.xz` | **SETTLED-UNSAT-by-construction** | CNF is a direct graph-colouring encoding; the underlying graph contains a 15-clique (`k+1` for `k=14`), verified pair-by-pair in the parsed CNF (§2). |

**Scoring recommendation:** both cells can return to the scored set. The
reason they were excluded from zero-mismatch claims — unresolved self-oracle
status (`tools/frozen30/manifest.json` binary note and per-instance
`expected_verdict_provenance` fields) — no longer applies. This is a
recommendation only; no manifest edits were made in this read-only task.

Confidence: **HIGH for both UNSAT verdicts** (exact structural certificates
checked from the parsed CNF bytes, whose SHA-256 matches the manifest).
Confidence is lower only for statements about the *original generator code*,
because no generator for either family exists in the repo (see searches in
§3): the settled argument is the identifiable-by-construction subformula
inside the CNF itself, not a citation of generator source lines.

---

## 1. `rphp_p25_r25` — SETTLED-UNSAT-by-construction

### 1.1 Manifest provenance record (current state)

`tools/frozen30/manifest.json`, instance `e430acf7…-rphp_p25_r25.cnf.xz`:

- `family_tag: symmetry_php`, `nvars: 1250`, `nclauses: 15375`
- `expected_verdict: UNSAT`
- `expected_source: "satcomp/results.csv synsat-symmetry UNSAT 0.122s
  (unverified --symmetry mode); kissat no verdict"`
- `kissat_ref_s: null` (`kissat TIMEOUT@30.008`, prescreen `@60.006`)
- `notes`: confidence MEDIUM, rests on prior unverified symmetry-mode UNSAT.
- `expected_verdict_provenance: "self-oracle (synsat unverified/label);
  independent recheck UNRESOLVED 2026-12-11 (oracle/) — excluded from
  zero-mismatch claims"`

`tools/frozen30/README.md:44-50` records the same basis and contrasts this
cell with `php_sudoku_p20_h19`, whose UNSAT was already proven in-session by
an embedded full PHP(20,19) subformula. No such subformula argument had
previously been made for `rphp_p25_r25`.

### 1.2 It is not plain PHP(26,25) or PHP(25,25) — but a relativized variant

Parsed header: `p cnf 1250 15375`. Clause-length distribution:
2-literal ×8125, 4-literal ×7200, 25-literal ×50.

Reference cardinalities for plain direct PHP:

| Formula | Vars | Clauses |
|---|---:|---:|
| PHP(26,25) (26 pigeons, 25 holes) | 650 | 26 + 25·C(26,2) = 8151 |
| PHP(25,25) | 625 | 25 + 25·C(25,2) = 7525 |
| PHP(50,25) | 1250 | 50 + 25·C(50,2) = 30675 |
| **This instance** | **1250** | **15375** |

So the "1250 vars" superficially matches a 50×25 grid, but the clause counts
and shapes (in particular 7200 four-literal clauses) rule out any plain
direct PHP. Externally, "RPHP" is the **relativized pigeonhole principle**:
"k pigeons … can fly into k−1 holes via n 'resting places,' where n is the
parameter used to scale the formulas" (Elffers et al., IJCAI 2018,
https://www.ijcai.org/proceedings/2018/0181.pdf). That naming identification
is external context only (confidence: medium-high that the filename uses
this family name); the proof in §1.4 does not depend on it — it is derived
from the exact clause set.

### 1.3 Exact structural decoding (verified set equality)

Define three disjoint variable blocks (0-based indices `p,h,i,k`):

- Core pigeon/hole variables `x(p,h) = 25p + h + 1` for `p,h ∈ 0..24`
  (vars 1–625): 25 pigeons, 25 holes.
- Resting-place variables `y(i,k) = 626 + 24i + k` for `i ∈ 0..24`,
  `k ∈ 0..23` (vars 626–1225): 25 groups × 24 slots.
- Hole-indicator variables `s(h) = 1226 + h` for `h ∈ 0..24`
  (vars 1226–1250).

The CNF clause set is **exactly** the disjoint union of:

| Block | Clauses | Count |
|---|---|---:|
| A: per pigeon, `⋁_h x(p,h)` | each pigeon in ≥1 hole | 25 |
| B-core: per hole `h`, `p<q`: `(¬x(p,h) ∨ ¬x(q,h))` | each hole ≤1 pigeon | 25·C(25,2) = 7500 |
| B-mixed: per `(p,h)`: `(¬x(p,h) ∨ s(h))` | hole occupied ⇒ `s(h)` | 625 |
| C: per group `i`: `(¬s(i) ∨ ⋁_{k=0..23} y(i,k))` | `s(i)` ⇒ group `i` uses a slot | 25 |
| D: per `i<j`, `k`: `(¬s(i) ∨ ¬s(j) ∨ ¬y(i,k) ∨ ¬y(j,k))` | two groups cannot share slot `k` (when both `s` true) | C(25,2)·24 = 7200 |
| **Total** | | **15375** |

Verification (Python `lzma` parse): predicted set = 15375 clauses, actual
distinct clause set = 15375, **missing = 0, extra = 0** (exact equality as
sets of frozensets). Decompressed SHA-256
`773833d592a65a8a22b254cc8c8ed98f641736705bc2018e0a7e6f8a072048de` matches
the manifest.

File order corroborates the blocks: 25 positive width-25 clauses
(pigeons 0–24), then 8125 binaries (7500 B-core + 625 B-mixed), then 25
mixed-sign width-25 clauses (Block C), then 7200 all-negative width-4
clauses (Block D). The file is not shuffled/sanitized (no `.sanitized`
suffix), so these block boundaries are visible directly.

### 1.4 UNSAT proof (counting, solver-independent)

1. Let `I = {(p,h) : x(p,h) true}`. Block A gives ≥1 element of `I` per
   pigeon, so `|I| ≥ 25`. Block B-core gives ≤1 element of `I` per hole, so
   `|I| ≤ 25`. Hence `|I| = 25` and **every hole `h` is occupied** by
   exactly one pigeon. (Core alone is the boundary case PHP(25,25): its
   satisfying assignments are exactly the permutation matrices.)
2. By Block B-mixed (`x(p,h) → s(h)`), every `s(h)` is therefore **true**.
3. By Block C, for each of the 25 groups `i` (with `s(i)` true), at least
   one `y(i,k)`, `k ∈ 0..23`, is true. Choose one such slot `k_i` per group.
4. By Block D (with all `s` true), no two groups can choose the same slot:
   `y(i,k) ∧ y(j,k)` is forbidden for every `i≠j` and `k`.
5. So `i ↦ k_i` would be an injection from 25 groups into 24 slots —
   impossible (pigeonhole). Contradiction. ∎

This is PHP(25,24) in the second layer, forced by the boundary-counting
argument in the first layer. **Verdict: SETTLED-UNSAT-by-construction.**

---

## 2. `adv_gc_n50_k14_UNSAT_s42` — SETTLED-UNSAT-by-construction

### 2.1 Manifest provenance record (current state)

`tools/frozen30/manifest.json`, instance `117b99ff…-adv_gc_n50_k14_UNSAT_s42.sanitized.cnf.xz`:

- `family_tag: crafted_graph`, `nvars: 1350`, `nclauses: 15166`
- `expected_verdict: UNSAT`
- `expected_source: "Filename label adv_gc_n50_k14_UNSAT_s42 (UNSAT by
  construction, same labeling as kissat-verified adv_gc siblings); no
  kissat verdict"`
- `kissat_ref_s: null` (`satcomp3/prescreen.csv kissat TIMEOUT@20.004`)
- `notes`: substitute crafted pick; confidence MEDIUM (filename label);
  both synsat configs TIMEOUT@30 in the baseline measurement.
- `expected_verdict_provenance`: same self-oracle / UNRESOLVED wording as §1.1.

Kissat-verified siblings in the same manifest (all `crafted_graph`, all
`_UNSAT_s42`):

| Instance | Kissat verdict (manifest) | Vars / clauses |
|---|---|---:|
| `adv_gc_n100_k10_UNSAT_s42` | UNSAT 0.459 s (satcomp5/prescreen) | 1900 / 14440 |
| `adv_gc_n200_k12_UNSAT_s42` | UNSAT 15.196 s (satcomp2/prescreen); `hard_target` | 4600 / 43812 |
| `adv_gc_n300_k10_UNSAT_s42` | UNSAT 2.452 s (satcomp3/prescreen) | 5700 / 42890 |

`tools/frozen30/README.md:39-43` records the n50_k14 basis as the shared
`_UNSAT_s42` construction label with these siblings. `tools/frozen30/
manifest.json` top-level `hard_targets` lists `adv_gc_n200_k12_UNSAT_s42`
(not the n50 cell).

### 2.2 Encoding identification from the parsed CNF

Header `p cnf 1350 15166`; lengths: 14-literal ×50, 2-literal ×15116.
Parameters decode as `n=50` vertices, `k=14` colours:
vars `= n·(2k−1) = 50·27 = 1350` (same formula checks for all siblings:
100·19=1900, 200·23=4600, 300·19=5700).

Components (all verified programmatically):

1. **Primary colour variables** `x(v,c) = 14v + c + 1`, `v∈0..49`,
   `c∈0..13` (vars 1–700). The 50 width-14 clauses are exactly the
   sequential blocks `(x(v,0) ∨ … ∨ x(v,13))`: every vertex gets ≥1 colour.
2. **Edge clauses (primary–primary binaries).** 13216 clauses
   `(¬x(u,c) ∨ ¬x(v,c))`. Decoded: 0 same-vertex pairs, 0 different-colour
   pairs; exactly **944 distinct vertex pairs (edges)**, each occurring for
   **all 14 colours** (per-edge count distribution `{14: 944}`). So the
   underlying graph `G` has `n=50` vertices and `E=944` edges
   (density 944/1225 = 0.7706; degrees 31–47, mean 37.76).
3. **Auxiliary variables** 701–1350 (650 = `n·(k−1)`): 1900 binary clauses
   (650 × `(¬P∨¬A)`, 650 × `(¬P∨A)`, 600 × `(¬A∨A)`), forming 50 chains of
   13 auxiliaries. These are exactly the Sinz sequential-counter
   at-most-one encoding over each vertex's 14 colour variables — verified
   exact per vertex under the per-vertex colour ordering actually used in
   the file (the chains run over a permuted colour order per vertex, a
   sanitization artefact; the order is irrelevant to the verdict). The
   auxiliary encoding is in any case unnecessary for the UNSAT proof,
   which uses only components 1–2.

Total: 50 + 13216 + 1900 = 15166. ✓ Decompressed SHA-256
`5f931681f7391ed2aa51d277d0b51856c28a1b5ba5a32ddeceeef99ca0142bf5` matches
the manifest.

### 2.3 The graph contains a 15-clique — UNSAT by construction

`G` contains a clique of size **15 = k+1**. One such clique (0-based vertex
ids), with all C(15,2)=105 pairs verified present as edge clauses in the
parsed CNF:

```
[1, 2, 5, 6, 7, 8, 14, 17, 24, 27, 37, 39, 40, 46, 47]
```

An exact bitset branch-and-bound maximum-clique computation on `G`
(104,709 search nodes) returned maximum clique size exactly 15, so this
witness is a maximum clique — consistent with a generator that plants a
`(k+1)`-clique and adds further edges. (Maximality is not needed for the
proof; existence of the 15-clique suffices.)

**Proof.** Suppose the CNF is satisfiable. For each clique vertex `v`, the
width-14 clause gives at least one true colour variable `x(v,c_v)`; choose
one per vertex. For any two clique vertices `u≠v` and any colour `c`, the
edge clause `(¬x(u,c) ∨ ¬x(v,c))` forbids both being true, so the chosen
colours `c_v` are pairwise distinct. That is an injection from 15 clique
vertices into 14 colours — impossible. Hence the CNF (indeed already its
wide+edge subformula restricted to these vertices: 15 wide clauses +
105·14 = 1470 edge binaries) is UNSAT. ∎

This also resolves the "planted-colouring" worry: a planted proper
14-colouring would have to colour this 15-clique with distinct colours,
which is impossible — so no SAT-planting interpretation is compatible with
this CNF. **Verdict: SETTLED-UNSAT-by-construction.**

### 2.4 Sibling cross-check (same structural signature)

Extracting `G` from each sibling the same way, and finding a `(k+1)`-clique
by randomized greedy search (seed 42; each presented clique verified
pair-by-pair against the extracted edge set):

| Instance | n | k | E (edges) | Density | (k+1)-clique found (0-based) | Kissat (manifest) |
|---|---:|---:|---:|---:|---|---|
| `adv_gc_n50_k14` | 50 | 14 | 944 | 0.771 | size 15: `[1,2,5,6,7,8,14,17,24,27,37,39,40,46,47]` | timeout (no verdict) |
| `adv_gc_n100_k10` | 100 | 10 | 1174 | 0.237 | size 11: `[3,13,14,17,28,31,35,69,81,86,94]` | UNSAT 0.459 s |
| `adv_gc_n200_k12` | 200 | 12 | 3101 | 0.156 | size 13: `[6,22,26,28,35,57,62,70,139,163,173,188,189]` | UNSAT 15.196 s |
| `adv_gc_n300_k10` | 300 | 10 | 3479 | 0.078 | size 11: `[12,16,44,52,57,71,114,125,140,216,279]` | UNSAT 2.452 s |

Every sibling — including all Kissat-verified ones — carries a
`(k+1)`-clique in its parsed graph, exactly as the n50 cell does. Inference
(confidence: medium — no generator code was found, §3): the `adv_gc`
generator plants a `(k+1)`-clique and adds additional edges (density
decreasing in `n`), which guarantees UNSAT regardless of the added edges,
and the filename `_UNSAT_s42` label reflects that construction. The verdict
for the n50 cell does not rely on this inference: it rests on the clique
exhibited in its own CNF.

---

## 3. Generator / provenance searches performed (negative results)

No generator code for either family exists in the searched locations:

- **Tracked repo files** (`git grep -i` over HEAD `af3b9d2` for `rphp`,
  `adv_gc`, pigeonhole/PHP, graph-colouring terms): hits are only
  - `tools/frozen30/manifest.json` + `README.md` (records quoted in §1–2),
  - `tools/satcomp_bench.py:274` (`rphp`/`php_` filename classification),
    `:284` (`adv_gc` → `crafted/graph` classification), `:301-303`
    (sample-16 filename list),
  - `tools/satcomp_bench.py:828-851` `generate_sentinel_cnf()` — a
    deterministic PHP(10,9) generator for the contention sentinel; it is
    *not* the `rphp_p25_r25` generator (different size/formula, in-repo
    purpose only),
  - `attic/gpu/ablation_cases.csv` lines for `adv_gc_n100_k12`,
    `adv_gc_n100_k11`, `adv_gc_n200_k12` (expected UNSAT labels, no generator),
  - `docs/EVIDENCE.md:168` and evidence reports recording the cells as
    UNRESOLVED self-oracles.
- **`tools/fetch_corpus.py`**: verified in full — it only verifies
  decompressed SHA-256 against the manifest and copies missing files
  byte-for-byte from a local corpus dir (default `F:\SATSolver`). It
  contains no generation logic and no provenance beyond the manifest.
- **`research/`** (gitignored, present): `frobenius/gen/` generators cover
  unrelated families (SHA-256, factor, miter, MQ, SPN, Tseitin, XOR, SAT3);
  `opengoat/` is Lean clique-lemma material unrelated to `adv_gc`. A text
  search for `adv_gc`/`rphp` over research (excluding vendored solver
  trees) found a single incidental mention
  (`research/frobenius/theory/H5_xor_tseitin.md:111`, BVA preprocessing
  remark). No `rphp`/`adv_gc` generator.
- **Original corpus `F:\SATSolver`** (read-only filename scan): a flat
  collection of `.cnf.xz` instances (13 matching `adv_gc`/`rphp` names,
  including extra `adv_gc` cells not in frozen30, e.g.
  `adv_gc_n50_k12_UNSAT_s42`, `adv_gc_n100_k13_UNSAT_s42`,
  `adv_gc_n300_k13_UNSAT_s42`). No generator scripts accompany them.
- **Git history**: `tools/frozen30/` was added in `da876b6` (Wave 37B) and
  the manifest updated in `a988df6` (Wave 78); commit messages add no
  generator provenance.
- **External (context only)**: `rphp` = relativized pigeonhole principle
  family (§1.2, IJCAI 2018). No external `adv_gc` generator definition was
  found; the planted-`(k+1)`-clique mechanism in §2.4 is an inference from
  the CNFs across siblings.

Hence "by construction" in the verdicts means: the CNF bytes themselves
contain an exact, elementary UNSAT substructure (chained pigeonhole /
`(k+1)`-clique colouring), which is stronger evidence than the previous
self-oracle labels and independent of any solver or of recovering the
original generator source.

## 4. Recommended manifest follow-up (not performed here)

For whoever updates the corpus: replace the two
`expected_verdict_provenance` strings and MEDIUM-confidence notes with a
pointer to this structural settlement (exact clause-set decoding for
`rphp_p25_r25`; 15-clique witness above for `adv_gc_n50_k14`), and remove
both files from the zero-mismatch exclusion note. No other frozen30 cell is
affected by this investigation.
