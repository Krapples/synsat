#pragma once
// Definitions shared by the solver's translation units (synsat.cpp and
// inprocess.cpp). Not part of the public API.
#include "synsat.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace synsat {

// Cold per-clause data. Propagation never reads it: the arena header before
// each clause's literals holds what the watch loop needs (including the use
// count that flush_clause_uses folds into recent_activity and reason_uses),
// and literals 0 and 1 are the watched pair. 32 bytes, two per cache line.
struct Solver::Clause {
  double recent_activity = 0.0;
  // First literal; header at offset - kClauseHeader. attach_clause keeps the
  // arena within the 32-bit watch reference range.
  std::uint32_t offset = 0;
  std::uint32_t size = 0;
  int lbd = 0;
  std::uint32_t reason_uses = 0; // saturating
  bool learned = false;
  bool deleted = false;
  // Unwatched binary reason synthesized by the native at-most-one propagator.
  // native_reason_clauses_ references it, so it must never be deleted.
  bool native_reason = false;
  ClauseTier tier = ClauseTier::Active;
  std::uint8_t used = 0;  // ReducePolicy::Cadical: reduces since last use
  bool vivified = false;  // already tried by vivification
};

struct Solver::ClauseStructuralMetadata {
  int gate_scope = 0;
  int row_scope = 0;
  int role_kinds = 0;
  std::array<int, 7> role_histogram{};
};

} // namespace synsat
