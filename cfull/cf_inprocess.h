/* cf_inprocess.h - inprocessing lanes (Phase 9; transliteration of
 * cdcl/inprocess.cpp, 1489 lines, plus the solve-loop dispatch and
 * stall sampler in cdcl/synsat.cpp). Lanes: root_simplify,
 * probe_failed_literals, vivify_clauses, subsume_clauses,
 * eliminate_variables (with AND/equiv, ITE and XOR gate detection),
 * substitute_equivalences, and the inprocess() round driver.
 *
 * Proof discipline (cdcl inprocess.cpp header): every clause added
 * here is RUP with explicit LRUP hints where recording is on, and
 * clauses are only ever replaced by "add the new clause, then delete
 * the old one". A clause is never edited in place, so watch lists,
 * reasons and LRUP references stay valid; clauses that are reasons
 * of root-level assignments are locked out of the lanes that would
 * delete them. DRUP recording disables inprocessing entirely
 * (cf_inprocessing_enabled); LRUP keeps it with the discipline
 * above. Eliminated/substituted variables are satisfiability-only:
 * they are restored in models by cf_extend_model and must not occur
 * in later clauses, imports or assumptions (freeze them first with
 * cf_freeze_variable; violations are refused, mirroring cdcl's
 * check_not_eliminated throws).
 *
 * Lane failures (allocation or a broken LRUP trace) set the sticky
 * terminal_error on the solver; the round then returns false and
 * the solve reports CF_PROP_OOM rather than a verdict. A false
 * return with terminal_error clear is a refutation proven by the
 * round (the solver is inconsistent). */
#ifndef CFULL_CF_INPROCESS_H
#define CFULL_CF_INPROCESS_H

#include <stdbool.h>
#include <stdint.h>

#include "cf_solver.h"

/* Solver::set_inprocessing / set_inprocess_interval /
 * set_inprocess_anytime / set_stall_inprocess (synsat.cpp:1050,
 * inprocess.cpp:33-35). Interval setter clamps to at least 1. */
void cf_set_inprocessing(CfSolver* s, const CfInprocessOptions* options);
void cf_set_inprocess_interval(CfSolver* s, uint64_t base);
void cf_set_inprocess_anytime(CfSolver* s, bool enabled);
void cf_set_stall_inprocess(CfSolver* s, bool enabled);

/* Solver::freeze_variable (inprocess.cpp:37-42): keeps a variable
 * from being eliminated/substituted so later clauses and assumptions
 * may use it. CF_INVALID for variable <= 0 or an already-eliminated
 * variable (cdcl throws invalid_argument/logic_error; no state
 * change beyond ensure_variable growth, exactly as cdcl). */
CfStatus cf_freeze_variable(CfSolver* s, int32_t variable);

/* Solver::variable_eliminated (inprocess.cpp:44-47). */
bool cf_variable_eliminated(const CfSolver* s, int32_t variable);

/* Solver::inprocessing_enabled (inprocess.cpp:57-61): false under
 * DRUP proof recording or once inconsistent; otherwise true when at
 * least one lane is switched on. */
bool cf_inprocessing_enabled(const CfSolver* s);

/* Solver::inprocess(bool) round driver (inprocess.cpp:1421-1487):
 * root_simplify, probe, substitute, subsume, eliminate (every other
 * round plus preprocessing), vivify (search rounds only), with the
 * Kissat-style conflict-share budgets. Runs at decision level 0. */
bool cf_run_inprocess(CfSolver* s, bool preprocessing);

/* Solver::extend_model (inprocess.cpp:1407-1419): reconstructs
 * eliminated/substituted variables in s->model (filled by the SAT
 * exit) by walking the extension stack backwards. Called by
 * cf_solve_internal only when the stack is non-empty. */
void cf_extend_model(CfSolver* s);

/* Stall sampler (synsat.cpp:1079-1126 + solve-entry arming at
 * 3781-3794): cf_ip_arm_stall runs once per solve when stall
 * inprocessing is on; cf_ip_sample_stall runs every 256 conflicts
 * at the post-conflict poll point and may bring next_inprocess_at
 * forward (counted in stats.stall_triggers). Both are no-ops (and
 * read no clock) while stall inprocessing is off. */
void cf_ip_arm_stall(CfSolver* s);
void cf_ip_sample_stall(CfSolver* s);

#endif /* CFULL_CF_INPROCESS_H */
