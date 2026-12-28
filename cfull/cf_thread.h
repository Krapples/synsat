/* cf_thread.h - minimal threading shim for cfull (Phase 11 foundation,
 * plan R3 option (a)). One thread shim for the Phase 11 consumers
 * (seed portfolio, cube search, synth portfolio): spawn/join with an
 * argument and a result, a mutex, and atomic flag/int64 helpers.
 *
 * Implementation: _beginthreadex on Windows, pthread on POSIX (MSVC
 * has no C11 <threads.h>). Atomic conventions follow the tree's
 * existing patterns, not new ones: the cf_main watchdog stop flag
 * (Interlocked* on a volatile LONG under _WIN32, C11 atomics
 * elsewhere) and the cfcert cancel flag (cf_lrup.h CfCancelFlag:
 * InterlockedExchange / InterlockedCompareExchange load on Windows,
 * atomic_bool elsewhere). Memory ordering: flag/i64 loads are
 * acquire, stores are release, exchange/fetch_add are acq_rel on
 * POSIX; the Windows Interlocked* operations are full barriers,
 * which is stronger than the POSIX orderings above.
 *
 * Mutexes are default (non-recursive) mutexes: POSIX
 * PTHREAD_MUTEX_DEFAULT semantics, Windows SRWLock exclusive
 * semantics. Locking a mutex twice from the same thread without
 * unlocking is a programming error on both platforms here.
 *
 * Lifetime: threads and mutexes are heap objects created through
 * cf_thread_create / cf_mutex_create. cf_thread_join consumes the
 * thread object (frees it) and must be called exactly once per
 * created thread. cf_mutex_destroy frees a mutex that no thread is
 * waiting on. Objects must be fully initialized (atomics included)
 * before they are published to other threads; the create/join and
 * mutex operations provide the usual happens-before edges. */
#ifndef CFULL_CF_THREAD_H
#define CFULL_CF_THREAD_H

#include <stdbool.h>
#include <stdint.h>
#if !defined(_WIN32)
#include <stdatomic.h> /* POSIX _Atomic members; MSVC cl defines
                          __STDC_NO_ATOMICS__ (Windows keeps
                          volatile + Interlocked*, as in cf_main) */
#endif

/* Thread entry point: receives the create argument, returns an
 * optional result pointer retrieved by cf_thread_join. */
typedef void* (*CfThreadFunc)(void* arg);

typedef struct CfThread CfThread;
typedef struct CfMutex CfMutex;

/* Create a thread running func(arg). On success *out owns the thread
 * and must be joined exactly once. Returns false (with *out NULL when
 * out is non-NULL) on NULL arguments or OS failure. */
bool cf_thread_create(CfThread** out, CfThreadFunc func, void* arg);

/* Join a created thread, optionally receiving its return value, and
 * free the thread object. Returns false on a NULL thread or if the
 * OS join fails (the object is freed either way once non-NULL). */
bool cf_thread_join(CfThread* thread, void** out_result);

/* Create a default (non-recursive) mutex. */
bool cf_mutex_create(CfMutex** out);
/* Lock (blocks until acquired) / unlock. False only on NULL or an OS
 * error reported by the underlying primitive. */
bool cf_mutex_lock(CfMutex* mutex);
bool cf_mutex_unlock(CfMutex* mutex);
/* Destroy a mutex nobody is waiting on; NULL-safe. */
void cf_mutex_destroy(CfMutex* mutex);

/* Atomic cancel-style flag (cfcert CfCancelFlag / cf_main watchdog
 * stop-flag pattern). Init before publishing to other threads. */
typedef struct {
#if defined(_WIN32)
  volatile long flag;
#else
  atomic_bool flag;
#endif
} CfAtomicFlag;

void cf_atomic_flag_init(CfAtomicFlag* flag);
bool cf_atomic_flag_load(const CfAtomicFlag* flag);
void cf_atomic_flag_store(CfAtomicFlag* flag, bool value);
/* Atomically replace and return the previous value. */
bool cf_atomic_flag_exchange(CfAtomicFlag* flag, bool value);

/* Atomic int64 counter/flag word (cf_tempfile counter pattern:
 * Interlocked*64 on Windows, _Atomic fetch-add on POSIX). */
typedef struct {
#if defined(_WIN32)
  volatile int64_t value;
#else
  _Atomic int64_t value;
#endif
} CfAtomicI64;

void cf_atomic_i64_init(CfAtomicI64* counter, int64_t value);
int64_t cf_atomic_i64_load(const CfAtomicI64* counter);
void cf_atomic_i64_store(CfAtomicI64* counter, int64_t value);
/* Atomically replace and return the previous value. */
int64_t cf_atomic_i64_exchange(CfAtomicI64* counter, int64_t value);
/* Atomically add delta and return the previous value. */
int64_t cf_atomic_i64_fetch_add(CfAtomicI64* counter, int64_t delta);

#endif /* CFULL_CF_THREAD_H */
