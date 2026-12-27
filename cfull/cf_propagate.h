/* cf_propagate.h - absorbed C17 propagate kernel types (plan 3.1/3.3).
 * 32-byte hybrid watch directory kept Phase 1 verbatim from
 * cport/propagate.h. Callbacks deleted: cf_propagate mutates owned
 * CfSolver fields directly. */
#ifndef CFULL_CF_PROPAGATE_H
#define CFULL_CF_PROPAGATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpre-c11-compat"
#pragma clang diagnostic ignored "-Wpadded"
#endif

#ifndef CF_BRANCHLESS_WATCHED
#define CF_BRANCHLESS_WATCHED 1
#endif
#ifndef CF_BLOCKER_X4
/* Default OFF (cfull-diag, Temp/opencode/cfulldiag/report.md): within
 * cfull, x4off beats x4on on mrpp@5000 by -1.58% CI[-2.09,-1.29] and is
 * neutral on SDP106 (coverage 0.30%) — mirrors tree cintablate T2
 * (SYNSAT_CP_BLOCKER_X4 default OFF). Define 1 to re-enable. */
#define CF_BLOCKER_X4 0
#endif
#ifndef CF_WATCHER_MIGRATE_T
#define CF_WATCHER_MIGRATE_T 32
#endif
#define CF_CLAUSE_DIRECT 0x80000000u
#define CF_CLAUSE_CAP(cap_) ((cap_) & ~CF_CLAUSE_DIRECT)

typedef struct {
  uint32_t ref;
  int32_t blocker;
} CfWatcher;

typedef struct {
  int32_t implied;
  int32_t reason;
} CfBinaryImplication;

typedef struct {
  uint32_t begin;
  uint32_t size;
  uint32_t capacity;
} CfWatchSegment;

typedef struct {
  union {
    uint32_t begin;    /* flat mode: offset into watcher_pool */
    CfWatcher* data;   /* direct mode: owner buffer */
  } u;
  uint32_t size;
  uint32_t capacity;   /* CF_CLAUSE_DIRECT | real capacity */
} CfClauseList;

typedef struct {
  CfWatchSegment binary;
  CfClauseList clauses;
} CfWatchLists;

_Static_assert(sizeof(CfWatcher) == 8, "Watcher must be 8 bytes");
_Static_assert(sizeof(CfBinaryImplication) == 8, "BinaryImplication must be 8 bytes");
_Static_assert(sizeof(CfWatchSegment) == 12, "WatchSegment must be 12 bytes");
_Static_assert(sizeof(CfClauseList) == 16, "ClauseList must be 16 bytes");
_Static_assert(sizeof(CfWatchLists) == 32, "WatchLists must be 32 bytes");

typedef struct {
  int32_t level;
  int32_t reason;
} CfVarInfo;

_Static_assert(sizeof(CfVarInfo) == 8, "VarInfo must be 8 bytes");

struct CfSolver;

/* Drains the trail queue on owned state. Returns CF_NO_CONFLICT (-1),
 * a clause id on conflict, CF_ABORTED (-2) when interrupted, or
 * CF_PROP_OOM (-3) on allocation failure (terminal). */
int32_t cf_propagate(struct CfSolver* s);

/* Append helpers shared with the solver's attach path (cold, but the
 * growth policy must match propagate's exactly). Return false on
 * invariant violation / OOM (descriptor untouched on growth failure,
 * except the in-capacity fast path which cannot fail). */
bool cf_append_binary_implication(struct CfSolver* s, size_t list_index,
                                  CfBinaryImplication imp);
bool cf_append_watcher(struct CfSolver* s, size_t list_index, CfWatcher watcher);

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif /* CFULL_CF_PROPAGATE_H */
