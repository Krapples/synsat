#include "farkas.hpp"

#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& name) {
  if (!condition) {
    std::cerr << "test_farkas: FAIL " << name << '\n';
    ++failures;
  }
}

// Mini rphp shape (round1-01 A1): N pigeons = N holes (square layer 1),
// K slots in layer 2.  Vars: x_{p,h} = p*N+h+1, y_{h,k} = N*N+h*K+k+1,
// s_h after the y block.
std::vector<std::vector<int>> rphp_like(int n, int k) {
  const auto x = [&](int p, int h) { return p * n + h + 1; };
  const auto y = [&](int h, int kk) { return n * n + h * k + kk + 1; };
  const auto s = [&](int h) { return n * n + n * k + h + 1; };
  std::vector<std::vector<int>> cnf;
  for (int p = 0; p < n; ++p) {
    std::vector<int> clause;
    for (int h = 0; h < n; ++h) clause.push_back(x(p, h));
    cnf.push_back(clause);
  }
  for (int h = 0; h < n; ++h)
    for (int a = 0; a < n; ++a)
      for (int b = a + 1; b < n; ++b) cnf.push_back({-x(a, h), -x(b, h)});
  for (int h = 0; h < n; ++h)
    for (int p = 0; p < n; ++p) cnf.push_back({-x(p, h), s(h)});
  for (int h = 0; h < n; ++h) {
    std::vector<int> clause{-s(h)};
    for (int kk = 0; kk < k; ++kk) clause.push_back(y(h, kk));
    cnf.push_back(clause);
  }
  for (int a = 0; a < n; ++a)
    for (int b = a + 1; b < n; ++b)
      for (int kk = 0; kk < k; ++kk)
        cnf.push_back({-s(a), -s(b), -y(a, kk), -y(b, kk)});
  return cnf;
}

bool cnf_satisfied_by(const std::vector<std::vector<int>>& cnf,
                      const std::vector<char>& assignment) {
  for (const auto& clause : cnf) {
    bool sat = false;
    for (int lit : clause) {
      const bool val = assignment[static_cast<std::size_t>(std::abs(lit))];
      if (lit > 0 ? val : !val) { sat = true; break; }
    }
    if (!sat) return false;
  }
  return true;
}

std::vector<std::vector<int>> square_free(int p, int h, bool relaxed) {
  const auto id = [&](int pp, int hh) { return pp * h + hh + 1; };
  std::vector<std::vector<int>> cnf;
  for (int pp = 0; pp < p; ++pp) {
    std::vector<int> clause;
    for (int hh = 0; hh < h; ++hh) clause.push_back(id(pp, hh));
    cnf.push_back(clause);
  }
  for (int hh = 0; hh < h; ++hh)
    for (int a = 0; a < p; ++a)
      for (int b = a + 1; b < p; ++b) {
        if (relaxed && hh == 0 && a == 0 && b == 1) continue;
        cnf.push_back({-id(a, hh), -id(b, hh)});
      }
  return cnf;
}

// Mini graph-colouring shape for the weighted subsystem channel: nvert
// vertices, k colours, vars x_{v,c} = v*k+c+1.  ALO clauses per vertex
// (all-positive width k); binary AMO clauses per graph edge/colour.
// The graph is a planted (k+1)-clique on vertices 0..k plus one extra
// vertex attached to vertices 0,1 only.  rotate_positions permutes the
// literal order inside each ALO clause by vertex (position alignment
// destroyed; the literal-graph components are still the colour classes).
std::vector<std::vector<int>> gc_like(int nvert, int k, bool rotate_positions) {
  const auto id = [&](int v, int c) { return v * k + c + 1; };
  std::vector<std::vector<int>> cnf;
  for (int v = 0; v < nvert; ++v) {
    std::vector<int> clause;
    for (int p = 0; p < k; ++p)
      clause.push_back(id(v, rotate_positions ? (p + v) % k : p));
    cnf.push_back(clause);
  }
  std::vector<std::pair<int, int>> edges;
  for (int a = 0; a <= k; ++a)
    for (int b = a + 1; b <= k; ++b) edges.emplace_back(a, b);
  if (nvert > k + 1) {
    edges.emplace_back(0, k + 1);
    edges.emplace_back(1, k + 1);
  }
  for (const auto& [u, v] : edges)
    for (int c = 0; c < k; ++c) cnf.push_back({-id(u, c), -id(v, c)});
  return cnf;
}

}  // namespace

int main() {
  // --- Mini PHP(3,2): 3 pigeons, 2 holes. RHS = 3 - 2 = 1.
  {
    const auto cnf = square_free(3, 2, false);
    const auto det = synsat::detect_partition_farkas(cnf);
    expect(det.kind == synsat::FarkasDetectionKind::kRefuted, "php32 refutes");
    expect(det.rhs_diff == 1, "php32 rhs_diff == 1");
    expect(det.cited == 18, "php32 D == 18");
    expect(det.nnz == 12, "php32 Z == 12");
    expect(det.rows == 5, "php32 R == 5");
    expect(det.bits == 1, "php32 B == 1");

    auto cert = det.certificate;
    cert.has_formula_id = true;
    cert.formula_id_original = "abc123";
    const auto check = synsat::check_farkas(cnf, cert, "abc123");
    expect(check.ok && check.refuted, "php32 checker passes");
    expect(check.margin == 1, "php32 margin == 1");
    expect(check.work == 18 + 12, "php32 W == D + Z");

    // Tamper: flip an ALO multiplier +1 -> -1 (sign rule + coefficients).
    auto bad = cert;
    bad.rows[0].multiplier = -1;
    expect(!synsat::check_farkas(cnf, bad, "abc123").ok, "flip ALO mult rejected");
    // Tamper: flip an AMO multiplier -1 -> +1.
    bad = cert;
    bad.rows.back().multiplier = 1;
    expect(!synsat::check_farkas(cnf, bad, "abc123").ok, "flip AMO mult rejected");
    // Tamper: scale an ALO multiplier +1 -> +2 (coefficients break).
    bad = cert;
    bad.rows[0].multiplier = 2;
    expect(!synsat::check_farkas(cnf, bad, "abc123").ok, "scaled mult rejected");
    // Tamper: wrong formula id binding.
    expect(!synsat::check_farkas(cnf, cert, "wrong-id").ok, "id mismatch rejected");
    // Tamper: declared bounds lie.
    bad = cert;
    bad.declared_cited += 1;
    expect(!synsat::check_farkas(cnf, bad, "abc123").ok, "bounds mismatch rejected");
    // Tamper: drop one hole pair from the CNF -> T2 re-derivation fails.
    {
      auto broken = cnf;
      broken.pop_back();
      expect(!synsat::check_farkas(broken, cert, "abc123").ok,
             "missing pair clause rejected by checker");
    }

    // Text round-trip: write -> parse -> check.
    {
      std::istringstream text(synsat::write_farkas_certificate(cert));
      const auto round = synsat::check_farkas(cnf, text, "abc123");
      expect(round.ok && round.refuted, "text round-trip passes");
    }
    // Detector on the broken CNF (one hole pair removed, relaxed grid
    // is PHP(3,2) with a missing pair) must abstain, never refute.
    {
      auto broken = square_free(3, 2, true);
      const auto bdet = synsat::detect_partition_farkas(broken);
      expect(bdet.kind == synsat::FarkasDetectionKind::kAbstain,
             "missing-pair detector abstains");
    }
    // Cap: BK clique cap of 1 overflows -> abstain with cap reason.
    {
      synsat::FarkasLimits limits;
      limits.max_bk_cliques = 1;
      const auto cdet = synsat::detect_partition_farkas(cnf, limits);
      expect(cdet.kind == synsat::FarkasDetectionKind::kAbstain &&
                 cdet.reason == "cap_bk_cliques",
             "bk clique cap abstains");
      expect(cdet.bk_truncated, "bk_truncated flagged");
    }
  }

  // --- Mixed-literal (homer-like) mini: three width-3 mixed ALO
  // groups over 9 literals, one K9 AMO clique.  RHS = 3 - 1 = 2.
  // (Width-3 ALO groups matter: with width-2 groups an all-positive
  // binary pair clause would hijack the max-width all-positive
  // primary family, exactly as in scout.py.)
  {
    std::vector<std::vector<int>> cnf{{1, -2, 3}, {-4, 5, -6}, {7, -8, 9}};
    const std::vector<int> lits{1, -2, 3, -4, 5, -6, 7, -8, 9};
    for (std::size_t i = 0; i < lits.size(); ++i)
      for (std::size_t j = i + 1; j < lits.size(); ++j)
        cnf.push_back({-lits[i], -lits[j]});
    const auto det = synsat::detect_partition_farkas(cnf);
    expect(det.kind == synsat::FarkasDetectionKind::kRefuted, "mixed mini refutes");
    expect(det.rhs_diff == 2, "mixed mini rhs == 2");
    expect(det.cited == 81 && det.nnz == 18 && det.rows == 4, "mixed mini D/Z/R");
    const auto check = synsat::check_farkas(cnf, det.certificate);
    expect(check.ok && check.refuted && check.margin == 2, "mixed mini checker passes");
  }

  // --- PHP(3,3): square case, RHS = 0 -> detector abstains and the
  // would-be certificate (margin 0) is rejected by the checker.
  {
    const auto cnf = square_free(3, 3, false);
    const auto det = synsat::detect_partition_farkas(cnf);
    expect(det.kind == synsat::FarkasDetectionKind::kAbstain, "php33 abstains");
    expect(det.reason == "rhs_nonpositive", "php33 reason rhs_nonpositive");
    synsat::FarkasCertificate cert;
    for (int p = 0; p < 3; ++p) {
      synsat::FarkasRow row;
      row.templ = synsat::FarkasTemplate::kAtLeastOne;
      row.literals = {p * 3 + 1, p * 3 + 2, p * 3 + 3};
      row.multiplier = 1;
      cert.rows.push_back(row);
    }
    for (int h = 0; h < 3; ++h) {
      synsat::FarkasRow row;
      row.templ = synsat::FarkasTemplate::kAtMostOne;
      row.literals = {1 + h, 4 + h, 7 + h};
      row.multiplier = -1;
      cert.rows.push_back(row);
    }
    expect(!synsat::check_farkas(cnf, cert).ok, "php33 margin-0 cert rejected");
  }

  // --- Trust predicate (report 3.5): only original-bound verification backs.
  {
    expect(synsat::farkas_backs_proof_backed_tier(true, "id-a", "id-a"),
           "trust: verified+id match backs");
    expect(!synsat::farkas_backs_proof_backed_tier(true, "id-b", "id-a"),
           "trust: transformed id does not back");
    expect(!synsat::farkas_backs_proof_backed_tier(false, "id-a", "id-a"),
           "trust: unverified does not back");
    expect(!synsat::farkas_backs_proof_backed_tier(true, "", ""),
           "trust: empty ids do not back");
  }

  // --- Staged v2 mini rphp(3,2): layer-1 hole equalities + T-EQ1 fixes +
  // layer-2 PHP(3,2).  Pinned units: R=17, Z=42, D_scan=78, B=1,
  // Zeff=57, W=135, margin=1 (round2-01 definitions).
  {
    const auto cnf = rphp_like(3, 2);
    const auto sdet = synsat::detect_staged_farkas(cnf);
    expect(sdet.kind == synsat::FarkasStagedDetectionKind::kRefuted,
           "staged mini refutes");
    expect(sdet.reason == "staged:rphp_shape", "staged mini reason");
    expect(sdet.pigeons == 3 && sdet.holes == 3 && sdet.slots == 2,
           "staged mini shape 3/3/2");
    expect(sdet.s_vars == std::vector<int>({16, 17, 18}), "staged mini s vars");
    expect(sdet.hole_groups ==
               std::vector<std::vector<int>>({{1, 4, 7}, {2, 5, 8}, {3, 6, 9}}),
           "staged mini holes");
    expect(sdet.rows == 17 && sdet.nnz == 42 && sdet.cited == 78 &&
               sdet.bits == 1 && sdet.eff_nnz == 57 && sdet.work == 135 &&
               sdet.margin == 1,
           "staged mini pinned R/Z/D/B/Zeff/W/margin");

    auto cert = sdet.certificate;
    cert.has_formula_id = true;
    cert.formula_id_original = "staged-id";
    const auto check = synsat::check_farkas_staged(cnf, cert, "staged-id");
    expect(check.ok && check.refuted, "staged mini checker passes");
    expect(check.rows == 17 && check.cited == 78 && check.nnz == 42 &&
               check.eff_nnz == 57 && check.bits == 1 && check.work == 135 &&
               check.margin == 1,
           "staged mini checker accounting");

    // Text round-trip, and v1 parser must reject the v2 magic (kind isolation).
    {
      const std::string text = synsat::write_farkas_staged_certificate(cert);
      std::istringstream in(text);
      const auto round = synsat::check_farkas_staged(cnf, in, "staged-id");
      expect(round.ok && round.refuted, "staged text round-trip passes");
      synsat::FarkasCertificate v1cert;
      std::istringstream v1in(text);
      std::string err;
      expect(!synsat::parse_farkas_certificate(v1in, v1cert, err),
             "v1 parser rejects staged cert");
    }

    // Tamper: flip a derive-segment multiplier (sign + aggregation).
    {
      auto bad = cert;
      for (auto& rec : bad.records) {
        if (rec.kind == synsat::FarkasStagedKind::kDerived && !rec.terms.empty()) {
          rec.terms[0].second = -1;
          break;
        }
      }
      expect(!synsat::check_farkas_staged(cnf, bad, "staged-id").ok,
             "staged flipped derive multiplier rejected");
    }
    // Tamper: flip a refute-segment multiplier.
    {
      auto bad = cert;
      bad.refute_terms[0].second = -1;
      expect(!synsat::check_farkas_staged(cnf, bad, "staged-id").ok,
             "staged flipped refute multiplier rejected");
    }
    // Tamper: wrong formula id; declared bounds lie.
    expect(!synsat::check_farkas_staged(cnf, cert, "wrong-id").ok,
           "staged id mismatch rejected");
    {
      auto bad = cert;
      bad.declared_eff_nnz += 1;
      expect(!synsat::check_farkas_staged(cnf, bad, "staged-id").ok,
             "staged Zeff bounds lie rejected");
    }

    // Tamper: drop one s-link binary from the CNF -> T-EQ1 premise missing.
    {
      auto broken = cnf;
      bool dropped = false;
      for (auto it = broken.begin(); it != broken.end(); ++it) {
        if ((*it == std::vector<int>({-1, 16}))) { broken.erase(it); dropped = true; break; }
      }
      expect(dropped, "found s-link to drop");
      expect(!synsat::check_farkas_staged(broken, cert, "staged-id").ok,
             "missing T-EQ1 binary rejected by checker");
      const auto bdet = synsat::detect_staged_farkas(broken);
      expect(bdet.kind == synsat::FarkasStagedDetectionKind::kAbstain,
             "missing s-link detector abstains");
    }

    // Tamper: drop one width-4 clause (slot 0, holes 0-1) -> checker
    // rejects, detector abstains, and the seat01 CE assignment satisfies
    // the broken CNF (so rejection is load-bearing, not incidental).
    {
      auto broken = cnf;
      bool dropped = false;
      for (auto it = broken.begin(); it != broken.end(); ++it) {
        if (*it == std::vector<int>({-16, -17, -10, -12})) {
          broken.erase(it);
          dropped = true;
          break;
        }
      }
      expect(dropped, "found width-4 clause to drop");
      expect(!synsat::check_farkas_staged(broken, cert, "staged-id").ok,
             "missing width-4 clause rejected by checker");
      const auto bdet = synsat::detect_staged_farkas(broken);
      expect(bdet.kind == synsat::FarkasStagedDetectionKind::kAbstain &&
                 bdet.reason == "staged_width4_missing",
             "missing width-4 detector abstains");
      // CE: identity core, s=1, y_{0,0}=y_{1,0}=y_{2,1}=1, rest 0.
      std::vector<char> asg(19, 0);
      for (int p = 0; p < 3; ++p) asg[static_cast<std::size_t>(p * 3 + p + 1)] = 1;
      asg[16] = asg[17] = asg[18] = 1;
      asg[10] = asg[12] = asg[15] = 1;
      expect(cnf_satisfied_by(broken, asg), "width-4-drop CE satisfies broken CNF");
      expect(!cnf_satisfied_by(cnf, asg), "CE falsifies the dropped clause itself");
    }

    // K = N: layer 2 is PHP(3,3) (SAT) -> detector abstains.
    {
      const auto cnf_sat = rphp_like(3, 3);
      const auto bdet = synsat::detect_staged_farkas(cnf_sat);
      expect(bdet.kind == synsat::FarkasStagedDetectionKind::kAbstain &&
                 bdet.reason == "staged_layer2_not_refuting",
             "staged K=N abstains");
    }
    // v1 detector on the mini still abstains (regression: staged is additive).
    expect(synsat::detect_partition_farkas(cnf).kind ==
               synsat::FarkasDetectionKind::kAbstain,
           "v1 detector unchanged on staged mini");
  }

  // --- Weighted subsystem mini (adv_gc shape): k=3 colours, planted
  // 4-clique.  Pattern: 4 T1 ALO rows (width 3) vs 3 T2 colour rows
  // (size 4), R=7, D=48, Z=24, B=1, margin 1.  The v1 global-partition
  // detector must abstain on the same CNF (subsystem, not partition).
  {
    const auto cnf = gc_like(5, 3, false);
    const auto det = synsat::detect_weighted_farkas(cnf);
    expect(det.kind == synsat::FarkasDetectionKind::kRefuted, "weighted mini refutes");
    expect(det.reason == "weighted:position-transpose", "weighted mini reason");
    expect(det.rhs_diff == 1 && det.weighted_coordinates == 3, "weighted mini margin/coords");
    expect(det.rows == 7 && det.cited == 48 && det.nnz == 24 && det.bits == 1,
           "weighted mini R/D/Z/B");
    expect(det.alo_groups.size() == 4 && det.amo_groups.size() == 3 &&
               det.amo_groups[0].size() == 4,
           "weighted mini subsystem shape");
    expect(synsat::detect_partition_farkas(cnf).kind ==
               synsat::FarkasDetectionKind::kAbstain,
           "v1 detector abstains on weighted mini");

    auto cert = det.certificate;
    cert.has_formula_id = true;
    cert.formula_id_original = "w-id";
    const auto check = synsat::check_farkas(cnf, cert, "w-id");
    expect(check.ok && check.refuted && check.margin == 1 && check.work == 72,
           "weighted mini v1 checker passes");
    // Tamper: flip an AMO multiplier -1 -> +1 (sign rule rejects).
    {
      auto bad = cert;
      bad.rows.back().multiplier = 1;
      expect(!synsat::check_farkas(cnf, bad, "w-id").ok, "weighted flip AMO mult rejected");
    }
    // Tamper: flip an ALO multiplier +1 -> -1 (sign rule rejects).
    {
      auto bad = cert;
      bad.rows[0].multiplier = -1;
      expect(!synsat::check_farkas(cnf, bad, "w-id").ok, "weighted flip ALO mult rejected");
    }
    // Tamper: scale an AMO multiplier -1 -> -2 (bounds/coeffs reject).
    {
      auto bad = cert;
      bad.rows.back().multiplier = -2;
      expect(!synsat::check_farkas(cnf, bad, "w-id").ok, "weighted scaled mult rejected");
    }
    // Text round-trip through the unchanged v1 parser/checker.
    {
      std::istringstream text(synsat::write_farkas_certificate(cert));
      const auto round = synsat::check_farkas(cnf, text, "w-id");
      expect(round.ok && round.refuted, "weighted text round-trip passes");
    }

    // Rotated ALO literal order: position alignment destroyed, the
    // components-transpose alignment must still find the subsystem.
    const auto cnf_rot = gc_like(5, 3, true);
    const auto rdet = synsat::detect_weighted_farkas(cnf_rot);
    expect(rdet.kind == synsat::FarkasDetectionKind::kRefuted &&
               rdet.reason == "weighted:graph-components-transpose",
           "weighted rotated mini refutes via components");
    expect(rdet.rows == 7 && rdet.cited == 48 && rdet.nnz == 24,
           "weighted rotated mini R/D/Z");
    expect(synsat::check_farkas(cnf_rot, rdet.certificate).ok,
           "weighted rotated checker passes");

    // Drop one planted pair clause ((-x00 v -x10) = {-1,-4}): the meta
    // edge between vertices 0,1 disappears; detector abstains and the
    // original certificate is rejected against the broken CNF.
    {
      auto broken = cnf;
      bool dropped = false;
      for (auto it = broken.begin(); it != broken.end(); ++it) {
        if (*it == std::vector<int>({-1, -4})) {
          broken.erase(it);
          dropped = true;
          break;
        }
      }
      expect(dropped, "found planted pair to drop");
      const auto bdet = synsat::detect_weighted_farkas(broken);
      expect(bdet.kind == synsat::FarkasDetectionKind::kAbstain &&
                 bdet.reason == "weighted_no_subsystem",
           "weighted broken-pair detector abstains");
      expect(!synsat::check_farkas(broken, cert, "w-id").ok,
             "weighted cert rejected on broken CNF");
    }

    // Caps fail closed with weighted reasons.
    {
      synsat::FarkasLimits limits;
      limits.max_weighted_work = 10;
      const auto cdet = synsat::detect_weighted_farkas(cnf, limits);
      expect(cdet.kind == synsat::FarkasDetectionKind::kAbstain &&
                 cdet.reason == "weighted_cap_work",
             "weighted work cap abstains");
    }
    {
      synsat::FarkasLimits limits;
      limits.max_weighted_groups = 2;
      const auto cdet = synsat::detect_weighted_farkas(cnf, limits);
      expect(cdet.kind == synsat::FarkasDetectionKind::kAbstain &&
                 cdet.reason == "weighted_cap_groups",
             "weighted groups cap abstains");
    }

    // PHP(3,2) is the degenerate whole-set case of the same pattern
    // (3 vs 2): weighted channel refutes with the v1 accounting.
    const auto php32 = square_free(3, 2, false);
    const auto wdet = synsat::detect_weighted_farkas(php32);
    expect(wdet.kind == synsat::FarkasDetectionKind::kRefuted &&
               wdet.rows == 5 && wdet.cited == 18 && wdet.nnz == 12,
           "weighted php32 refutes with v1 accounting");

    // PHP(3,3) (square, layer-1 feasible like rphp): only 3 groups for
    // a target of 4, so no alignment is applicable -> abstain.
    const auto php33 = square_free(3, 3, false);
    const auto sdet = synsat::detect_weighted_farkas(php33);
    expect(sdet.kind == synsat::FarkasDetectionKind::kAbstain &&
               sdet.reason == "weighted_no_alignment",
           "weighted php33 abstains no alignment");

    // Overlapping ALO literals: weighted detector abstains (fail closed).
    const std::vector<std::vector<int>> overlap{{1, 2, 3}, {3, 4, 5}};
    const auto odet = synsat::detect_weighted_farkas(overlap);
    expect(odet.kind == synsat::FarkasDetectionKind::kAbstain &&
               odet.reason == "weighted_alo_not_literal_partition",
           "weighted overlap abstains");
  }

  // --- Trivial abstentions: empty CNF, single clause, SAT-ish grid.
  {
    expect(synsat::detect_partition_farkas({}).kind ==
               synsat::FarkasDetectionKind::kAbstain,
           "empty cnf abstains");
    expect(synsat::detect_partition_farkas({{1, 2}}).kind ==
               synsat::FarkasDetectionKind::kAbstain,
           "single clause abstains");
  }

  if (failures == 0) std::cout << "test_farkas: PASS\n";
  return failures == 0 ? 0 : 1;
}
