#include "lrup_check.hpp"
#include "synsat_c_api.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

int main() {
  if (!synsat_version() || synsat_version()[0] == '\0' ||
      synsat_stats_size() != sizeof(SynsatStats)) {
    std::cerr << "C API synsat_version/synsat_stats_size failed\n";
    return 1;
  }
  for (int policy = SYNSAT_REDUCE_LBD; policy <= SYNSAT_REDUCE_KISSAT; ++policy) {
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(policy), synsat_destroy);
    auto* s = handle.get();
    const int clause[] = {1, 2};
    const int assumptions[] = {-1, -2};
    int model[2] = {};
    if (!s || !synsat_add_clause(s, clause, 2) ||
        synsat_solve(s, assumptions, 2) != SYNSAT_UNSAT ||
        synsat_solve(s, assumptions, 1) != SYNSAT_SAT ||
        synsat_copy_model(s, model, 2) != 2 || model[0] != -1 || model[1] != 2) {
      std::cerr << "C API incremental solve failed for policy " << policy << '\n';
      return 1;
    }
  }
  // An oversized variable scope fails inside the solver; the handle must be
  // poisoned (later calls fail cleanly) rather than left half-grown.
  {
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(synsat_create(0),
                                                                     synsat_destroy);
    SynsatHandle* s = handle.get();
    const int clause[] = {1, 2};
    synsat_set_variable_scope(s, 100000000, 0, -1, -1);
    synsat_interrupt(s);  // still safe on a poisoned handle
    synsat_clear_interrupt(s);
    if (!s || synsat_add_clause(s, clause, 2) != 0 ||
        synsat_solve(s, nullptr, 0) != SYNSAT_UNKNOWN ||
        synsat_copy_model(s, nullptr, 0) != 0 || synsat_variable_count(s) != 0) {
      std::cerr << "C API failed-handle poisoning did not latch\n";
      return 1;
    }
  }

  // synsat_copy_core: subset of the last assumptions behind an UNSAT
  // verdict (mirrors the C++ assumption_core() cases), empty otherwise.
  {
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    const int clause[] = {1, 2};
    const int both_false[] = {-1, -2};
    const int one_false[] = {-1};
    int core[2] = {};
    if (!s || !synsat_add_clause(s, clause, 2) ||
        synsat_copy_core(s, nullptr, 0) != 0 ||
        synsat_solve(s, both_false, 2) != SYNSAT_UNSAT ||
        synsat_copy_core(s, nullptr, 0) != 2 ||
        synsat_copy_core(s, core, 1) != 2 /* required size, not copied */ ||
        synsat_copy_core(s, core, 2) != 2) {
      std::cerr << "C API synsat_copy_core size query failed\n";
      return 1;
    }
    std::sort(core, core + 2);
    if (core[0] != -2 || core[1] != -1) {
      std::cerr << "C API synsat_copy_core {-1,-2} mismatch\n";
      return 1;
    }
    // SAT afterwards clears the core; a no-assumption solve has none.
    if (synsat_solve(s, one_false, 1) != SYNSAT_SAT ||
        synsat_copy_core(s, nullptr, 0) != 0 ||
        synsat_solve(s, nullptr, 0) != SYNSAT_SAT ||
        synsat_copy_core(s, nullptr, 0) != 0) {
      std::cerr << "C API synsat_copy_core not empty after SAT\n";
      return 1;
    }
  }

  // Drup/LRUP emptiness + LRUP checker round-trip: synsat_copy_lrup_proof
  // must verify with synsat::check_lrup, be repeatable (non-consuming),
  // and be empty (required size 1) when LRUP was never enabled.
  {
    std::vector<std::vector<int>> php;
    for (int p = 0; p < 4; ++p)
      php.push_back({p * 3 + 1, p * 3 + 2, p * 3 + 3});
    for (int h = 0; h < 3; ++h)
      for (int p = 0; p < 4; ++p)
        for (int q = p + 1; q < 4; ++q)
          php.push_back({-(p * 3 + h + 1), -(q * 3 + h + 1)});
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    synsat_enable_lrup(s);  // before any clause, instead of DRUP
    bool added = s != nullptr;
    for (const auto& clause : php)
      added = added && synsat_add_clause(s, clause.data(), clause.size()) == 1;
    const bool unsat = added && synsat_solve(s, nullptr, 0) == SYNSAT_UNSAT;
    const std::size_t required = unsat ? synsat_copy_lrup_proof(s, nullptr, 0) : 0;
    if (!unsat || synsat_copy_core(s, nullptr, 0) != 0 /* root UNSAT: no assumptions */ ||
        required <= 1 || synsat_copy_lrup_proof(s, nullptr, 0) != required) {
      std::cerr << "C API LRUP setup/size query failed\n";
      return 1;
    }
    std::vector<char> buffer(required);
    std::vector<char> again(required);
    if (synsat_copy_lrup_proof(s, buffer.data(), required) != required ||
        synsat_copy_lrup_proof(s, again.data(), required) != required ||
        buffer != again || buffer.back() != '\0') {
      std::cerr << "C API LRUP copy is not repeatable/non-consuming\n";
      return 1;
    }
    const std::string text(buffer.data(), required - 1);
    std::istringstream proof(text);
    const auto checked = synsat::check_lrup(php, proof);
    if (!checked.ok || !checked.refuted) {
      std::cerr << "C API LRUP copy failed check_lrup: " << checked.message << '\n';
      return 1;
    }
  }
  {
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    const int pos[] = {1};
    const int neg[] = {-1};
    // The contradictory unit (-1) need not report 1 (root conflict), but
    // the formula is UNSAT either way.
    if (!s || synsat_add_clause(s, pos, 1) != 1 ||
        (synsat_add_clause(s, neg, 1), synsat_solve(s, nullptr, 0)) != SYNSAT_UNSAT ||
        synsat_copy_lrup_proof(s, nullptr, 0) != 1 /* LRUP not enabled */) {
      std::cerr << "C API LRUP unavailable must be an empty proof (size 1)\n";
      return 1;
    }
    // Enabling LRUP after clauses exist fails internally and poisons.
    synsat_enable_lrup(s);
    if (synsat_solve(s, nullptr, 0) != SYNSAT_UNKNOWN ||
        synsat_copy_core(s, nullptr, 0) != 0 ||
        synsat_copy_lrup_proof(s, nullptr, 0) != 0) {
      std::cerr << "C API enable_lrup after clauses did not poison\n";
      return 1;
    }
  }

  // Empty-clause contrast (documented in synsat_c_api.h): an empty clause
  // via synsat_add_clause is a no-op (covered in test_incremental_solver),
  // but an empty clause in DIMACS input loads and makes the solver UNSAT.
  {
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    if (!s || synsat_load_dimacs_string(s, "p cnf 1 2\n1 0\n0\n") != 1 ||
        synsat_solve(s, nullptr, 0) != SYNSAT_UNSAT) {
      std::cerr << "C API DIMACS empty clause must load and be UNSAT\n";
      return 1;
    }
  }

  // SynsatStats completeness: synsat_get_stats must write every field.
  // Prefill with 0xFF so any field the writer skips stays UINT64_MAX;
  // this fails if a field is added to the struct but not copied out.
  {
    static_assert(sizeof(SynsatStats) ==
                  SYNSAT_STATS_FIELD_COUNT * sizeof(std::uint64_t));
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    const int clause[] = {1, 2};
    SynsatStats stats;
    std::memset(&stats, 0xFF, sizeof(stats));
    if (!s || !synsat_add_clause(s, clause, 2) ||
        synsat_solve(s, nullptr, 0) != SYNSAT_SAT || !synsat_get_stats(s, &stats)) {
      std::cerr << "C API stats solve/get failed\n";
      return 1;
    }
    const auto* words = reinterpret_cast<const std::uint64_t*>(&stats);
    for (std::size_t i = 0; i < SYNSAT_STATS_FIELD_COUNT; ++i) {
      if (words[i] == std::numeric_limits<std::uint64_t>::max()) {
        std::cerr << "C API SynsatStats field " << i << " was not written\n";
        return 1;
      }
    }
    if (stats.decisions == 0) {
      std::cerr << "C API stats.decisions unexpectedly zero after a solve\n";
      return 1;
    }
    if (stats.walk_improved == std::numeric_limits<std::uint64_t>::max()) {
      std::cerr << "C API SynsatStats last field was not written\n";
      return 1;
    }
  }

  // Sized core/diag API: size query, header, sentinel, canary/guard,
  // undersized/sub-header, future want_schema, null/poisoned/unknown.
  {
    static_assert(sizeof(SynsatCoreStats) == 22 * sizeof(std::uint64_t));
    static_assert(sizeof(SynsatDiagStats) == 105 * sizeof(std::uint64_t));
    static_assert(offsetof(SynsatCoreStats, stable_mode_ns) ==
                  21 * sizeof(std::uint64_t));
    static_assert(offsetof(SynsatDiagStats, ge_abstain_matrix_cap) ==
                  99 * sizeof(std::uint64_t));
    static_assert(offsetof(SynsatDiagStats, propagate_ns) ==
                  100 * sizeof(std::uint64_t));
    static_assert(offsetof(SynsatDiagStats, phase_timing_enabled) ==
                  104 * sizeof(std::uint64_t));
    if (synsat_stats_schema_version(SYNSAT_STATS_KIND_CORE) != 1 ||
        synsat_stats_schema_version(SYNSAT_STATS_KIND_DIAG) != 1 ||
        synsat_stats_schema_version(99) != 0) {
      std::cerr << "C API sized schema_version mismatch\n";
      return 1;
    }
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    const int clause[] = {1, 2};
    SynsatStats legacy;
    std::memset(&legacy, 0xFF, sizeof(legacy));
    if (!s || !synsat_add_clause(s, clause, 2) ||
        synsat_solve(s, nullptr, 0) != SYNSAT_SAT ||
        !synsat_get_stats(s, &legacy) ||
        synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, nullptr, 0) !=
            sizeof(SynsatCoreStats) ||
        synsat_get_stats_sized(s, SYNSAT_STATS_KIND_DIAG, 0, nullptr, 0) !=
            sizeof(SynsatDiagStats) ||
        synsat_get_stats_sized(s, 99, 0, nullptr, 0) != 0) {
      std::cerr << "C API sized size query failed\n";
      return 1;
    }
    // Full-size with guards after the struct: guards stay 0xA5..., every
    // struct word is overwritten.
    constexpr std::uint64_t kGuard = 0xA5A5A5A5A5A5A5A5ull;
    std::vector<std::uint64_t> buf(24, kGuard);
    std::fill(buf.begin(), buf.begin() + 22,
              std::numeric_limits<std::uint64_t>::max());
    if (synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, buf.data(),
                               22 * sizeof(std::uint64_t)) !=
            sizeof(SynsatCoreStats) ||
        buf[0] != 1 || buf[1] != sizeof(SynsatCoreStats) || buf[2] != 22 ||
        buf[3] != 0 || buf[22] != kGuard || buf[23] != kGuard) {
      std::cerr << "C API sized core header/guard mismatch\n";
      return 1;
    }
    for (std::size_t i = 0; i < 22; ++i) {
      if (buf[i] == std::numeric_limits<std::uint64_t>::max()) {
        std::cerr << "C API sized core word " << i << " not written\n";
        return 1;
      }
    }
    const auto* core = reinterpret_cast<const SynsatCoreStats*>(buf.data());
    if (core->conflicts != legacy.conflicts || core->learned != legacy.learned ||
        core->binary_propagations != legacy.binary_propagations ||
        core->search_ns != legacy.search_ns ||
        core->focused_mode_ns != legacy.focused_mode_ns ||
        core->stable_mode_ns != legacy.stable_mode_ns ||
        core->stable_mode_ns != legacy.stable_mode_ns) {
      std::cerr << "C API sized core values != legacy\n";
      return 1;
    }
    // Diag values match legacy for sampled diag+scratch fields.
    SynsatDiagStats diag{};
    if (synsat_get_stats_sized(s, SYNSAT_STATS_KIND_DIAG, 99, &diag,
                               sizeof(diag)) != sizeof(SynsatDiagStats) ||
        diag.schema_version != 1 || diag.struct_size != sizeof(diag) ||
        diag.field_count != 105 ||
        diag.watcher_visits != legacy.watcher_visits ||
        diag.slice_scan_steps != legacy.slice_scan_steps ||
        diag.walk_flips != legacy.walk_flips ||
        diag.sd0_census_enabled != legacy.sd0_census_enabled ||
        diag.ge_abstain_matrix_cap != legacy.ge_abstain_matrix_cap ||
        // Diag-only phase timers: C API exposes no setter, so off-state
        // values stay zero (legacy 114-field layout is untouched).
        diag.propagate_ns != 0 || diag.minimize_ns != 0 ||
        diag.reduce_database_ns != 0 || diag.garbage_collect_ns != 0 ||
        diag.phase_timing_enabled != 0) {
      std::cerr << "C API sized diag (future want_schema) mismatch\n";
      return 1;
    }
    // Header-only capacity: only the 4 header words written.
    std::vector<std::uint64_t> small(8, std::numeric_limits<std::uint64_t>::max());
    if (synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, small.data(),
                               4 * sizeof(std::uint64_t)) !=
            sizeof(SynsatCoreStats) ||
        small[0] != 1 || small[3] != 0 ||
        small[4] != std::numeric_limits<std::uint64_t>::max()) {
      std::cerr << "C API sized header-only capacity mismatch\n";
      return 1;
    }
    // Sub-header capacity: nothing written.
    std::fill(small.begin(), small.end(),
              std::numeric_limits<std::uint64_t>::max());
    if (synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, small.data(), 8) !=
            sizeof(SynsatCoreStats) ||
        small[0] != std::numeric_limits<std::uint64_t>::max() ||
        small[4] != std::numeric_limits<std::uint64_t>::max()) {
      std::cerr << "C API sized sub-header must write nothing\n";
      return 1;
    }
    // Null / unknown kind: 0 and buffer untouched.
    std::vector<std::uint64_t> untouched(4, kGuard);
    if (synsat_get_stats_sized(nullptr, SYNSAT_STATS_KIND_CORE, 0,
                               untouched.data(), sizeof(SynsatCoreStats)) != 0 ||
        synsat_get_stats_sized(s, 99, 0, untouched.data(),
                               sizeof(SynsatCoreStats)) != 0 ||
        untouched[0] != kGuard) {
      std::cerr << "C API sized null/unknown must write nothing\n";
      return 1;
    }
  }
  {
    // Poisoned handle: sized getter returns 0, buffer untouched.
    std::unique_ptr<SynsatHandle, decltype(&synsat_destroy)> handle(
        synsat_create(0), synsat_destroy);
    SynsatHandle* s = handle.get();
    synsat_set_variable_scope(s, 100000000, 0, -1, -1);
    std::uint64_t words[4] = {7, 7, 7, 7};
    if (!s || synsat_get_stats_sized(s, SYNSAT_STATS_KIND_CORE, 0, words,
                                     sizeof(words)) != 0 ||
        words[0] != 7) {
      std::cerr << "C API sized poisoned handle must fail untouched\n";
      return 1;
    }
  }
}
