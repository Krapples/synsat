/* synsat_c_api.c - public C API (bindings/synsat_c_api.h, 30 symbols)
 * over the C solver core (cfull_lib). This is the Phase 10a C
 * implementation replacing bindings/synsat_c_api.cpp for the
 * synsat_c_api_shared target; every semantic quirk documented in
 * synsat_c_api.h is preserved from the C++ implementation:
 * poison-latch after an internal failure, the empty-clause asymmetry
 * between synsat_add_clause (clean no-op) and DIMACS input (UNSAT),
 * copy-out size+prefix semantics for model/core/proofs, the LRUP
 * "no complete refutation" empty-proof path (returns 1, writes
 * nothing, no poison), and the sized-stats negotiation (header words
 * 0/1/2/3, never writing beyond capacity, nothing below the header).
 * No cfcert linkage is needed: like the C++ implementation, proof
 * copy-out serializes (cf_write_drup/cf_write_lrup) without checking.
 *
 * Internal setters that cf_solver.h does not expose (reduce policy,
 * restart policy, reduce interval, blocking literals, clause
 * minimization) are applied by direct field writes below: CfSolver
 * is the exposed internal layout (cf_configure assigns the same
 * fields), and the writes replicate the static helpers in
 * cf_solver.c exactly. Same-name extern declarations added to
 * cf_solver.h would collide with those static helpers in
 * cf_solver.c's translation unit, so no header addition is made. */

#include "synsat_c_api.h"
#include "synsat/version.hpp"

#include "cf_solver.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

struct SynsatHandle {
  CfSolver* solver;
  /* Latched when an operation fails internally. A failure can leave the
   * solver mid-update, so a poisoned handle refuses further work (except
   * interrupt/clear/destroy) instead of risking inconsistent state. */
  int failed;
};

static CfSolver* synsat_get(SynsatHandle* handle) {
  return handle != NULL && !handle->failed ? handle->solver : NULL;
}

static void synsat_fail(SynsatHandle* handle) {
  if (handle != NULL) handle->failed = 1;
}

/* Enum/layout parity between the public header and the C core. */
_Static_assert((int)SYNSAT_SAT == (int)CF_RESULT_SAT &&
               (int)SYNSAT_UNSAT == (int)CF_RESULT_UNSAT &&
               (int)SYNSAT_UNKNOWN == (int)CF_RESULT_UNKNOWN,
               "result enum parity");
_Static_assert((int)SYNSAT_REDUCE_LBD == (int)CF_RED_LBD &&
               (int)SYNSAT_REDUCE_SIZE == (int)CF_RED_SIZE &&
               (int)SYNSAT_REDUCE_SCOPE == (int)CF_RED_SCOPE &&
               (int)SYNSAT_REDUCE_TIERED_LBD == (int)CF_RED_TIERED_LBD &&
               (int)SYNSAT_REDUCE_CADICAL == (int)CF_RED_CADICAL &&
               (int)SYNSAT_REDUCE_KISSAT == (int)CF_RED_KISSAT,
               "reduce policy enum parity");
_Static_assert(sizeof(int) == sizeof(int32_t), "int must be 32-bit");
_Static_assert(SYNSAT_STATS_FIELD_COUNT == 114, "legacy stats frozen at 114");
_Static_assert(CF_STATS_FIELD_COUNT == 119, "CfStats must be 119 fields");
_Static_assert(sizeof(SynsatStats) == SYNSAT_STATS_FIELD_COUNT * sizeof(uint64_t),
               "SynsatStats size");
_Static_assert(sizeof(CfStats) == CF_STATS_FIELD_COUNT * sizeof(uint64_t),
               "CfStats size");
_Static_assert(offsetof(CfStats, conflicts) == offsetof(SynsatStats, conflicts),
               "legacy stats prefix: first field");
_Static_assert(offsetof(CfStats, search_ns) == offsetof(SynsatStats, search_ns),
               "legacy stats prefix: middle field");
_Static_assert(offsetof(CfStats, ge_abstain_matrix_cap) ==
               offsetof(SynsatStats, ge_abstain_matrix_cap),
               "legacy stats prefix: last field");
_Static_assert(offsetof(CfStats, phase_timing_enabled) ==
               (CF_STATS_FIELD_COUNT - 1) * sizeof(uint64_t),
               "diag-only phase timers are appended last");

/* Sized-schema field tables (offsets into CfStats). Order must match
 * SynsatCoreStats / SynsatDiagStats in synsat_c_api.h and the Python
 * tuples in bindings/python/synsat.py; tools/check_stats_mirrors.py
 * pins the header/Python/C++ mirrors and the legacy prefix above pins
 * CfStats order at the anchors. */
static const size_t kCoreStatsOffsets[] = {
    offsetof(CfStats, conflicts), offsetof(CfStats, decisions), offsetof(CfStats, propagations), offsetof(CfStats, restarts),
    offsetof(CfStats, reused_levels), offsetof(CfStats, learned), offsetof(CfStats, deleted), offsetof(CfStats, reason_uses),
    offsetof(CfStats, binary_propagations), offsetof(CfStats, binary_conflicts), offsetof(CfStats, garbage_collections), offsetof(CfStats, search_ns),
    offsetof(CfStats, proof_record_ns), offsetof(CfStats, mode_switches), offsetof(CfStats, stable_conflicts), offsetof(CfStats, rephases),
    offsetof(CfStats, focused_mode_ns), offsetof(CfStats, stable_mode_ns),
};
static const size_t kDiagStatsOffsets[] = {
    offsetof(CfStats, watcher_blocker_hits), offsetof(CfStats, watcher_visits), offsetof(CfStats, watcher_clause_fetches), offsetof(CfStats, watcher_stale_entries),
    offsetof(CfStats, watcher_relocations), offsetof(CfStats, binary_visits), offsetof(CfStats, learned_literals_before_minimization), offsetof(CfStats, learned_literals_removed),
    offsetof(CfStats, dwarf_scans), offsetof(CfStats, learned_literals_shrunk), offsetof(CfStats, clauses_relocated), offsetof(CfStats, watcher_clause_remaps),
    offsetof(CfStats, binary_clause_remaps), offsetof(CfStats, native_cardinality_propagations), offsetof(CfStats, native_cardinality_conflicts), offsetof(CfStats, long_clause_literal_scans),
    offsetof(CfStats, learned_lbd_updates), offsetof(CfStats, subsumed_clauses), offsetof(CfStats, exported_clauses), offsetof(CfStats, imported_clauses),
    offsetof(CfStats, binary_clauses_simplified), offsetof(CfStats, inprocess_rounds), offsetof(CfStats, inprocess_propagations), offsetof(CfStats, root_simplified_clauses),
    offsetof(CfStats, probes), offsetof(CfStats, failed_literals), offsetof(CfStats, vivify_checks), offsetof(CfStats, vivified_clauses),
    offsetof(CfStats, vivified_literals), offsetof(CfStats, inprocess_subsumed), offsetof(CfStats, strengthened_clauses), offsetof(CfStats, eliminated_variables),
    offsetof(CfStats, resolvents), offsetof(CfStats, gates), offsetof(CfStats, substituted_variables), offsetof(CfStats, subsume_steps),
    offsetof(CfStats, eliminate_steps), offsetof(CfStats, gate_detection_steps), offsetof(CfStats, root_simplify_calls), offsetof(CfStats, root_simplify_scans),
    offsetof(CfStats, root_simplify_literals), offsetof(CfStats, slice_scan_steps), offsetof(CfStats, cold_restarts), offsetof(CfStats, stall_triggers),
    offsetof(CfStats, focused_vmtf_conflicts), offsetof(CfStats, walk_flips), offsetof(CfStats, walk_improved), offsetof(CfStats, focused_mode_conflicts),
    offsetof(CfStats, stable_mode_conflicts), offsetof(CfStats, focused_mode_propagations), offsetof(CfStats, stable_mode_propagations), offsetof(CfStats, sc_decisions),
    offsetof(CfStats, mc_decisions), offsetof(CfStats, clean_decisions), offsetof(CfStats, sc_learned), offsetof(CfStats, mc_learned),
    offsetof(CfStats, sc_learned_lbd_sum), offsetof(CfStats, mc_learned_lbd_sum), offsetof(CfStats, sd0_learned_n_struct), offsetof(CfStats, sd0_learned_n_sim),
    offsetof(CfStats, sd0_learned_n_other), offsetof(CfStats, sd0_lbd_sum_struct), offsetof(CfStats, sd0_lbd_sum_sim), offsetof(CfStats, sd0_lbd_sum_other),
    offsetof(CfStats, sd0_lbd_le6_n_struct), offsetof(CfStats, sd0_lbd_le6_n_sim), offsetof(CfStats, sd0_lbd_le6_n_other), offsetof(CfStats, sd0_size_sum_struct),
    offsetof(CfStats, sd0_size_sum_sim), offsetof(CfStats, sd0_size_sum_other), offsetof(CfStats, sd0_trail_n_struct), offsetof(CfStats, sd0_trail_n_sim),
    offsetof(CfStats, sd0_trail_n_other), offsetof(CfStats, sd0_conf_n_struct), offsetof(CfStats, sd0_conf_n_sim), offsetof(CfStats, sd0_conf_n_other),
    offsetof(CfStats, sd0_btlevel_sum_struct), offsetof(CfStats, sd0_btlevel_sum_sim), offsetof(CfStats, sd0_btlevel_sum_other), offsetof(CfStats, sd0_margin_n),
    offsetof(CfStats, sd0_margin_hist0), offsetof(CfStats, sd0_margin_hist1), offsetof(CfStats, sd0_margin_hist2), offsetof(CfStats, sd0_margin_hist3),
    offsetof(CfStats, sd0_margin_hist4), offsetof(CfStats, sd0_anomaly_learned_mismatch), offsetof(CfStats, sd0_anomaly_margin_zero), offsetof(CfStats, sd0_census_enabled),
    offsetof(CfStats, ge_rows_touched), offsetof(CfStats, ge_row_entries_scanned), offsetof(CfStats, ge_wordops), offsetof(CfStats, ge_det_visits_prim),
    offsetof(CfStats, ge_det_visits_win), offsetof(CfStats, ge_abstain_cap_visits_prim), offsetof(CfStats, ge_abstain_cap_visits_win), offsetof(CfStats, ge_abstain_matrix_cap),
    offsetof(CfStats, propagate_ns), offsetof(CfStats, minimize_ns), offsetof(CfStats, reduce_database_ns), offsetof(CfStats, garbage_collect_ns),
    offsetof(CfStats, phase_timing_enabled),
};
_Static_assert(sizeof(kCoreStatsOffsets) / sizeof(kCoreStatsOffsets[0]) ==
               SYNSAT_CORE_STATS_FIELD_COUNT, "core stats table size");
_Static_assert(sizeof(kDiagStatsOffsets) / sizeof(kDiagStatsOffsets[0]) ==
               SYNSAT_DIAG_STATS_FIELD_COUNT, "diag stats table size");

/* ---- DIMACS loading ----
 * Transliterates the C++ adapters in synsat_c_api.cpp (which reused
 * synsat::read_dimacs from certificates/drup_check.cpp): the '%' token
 * truncates the input first, then the line-based stream parser runs
 * with a required "p cnf" header, exact declared counts, the declared
 * variable bound, and the 1<<24 dense cap. The whole input is parsed
 * into memory before the solver is touched; parse failures return 0
 * without poisoning. Only allocation failures while adding clauses
 * (after a successful parse) poison, exactly as in the C++ version.
 * cf_read_dimacs (cfull/cf_dimacs.c) is the CLI reader and differs
 * (e.g. mid-line 'c' comments), so it is not reused here. */
#define SYNSAT_DIMACS_MAX_VARIABLE (1 << 24)
#define SYNSAT_DIMACS_HEADER_RESERVE_CAP (1 << 20)

typedef struct {
  CfIntVec* items;
  size_t len;
  size_t cap;
} SynsatClauseList;

static void synsat_clause_list_free(SynsatClauseList* list) {
  size_t i;
  for (i = 0; i < list->len; i++) CfIntVec_free(&list->items[i]);
  free(list->items);
  list->items = NULL;
  list->len = 0;
  list->cap = 0;
}

static int synsat_clause_list_push_move(SynsatClauseList* list, CfIntVec* clause) {
  if (list->len == list->cap) {
    size_t grown = list->cap != 0 ? list->cap * 2 : 16;
    CfIntVec* next = (CfIntVec*)realloc(list->items, grown * sizeof(CfIntVec));
    if (next == NULL) return 0;
    list->items = next;
    list->cap = grown;
  }
  list->items[list->len++] = *clause;
  clause->data = NULL;
  clause->len = 0;
  clause->cap = 0;
  return 1;
}

static int synsat_is_percent_space(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\v' || ch == '\f';
}

static size_t synsat_dimacs_before_percent(const char* text, size_t len) {
  int line_start = 1;
  int in_comment = 0;
  size_t i;
  for (i = 0; i < len; ++i) {
    char ch = text[i];
    if (in_comment) {
      if (ch == '\n') { in_comment = 0; line_start = 1; }
      continue;
    }
    if (ch == '\n') { line_start = 1; continue; }
    if (ch == '%') {
      int token_start = line_start || i == 0 ||
                        synsat_is_percent_space(text[i - 1]) || text[i - 1] == '\n';
      if (token_start) return i;
      line_start = 0;
      continue;
    }
    if (synsat_is_percent_space(ch)) continue;
    if (line_start && ch == 'c') in_comment = 1;
    line_start = 0;
  }
  return len;
}

static int synsat_parse_dimacs_count(const char* word, size_t len, int32_t* out) {
  /* DimacsHeader::count: one optional '+', then from_chars(int), >= 0. */
  unsigned long long magnitude = 0;
  int negative = 0;
  size_t i = 0;
  size_t digits_start;
  if (i < len && word[i] == '+') i++;
  if (i < len && word[i] == '-') { negative = 1; i++; }
  digits_start = i;
  for (; i < len; ++i) {
    unsigned int digit;
    if (word[i] < '0' || word[i] > '9') return 0;
    digit = (unsigned int)(word[i] - '0');
    if (magnitude > (2147483648ULL - digit) / 10ULL) return 0;
    magnitude = magnitude * 10ULL + digit;
  }
  if (i == digits_start) return 0;
  if (negative) {
    if (magnitude != 0) return 0;
    *out = 0;
    return 1;
  }
  if (magnitude > 2147483647ULL) return 0;
  *out = (int32_t)magnitude;
  return 1;
}

static int synsat_dimacs_is_space(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' || ch == '\r';
}

static int synsat_parse_header_line(const char* line, size_t len,
                                    int32_t* variables, int32_t* clauses) {
  const char* tokens[5];
  size_t token_lens[5];
  size_t token_count = 0;
  size_t pos = 0;
  while (pos < len) {
    size_t start;
    while (pos < len && synsat_dimacs_is_space(line[pos])) pos++;
    if (pos >= len) break;
    start = pos;
    while (pos < len && !synsat_dimacs_is_space(line[pos])) pos++;
    if (token_count < 5) {
      tokens[token_count] = line + start;
      token_lens[token_count] = pos - start;
    }
    token_count++;
  }
  if (token_count != 4) return 0;
  if (token_lens[0] != 1 || tokens[0][0] != 'p') return 0;
  if (token_lens[1] != 3 || memcmp(tokens[1], "cnf", 3) != 0) return 0;
  if (!synsat_parse_dimacs_count(tokens[2], token_lens[2], variables)) return 0;
  if (!synsat_parse_dimacs_count(tokens[3], token_lens[3], clauses)) return 0;
  return 1;
}

static int synsat_parse_literal_token(const char* line, size_t len, size_t* pos_io,
                                      int32_t* out) {
  /* strtoll semantics of the stream parser: skip whitespace, optional
   * sign, at least one digit, saturate like strtoll, then the range
   * check and the separator check in the caller-visible code below. */
  size_t pos = *pos_io;
  unsigned long long cap;
  unsigned long long magnitude = 0;
  int negative = 0;
  int digits = 0;
  long long value;
  while (pos < len && synsat_dimacs_is_space(line[pos])) pos++;
  if (pos < len && (line[pos] == '-' || line[pos] == '+')) {
    negative = line[pos] == '-';
    pos++;
  }
  cap = negative ? 9223372036854775808ULL : 9223372036854775807ULL;
  while (pos < len && line[pos] >= '0' && line[pos] <= '9') {
    unsigned int digit = (unsigned int)(line[pos] - '0');
    if (magnitude > (cap - digit) / 10ULL) {
      magnitude = cap;
    } else if (magnitude != cap) {
      magnitude = magnitude * 10ULL + digit;
    }
    digits++;
    pos++;
  }
  if (digits == 0) return 0;
  if (negative) {
    value = magnitude == 9223372036854775808ULL
                ? (-9223372036854775807LL - 1)
                : -(long long)magnitude;
  } else {
    value = (long long)magnitude;
  }
  if (value > 2147483647LL || value < -2147483647LL) return 0;
  if (pos < len && line[pos] != ' ' && line[pos] != '\t' && line[pos] != '\r' &&
      line[pos] != '\n')
    return 0;
  *pos_io = pos;
  *out = (int32_t)value;
  return 1;
}

static int synsat_parse_dimacs_text(const char* text, size_t len,
                                    SynsatClauseList* out_clauses,
                                    int32_t* out_declared) {
  size_t effective = synsat_dimacs_before_percent(text, len);
  CfIntVec clause;
  int have_header = 0;
  int32_t declared_variables = -1;
  int32_t declared_clauses = -1;
  size_t seen = 0;
  size_t pos = 0;
  memset(&clause, 0, sizeof(clause));
  memset(out_clauses, 0, sizeof(*out_clauses));
  while (pos < effective) {
    size_t line_start = pos;
    size_t line_len;
    const char* line;
    size_t p = 0;
    int line_start_flag = 1;
    while (pos < effective && text[pos] != '\n') pos++;
    line_len = pos - line_start;
    line = text + line_start;
    if (pos < effective) pos++; /* skip '\n' (std::getline) */
    while (p < line_len) {
      char ch = line[p];
      int32_t literal;
      if (ch == ' ' || ch == '\t' || ch == '\r') { p++; continue; }
      if (line_start_flag && ch == 'c') break;
      if (line_start_flag && ch == 'p') {
        int32_t variables;
        int32_t clauses;
        if (clause.len != 0 || have_header || seen != 0) goto fail;
        if (!synsat_parse_header_line(line, line_len, &variables, &clauses)) goto fail;
        declared_variables = variables;
        declared_clauses = clauses;
        have_header = 1;
        break;
      }
      if (line_start_flag && clause.len == 0 && ch == 'd') goto fail;
      line_start_flag = 0;
      if (!synsat_parse_literal_token(line, line_len, &p, &literal)) goto fail;
      if (literal == 0) {
        if (have_header && seen >= (size_t)declared_clauses) goto fail;
        seen++;
        if (!synsat_clause_list_push_move(out_clauses, &clause)) goto fail;
      } else {
        int64_t variable = literal < 0 ? -(int64_t)literal : (int64_t)literal;
        if (have_header && variable > (int64_t)declared_variables) goto fail;
        if (!CfIntVec_push(&clause, literal)) goto fail;
      }
    }
  }
  if (!have_header) goto fail;
  if (seen != (size_t)declared_clauses) goto fail;
  if (clause.len != 0) goto fail;
  {
    size_t i;
    size_t j;
    for (i = 0; i < out_clauses->len; i++) {
      for (j = 0; j < out_clauses->items[i].len; j++) {
        int32_t lit = out_clauses->items[i].data[j];
        int64_t variable = lit < 0 ? -(int64_t)lit : (int64_t)lit;
        if (variable > (int64_t)SYNSAT_DIMACS_MAX_VARIABLE) goto fail;
      }
    }
  }
  *out_declared = declared_variables;
  CfIntVec_free(&clause);
  return 1;
fail:
  CfIntVec_free(&clause);
  synsat_clause_list_free(out_clauses);
  return 0;
}

static int synsat_add_parsed_clauses(SynsatHandle* handle, CfSolver* solver,
                                     SynsatClauseList* clauses, int32_t declared) {
  int ok = 1;
  size_t i;
  if (declared > 0) {
    int32_t reserve = declared < SYNSAT_DIMACS_HEADER_RESERVE_CAP
                          ? declared
                          : SYNSAT_DIMACS_HEADER_RESERVE_CAP;
    if (cf_ensure_variable(solver, reserve, 0) != CF_OK) {
      synsat_fail(handle);
      ok = 0;
    }
  }
  if (ok) {
    for (i = 0; i < clauses->len; i++) {
      /* Bypass synsat_add_clause's empty-clause no-op: a DIMACS empty
       * clause (or contradictory units) must make the solver UNSAT,
       * exactly as when the CLI feeds clauses to Solver::add_clause.
       * cf_add_clause returning 0 (rejected-inconsistent) is not a
       * load error; only negative returns (invalid/OOM, where the
       * C++ solver throws) poison the handle. */
      int result = cf_add_clause(solver, clauses->items[i].data, clauses->items[i].len);
      if (result < 0) {
        synsat_fail(handle);
        ok = 0;
        break;
      }
    }
  }
  synsat_clause_list_free(clauses);
  return ok;
}

/* MSVC-secure fopen/tmpfile (repo cf_util.c precedent), binary mode
 * pinned for the tmpfile so proof bytes stay byte-exact. */
static FILE* synsat_fopen_read(const char* path) {
#if defined(_WIN32)
  FILE* input = NULL;
  if (fopen_s(&input, path, "rb") != 0) return NULL;
  return input;
#else
  return fopen(path, "rb");
#endif
}

static FILE* synsat_tmpfile(void) {
#if defined(_WIN32)
  FILE* tmp = NULL;
  if (tmpfile_s(&tmp) != 0) return NULL;
  if (_setmode(_fileno(tmp), _O_BINARY) == -1) {
    fclose(tmp);
    return NULL;
  }
  return tmp;
#else
  return tmpfile();
#endif
}

static int synsat_read_entire_file(const char* path, char** out_data, size_t* out_len) {
  FILE* input = synsat_fopen_read(path);
  char* data = NULL;
  size_t len = 0;
  size_t cap = 0;
  if (input == NULL) return 0;
  for (;;) {
    size_t avail;
    size_t got;
    if (len == cap) {
      size_t grown = cap != 0 ? cap * 2 : 65536;
      char* next;
      if (grown < cap) { free(data); fclose(input); return 0; }
      next = (char*)realloc(data, grown);
      if (next == NULL) { free(data); fclose(input); return 0; }
      data = next;
      cap = grown;
    }
    avail = cap - len;
    got = fread(data + len, 1, avail, input);
    len += got;
    if (got < avail) {
      if (ferror(input)) { free(data); fclose(input); return 0; }
      break;
    }
  }
  fclose(input);
  *out_data = data;
  *out_len = len;
  return 1;
}

/* ---- proof capture (DRUP/LRUP text via cf_write_* to a tmpfile) ---- */
static int synsat_append_bytes(char** data, size_t* len, size_t* cap,
                               const char* chunk, size_t chunk_len) {
  if (*len + chunk_len > *cap) {
    size_t grown = *cap != 0 ? *cap : 8192;
    char* next;
    while (grown < *len + chunk_len) {
      if (grown > (size_t)-1 / 2) { grown = *len + chunk_len; break; }
      grown *= 2;
    }
    next = (char*)realloc(*data, grown);
    if (next == NULL) return 0;
    *data = next;
    *cap = grown;
  }
  memcpy(*data + *len, chunk, chunk_len);
  *len += chunk_len;
  return 1;
}

static int synsat_read_tmpfile(FILE* tmp, char** out_data, size_t* out_len) {
  char* data = NULL;
  size_t len = 0;
  size_t cap = 0;
  char chunk[8192];
  size_t got;
  if (fflush(tmp) != 0) return 0;
  rewind(tmp);
  while ((got = fread(chunk, 1, sizeof(chunk), tmp)) > 0) {
    if (!synsat_append_bytes(&data, &len, &cap, chunk, got)) {
      free(data);
      return 0;
    }
  }
  if (ferror(tmp)) {
    free(data);
    return 0;
  }
  *out_data = data;
  *out_len = len;
  return 1;
}

static size_t synsat_copy_text(const char* proof, size_t proof_len,
                               char* output, size_t capacity) {
  size_t required = proof_len + 1;
  if (output != NULL && capacity > 0) {
    size_t copied = proof_len < capacity - 1 ? proof_len : capacity - 1;
    if (copied > 0) memcpy(output, proof, copied);
    output[copied] = '\0';
  }
  return required;
}

/* Reduce policy at create time (Solver::set_reduce_policy on a fresh
 * solver): flush_all_clause_uses is a no-op with no clauses and the
 * Scope metadata compute loop is vacuous, so only the field writes
 * (and the C++ Scope resize(0), mirrored here as a one-entry grow
 * matching cf_solver.c's static helper) remain. */
static int synsat_apply_create_reduce_policy(CfSolver* solver, int policy) {
  solver->reduce_policy = (CfReducePolicy)policy;
  if (policy == CF_RED_CADICAL) solver->next_reduce_at = 300;
  if (policy == CF_RED_KISSAT) solver->next_reduce_at = 1000;
  if (policy == CF_RED_SCOPE) {
    void* next = cf_grow_bytes(solver->scope_meta, &solver->scope_meta_cap,
                               solver->clauses_len != 0 ? solver->clauses_len : 1,
                               sizeof(CfClauseMeta));
    if (next == NULL) return 0;
    solver->scope_meta = (CfClauseMeta*)next;
    solver->scope_meta_len = solver->clauses_len;
  } else {
    solver->scope_meta_len = 0;
  }
  return 1;
}

/* Solver::set_restart_policy, replicated from cf_solver.c's static
 * helper (same field writes, in the same order). */
static void synsat_apply_restart_policy(CfSolver* solver, int policy) {
  solver->restart_policy = (CfRestartPolicy)policy;
  solver->restart_index = 1;
  solver->restart_interval = 100;
  solver->recent_lbd_window.len = 0;
  solver->recent_lbd_next = 0;
  solver->recent_lbd_count = 0;
  solver->recent_lbd_sum = 0;
  solver->global_lbd_average = 0.0;
  solver->global_lbd_samples = 0;
}

const char* synsat_version(void) { return SYNSAT_VERSION_STRING; }

uint32_t synsat_stats_size(void) {
  return (uint32_t)sizeof(SynsatStats);
}

SynsatHandle* synsat_create(int reduce_policy) {
  SynsatHandle* handle = (SynsatHandle*)malloc(sizeof(SynsatHandle));
  if (handle == NULL) return NULL;
  handle->failed = 0;
  handle->solver = cf_new();
  if (handle->solver == NULL) {
    free(handle);
    return NULL;
  }
  if (reduce_policy >= SYNSAT_REDUCE_LBD && reduce_policy <= SYNSAT_REDUCE_KISSAT) {
    if (!synsat_apply_create_reduce_policy(handle->solver, reduce_policy)) {
      cf_free(handle->solver);
      free(handle);
      return NULL;
    }
  }
  return handle;
}

void synsat_destroy(SynsatHandle* handle) {
  if (handle == NULL) return;
  cf_free(handle->solver);
  free(handle);
}

int synsat_add_clause(SynsatHandle* handle, const int* literals, size_t count) {
  CfSolver* solver = synsat_get(handle);
  size_t i;
  int all_zero = 1;
  int result;
  if (solver == NULL || count == 0) return 0;
  if (literals == NULL) return 0;
  /* An all-zero clause is a clean no-op at this layer: return 0 without
   * installing a clause or latching the solver UNSAT. A zero embedded
   * in a non-empty clause falls through; the solver strips it. */
  for (i = 0; i < count; i++) {
    if (literals[i] != 0) { all_zero = 0; break; }
  }
  if (all_zero) return 0;
  result = cf_add_clause(solver, (const int32_t*)literals, count);
  if (result < 0) {
    /* -1 invalid literal and -2 OOM both correspond to throws in the
     * C++ Solver::add_clause, which the C API caught and latched. */
    synsat_fail(handle);
    return 0;
  }
  return result;
}

int synsat_load_dimacs_string(SynsatHandle* handle, const char* text) {
  SynsatClauseList clauses;
  int32_t declared = -1;
  if (synsat_get(handle) == NULL || text == NULL) return 0;
  if (!synsat_parse_dimacs_text(text, strlen(text), &clauses, &declared)) return 0;
  return synsat_add_parsed_clauses(handle, handle->solver, &clauses, declared);
}

int synsat_load_dimacs(SynsatHandle* handle, const char* path) {
  char* text = NULL;
  size_t len = 0;
  SynsatClauseList clauses;
  int32_t declared = -1;
  int result;
  if (synsat_get(handle) == NULL || path == NULL) return 0;
  if (!synsat_read_entire_file(path, &text, &len)) return 0;
  if (!synsat_parse_dimacs_text(text, len, &clauses, &declared)) {
    free(text);
    return 0;
  }
  free(text);
  result = synsat_add_parsed_clauses(handle, handle->solver, &clauses, declared);
  return result;
}

void synsat_set_variable_scope(SynsatHandle* handle, int variable, int role, int gate, int row) {
  CfSolver* solver = synsat_get(handle);
  CfStatus status;
  if (solver == NULL || role < 0 || role > 6) return;
  /* CF_OOM (oversized variable / allocation) poisons, mirroring the
   * C++ throw. CF_INVALID here is only variable <= 0, which
   * Solver::set_variable_scope silently ignores. */
  status = cf_set_variable_scope(solver, (int32_t)variable, (int32_t)role,
                                 (int32_t)gate, (int32_t)row);
  if (status == CF_OOM) synsat_fail(handle);
}

void synsat_set_reduce_interval(SynsatHandle* handle, uint64_t learned_clause_interval) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  /* Solver::set_reduce_interval: Cadical/Kissat ignore it. */
  if (solver->reduce_policy == CF_RED_CADICAL || solver->reduce_policy == CF_RED_KISSAT)
    return;
  solver->next_reduce_at = learned_clause_interval > 1 ? learned_clause_interval : 1;
}

void synsat_set_restart_policy(SynsatHandle* handle, int restart_policy) {
  CfSolver* solver;
  if (restart_policy < 0 || restart_policy > 2) return;
  solver = synsat_get(handle);
  if (solver == NULL) return;
  synsat_apply_restart_policy(solver, restart_policy);
}

void synsat_set_synthesis_branching(SynsatHandle* handle, int enabled) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  cf_set_synthesis_branching(solver, enabled != 0);
}

void synsat_set_clause_subsumption(SynsatHandle* handle, int enabled) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  if (!cf_set_clause_subsumption(solver, enabled != 0)) synsat_fail(handle);
}

void synsat_set_binary_implication_simplification(SynsatHandle* handle, int enabled) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  cf_set_binary_implication_simplification(solver, enabled != 0);
}

void synsat_set_blocking_literals(SynsatHandle* handle, int enabled) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  solver->blocking_literals = enabled != 0;
}

void synsat_set_clause_minimization(SynsatHandle* handle, int enabled) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  solver->clause_minimization = enabled != 0;
}

void synsat_set_proof_enabled(SynsatHandle* handle, int enabled) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  /* CF_INVALID refusals (LRUP on, incomplete log) and CF_OOM both
   * correspond to throws in Solver::set_proof_enabled. */
  if (cf_set_proof_enabled(solver, enabled != 0) != CF_OK) synsat_fail(handle);
}

void synsat_enable_lrup(SynsatHandle* handle) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  /* Refuses (and here poisons) when clauses already exist or DRUP
   * recording is on, exactly like Solver::enable_lrup. */
  if (cf_enable_lrup(solver) != CF_OK) synsat_fail(handle);
}

void synsat_set_limits(SynsatHandle* handle, uint64_t conflict_limit, uint64_t propagation_limit) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL) return;
  cf_set_limits(solver, conflict_limit, propagation_limit);
}

int synsat_solve(SynsatHandle* handle, const int* assumptions, size_t count) {
  CfSolver* solver = synsat_get(handle);
  int result;
  if (solver == NULL || (count != 0 && assumptions == NULL)) return SYNSAT_UNKNOWN;
  result = cf_solve_with_assumptions(solver, (const int32_t*)assumptions, count);
  if (result < 0) {
    /* CF_SOLVE_INVALID (out-of-range/eliminated assumption), CF_PROP_OOM
     * and CF_PROP_CONFIG all correspond to throws out of
     * Solver::solve in the C++ implementation. */
    synsat_fail(handle);
    return SYNSAT_UNKNOWN;
  }
  return result;
}

size_t synsat_copy_model(SynsatHandle* handle, int* output, size_t capacity) {
  CfSolver* solver = synsat_get(handle);
  size_t len = 0;
  const int32_t* model;
  if (solver == NULL) return 0;
  model = cf_model(solver, &len);
  if (output != NULL && len > 0) {
    size_t copied = capacity < len ? capacity : len;
    if (copied > 0) memcpy(output, model, copied * sizeof(int32_t));
  }
  return len;
}

size_t synsat_copy_core(SynsatHandle* handle, int* output, size_t capacity) {
  CfSolver* solver = synsat_get(handle);
  size_t len = 0;
  const int32_t* core;
  if (solver == NULL) return 0;
  core = cf_assumption_core(solver, &len);
  if (output != NULL && len > 0) {
    size_t copied = capacity < len ? capacity : len;
    if (copied > 0) memcpy(output, core, copied * sizeof(int32_t));
  }
  return len;
}

size_t synsat_copy_lrup_proof(SynsatHandle* handle, char* output, size_t capacity) {
  CfSolver* solver = synsat_get(handle);
  FILE* tmp;
  char err[128];
  char* proof = NULL;
  size_t proof_len = 0;
  size_t required;
  if (solver == NULL) return 0;
  tmp = synsat_tmpfile();
  if (tmp == NULL) {
    synsat_fail(handle);
    return 0;
  }
  err[0] = '\0';
  if (!cf_write_lrup(tmp, solver, err, sizeof(err))) {
    fclose(tmp);
    if (strcmp(err, "no complete LRUP refutation is available") == 0) {
      /* No complete refutation (LRUP off, last solve not UNSAT, or no
       * steps recorded): an empty proof, required size 1 incl. NUL,
       * nothing written. Mirrors the C++ logic_error catch: not an
       * internal failure, so the handle is not poisoned. */
      return 1;
    }
    synsat_fail(handle);
    return 0;
  }
  if (!synsat_read_tmpfile(tmp, &proof, &proof_len)) {
    fclose(tmp);
    free(proof);
    synsat_fail(handle);
    return 0;
  }
  fclose(tmp);
  /* Non-consuming (cf_write_lrup serializes without taking the log):
   * the handle stays usable and the copy is repeatable. */
  required = synsat_copy_text(proof, proof_len, output, capacity);
  free(proof);
  return required;
}

size_t synsat_copy_proof(SynsatHandle* handle, char* output, size_t capacity) {
  CfSolver* solver = synsat_get(handle);
  FILE* tmp;
  char* proof = NULL;
  size_t proof_len = 0;
  size_t required;
  if (solver == NULL) return 0;
  tmp = synsat_tmpfile();
  if (tmp == NULL) {
    synsat_fail(handle);
    return 0;
  }
  if (!cf_write_drup(tmp, solver)) {
    fclose(tmp);
    synsat_fail(handle);
    return 0;
  }
  if (!synsat_read_tmpfile(tmp, &proof, &proof_len)) {
    fclose(tmp);
    free(proof);
    synsat_fail(handle);
    return 0;
  }
  fclose(tmp);
  required = synsat_copy_text(proof, proof_len, output, capacity);
  free(proof);
  return required;
}

int synsat_get_stats(SynsatHandle* handle, SynsatStats* output) {
  CfSolver* solver = synsat_get(handle);
  if (solver == NULL || output == NULL) return 0;
  /* Legacy is frozen at the first 114 CfStats words: CfStats and
   * SynsatStats share the field order for exactly those fields (the
   * _Static_asserts above pin the anchors; check_stats_mirrors pins
   * the full ordered lists). The 5 diag-only phase timers appended
   * to CfStats never leak into this 912-byte legacy layout. */
  memcpy(output, &solver->stats, sizeof(SynsatStats));
  return 1;
}

uint32_t synsat_stats_schema_version(uint32_t kind) {
  if (kind == SYNSAT_STATS_KIND_CORE) return SYNSAT_CORE_STATS_SCHEMA_VERSION;
  if (kind == SYNSAT_STATS_KIND_DIAG) return SYNSAT_DIAG_STATS_SCHEMA_VERSION;
  return 0;
}

size_t synsat_get_stats_sized(SynsatHandle* handle, uint32_t kind,
                              uint32_t want_schema, void* out,
                              size_t capacity) {
  CfSolver* solver = synsat_get(handle);
  const size_t* fields = NULL;
  size_t field_count = 0;
  uint32_t current = 0;
  size_t required;
  uint32_t used_schema;
  size_t fields_to_write;
  size_t to_copy;
  size_t i;
  uint64_t words[4u + SYNSAT_DIAG_STATS_FIELD_COUNT];
  if (solver == NULL) return 0;
  if (kind == SYNSAT_STATS_KIND_CORE) {
    fields = kCoreStatsOffsets;
    field_count = SYNSAT_CORE_STATS_FIELD_COUNT;
    current = SYNSAT_CORE_STATS_SCHEMA_VERSION;
  } else if (kind == SYNSAT_STATS_KIND_DIAG) {
    fields = kDiagStatsOffsets;
    field_count = SYNSAT_DIAG_STATS_FIELD_COUNT;
    current = SYNSAT_DIAG_STATS_SCHEMA_VERSION;
  } else {
    return 0;
  }
  required = (4 + field_count) * sizeof(uint64_t);
  if (out == NULL || capacity == 0) return required;
  if (capacity < 4 * sizeof(uint64_t)) return required;
  used_schema = want_schema == 0 ? current
                                 : (want_schema < current ? want_schema : current);
  /* Append-only schemas: a caller asking for an older schema gets only
   * the fields that schema had. Schema 1 is the first of each kind, so
   * want_schema < current currently has no earlier field set (the
   * header still reports the full current required size), exactly as
   * in the C++ implementation. */
  fields_to_write = used_schema == current ? field_count : 0;
  memset(words, 0, sizeof(words));
  words[0] = used_schema;
  words[1] = (uint64_t)required;
  words[2] = (uint64_t)(4 + field_count);
  words[3] = 0;
  for (i = 0; i < fields_to_write; i++) {
    memcpy(&words[4 + i], (const char*)&solver->stats + fields[i], sizeof(uint64_t));
  }
  to_copy = capacity < required ? capacity : required;
  memcpy(out, words, to_copy);
  return required;
}

int synsat_variable_count(SynsatHandle* handle) {
  CfSolver* solver = synsat_get(handle);
  return solver != NULL ? (int)solver->variable_count : 0;
}

int synsat_clause_count(SynsatHandle* handle) {
  CfSolver* solver = synsat_get(handle);
  return solver != NULL ? (int)solver->active_clause_count : 0;
}

void synsat_interrupt(SynsatHandle* handle) {
  if (handle != NULL && handle->solver != NULL) cf_solver_interrupt(handle->solver);
}

void synsat_clear_interrupt(SynsatHandle* handle) {
  if (handle != NULL && handle->solver != NULL) cf_clear_interrupt(handle->solver);
}
