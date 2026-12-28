/* cf_inprocess.c - inprocessing lanes (Phase 9). Transliteration of
 * cdcl/inprocess.cpp (Solver methods there) plus the stall sampler
 * and solve-loop arming from cdcl/synsat.cpp. Lane-by-lane mapping
 * is annotated at each function; divergences from upstream (only
 * where the C solver's explicit-allocation contract forces them)
 * are noted inline and in the Phase 9 report.
 *
 * All lanes run at decision level 0 and obey the add-then-delete
 * discipline: a replacement clause is attached (through the
 * recording-aware cf_ip_add_derived) before the original is deleted
 * (cf_ip_delete_clause), so watch lists, reasons and LRUP references
 * never dangle and the LRUP log stays checker-valid. Clauses that
 * are reasons of root-level assignments are locked out where
 * upstream locks them.
 *
 * Arena/clause-array pointers are never held across an attach: the
 * arena may realloc. Scratch vectors are the caller's; allocation
 * failure sets the sticky terminal_error and fails the round. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_inprocess.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Phase 11 reentrancy (same decision as cf_solver.c g_sort_ctx):
 * the vivify/subsume/eliminate qsort comparator contexts below are
 * thread-local, preserving the save/set/restore nesting per thread
 * so independent solvers with inprocessing on can run concurrently.
 * All four comparators are total orders (unique-id tie-breaks), and
 * the libc qsort is unchanged, so single-threaded output is
 * identical. */
#if defined(_WIN32)
#define CF_IP_THREAD_LOCAL __declspec(thread)
#else
#define CF_IP_THREAD_LOCAL _Thread_local
#endif

enum {
  CF_IP_K_INTERRUPTED = -2,
  CF_IP_ELIM_OCC_LIMIT = 100,
  CF_IP_ELIM_CLAUSE_LIMIT = 100,
  CF_IP_SUBSUME_CLAUSE_LIMIT = 100
};

/* ---------- small helpers ---------- */
static int32_t ip_abs(int32_t lit) { return lit < 0 ? -lit : lit; }

static const int32_t* ip_span(const CfSolver* s, int32_t id) {
  return s->arena + s->clauses[id].offset;
}
static uint32_t ip_csize(const CfSolver* s, int32_t id) { return s->clauses[id].size; }
static int32_t ip_clit(const CfSolver* s, int32_t id, size_t pos) {
  return s->arena[s->clauses[id].offset + pos];
}
static int ip_fast_value(const CfSolver* s, int32_t lit) {
  int32_t av = ip_abs(lit);
  if (av < 1 || av > s->variable_count) return 0;
  return (int)s->values[lit];
}
static int32_t ip_var_value(const CfSolver* s, int32_t variable /*0-based*/) {
  return (int32_t)s->values[variable + 1];
}
static bool ip_fail(CfSolver* s) {
  s->callback_oom = true;
  s->terminal_error = true;
  return false;
}
static int ip_decision_level(const CfSolver* s) { return (int)s->trail_limits_len; }

static bool ip_new_stamp(CfSolver* s) {
  if (++s->inprocess_stamp == 0) {
    if (s->inprocess_mark.len > 0)
      memset(s->inprocess_mark.data, 0, s->inprocess_mark.len * sizeof(uint32_t));
    s->inprocess_stamp = 1;
  }
  return true;
}
static bool ip_marked(const CfSolver* s, int32_t lit) {
  int32_t idx = cf_literal_index_of(lit);
  return idx >= 0 && (size_t)idx < s->inprocess_mark.len &&
         s->inprocess_mark.data[idx] == s->inprocess_stamp;
}
static void ip_mark(CfSolver* s, int32_t lit) {
  int32_t idx = cf_literal_index_of(lit);
  if (idx >= 0 && (size_t)idx < s->inprocess_mark.len)
    s->inprocess_mark.data[idx] = s->inprocess_stamp;
}
/* Locked-reason stamp set (root_locked_seen_/subsume_locked_seen_). */
static bool ip_locked_begin(CfSolver* s, CfU32Vec* seen, uint32_t* stamp_io) {
  if (seen->len < s->clauses_len && !cf_u32vec_resize(seen, s->clauses_len))
    return ip_fail(s);
  if (++*stamp_io == 0) {
    if (seen->len > 0) memset(seen->data, 0, seen->len * sizeof(uint32_t));
    ++*stamp_io;
  }
  uint32_t stamp = *stamp_io;
  for (size_t i = 0; i < s->trail_len; i++) {
    int32_t var = ip_abs(s->trail[i]) - 1;
    if (var < 0 || (size_t)var >= s->info_len) continue;
    int32_t reason = s->info[var].reason;
    if (reason >= 0 && (size_t)reason < seen->len) seen->data[reason] = stamp;
  }
  return true;
}
static bool ip_binary_empty(const CfSolver* s, int32_t lit) {
  int32_t idx = cf_literal_index_of(lit);
  if (idx < 0 || (size_t)idx >= s->watch_lists_len) return true;
  return s->watch_lists[idx].binary.size == 0;
}

/* Solver::learn_root_unit (inprocess.cpp:128-137). */
static bool ip_learn_root_unit(CfSolver* s, int32_t lit, int64_t proof_ref,
                               bool learned) {
  cf_ip_prune_deleted_binary(s);
  int32_t lits[1] = {lit};
  int32_t id = cf_ip_add_derived(s, lits, 1, learned, 1, proof_ref);
  if (id < 0) return false;
  if (!cf_enqueue_pub(s, lit, id)) {
    if (s->terminal_error || s->callback_oom) return false;
    if (s->lrup_enabled && !cf_ip_record_lrup_conflict(s, id)) return false;
    s->consistent = false;
    return false;
  }
  return cf_ip_propagate_root(s);
}

/* ---------- root_simplify (inprocess.cpp:142-217) ---------- */
static bool ip_root_simplify(CfSolver* s) {
  CfIntVec reduced = {0};
  CfIntVec falsified = {0};
  bool ok = true;
  s->stats.root_simplify_calls++;
  if (!cf_ip_propagate_root(s)) return false;
  if (s->root_simplify_completed &&
      s->inprocess_clause_version == s->root_simplify_version &&
      s->trail_len == s->root_simplify_trail_size &&
      s->clauses_len == s->root_simplify_clause_count &&
      s->stats.conflicts == s->root_simplify_conflicts) {
    cf_ip_prune_deleted_binary(s);
    return true;
  }
  s->stats.root_simplify_scans++;
  if (!ip_locked_begin(s, &s->root_locked_seen, &s->root_locked_stamp)) return false;
  uint32_t stamp = s->root_locked_stamp;
  size_t count = s->clauses_len;
  for (size_t id = 0; id < count; id++) {
    {
      const CfClause* clause = &s->clauses[id];
      if (clause->deleted || clause->native_reason ||
          (id < s->root_locked_seen.len && s->root_locked_seen.data[id] == stamp))
        continue;
      s->stats.root_simplify_literals += clause->size;
    }
    reduced.len = 0;
    falsified.len = 0;
    bool satisfied = false;
    {
      const int32_t* span = ip_span(s, (int32_t)id);
      uint32_t size = ip_csize(s, (int32_t)id);
      for (uint32_t q = 0; q < size; q++) {
        int32_t lit = span[q];
        int value = ip_fast_value(s, lit);
        if (value > 0) { satisfied = true; break; }
        if (value < 0) {
          if (!CfIntVec_push(&falsified, lit)) { ip_fail(s); ok = false; goto done; }
        } else {
          if (!CfIntVec_push(&reduced, lit)) { ip_fail(s); ok = false; goto done; }
        }
      }
    }
    if (satisfied) {
      if (!cf_ip_delete_clause(s, (int32_t)id)) { ok = false; goto done; }
      s->stats.root_simplified_clauses++;
      continue;
    }
    if (falsified.len == 0) continue;
    if (reduced.len < 2) continue;
    int64_t ref = 0;
    if (s->lrup_enabled) {
      int64_t cref = 0;
      if (!cf_ip_lrup_ref(s, (int32_t)id, &cref)) { ok = false; goto done; }
      if (!cf_ip_record_lrup(s, reduced.data, reduced.len, falsified.data,
                             falsified.len, cref, false, &ref)) {
        ok = false;
        goto done;
      }
    }
    {
      bool old_learned = s->clauses[id].learned;
      int32_t old_lbd = s->clauses[id].lbd;
      uint8_t old_used = s->clauses[id].used;
      int32_t rl = (int32_t)reduced.len;
      int32_t fresh = cf_ip_add_derived(s, reduced.data, reduced.len, old_learned,
                                        old_lbd < rl ? old_lbd : rl, ref);
      if (fresh < 0) { ok = false; goto done; }
      s->clauses[fresh].used = old_used;
    }
    if (!cf_ip_delete_clause(s, (int32_t)id)) { ok = false; goto done; }
    s->stats.root_simplified_clauses++;
  }
  cf_ip_prune_deleted_binary(s);
  s->root_simplify_completed = true;
  s->root_simplify_version = s->inprocess_clause_version;
  s->root_simplify_trail_size = s->trail_len;
  s->root_simplify_clause_count = s->clauses_len;
  s->root_simplify_conflicts = s->stats.conflicts;
done:
  CfIntVec_free(&reduced);
  CfIntVec_free(&falsified);
  return ok;
}

/* ---------- probe_failed_literals (inprocess.cpp:222-264) ---------- */
static bool ip_probe(CfSolver* s, uint64_t budget) {
  CfIntVec probes = {0};
  CfIntVec learned = {0};
  bool ok = true;
  for (int32_t v = 0; v < s->variable_count; v++) {
    if (ip_var_value(s, v) != 0) continue;
    if (v < (int32_t)s->eliminated.len && s->eliminated.data[v]) continue;
    if (v < (int32_t)s->variable_active.len &&
        s->variable_active.data[v] == CF_VAR_INACTIVE)
      continue;
    int32_t lits[2] = {v + 1, -(v + 1)};
    for (int k = 0; k < 2; k++) {
      int32_t lit = lits[k];
      if (!ip_binary_empty(s, lit) && ip_binary_empty(s, -lit)) {
        if (!CfIntVec_push(&probes, lit)) { ip_fail(s); ok = false; goto done; }
      }
    }
  }
  if (probes.len == 0) goto done;
  {
    size_t start = probes.len > 0 ? s->probe_cursor % probes.len : 0;
    uint64_t start_propagations = s->stats.propagations;
    size_t done_count = 0;
    for (size_t i = 0; i < probes.len; i++) {
      int32_t probe = probes.data[(start + i) % probes.len];
      if (s->stats.propagations - start_propagations > budget) break;
      if (cf_solver_is_interrupted(s)) break;
      done_count++;
      if (ip_fast_value(s, probe) != 0) continue;
      s->stats.probes++;
      if (!cf_new_decision_level_pub(s)) { ok = false; goto done; }
      (void)cf_enqueue_pub(s, probe, -1);
      if (s->terminal_error) { ok = false; goto done; }
      int32_t conflict = cf_propagate_now(s);
      if (conflict == CF_IP_K_INTERRUPTED) { cf_cancel_until_pub(s, 0); break; }
      if (conflict == CF_PROP_OOM) { ip_fail(s); ok = false; goto done; }
      if (conflict < 0) { cf_cancel_until_pub(s, 0); continue; }
      {
        int32_t bt = 0, lbd = 0;
        if (!cf_ip_analyze(s, conflict, &learned, &bt, &lbd)) { ok = false; goto done; }
      }
      int64_t ref = 0;
      if (s->lrup_enabled) {
        int64_t cref = 0;
        if (!cf_ip_lrup_ref(s, conflict, &cref)) { ok = false; goto done; }
        const int32_t* span = ip_span(s, conflict);
        uint32_t sz = ip_csize(s, conflict);
        if (!cf_ip_record_lrup(s, learned.data, learned.len, span, sz, cref, true,
                                &ref)) {
          ok = false;
          goto done;
        }
      }
      cf_cancel_until_pub(s, 0);
      if (learned.len != 1) { ip_fail(s); ok = false; goto done; }
      s->stats.failed_literals++;
      if (!ip_learn_root_unit(s, learned.data[0], ref, true)) { ok = false; goto done; }
    }
    s->probe_cursor = start + done_count;
  }
done:
  CfIntVec_free(&probes);
  CfIntVec_free(&learned);
  return ok;
}

/* ---------- vivify_clauses (inprocess.cpp:266-479) ---------- */
static CF_IP_THREAD_LOCAL CfSolver* g_ip_sort_ctx = NULL;
static int ip_cmp_vivify_learned(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  const CfClause* cx = &g_ip_sort_ctx->clauses[x];
  const CfClause* cy = &g_ip_sort_ctx->clauses[y];
  if (cx->lbd != cy->lbd) return cx->lbd < cy->lbd ? -1 : 1;
  if (cx->size != cy->size) return cx->size < cy->size ? -1 : 1;
  return x < y ? -1 : x > y ? 1 : 0;
}
static CF_IP_THREAD_LOCAL const uint32_t* g_ip_occ = NULL;
static int ip_lit_cmp_occ(int32_t a, int32_t b) {
  uint32_t oa = g_ip_occ[cf_literal_index_of(a)];
  uint32_t ob = g_ip_occ[cf_literal_index_of(b)];
  if (oa != ob) return oa > ob ? -1 : 1;
  return a < b ? -1 : a > b ? 1 : 0;
}
static int ip_cmp_lit_occ(const void* a, const void* b) {
  return ip_lit_cmp_occ(*(const int32_t*)a, *(const int32_t*)b);
}
typedef struct {
  const int32_t* lits;
  const size_t* starts;
  const uint32_t* occ;
} IpVivifyOrderCtx;
static CF_IP_THREAD_LOCAL IpVivifyOrderCtx* g_ip_order = NULL;
static int ip_cmp_order(const void* a, const void* b) {
  int32_t pa = *(const int32_t*)a, pb = *(const int32_t*)b;
  const IpVivifyOrderCtx* ctx = g_ip_order;
  size_t ia = (size_t)pa, ib = (size_t)pb;
  size_t ba = ctx->starts[ia], ea = ctx->starts[ia + 1];
  size_t bb = ctx->starts[ib], eb = ctx->starts[ib + 1];
  size_t na = ea - ba, nb = eb - bb;
  size_t n = na < nb ? na : nb;
  for (size_t i = 0; i < n; i++) {
    int32_t x = ctx->lits[ba + i], y = ctx->lits[bb + i];
    uint32_t oa = ctx->occ[cf_literal_index_of(x)];
    uint32_t ob = ctx->occ[cf_literal_index_of(y)];
    if (oa != ob) return oa > ob ? -1 : 1;
    if (x != y) return x < y ? -1 : 1;
  }
  if (na != nb) return na < nb ? -1 : 1;
  return pa < pb ? -1 : pa > pb ? 1 : 0;
}

static bool ip_vivify(CfSolver* s, uint64_t budget, bool learned_pass) {
  CfIntVec candidates = {0};
  CfU32Vec occurrences = {0};
  CfIntVec sorted_literals = {0};
  CfU64Vec start_of = {0};
  CfIntVec order = {0};
  CfIntVec literals = {0};
  CfIntVec kept = {0};
  bool ok = true;
  for (size_t id = 0; id < s->clauses_len; id++) {
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->size < 3 || clause->vivified ||
        clause->native_reason)
      continue;
    if (clause->learned != learned_pass) continue;
    if (!CfIntVec_push(&candidates, (int32_t)id)) { ip_fail(s); goto done; }
  }
  if (candidates.len == 0) {
    for (size_t id = 0; id < s->clauses_len; id++)
      if (!s->clauses[id].deleted && s->clauses[id].learned == learned_pass)
        s->clauses[id].vivified = false;
    goto done;
  }
  if (learned_pass && candidates.len > 1) {
    CfSolver* saved = g_ip_sort_ctx;
    g_ip_sort_ctx = s;
    qsort(candidates.data, candidates.len, sizeof(int32_t), ip_cmp_vivify_learned);
    g_ip_sort_ctx = saved;
  }
  {
    size_t cap = candidates.len;
    uint64_t estimate = 0;
    for (size_t i = 0; i < candidates.len; i++) {
      estimate += 2ull * s->clauses[candidates.data[i]].size;
      if (estimate > 4 * budget + 1000) { cap = i + 1; break; }
    }
    candidates.len = cap;
  }
  {
    size_t litcount = 2 * (size_t)s->variable_count;
    if (litcount > 0) {
      if (!cf_u32vec_resize(&occurrences, litcount)) { ip_fail(s); goto done; }
      memset(occurrences.data, 0, litcount * sizeof(uint32_t));
    }
    for (size_t ci = 0; ci < candidates.len; ci++) {
      int32_t id = candidates.data[ci];
      const int32_t* span = ip_span(s, id);
      uint32_t size = ip_csize(s, id);
      for (uint32_t q = 0; q < size; q++)
        occurrences.data[cf_literal_index_of(span[q])]++;
    }
  }
  for (size_t ci = 0; ci < candidates.len; ci++) {
    int32_t id = candidates.data[ci];
    if (!CfU64Vec_push(&start_of, sorted_literals.len)) { ip_fail(s); goto done; }
    size_t begin = sorted_literals.len;
    const int32_t* span = ip_span(s, id);
    uint32_t size = ip_csize(s, id);
    for (uint32_t q = 0; q < size; q++) {
      if (!CfIntVec_push(&sorted_literals, span[q])) { ip_fail(s); goto done; }
    }
    if (size > 1) {
      const uint32_t* saved_occ = g_ip_occ;
      g_ip_occ = occurrences.data;
      qsort(sorted_literals.data + begin, size, sizeof(int32_t), ip_cmp_lit_occ);
      g_ip_occ = saved_occ;
    }
    (void)begin;
  }
  if (!CfU64Vec_push(&start_of, sorted_literals.len)) { ip_fail(s); goto done; }
  if (!cf_intvec_resize(&order, candidates.len)) { ip_fail(s); goto done; }
  for (size_t i = 0; i < candidates.len; i++) order.data[i] = (int32_t)i;
  if (order.len > 1) {
    IpVivifyOrderCtx ctx;
    IpVivifyOrderCtx* saved = g_ip_order;
    ctx.lits = sorted_literals.data;
    ctx.starts = start_of.data;
    ctx.occ = occurrences.data;
    g_ip_order = &ctx;
    qsort(order.data, order.len, sizeof(int32_t), ip_cmp_order);
    g_ip_order = saved;
  }
  {
    uint64_t start_propagations = s->stats.propagations;
    for (size_t oi = 0; oi < order.len; oi++) {
      size_t position = (size_t)order.data[oi];
      if (s->stats.propagations - start_propagations > budget) break;
      if (cf_solver_is_interrupted(s)) break;
      int32_t id = candidates.data[position];
      if (s->clauses[id].deleted) continue;
      s->clauses[id].vivified = true;
      literals.len = 0;
      {
        size_t b = (size_t)start_of.data[position];
        size_t e = (size_t)start_of.data[position + 1];
        for (size_t q = b; q < e; q++) {
          if (!CfIntVec_push(&literals, sorted_literals.data[q])) {
            ip_fail(s);
            goto done;
          }
        }
      }
      bool root_satisfied = false;
      for (size_t q = 0; q < literals.len; q++) {
        int32_t lit = literals.data[q];
        int32_t av = ip_abs(lit) - 1;
        if (ip_fast_value(s, lit) > 0 && av >= 0 && (size_t)av < s->info_len &&
            s->info[av].level == 0)
          root_satisfied = true;
      }
      if (root_satisfied) continue;
      s->stats.vivify_checks++;
      int reuse = 0;
      for (size_t q = 0; q < literals.len; q++) {
        int32_t lit = literals.data[q];
        int value = ip_fast_value(s, lit);
        int32_t av = ip_abs(lit) - 1;
        int level = (av >= 0 && (size_t)av < s->info_len) ? s->info[av].level : 0;
        if (value != 0 && level <= reuse) continue;
        if (reuse < ip_decision_level(s) &&
            s->trail[s->trail_limits[reuse]] == -lit) {
          reuse++;
          continue;
        }
        break;
      }
      for (size_t q = 0; q < literals.len; q++) {
        int32_t lit = literals.data[q];
        int32_t av = ip_abs(lit) - 1;
        if (av < 0 || (size_t)av >= s->info_len) continue;
        if (ip_fast_value(s, lit) > 0 && s->info[av].reason == id &&
            s->info[av].level <= reuse)
          reuse = s->info[av].level - 1;
      }
      cf_cancel_until_pub(s, reuse);
      int32_t conflict = -1;
      int32_t implied = 0;
      bool interrupted = false;
      s->vivify_ignore_ref = s->clauses[id].offset;
      for (size_t q = 0; q < literals.len; q++) {
        int32_t lit = literals.data[q];
        int value = ip_fast_value(s, lit);
        if (value < 0) continue;
        if (value > 0) { implied = lit; break; }
        if (!cf_new_decision_level_pub(s)) { ok = false; break; }
        (void)cf_enqueue_pub(s, -lit, -1);
        if (s->terminal_error) { ok = false; break; }
        conflict = cf_propagate_now(s);
        if (conflict == CF_IP_K_INTERRUPTED) { interrupted = true; break; }
        if (conflict == CF_PROP_OOM) { ip_fail(s); ok = false; break; }
        if (conflict >= 0) break;
      }
      s->vivify_ignore_ref = UINT32_MAX;
      if (!ok) goto done;
      if (interrupted) break;
      if (conflict < 0 && implied == 0) conflict = id;
      int32_t implied_reason = -1;
      if (implied != 0) {
        int32_t av = ip_abs(implied) - 1;
        if (av >= 0 && (size_t)av < s->info_len) implied_reason = s->info[av].reason;
      }
      if (implied != 0 && implied_reason < 0) continue;
      int32_t start = conflict >= 0 ? conflict : implied_reason;
      kept.len = 0;
      {
        if (s->vivify_seen.len < (size_t)s->variable_count &&
            !cf_u32vec_resize(&s->vivify_seen, (size_t)s->variable_count)) {
          ip_fail(s);
          goto done;
        }
        if (++s->vivify_stamp == 0) {
          if (s->vivify_seen.len > 0)
            memset(s->vivify_seen.data, 0, s->vivify_seen.len * sizeof(uint32_t));
          ++s->vivify_stamp;
        }
        uint32_t vstamp = s->vivify_stamp;
        CfIntVec* stack = &s->vivify_stack;
        stack->len = 0;
        bool alloc_ok = true;
        if (implied != 0) {
          s->vivify_seen.data[ip_abs(implied) - 1] = vstamp;
          if (!CfIntVec_push(&kept, implied)) alloc_ok = false;
        }
        if (alloc_ok) {
          const int32_t* sspan = ip_span(s, start);
          uint32_t ssize = ip_csize(s, start);
          for (uint32_t q = 0; q < ssize && alloc_ok; q++)
            if (!CfIntVec_push(stack, ip_abs(sspan[q]) - 1)) alloc_ok = false;
        }
        while (alloc_ok && stack->len > 0) {
          int32_t variable = stack->data[--stack->len];
          if (variable < 0 || (size_t)variable >= s->vivify_seen.len) continue;
          if (s->vivify_seen.data[variable] == vstamp) continue;
          s->vivify_seen.data[variable] = vstamp;
          if (s->info[variable].level == 0) continue;
          if (s->info[variable].reason < 0) {
            int32_t positive = variable + 1;
            int32_t klit = ip_var_value(s, variable) > 0 ? -positive : positive;
            if (!CfIntVec_push(&kept, klit)) alloc_ok = false;
            continue;
          }
          const int32_t* rspan = ip_span(s, s->info[variable].reason);
          uint32_t rsize = ip_csize(s, s->info[variable].reason);
          for (uint32_t q = 0; q < rsize && alloc_ok; q++)
            if (!CfIntVec_push(stack, ip_abs(rspan[q]) - 1)) alloc_ok = false;
        }
        if (!alloc_ok) { ip_fail(s); goto done; }
      }
      if (kept.len == 0) continue;
      if (kept.len >= literals.len) {
        if (implied != 0 && implied_reason != id && s->clauses[id].learned) {
          cf_cancel_until_pub(s, 0);
          if (!cf_ip_delete_clause(s, id)) goto done;
          s->stats.vivified_clauses++;
          s->stats.vivified_literals += literals.len;
        }
        continue;
      }
      int64_t ref = 0;
      if (s->lrup_enabled) {
        int64_t sref = 0;
        if (!cf_ip_lrup_ref(s, start, &sref)) goto done;
        const int32_t* sspan = ip_span(s, start);
        uint32_t ssize = ip_csize(s, start);
        if (!cf_ip_record_lrup(s, kept.data, kept.len, sspan, ssize, sref, false,
                                &ref))
          goto done;
      }
      cf_cancel_until_pub(s, 0);
      {
        bool old_learned = s->clauses[id].learned;
        int32_t old_lbd = s->clauses[id].lbd;
        uint8_t old_used = s->clauses[id].used;
        s->stats.vivified_clauses++;
        s->stats.vivified_literals += literals.len - kept.len;
        if (kept.len == 1) {
          if (!ip_learn_root_unit(s, kept.data[0], ref, old_learned)) goto done;
          if (!cf_ip_delete_clause(s, id)) goto done;
          continue;
        }
        int32_t kl = (int32_t)kept.len;
        int32_t fresh = cf_ip_add_derived(s, kept.data, kept.len, old_learned,
                                          old_lbd < kl ? old_lbd : kl, ref);
        if (fresh < 0) goto done;
        s->clauses[fresh].vivified = true;
        s->clauses[fresh].used = old_used;
      }
      if (!cf_ip_delete_clause(s, id)) goto done;
    }
    cf_cancel_until_pub(s, 0);
    if (!cf_ip_propagate_root(s)) goto done;
  }
done:
  CfIntVec_free(&candidates);
  CfU32Vec_free(&occurrences);
  CfIntVec_free(&sorted_literals);
  CfU64Vec_free(&start_of);
  CfIntVec_free(&order);
  CfIntVec_free(&literals);
  CfIntVec_free(&kept);
  /* Failure gotos above rely on the terminal flag / inconsistency
   * exactly as the C++ exceptions they transliterate. */
  return ok && !s->terminal_error && s->consistent;
}

/* ---------- CSR occurrence cache (inprocess.cpp:481-524) ---------- */
static bool ip_build_occ(CfSolver* s) {
  size_t litcount = 2 * (size_t)s->variable_count;
  if (litcount > 0) {
    if (!cf_u32vec_resize(&s->occ_counts, litcount)) return ip_fail(s);
    memset(s->occ_counts.data, 0, litcount * sizeof(uint32_t));
  } else {
    s->occ_counts.len = 0;
  }
  s->stats.slice_scan_steps += s->clauses_len;
  for (size_t id = 0; id < s->clauses_len; id++) {
    if (s->clauses[id].deleted) continue;
    const int32_t* span = ip_span(s, (int32_t)id);
    uint32_t size = ip_csize(s, (int32_t)id);
    for (uint32_t q = 0; q < size; q++) {
      s->stats.slice_scan_steps++;
      s->occ_counts.data[cf_literal_index_of(span[q])]++;
    }
  }
  if (litcount > 0) {
    if (!cf_u32vec_resize(&s->occ_caps, litcount) ||
        !cf_u32vec_resize(&s->occ_offsets, litcount))
      return ip_fail(s);
  } else {
    s->occ_caps.len = 0;
    s->occ_offsets.len = 0;
  }
  uint64_t total_cap = 0;
  for (size_t i = 0; i < litcount; i++) {
    uint32_t cap = s->occ_counts.data[i] + s->occ_counts.data[i] / 2 + 16;
    s->occ_caps.data[i] = cap;
    if (total_cap > UINT32_MAX) return ip_fail(s);
    s->occ_offsets.data[i] = (uint32_t)total_cap;
    total_cap += cap;
  }
  if (total_cap > UINT32_MAX) return ip_fail(s);
  if (!cf_intvec_resize(&s->occ_entries, (size_t)total_cap)) return ip_fail(s);
  if (total_cap > 0) memset(s->occ_entries.data, 0xFF, (size_t)total_cap * sizeof(int32_t));
  if (litcount > 0) memset(s->occ_counts.data, 0, litcount * sizeof(uint32_t));
  for (size_t id = 0; id < s->clauses_len; id++) {
    if (s->clauses[id].deleted) continue;
    const int32_t* span = ip_span(s, (int32_t)id);
    uint32_t size = ip_csize(s, (int32_t)id);
    for (uint32_t q = 0; q < size; q++) {
      int32_t idx = cf_literal_index_of(span[q]);
      s->occ_entries.data[s->occ_offsets.data[idx] + s->occ_counts.data[idx]++] =
          (int32_t)id;
    }
  }
  s->occ_cache_valid = true;
  s->occ_appended_since_build = 0;
  return true;
}
static bool ip_ensure_occ(CfSolver* s) {
  size_t litcount = 2 * (size_t)s->variable_count;
  if (!s->occ_cache_valid || s->occ_counts.len != litcount ||
      s->occ_offsets.len != litcount || s->occ_caps.len != litcount)
    return ip_build_occ(s);
  return true;
}
static int ip_cmp_id_clause_size(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  const CfClause* cx = &g_ip_sort_ctx->clauses[x];
  const CfClause* cy = &g_ip_sort_ctx->clauses[y];
  if (cx->size != cy->size) return cx->size < cy->size ? -1 : 1;
  return x < y ? -1 : x > y ? 1 : 0;
}

/* ---------- subsume_clauses (inprocess.cpp:530-705) ---------- */
static bool ip_subsume(CfSolver* s, uint64_t budget) {
  CfIntVec queue = {0};
  CfIntVec subsumer = {0};
  CfIntVec strengthened = {0};
  bool ok = true;
  bool stop_all = false;
  if (!ip_ensure_occ(s)) return false;
  if (!ip_locked_begin(s, &s->subsume_locked_seen, &s->subsume_locked_stamp))
    return false;
  uint32_t lock_stamp = s->subsume_locked_stamp;
  for (size_t id = 0; id < s->clauses_len; id++) {
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->native_reason ||
        (id < s->subsume_locked_seen.len &&
         s->subsume_locked_seen.data[id] == lock_stamp) ||
        clause->size > CF_IP_SUBSUME_CLAUSE_LIMIT)
      continue;
    if (!CfIntVec_push(&queue, (int32_t)id)) { ip_fail(s); goto done; }
  }
  if (queue.len > 1) {
    CfSolver* saved = g_ip_sort_ctx;
    g_ip_sort_ctx = s;
    qsort(queue.data, queue.len, sizeof(int32_t), ip_cmp_id_clause_size);
    g_ip_sort_ctx = saved;
  }
  {
    size_t subsume_start = queue.len == 0 ? 0 : s->subsume_cursor % queue.len;
    if (subsume_start != 0) {
      CfIntVec rotated = {0};
      bool rot_ok = true;
      for (size_t i = subsume_start; i < queue.len && rot_ok; i++)
        rot_ok = CfIntVec_push(&rotated, queue.data[i]);
      for (size_t i = 0; i < subsume_start && rot_ok; i++)
        rot_ok = CfIntVec_push(&rotated, queue.data[i]);
      CfIntVec_free(&queue);
      queue = rotated;
      if (!rot_ok) { ip_fail(s); goto done; }
    }
    {
      size_t litcount = 2 * (size_t)s->variable_count;
      if (litcount > 0 && s->inprocess_mark.len < litcount &&
          !cf_u32vec_resize(&s->inprocess_mark, litcount)) {
        ip_fail(s);
        goto done;
      }
    }
    uint64_t steps = 0;
    uint64_t yield_before = s->stats.inprocess_subsumed + s->stats.strengthened_clauses;
    size_t subsume_processed = 0;
    for (size_t head = 0; head < queue.len && !stop_all; head++) {
      if (steps > budget || cf_solver_is_interrupted(s)) break;
      subsume_processed = head + 1;
      int32_t c = queue.data[head];
      if (s->clauses[c].deleted) continue;
      subsumer.len = 0;
      {
        const int32_t* span = ip_span(s, c);
        uint32_t size = ip_csize(s, c);
        for (uint32_t q = 0; q < size; q++) {
          if (!CfIntVec_push(&subsumer, span[q])) { ip_fail(s); goto done; }
        }
      }
      if (subsumer.len == 0) continue;
      if (!ip_new_stamp(s)) goto done;
      for (size_t q = 0; q < subsumer.len; q++) ip_mark(s, subsumer.data[q]);
      int32_t pivot = subsumer.data[0];
      {
        size_t best = (size_t)-1;
        for (size_t q = 0; q < subsumer.len; q++) {
          int32_t idxp = cf_literal_index_of(subsumer.data[q]);
          int32_t idxn = cf_literal_index_of(-subsumer.data[q]);
          size_t n = ((size_t)idxp < s->occ_counts.len ? s->occ_counts.data[idxp]
                                                       : (size_t)-1) +
                     ((size_t)idxn < s->occ_counts.len ? s->occ_counts.data[idxn]
                                                       : (size_t)-1);
          if (n < best) { best = n; pivot = subsumer.data[q]; }
        }
      }
      bool stop = false;
      int32_t phases[2] = {pivot, -pivot};
      for (int ph = 0; ph < 2 && !stop; ph++) {
        int32_t phase = phases[ph];
        if (!ip_ensure_occ(s)) goto done;
        int32_t phase_index = cf_literal_index_of(phase);
        if (phase_index < 0 || (size_t)phase_index >= s->occ_counts.len) continue;
        size_t list_size = s->occ_counts.data[phase_index];
        uint32_t phase_offset = s->occ_offsets.data[phase_index];
        for (size_t li = 0; li < list_size; li++) {
          s->stats.slice_scan_steps++;
          int32_t d = s->occ_entries.data[phase_offset + li];
          if (d < 0 || d == c) continue;
          if (s->clauses[c].deleted) break;
          if (d >= (int32_t)s->clauses_len) continue;
          {
            const CfClause* other = &s->clauses[d];
            if (other->deleted || other->native_reason ||
                (d < (int32_t)s->subsume_locked_seen.len &&
                 s->subsume_locked_seen.data[d] == lock_stamp) ||
                other->size > CF_IP_SUBSUME_CLAUSE_LIMIT ||
                other->size < subsumer.len)
              continue;
          }
          steps += ip_csize(s, d);
          s->stats.subsume_steps += ip_csize(s, d);
          size_t same = 0, negated = 0;
          int32_t removed = 0;
          {
            const int32_t* span = ip_span(s, d);
            uint32_t size = ip_csize(s, d);
            for (uint32_t q = 0; q < size; q++) {
              int32_t lit = span[q];
              if (ip_marked(s, lit))
                same++;
              else if (ip_marked(s, -lit)) {
                negated++;
                removed = lit;
              }
            }
          }
          if (same + negated != subsumer.len || negated > 1) continue;
          if (negated == 0) {
            if (s->clauses[c].learned && !s->clauses[d].learned)
              s->clauses[c].learned = false;
            if (!cf_ip_delete_clause(s, d)) goto done;
            s->stats.inprocess_subsumed++;
            continue;
          }
          strengthened.len = 0;
          {
            const int32_t* span = ip_span(s, d);
            uint32_t size = ip_csize(s, d);
            for (uint32_t q = 0; q < size; q++) {
              if (span[q] != removed) {
                if (!CfIntVec_push(&strengthened, span[q])) {
                  ip_fail(s);
                  goto done;
                }
              }
            }
          }
          int64_t ref = 0;
          if (s->lrup_enabled) {
            int64_t hints[2];
            if (!cf_ip_lrup_ref(s, c, &hints[0]) || !cf_ip_lrup_ref(s, d, &hints[1])) {
              ok = false;
              goto done;
            }
            ref = cf_ip_lrup_add(s, strengthened.data, strengthened.len, hints, 2);
            if (ref == 0) { ok = false; goto done; }
          }
          int32_t fresh = -1;
          {
            bool old_learned = s->clauses[d].learned;
            int32_t old_lbd = s->clauses[d].lbd;
            s->stats.strengthened_clauses++;
            if (strengthened.len == 0) {
              s->consistent = false;
              ok = false;
              goto done;
            }
            if (strengthened.len == 1) {
              if (!ip_learn_root_unit(s, strengthened.data[0], ref, old_learned)) {
                ok = false;
                goto done;
              }
              if (!cf_ip_delete_clause(s, d)) { ok = false; goto done; }
              stop = true;
              break;
            }
            int32_t sl = (int32_t)strengthened.len;
            fresh = cf_ip_add_derived(s, strengthened.data, strengthened.len,
                                              old_learned, old_lbd < sl ? old_lbd : sl,
                                              ref);
            if (fresh < 0) { ok = false; goto done; }
          }
          if (!cf_ip_delete_clause(s, d)) { ok = false; goto done; }
          if (!CfIntVec_push(&queue, fresh)) { ip_fail(s); goto done; }
        }
      }
      if (stop) stop_all = true;
    }
    if (s->stats.inprocess_subsumed + s->stats.strengthened_clauses == yield_before)
      s->subsume_cursor = subsume_start + subsume_processed;
    else
      s->subsume_cursor = 0;
    cf_ip_prune_deleted_binary(s);
  }
done:
  CfIntVec_free(&queue);
  CfIntVec_free(&subsumer);
  CfIntVec_free(&strengthened);
  return ok && !s->terminal_error && s->consistent;
}

/* ---------- eliminate_variables (inprocess.cpp:713-1173) ---------- */
typedef struct {
  CfSolver* s;
  uint64_t steps;
  uint64_t budget;
  bool gate_over_budget;
  CfIntVec* resolvent;
} IpElimCtx;

static void ip_charge_gate(IpElimCtx* ctx, uint64_t n) {
  ctx->steps += n;
  ctx->s->stats.eliminate_steps += n;
  ctx->s->stats.gate_detection_steps += n;
  if (ctx->steps > ctx->budget) ctx->gate_over_budget = true;
}
/* resolve() lambda (inprocess.cpp:792-809). False = tautology or OOM
 * (terminal flag distinguishes). */
static bool ip_elim_resolve(IpElimCtx* ctx, int32_t c, int32_t d, int32_t pivot) {
  CfSolver* s = ctx->s;
  CfIntVec* res = ctx->resolvent;
  res->len = 0;
  if (!ip_new_stamp(s)) return false;
  {
    const int32_t* span = ip_span(s, c);
    uint32_t size = ip_csize(s, c);
    for (uint32_t q = 0; q < size; q++) {
      int32_t lit = span[q];
      if (lit == pivot) continue;
      ip_mark(s, lit);
      if (!CfIntVec_push(res, lit)) { ip_fail(s); return false; }
    }
  }
  {
    const int32_t* span = ip_span(s, d);
    uint32_t size = ip_csize(s, d);
    for (uint32_t q = 0; q < size; q++) {
      int32_t lit = span[q];
      if (lit == -pivot) continue;
      if (ip_marked(s, -lit)) return false;
      if (ip_marked(s, lit)) continue;
      if (!CfIntVec_push(res, lit)) { ip_fail(s); return false; }
    }
  }
  ctx->steps += res->len;
  s->stats.eliminate_steps += res->len;
  return true;
}
static bool ip_ternary_other(IpElimCtx* ctx, int32_t id, int32_t skip, int32_t* x,
                             int32_t* y) {
  CfSolver* s = ctx->s;
  if (ip_csize(s, id) != 3) { ip_charge_gate(ctx, 1); return false; }
  ip_charge_gate(ctx, 3);
  if (ctx->gate_over_budget) return false;
  int32_t found[2] = {0, 0};
  int n = 0;
  const int32_t* span = ip_span(s, id);
  for (uint32_t q = 0; q < 3; q++) {
    int32_t lit = span[q];
    if (lit != skip) {
      if (n == 2) return false;
      found[n++] = lit;
    }
  }
  if (n != 2) return false;
  *x = found[0];
  *y = found[1];
  return true;
}
static int32_t ip_find_ternary(IpElimCtx* ctx, const CfIntVec* list, int32_t skip,
                               int32_t a, int32_t b) {
  for (size_t k = 0; k < list->len && !ctx->gate_over_budget; k++) {
    int32_t x = 0, y = 0;
    if (!ip_ternary_other(ctx, list->data[k], skip, &x, &y)) continue;
    if ((x == a && y == b) || (x == b && y == a)) return (int32_t)k;
  }
  return -1;
}
static int ip_cmp_int_plain_ip(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  return x < y ? -1 : x > y ? 1 : 0;
}
static CF_IP_THREAD_LOCAL const uint64_t* g_ip_elim_cost = NULL;
static int ip_cmp_elim_cost(const void* a, const void* b) {
  int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
  uint64_t cx = g_ip_elim_cost[x], cy = g_ip_elim_cost[y];
  if (cx != cy) return cx < cy ? -1 : 1;
  return x < y ? -1 : x > y ? 1 : 0;
}

/* Filtered occurrence count over one CSR span (inprocess.cpp:728-742). */
static bool ip_filtered_count(CfSolver* s, size_t span_index, size_t* out) {
  size_t count = 0;
  *out = 0;
  if (span_index >= s->occ_counts.len) return true;
  size_t len = s->occ_counts.data[span_index];
  uint32_t offset = s->occ_offsets.data[span_index];
  for (size_t i = 0; i < len; i++) {
    s->stats.slice_scan_steps++;
    int32_t id = s->occ_entries.data[offset + i];
    if (id < 0 || id >= (int32_t)s->clauses_len) continue;
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->learned || clause->native_reason) continue;
    if (++count > CF_IP_ELIM_OCC_LIMIT) break;
  }
  *out = count;
  return true;
}
/* collect_filtered lambda (inprocess.cpp:814-828). */
static bool ip_collect_filtered(CfSolver* s, CfIntVec* list, size_t span_index) {
  list->len = 0;
  if (span_index >= s->occ_counts.len) return true;
  size_t len = s->occ_counts.data[span_index];
  uint32_t offset = s->occ_offsets.data[span_index];
  for (size_t i = 0; i < len; i++) {
    s->stats.slice_scan_steps++;
    int32_t id = s->occ_entries.data[offset + i];
    if (id < 0 || id >= (int32_t)s->clauses_len) continue;
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || clause->learned || clause->native_reason) continue;
    if (!CfIntVec_push(list, id)) return ip_fail(s);
    if (list->len > CF_IP_ELIM_OCC_LIMIT) break;
  }
  return true;
}
/* purge_learned_over lambda (inprocess.cpp:837-851). */
static bool ip_purge_learned_over(CfSolver* s, size_t index) {
  size_t spans[2] = {2 * index, 2 * index + 1};
  for (int k = 0; k < 2; k++) {
    size_t span_index = spans[k];
    if (span_index >= s->occ_counts.len) continue;
    size_t len = s->occ_counts.data[span_index];
    uint32_t offset = s->occ_offsets.data[span_index];
    s->stats.eliminate_steps += len;
    s->stats.slice_scan_steps += len;
    for (size_t i = 0; i < len; i++) {
      int32_t id = s->occ_entries.data[offset + i];
      if (id < 0 || id >= (int32_t)s->clauses_len) continue;
      const CfClause* clause = &s->clauses[id];
      if (!clause->deleted && clause->learned) {
        if (!cf_ip_delete_clause(s, id)) return false;
      }
    }
  }
  return true;
}

static bool ip_eliminate(CfSolver* s, uint64_t budget, int32_t bound) {
  CfIntVec candidates = {0};
  CfU64Vec cost = {0};
  CfIntVec positive = {0};
  CfIntVec negative = {0};
  CfIntVec resolvent = {0};
  CfU8Vec gate_positive = {0};
  CfU8Vec gate_negative = {0};
  CfIntVec unit_lits = {0};
  CfI64Vec unit_refs = {0};
  CfIntVec all = {0};
  CfIntVec vars_c = {0};
  CfIntVec vars_d = {0};
  CfU32Vec masks = {0};
  CfIntVec members = {0};
  IpElimCtx ctx;
  bool ok = true;
  /* cfull stores no native AMO constraints (unreachable stub), so
   * upstream's early return on native constraints is vacuous. */
  if (!ip_ensure_occ(s)) return false;
  {
    size_t litcount = 2 * (size_t)s->variable_count;
    if (litcount > 0 && s->inprocess_mark.len < litcount &&
        !cf_u32vec_resize(&s->inprocess_mark, litcount))
      return ip_fail(s);
  }
  if (s->variable_count > 0 && !cf_u64vec_resize(&cost, (size_t)s->variable_count)) {
    ip_fail(s);
    goto done;
  }
  for (int32_t v = 0; v < s->variable_count; v++) {
    size_t index = (size_t)v;
    if (ip_var_value(s, v) != 0) continue;
    if (index < s->frozen.len && s->frozen.data[index]) continue;
    if (index < s->eliminated.len && s->eliminated.data[index]) continue;
    if (index < s->variable_active.len &&
        s->variable_active.data[index] == CF_VAR_INACTIVE)
      continue;
    size_t pos_count = 0, neg_count = 0;
    ip_filtered_count(s, 2 * index, &pos_count);
    if (pos_count > CF_IP_ELIM_OCC_LIMIT) continue;
    ip_filtered_count(s, 2 * index + 1, &neg_count);
    if (neg_count > CF_IP_ELIM_OCC_LIMIT) continue;
    if (pos_count + neg_count == 0) continue;
    cost.data[index] = (uint64_t)pos_count * (uint64_t)neg_count;
    if (!CfIntVec_push(&candidates, v)) { ip_fail(s); goto done; }
  }
  if (candidates.len > 1) {
    const uint64_t* saved_cost = g_ip_elim_cost;
    g_ip_elim_cost = cost.data;
    qsort(candidates.data, candidates.len, sizeof(int32_t), ip_cmp_elim_cost);
    g_ip_elim_cost = saved_cost;
  }
  if (s->elim_fail_bound.len < (size_t)s->variable_count) {
    size_t old_len = s->elim_fail_bound.len;
    if (!cf_intvec_resize(&s->elim_fail_bound, (size_t)s->variable_count) ||
        !cf_intvec_resize(&s->elim_fail_occ, (size_t)s->variable_count)) {
      ip_fail(s);
      goto done;
    }
    for (size_t i = old_len; i < (size_t)s->variable_count; i++) {
      s->elim_fail_bound.data[i] = -1;
      s->elim_fail_occ.data[i] = -1;
    }
  }
  ctx.s = s;
  ctx.steps = 0;
  ctx.budget = budget;
  ctx.gate_over_budget = false;
  ctx.resolvent = &resolvent;
  {
    size_t eliminated_this_round = 0;
    for (size_t ci = 0; ci < candidates.len; ci++) {
      int32_t v = candidates.data[ci];
      if (ctx.steps > budget || unit_lits.len > 0 ||
          (s->inprocess.eliminate_per_round != 0 &&
           eliminated_this_round >= s->inprocess.eliminate_per_round) ||
          cf_solver_is_interrupted(s))
        break;
      size_t index = (size_t)v;
      if (ip_var_value(s, v) != 0) continue;
      if (index < s->eliminated.len && s->eliminated.data[index]) continue;
      if (!ip_ensure_occ(s)) { ok = false; goto done; }
      int32_t pivot = v + 1;
      if (!ip_collect_filtered(s, &positive, 2 * index) ||
          !ip_collect_filtered(s, &negative, 2 * index + 1)) {
        ok = false;
        goto done;
      }
      if (positive.len == 0 && negative.len == 0) continue;
      if (positive.len > CF_IP_ELIM_OCC_LIMIT || negative.len > CF_IP_ELIM_OCC_LIMIT)
        continue;
      size_t occ_total = positive.len + negative.len;
      if (s->elim_fail_bound.data[index] >= 0 &&
          s->elim_fail_bound.data[index] >= bound &&
          s->elim_fail_occ.data[index] == (int32_t)occ_total) {
        ctx.steps += occ_total;
        s->stats.eliminate_steps += occ_total;
        continue;
      }
      {
        bool too_long = false;
        for (size_t q = 0; q < positive.len; q++)
          if (ip_csize(s, positive.data[q]) > CF_IP_ELIM_CLAUSE_LIMIT) too_long = true;
        for (size_t q = 0; q < negative.len; q++)
          if (ip_csize(s, negative.data[q]) > CF_IP_ELIM_CLAUSE_LIMIT) too_long = true;
        if (too_long) continue;
      }
      ctx.steps += positive.len + negative.len;
      s->stats.eliminate_steps += positive.len + negative.len;
      ctx.gate_over_budget = false;
      if (!cf_u8vec_resize(&gate_positive, positive.len ? positive.len : 1) ||
          !cf_u8vec_resize(&gate_negative, negative.len ? negative.len : 1)) {
        ip_fail(s);
        goto done;
      }
      memset(gate_positive.data, 0, (positive.len ? positive.len : 1));
      memset(gate_negative.data, 0, (negative.len ? negative.len : 1));
      bool gate = false;
      /* AND / equivalence gate detection. */
      for (int side = 0; side < 2 && !gate && !ctx.gate_over_budget; side++) {
        int32_t output = side == 0 ? pivot : -pivot;
        CfIntVec* binaries = side == 0 ? &negative : &positive;
        CfIntVec* longs = side == 0 ? &positive : &negative;
        CfU8Vec* binary_gate = side == 0 ? &gate_negative : &gate_positive;
        CfU8Vec* long_gate = side == 0 ? &gate_positive : &gate_negative;
        if (!ip_new_stamp(s)) goto done;
        for (size_t q = 0; q < binaries->len; q++) {
          int32_t bid = binaries->data[q];
          ip_charge_gate(&ctx, ip_csize(s, bid) == 2 ? 2 : 1);
          if (ctx.gate_over_budget) break;
          if (ip_csize(s, bid) != 2) continue;
          int32_t a = ip_clit(s, bid, 0) == -output ? ip_clit(s, bid, 1)
                                                     : ip_clit(s, bid, 0);
          ip_mark(s, a);
        }
        for (size_t i2 = 0; i2 < longs->len && !gate && !ctx.gate_over_budget; i2++) {
          bool all_lits = true;
          const int32_t* span = ip_span(s, longs->data[i2]);
          uint32_t sz = ip_csize(s, longs->data[i2]);
          for (uint32_t q = 0; q < sz; q++) {
            int32_t lit = span[q];
            ip_charge_gate(&ctx, 1);
            if (ctx.gate_over_budget) { all_lits = false; break; }
            if (lit != output && !ip_marked(s, -lit)) { all_lits = false; break; }
          }
          if (!all_lits) continue;
          gate = true;
          long_gate->data[i2] = 1;
          if (!ip_new_stamp(s)) goto done;
          {
            const int32_t* span2 = ip_span(s, longs->data[i2]);
            uint32_t sz2 = ip_csize(s, longs->data[i2]);
            for (uint32_t q = 0; q < sz2; q++) {
              int32_t lit = span2[q];
              ip_charge_gate(&ctx, 1);
              if (lit != output) ip_mark(s, -lit);
            }
          }
          for (size_t j = 0; j < binaries->len; j++) {
            int32_t bid = binaries->data[j];
            ip_charge_gate(&ctx, ip_csize(s, bid) == 2 ? 2 : 1);
            if (ctx.gate_over_budget) break;
            if (ip_csize(s, bid) != 2) continue;
            int32_t a = ip_clit(s, bid, 0) == -output ? ip_clit(s, bid, 1)
                                                       : ip_clit(s, bid, 0);
            if (!ip_marked(s, a)) continue;
            binary_gate->data[j] = 1;
            int32_t aidx = cf_literal_index_of(a);
            if (aidx >= 0 && (size_t)aidx < s->inprocess_mark.len)
              s->inprocess_mark.data[aidx] = 0;
          }
        }
      }
      /* ITE gate detection. */
      if (!gate && !ctx.gate_over_budget) {
        size_t ternary_positive = 0, ternary_negative = 0;
        for (size_t q = 0; q < positive.len; q++)
          if (ip_csize(s, positive.data[q]) == 3) ternary_positive++;
        for (size_t q = 0; q < negative.len; q++)
          if (ip_csize(s, negative.data[q]) == 3) ternary_negative++;
        ip_charge_gate(&ctx, positive.len + negative.len);
        if (ternary_positive >= 2 && ternary_negative >= 2 && !ctx.gate_over_budget) {
          for (size_t i2 = 0; i2 < negative.len && !gate && !ctx.gate_over_budget;
               i2++) {
            int32_t x1 = 0, y1 = 0;
            if (!ip_ternary_other(&ctx, negative.data[i2], -pivot, &x1, &y1)) continue;
            for (int swap = 0; swap < 2 && !gate && !ctx.gate_over_budget; swap++) {
              int32_t condition = swap ? y1 : x1;
              int32_t then1 = swap ? x1 : y1;
              for (size_t j = i2 + 1; j < negative.len && !gate && !ctx.gate_over_budget;
                   j++) {
                int32_t x2 = 0, y2 = 0;
                if (!ip_ternary_other(&ctx, negative.data[j], -pivot, &x2, &y2))
                  continue;
                int32_t else1 = 0;
                if (x2 == -condition)
                  else1 = y2;
                else if (y2 == -condition)
                  else1 = x2;
                else
                  continue;
                if (ip_abs(else1) == ip_abs(then1) ||
                    ip_abs(else1) == ip_abs(condition))
                  continue;
                int32_t k1 = ip_find_ternary(&ctx, &positive, pivot, condition, -then1);
                if (k1 < 0) continue;
                int32_t k2 =
                    ip_find_ternary(&ctx, &positive, pivot, -condition, -else1);
                if (k2 < 0) continue;
                gate = true;
                gate_negative.data[i2] = 1;
                gate_negative.data[j] = 1;
                gate_positive.data[k1] = 1;
                gate_positive.data[k2] = 1;
              }
            }
          }
        }
      }
      /* XOR gate detection over k <= 3 other variables. */
      {
        bool xor_possible = false;
        if (!gate && !ctx.gate_over_budget && positive.len + negative.len <= 64) {
          size_t size3_clauses = 0, size4_clauses = 0;
          for (size_t q = 0; q < positive.len; q++) {
            uint32_t sz = ip_csize(s, positive.data[q]);
            if (sz == 3)
              size3_clauses++;
            else if (sz == 4)
              size4_clauses++;
          }
          for (size_t q = 0; q < negative.len; q++) {
            uint32_t sz = ip_csize(s, negative.data[q]);
            if (sz == 3)
              size3_clauses++;
            else if (sz == 4)
              size4_clauses++;
          }
          ip_charge_gate(&ctx, positive.len + negative.len);
          xor_possible = size3_clauses >= 4 || size4_clauses >= 8;
        }
        if (!gate && !ctx.gate_over_budget && xor_possible &&
            positive.len + negative.len <= 64) {
          all.len = 0;
          for (size_t q = 0; q < positive.len; q++)
            if (!CfIntVec_push(&all, positive.data[q])) { ip_fail(s); goto done; }
          for (size_t q = 0; q < negative.len; q++)
            if (!CfIntVec_push(&all, negative.data[q])) { ip_fail(s); goto done; }
          for (size_t i2 = 0; i2 < all.len && !gate && !ctx.gate_over_budget; i2++) {
            uint32_t size = ip_csize(s, all.data[i2]);
            ip_charge_gate(&ctx, 1);
            if (ctx.gate_over_budget) break;
            if (size < 3 || size > 4) continue;
            vars_c.len = 0;
            int parity = 0;
            {
              const int32_t* span = ip_span(s, all.data[i2]);
              for (uint32_t q = 0; q < size; q++) {
                ip_charge_gate(&ctx, 1);
                if (!CfIntVec_push(&vars_c, ip_abs(span[q]))) { ip_fail(s); goto done; }
                if (span[q] < 0) parity ^= 1;
              }
            }
            if (ctx.gate_over_budget) break;
            if (vars_c.len > 1)
              qsort(vars_c.data, vars_c.len, sizeof(int32_t), ip_cmp_int_plain_ip);
            size_t needed = (size_t)1 << (size - 1);
            masks.len = 0;
            members.len = 0;
            for (size_t j = 0; j < all.len && !ctx.gate_over_budget; j++) {
              ip_charge_gate(&ctx, 1);
              if (ctx.gate_over_budget) break;
              if (ip_csize(s, all.data[j]) != size) continue;
              vars_d.len = 0;
              int parity_d = 0;
              {
                const int32_t* span = ip_span(s, all.data[j]);
                for (uint32_t q = 0; q < size; q++) {
                  ip_charge_gate(&ctx, 1);
                  if (!CfIntVec_push(&vars_d, ip_abs(span[q]))) {
                    ip_fail(s);
                    goto done;
                  }
                  if (span[q] < 0) parity_d ^= 1;
                }
              }
              if (ctx.gate_over_budget) break;
              if (vars_d.len > 1)
                qsort(vars_d.data, vars_d.len, sizeof(int32_t), ip_cmp_int_plain_ip);
              if (vars_d.len != vars_c.len || parity_d != parity) continue;
              {
                bool same_vars = true;
                for (size_t q = 0; q < vars_c.len; q++)
                  if (vars_d.data[q] != vars_c.data[q]) same_vars = false;
                if (!same_vars) continue;
              }
              uint32_t m = 0;
              {
                const int32_t* span = ip_span(s, all.data[j]);
                for (uint32_t q = 0; q < size; q++) {
                  ip_charge_gate(&ctx, 1);
                  int32_t av = ip_abs(span[q]);
                  size_t at = 0;
                  while (at < vars_c.len && vars_c.data[at] < av) at++;
                  if (span[q] < 0) m |= 1u << at;
                }
              }
              if (ctx.gate_over_budget) break;
              {
                bool dup = false;
                for (size_t q = 0; q < masks.len; q++)
                  if (masks.data[q] == m) dup = true;
                if (dup) continue;
              }
              if (!CfU32Vec_push(&masks, m) || !CfIntVec_push(&members, (int32_t)j)) {
                ip_fail(s);
                goto done;
              }
            }
            if (ctx.gate_over_budget) break;
            if (masks.len != needed) continue;
            gate = true;
            for (size_t q = 0; q < members.len; q++) {
              size_t j = (size_t)members.data[q];
              if (j < positive.len)
                gate_positive.data[j] = 1;
              else
                gate_negative.data[j - positive.len] = 1;
            }
          }
        }
      }
      if (ctx.gate_over_budget) continue;
      /* Count resolvents against the bound. */
      {
        size_t limit =
            positive.len + negative.len + (size_t)(bound > 0 ? bound : 0);
        size_t count = 0;
        bool give_up = false;
        for (size_t i2 = 0; i2 < positive.len && !give_up; i2++) {
          for (size_t j = 0; j < negative.len; j++) {
            if (gate && gate_positive.data[i2] == gate_negative.data[j]) continue;
            if (!ip_elim_resolve(&ctx, positive.data[i2], negative.data[j], pivot)) {
              if (s->terminal_error) { ok = false; goto done; }
              continue;
            }
            if (resolvent.len > CF_IP_ELIM_CLAUSE_LIMIT) { give_up = true; break; }
            bool root_assigned = false;
            for (size_t q = 0; q < resolvent.len; q++)
              if (ip_fast_value(s, resolvent.data[q]) != 0) root_assigned = true;
            if (root_assigned) { give_up = true; break; }
            if (++count > limit) { give_up = true; break; }
          }
        }
        if (give_up) {
          s->elim_fail_bound.data[index] = bound;
          s->elim_fail_occ.data[index] = (int32_t)occ_total;
          continue;
        }
      }
      /* Eliminate. */
      if (gate) s->stats.gates++;
      for (size_t i2 = 0; i2 < positive.len; i2++) {
        for (size_t j = 0; j < negative.len; j++) {
          if (gate && gate_positive.data[i2] == gate_negative.data[j]) continue;
          if (!ip_elim_resolve(&ctx, positive.data[i2], negative.data[j], pivot)) {
            if (s->terminal_error) { ok = false; goto done; }
            continue;
          }
          int64_t ref = 0;
          if (s->lrup_enabled) {
            int64_t hints[2];
            if (!cf_ip_lrup_ref(s, positive.data[i2], &hints[0]) ||
                !cf_ip_lrup_ref(s, negative.data[j], &hints[1])) {
              ok = false;
              goto done;
            }
            ref = cf_ip_lrup_add(s, resolvent.data, resolvent.len, hints, 2);
            if (ref == 0) { ok = false; goto done; }
          }
          s->stats.resolvents++;
          if (resolvent.len == 0) {
            s->consistent = false;
            ok = false;
            goto done;
          }
          if (resolvent.len == 1) {
            if (!CfIntVec_push(&unit_lits, resolvent.data[0])) {
              ip_fail(s);
              goto done;
            }
            if (!CfI64Vec_push(&unit_refs, ref)) { ip_fail(s); goto done; }
            continue;
          }
          if (cf_ip_add_derived(s, resolvent.data, resolvent.len, false, 0, ref) < 0) {
            ok = false;
            goto done;
          }
        }
      }
      for (int side = 0; side < 2; side++) {
        CfIntVec* list = side == 0 ? &positive : &negative;
        int32_t witness = side == 0 ? pivot : -pivot;
        for (size_t q = 0; q < list->len; q++) {
          int32_t cid = list->data[q];
          if (!CfU64Vec_push(&s->extension_starts, s->extension.len)) {
            ip_fail(s);
            goto done;
          }
          if (!CfIntVec_push(&s->extension, witness)) { ip_fail(s); goto done; }
          {
            const int32_t* span = ip_span(s, cid);
            uint32_t sz = ip_csize(s, cid);
            for (uint32_t qq = 0; qq < sz; qq++) {
              if (!CfIntVec_push(&s->extension, span[qq])) { ip_fail(s); goto done; }
            }
          }
          if (!cf_ip_delete_clause(s, cid)) { ok = false; goto done; }
        }
      }
      s->eliminated.data[index] = 1;
      if (!ip_purge_learned_over(s, index)) { ok = false; goto done; }
      s->variable_active.data[index] = CF_VAR_INACTIVE;
      cf_ip_remove_heap_entry(s, v);
      s->stats.eliminated_variables++;
      eliminated_this_round++;
    }
  }
  cf_ip_prune_deleted_binary(s);
  for (size_t q = 0; q < unit_lits.len; q++) {
    int32_t lit = unit_lits.data[q];
    if (ip_fast_value(s, lit) > 0) continue;
    if (!ip_learn_root_unit(s, lit, unit_refs.data[q], false)) { ok = false; goto done; }
  }
done:
  CfIntVec_free(&candidates);
  CfU64Vec_free(&cost);
  CfIntVec_free(&positive);
  CfIntVec_free(&negative);
  CfIntVec_free(&resolvent);
  CfU8Vec_free(&gate_positive);
  CfU8Vec_free(&gate_negative);
  CfIntVec_free(&unit_lits);
  CfI64Vec_free(&unit_refs);
  CfIntVec_free(&all);
  CfIntVec_free(&vars_c);
  CfIntVec_free(&vars_d);
  CfU32Vec_free(&masks);
  CfIntVec_free(&members);
  return ok && !s->terminal_error && s->consistent;
}

/* ---------- substitute_equivalences (inprocess.cpp:1175-1403) ---------- */
typedef struct {
  CfSolver* s;
  CfU64Vec* parent;
  CfIntVec* parent_reason;
  CfU32Vec* seen_stamp;
  uint32_t stamp;
  CfU64Vec* queue;
  const CfIntVec* component;
} IpSubstCtx;

static bool ip_subst_usable(const CfSolver* s, int32_t lit) {
  int32_t av = ip_abs(lit);
  if (av < 1 || av > s->variable_count) return false;
  size_t v = (size_t)(av - 1);
  return ip_fast_value(s, lit) == 0 &&
         !(v < s->eliminated.len && s->eliminated.data[v]) &&
         !(v < s->variable_active.len &&
           s->variable_active.data[v] == CF_VAR_INACTIVE);
}
/* BFS path hints inside one SCC (inprocess.cpp:1257-1282). */
static bool ip_path_hints(IpSubstCtx* ctx, int32_t from, int32_t to,
                          CfI64Vec* out_hints) {
  CfSolver* s = ctx->s;
  out_hints->len = 0;
  size_t source = (size_t)cf_literal_index_of(from);
  size_t target = (size_t)cf_literal_index_of(to);
  int32_t scc = ctx->component->data[source];
  if (++ctx->stamp == 0) {
    memset(ctx->seen_stamp->data, 0, ctx->seen_stamp->len * sizeof(uint32_t));
    ctx->stamp = 1;
  }
  uint32_t stamp = ctx->stamp;
  ctx->queue->len = 0;
  if (!CfU64Vec_push(ctx->queue, source)) return ip_fail(s);
  ctx->seen_stamp->data[source] = stamp;
  for (size_t head = 0; head < ctx->queue->len && ctx->seen_stamp->data[target] != stamp;
       head++) {
    size_t u = (size_t)ctx->queue->data[head];
    CfWatchSegment* seg = &s->watch_lists[u].binary;
    uint32_t bbegin = seg->begin;
    uint32_t bsize = seg->size;
    for (uint32_t e = 0; e < bsize; e++) {
      CfBinaryImplication imp = s->binary_pool[bbegin + e];
      if (!ip_subst_usable(s, imp.implied)) continue;
      size_t w = (size_t)cf_literal_index_of(imp.implied);
      if (w >= (size_t)ctx->component->len || ctx->component->data[w] != scc) continue;
      if (ctx->seen_stamp->data[w] == stamp) continue;
      ctx->seen_stamp->data[w] = stamp;
      ctx->parent->data[w] = (uint64_t)u;
      ctx->parent_reason->data[w] = imp.reason;
      if (!CfU64Vec_push(ctx->queue, (uint64_t)w)) return ip_fail(s);
    }
  }
  if (ctx->seen_stamp->data[target] != stamp) return ip_fail(s);
  {
    /* collect reasons target->source reversed */
    CfI64Vec rev = {0};
    for (size_t at = target; at != source; at = (size_t)ctx->parent->data[at]) {
      int64_t rref = 0;
      int32_t reason = ctx->parent_reason->data[at];
      if (!cf_ip_lrup_ref(s, reason, &rref)) {
        CfI64Vec_free(&rev);
        return false;
      }
      if (!CfI64Vec_push(&rev, rref)) {
        CfI64Vec_free(&rev);
        return ip_fail(s);
      }
    }
    for (size_t i = rev.len; i > 0; i--) {
      if (!CfI64Vec_push(out_hints, rev.data[i - 1])) {
        CfI64Vec_free(&rev);
        return ip_fail(s);
      }
    }
    CfI64Vec_free(&rev);
  }
  return true;
}

static bool ip_substitute(CfSolver* s) {
  /* cfull stores no native AMO constraints: that early return is
   * vacuous here (see ip_eliminate). */
  CfIntVec order = {0};
  CfIntVec low = {0};
  CfIntVec component = {0};
  CfU8Vec on_stack = {0};
  CfU64Vec edge = {0};
  CfU64Vec stack = {0};
  CfU64Vec call = {0};
  CfIntVec image = {0};
  CfU8Vec handled = {0};
  CfIntVec replaced = {0};
  CfI64Vec implies_image = {0};
  CfI64Vec implied_by_image = {0};
  CfIntVec fresh_literals = {0};
  CfI64Vec hints = {0};
  CfI64Vec hintbuf = {0};
  CfIntVec unit_lits = {0};
  CfI64Vec unit_refs = {0};
  CfU64Vec parent = {0};
  CfIntVec parent_reason = {0};
  CfU32Vec seen_stamp = {0};
  CfU64Vec queuev = {0};
  CfIntVec* members = NULL;
  bool ok = true;
  size_t components = 0;
  bool nontrivial = false;
  if (s->variable_count == 0) return true;
  cf_ip_prune_deleted_binary(s);
  {
    size_t nodes = 2 * (size_t)s->variable_count;
    if (!cf_intvec_resize(&order, nodes) || !cf_intvec_resize(&low, nodes) ||
        !cf_intvec_resize(&component, nodes) ||
        !cf_u8vec_resize(&on_stack, nodes) || !cf_u64vec_resize(&edge, nodes)) {
      ip_fail(s);
      goto done;
    }
    for (size_t i = 0; i < nodes; i++) {
      order.data[i] = -1;
      component.data[i] = -1;
    }
    /* Iterative Tarjan (inprocess.cpp:1206-1243). */
    int32_t counter = 0;
    int32_t ncomp = 0;
    for (size_t root = 0; root < nodes; root++) {
      int32_t root_lit =
          (root & 1) != 0 ? -((int32_t)(root / 2) + 1) : (int32_t)(root / 2) + 1;
      if (order.data[root] >= 0 || s->watch_lists[root].binary.size == 0 ||
          !ip_subst_usable(s, root_lit))
        continue;
      order.data[root] = low.data[root] = counter++;
      if (!CfU64Vec_push(&stack, (uint64_t)root)) { ip_fail(s); goto done; }
      on_stack.data[root] = 1;
      if (!CfU64Vec_push(&call, (uint64_t)root)) { ip_fail(s); goto done; }
      while (call.len > 0) {
        size_t u = (size_t)call.data[call.len - 1];
        CfWatchSegment* seg = &s->watch_lists[u].binary;
        if (edge.data[u] < seg->size) {
          uint32_t eidx = (uint32_t)edge.data[u]++;
          CfBinaryImplication imp = s->binary_pool[seg->begin + eidx];
          int32_t implied = imp.implied;
          if (!ip_subst_usable(s, implied)) continue;
          size_t w = (size_t)cf_literal_index_of(implied);
          if (order.data[w] < 0) {
            order.data[w] = low.data[w] = counter++;
            if (!CfU64Vec_push(&stack, (uint64_t)w)) { ip_fail(s); goto done; }
            on_stack.data[w] = 1;
            if (!CfU64Vec_push(&call, (uint64_t)w)) { ip_fail(s); goto done; }
          } else if (on_stack.data[w]) {
            if (order.data[w] < low.data[u]) low.data[u] = order.data[w];
          }
          continue;
        }
        call.len--;
        if (call.len > 0) {
          size_t top = (size_t)call.data[call.len - 1];
          if (low.data[u] < low.data[top]) low.data[top] = low.data[u];
        }
        if (low.data[u] != order.data[u]) continue;
        size_t sz = 0;
        size_t w = 0;
        do {
          w = (size_t)stack.data[stack.len - 1];
          stack.len--;
          on_stack.data[w] = 0;
          component.data[w] = ncomp;
          sz++;
        } while (w != u);
        if (sz > 1) nontrivial = true;
        ncomp++;
      }
    }
    components = (size_t)ncomp;
    if (!nontrivial) goto done;
    members = (CfIntVec*)cfp_calloc(components ? components : 1, sizeof(CfIntVec));
    if (members == NULL) { ip_fail(s); goto done; }
    for (size_t node = 0; node < nodes; node++) {
      if (component.data[node] >= 0) {
        if (!CfIntVec_push(&members[component.data[node]], (int32_t)node)) {
          ip_fail(s);
          goto done;
        }
      }
    }
    if (!cf_u64vec_resize(&parent, nodes) ||
        !cf_intvec_resize(&parent_reason, nodes) ||
        !cf_u32vec_resize(&seen_stamp, nodes)) {
      ip_fail(s);
      goto done;
    }
    memset(parent_reason.data, 0xFF, nodes * sizeof(int32_t));
  }
  {
    IpSubstCtx ctx;
    ctx.s = s;
    ctx.parent = &parent;
    ctx.parent_reason = &parent_reason;
    ctx.seen_stamp = &seen_stamp;
    ctx.stamp = 0;
    ctx.queue = &queuev;
    ctx.component = &component;
    size_t nodes = 2 * (size_t)s->variable_count;
    /* A literal equivalent to its negation refutes the formula. */
    for (size_t node = 0; node + 1 < nodes; node += 2) {
      if (component.data[node] < 0 || component.data[node] != component.data[node + 1])
        continue;
      int32_t lit = (int32_t)(node / 2) + 1;
      int64_t ref = 0;
      if (s->lrup_enabled) {
        int32_t lemma[1] = {-lit};
        if (!ip_path_hints(&ctx, lit, -lit, &hintbuf)) { ok = false; goto done; }
        ref = cf_ip_lrup_add(s, lemma, 1, hintbuf.data, hintbuf.len);
        if (ref == 0) { ok = false; goto done; }
      }
      ok = ip_learn_root_unit(s, -lit, ref, false);
      goto done;
    }
    /* Representatives: image[v] is the literal replacing +(v+1). */
    if (!cf_intvec_resize(&image, (size_t)s->variable_count) ||
        !cf_u8vec_resize(&handled, (size_t)s->variable_count)) {
      ip_fail(s);
      goto done;
    }
    for (size_t ci = 0; ci < components; ci++) {
      CfIntVec* scc = &members[ci];
      if (scc->len < 2) continue;
      {
        int32_t first_node = scc->data[0];
        int32_t first_lit =
            (first_node & 1) != 0 ? -((first_node / 2) + 1) : (first_node / 2) + 1;
        if (handled.data[ip_abs(first_lit) - 1]) continue;
      }
      int32_t representative = 0;
      for (size_t q = 0; q < scc->len; q++) {
        int32_t node = scc->data[q];
        int32_t lit = (node & 1) != 0 ? -((node / 2) + 1) : (node / 2) + 1;
        size_t v = (size_t)(ip_abs(lit) - 1);
        if (v < s->frozen.len && s->frozen.data[v]) { representative = lit; break; }
        if (representative == 0 || ip_abs(lit) < ip_abs(representative))
          representative = lit;
      }
      for (size_t q = 0; q < scc->len; q++) {
        int32_t node = scc->data[q];
        int32_t lit = (node & 1) != 0 ? -((node / 2) + 1) : (node / 2) + 1;
        size_t v = (size_t)(ip_abs(lit) - 1);
        handled.data[v] = 1;
        if (lit == representative) continue;
        if (v < s->frozen.len && s->frozen.data[v]) continue;
        image.data[v] = lit > 0 ? representative : -representative;
        if (!CfIntVec_push(&replaced, (int32_t)v + 1)) { ip_fail(s); goto done; }
      }
    }
    if (replaced.len == 0) goto done;
    if (!cf_i64vec_resize(&implies_image, (size_t)s->variable_count) ||
        !cf_i64vec_resize(&implied_by_image, (size_t)s->variable_count)) {
      ip_fail(s);
      goto done;
    }
    if (s->lrup_enabled) {
      for (size_t q = 0; q < replaced.len; q++) {
        int32_t x = replaced.data[q];
        int32_t r = image.data[x - 1];
        int32_t lemma1[2] = {-x, r};
        int32_t lemma2[2] = {x, -r};
        int64_t ref1, ref2;
        if (!ip_path_hints(&ctx, x, r, &hintbuf)) { ok = false; goto done; }
        ref1 = cf_ip_lrup_add(s, lemma1, 2, hintbuf.data, hintbuf.len);
        if (ref1 == 0) { ok = false; goto done; }
        implies_image.data[x - 1] = ref1;
        if (!ip_path_hints(&ctx, r, x, &hintbuf)) { ok = false; goto done; }
        ref2 = cf_ip_lrup_add(s, lemma2, 2, hintbuf.data, hintbuf.len);
        if (ref2 == 0) { ok = false; goto done; }
        implied_by_image.data[x - 1] = ref2;
      }
    }
    /* Rewrite every touched, root-unsatisfied clause. */
    {
      size_t count = s->clauses_len;
      for (size_t id = 0; id < count; id++) {
        if (s->clauses[id].deleted || s->clauses[id].native_reason) continue;
        bool touched = false, satisfied = false;
        {
          const int32_t* span = ip_span(s, (int32_t)id);
          uint32_t sz = ip_csize(s, (int32_t)id);
          for (uint32_t qq = 0; qq < sz; qq++) {
            int32_t lit = span[qq];
            if (ip_fast_value(s, lit) > 0) satisfied = true;
            if (image.data[ip_abs(lit) - 1] != 0) touched = true;
          }
        }
        if (!touched || satisfied) continue;
        fresh_literals.len = 0;
        hints.len = 0;
        bool tautology = false;
        {
          const int32_t* span = ip_span(s, (int32_t)id);
          uint32_t sz = ip_csize(s, (int32_t)id);
          for (uint32_t qq = 0; qq < sz && !tautology; qq++) {
            int32_t lit = span[qq];
            size_t v = (size_t)(ip_abs(lit) - 1);
            int32_t mapped = lit;
            if (image.data[v] != 0) {
              mapped = lit > 0 ? image.data[v] : -image.data[v];
              if (s->lrup_enabled) {
                int64_t h = lit > 0 ? implies_image.data[v] : implied_by_image.data[v];
                if (!CfI64Vec_push(&hints, h)) { ip_fail(s); goto done; }
              }
            }
            bool has_neg = false, has_pos = false;
            for (size_t w = 0; w < fresh_literals.len; w++) {
              if (fresh_literals.data[w] == -mapped) has_neg = true;
              if (fresh_literals.data[w] == mapped) has_pos = true;
            }
            if (has_neg) { tautology = true; break; }
            if (!has_pos) {
              if (!CfIntVec_push(&fresh_literals, mapped)) { ip_fail(s); goto done; }
            }
          }
        }
        {
          bool old_learned = s->clauses[id].learned;
          int32_t old_lbd = s->clauses[id].lbd;
          uint8_t old_used = s->clauses[id].used;
          if (tautology) {
            if (!cf_ip_delete_clause(s, (int32_t)id)) { ok = false; goto done; }
            continue;
          }
          int64_t ref = 0;
          if (s->lrup_enabled) {
            int64_t idref = 0;
            if (!cf_ip_lrup_ref(s, (int32_t)id, &idref)) { ok = false; goto done; }
            if (!CfI64Vec_push(&hints, idref)) { ip_fail(s); goto done; }
            ref = cf_ip_lrup_add(s, fresh_literals.data, fresh_literals.len,
                                 hints.data, hints.len);
            if (ref == 0) { ok = false; goto done; }
          }
          if (fresh_literals.len == 1) {
            if (!CfIntVec_push(&unit_lits, fresh_literals.data[0]) ||
                !CfI64Vec_push(&unit_refs, ref)) {
              ip_fail(s);
              goto done;
            }
          } else {
            int32_t fl = (int32_t)fresh_literals.len;
            int32_t fresh = cf_ip_add_derived(s, fresh_literals.data,
                                              fresh_literals.len, old_learned,
                                              old_lbd < fl ? old_lbd : fl, ref);
            if (fresh < 0) { ok = false; goto done; }
            s->clauses[fresh].used = old_used;
          }
          if (!cf_ip_delete_clause(s, (int32_t)id)) { ok = false; goto done; }
        }
      }
    }
    for (size_t q = 0; q < replaced.len; q++) {
      int32_t x = replaced.data[q];
      size_t v = (size_t)(x - 1);
      int32_t r = image.data[v];
      int32_t e1[3] = {x, x, -r};
      int32_t e2[3] = {-x, -x, r};
      for (int e = 0; e < 2; e++) {
        if (!CfU64Vec_push(&s->extension_starts, s->extension.len)) {
          ip_fail(s);
          goto done;
        }
        for (int qq = 0; qq < 3; qq++) {
          if (!CfIntVec_push(&s->extension, e == 0 ? e1[qq] : e2[qq])) {
            ip_fail(s);
            goto done;
          }
        }
      }
      s->eliminated.data[v] = 1;
      s->variable_active.data[v] = CF_VAR_INACTIVE;
      cf_ip_remove_heap_entry(s, x - 1);
      s->stats.substituted_variables++;
    }
    cf_ip_prune_deleted_binary(s);
    for (size_t q = 0; q < unit_lits.len; q++) {
      int32_t lit = unit_lits.data[q];
      if (ip_fast_value(s, lit) > 0) continue;
      if (!ip_learn_root_unit(s, lit, unit_refs.data[q], false)) {
        ok = false;
        goto done;
      }
    }
  }
done:
  if (members != NULL) {
    for (size_t i = 0; i < components; i++) CfIntVec_free(&members[i]);
    free(members);
  }
  CfIntVec_free(&order);
  CfIntVec_free(&low);
  CfIntVec_free(&component);
  CfU8Vec_free(&on_stack);
  CfU64Vec_free(&edge);
  CfU64Vec_free(&stack);
  CfU64Vec_free(&call);
  CfIntVec_free(&image);
  CfU8Vec_free(&handled);
  CfIntVec_free(&replaced);
  CfI64Vec_free(&implies_image);
  CfI64Vec_free(&implied_by_image);
  CfIntVec_free(&fresh_literals);
  CfI64Vec_free(&hints);
  CfI64Vec_free(&hintbuf);
  CfIntVec_free(&unit_lits);
  CfI64Vec_free(&unit_refs);
  CfU64Vec_free(&parent);
  CfIntVec_free(&parent_reason);
  CfU32Vec_free(&seen_stamp);
  CfU64Vec_free(&queuev);
  return ok && !s->terminal_error && s->consistent;
}

/* ---------- extend_model (inprocess.cpp:1407-1419) ---------- */
void cf_extend_model(CfSolver* s) {
  if (s == NULL) return;
  for (size_t k = s->extension_starts.len; k-- > 0;) {
    size_t begin = (size_t)s->extension_starts.data[k];
    size_t end = k + 1 < s->extension_starts.len
                     ? (size_t)s->extension_starts.data[k + 1]
                     : s->extension.len;
    if (begin >= s->extension.len || begin >= end) continue;
    int32_t witness = s->extension.data[begin];
    bool satisfied = false;
    for (size_t i = begin + 1; i < end && !satisfied; i++) {
      int32_t lit = s->extension.data[i];
      int32_t av = ip_abs(lit) - 1;
      if (av >= 0 && (size_t)av < s->model.len && s->model.data[av] == lit)
        satisfied = true;
    }
    if (!satisfied) {
      int32_t av = ip_abs(witness) - 1;
      if (av >= 0 && (size_t)av < s->model.len) s->model.data[av] = witness;
    }
  }
}

/* ---------- finish_inprocessing (inprocess.cpp:116-125) ---------- */
static void ip_finish(CfSolver* s) {
  cf_ip_prune_deleted_binary(s);
  size_t write = 0;
  for (size_t i = 0; i < s->live_long_learned.len; i++) {
    int32_t id = s->live_long_learned.data[i];
    if (id < 0 || (size_t)id >= s->clauses_len) continue;
    const CfClause* clause = &s->clauses[id];
    if (clause->deleted || !clause->learned || clause->size <= 2) continue;
    s->live_long_learned.data[write++] = id;
  }
  s->live_long_learned.len = write;
  (void)cf_ip_maybe_gc(s);
}

/* ---------- inprocess() round driver (inprocess.cpp:1421-1487) ---------- */
bool cf_run_inprocess(CfSolver* s, bool preprocessing) {
  CfI8Vec phases = {0};
  bool ok = true;
  if (s == NULL) return false;
  if (ip_decision_level(s) != 0) cf_cancel_until_pub(s, 0);
  s->stats.inprocess_rounds++;
  uint64_t propagations_before = s->stats.propagations;
  if (s->saved_phase.len > 0) {
    if (!CfI8Vec_reserve(&phases, s->saved_phase.len)) {
      ip_fail(s);
      return false;
    }
    memcpy(phases.data, s->saved_phase.data, s->saved_phase.len * sizeof(int8_t));
    phases.len = s->saved_phase.len;
  }
  s->inprocessing_active = true;
  {
    uint64_t search = s->stats.propagations >= s->search_propagations_mark
                          ? s->stats.propagations - s->search_propagations_mark
                          : 0;
    uint64_t size_reference = s->arena_len;
    uint64_t reference = preprocessing
                             ? (size_reference > 100000 ? size_reference : 100000)
                             : (search > 100000 ? search : 100000);
    ok = ip_root_simplify(s);
    if (ok && s->inprocess.probe) {
      size_t before = s->trail_len;
      ok = ip_probe(s, reference / 20 + 10000);
      if (ok && s->trail_len != before) ok = ip_root_simplify(s);
    }
    if (ok && s->inprocess.substitute) {
      size_t before = s->trail_len;
      ok = ip_substitute(s);
      if (ok && s->trail_len != before) ok = ip_root_simplify(s);
    }
    if (ok && s->inprocess.subsume) {
      size_t before = s->trail_len;
      ok = ip_subsume(s, reference / 2 + 100000);
      if (ok && s->trail_len != before) ok = ip_root_simplify(s);
    }
    if (ok && s->inprocess.eliminate && (preprocessing || s->inprocess_round % 2 == 1)) {
      int32_t bound;
      if (s->eliminate_round == 0) {
        bound = 0;
      } else {
        int shift = s->eliminate_round - 1 < 4 ? (int)(s->eliminate_round - 1) : 4;
        bound = 1 << shift;
        if (bound > 16) bound = 16;
      }
      s->eliminate_round++;
      size_t before = s->trail_len;
      ok = ip_eliminate(s, reference + 1000000, bound);
      if (ok && s->trail_len != before) ok = ip_root_simplify(s);
    }
    if (ok && s->inprocess.vivify && !preprocessing) {
      ok = ip_vivify(s, reference / 10 + 10000, true);
      if (ok) ok = ip_vivify(s, reference / 50 + 2000, false);
      if (ok) ok = ip_root_simplify(s);
    }
  }
  if (ip_decision_level(s) != 0) cf_cancel_until_pub(s, 0);
  s->inprocessing_active = false;
  if (phases.len == s->saved_phase.len && phases.len > 0)
    memcpy(s->saved_phase.data, phases.data, phases.len * sizeof(int8_t));
  CfI8Vec_free(&phases);
  if (ok) ip_finish(s);
  if (s->terminal_error) ok = false;
  s->stats.inprocess_propagations += s->stats.propagations - propagations_before;
  s->search_propagations_mark = s->stats.propagations;
  s->inprocess_round++;
  s->next_inprocess_at =
      s->stats.conflicts +
      (uint64_t)((double)s->inprocess_interval *
                 sqrt((double)s->inprocess_round));
  return ok;
}

/* ---------- stall sampler (synsat.cpp:1079-1126, 3781-3794) ---------- */
void cf_ip_arm_stall(CfSolver* s) {
  if (s == NULL || !s->stall_inprocess) return;
  s->stall_sample_conflicts = s->stats.conflicts;
  s->stall_sample_time_ns = cf_now_ns();
  s->stall_ema_rate = 0.0;
  s->stall_ema_valid = false;
  s->stall_seen_inprocess_round = s->inprocess_round;
  s->stall_last_inprocess_conflicts = s->stats.conflicts;
  s->next_stall_sample_at = s->stats.conflicts > UINT64_MAX - 256
                                ? UINT64_MAX
                                : s->stats.conflicts + 256;
}

void cf_ip_sample_stall(CfSolver* s) {
  if (s == NULL || !s->stall_inprocess) return;
  uint64_t now = cf_now_ns();
  uint64_t conflicts = s->stats.conflicts;
  if (s->inprocess_round != s->stall_seen_inprocess_round) {
    s->stall_seen_inprocess_round = s->inprocess_round;
    s->stall_last_inprocess_conflicts = conflicts;
  }
  double elapsed = now >= s->stall_sample_time_ns
                       ? (double)(now - s->stall_sample_time_ns) / 1000000000.0
                       : 0.0;
  uint64_t window_conflicts = conflicts >= s->stall_sample_conflicts
                                  ? conflicts - s->stall_sample_conflicts
                                  : 0;
  if (window_conflicts > 0 && elapsed > 0.0) {
    double window_rate = (double)window_conflicts / elapsed;
    bool triggered = false;
    if (s->stall_ema_valid && window_rate < 0.3 * s->stall_ema_rate &&
        cf_inprocessing_enabled(s) && conflicts >= s->stall_last_inprocess_conflicts &&
        conflicts - s->stall_last_inprocess_conflicts >= s->inprocess_interval &&
        conflicts < s->next_inprocess_at) {
      s->next_inprocess_at = conflicts;
      s->stats.stall_triggers++;
      triggered = true;
    }
    if (triggered || !s->stall_ema_valid) {
      s->stall_ema_rate = window_rate;
      s->stall_ema_valid = true;
    } else {
      s->stall_ema_rate += 0.2 * (window_rate - s->stall_ema_rate);
    }
  }
  s->stall_sample_conflicts = conflicts;
  s->stall_sample_time_ns = now;
  s->next_stall_sample_at =
      conflicts > UINT64_MAX - 256 ? UINT64_MAX : conflicts + 256;
}

/* ---------- setters / freeze (inprocess.cpp:33-61) ---------- */
void cf_set_inprocessing(CfSolver* s, const CfInprocessOptions* options) {
  if (s == NULL || options == NULL) return;
  s->inprocess = *options;
}
void cf_set_inprocess_interval(CfSolver* s, uint64_t base) {
  if (s == NULL) return;
  s->inprocess_interval = base < 1 ? 1 : base;
}
void cf_set_inprocess_anytime(CfSolver* s, bool enabled) {
  if (s == NULL) return;
  s->inprocess_anytime = enabled;
}
void cf_set_stall_inprocess(CfSolver* s, bool enabled) {
  if (s == NULL) return;
  s->stall_inprocess = enabled;
}

CfStatus cf_freeze_variable(CfSolver* s, int32_t variable) {
  if (s == NULL) return CF_INVALID;
  if (variable <= 0) return CF_INVALID;
  if (cf_ensure_variable(s, variable, true) != CF_OK) return CF_OOM;
  if (cf_ip_var_eliminated(s, variable)) return CF_INVALID;
  if ((size_t)variable <= s->frozen.len) s->frozen.data[variable - 1] = 1;
  return CF_OK;
}

bool cf_variable_eliminated(const CfSolver* s, int32_t variable) {
  return cf_ip_var_eliminated(s, variable);
}

bool cf_inprocessing_enabled(const CfSolver* s) {
  if (s == NULL || s->proof_enabled || !s->consistent) return false;
  return s->inprocess.probe || s->inprocess.vivify || s->inprocess.subsume ||
         s->inprocess.eliminate || s->inprocess.substitute;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif


