/* cf_thread.c - see cf_thread.h. _beginthreadex on Windows (the
 * cf_main watchdog pattern), pthread on POSIX; no C11 <threads.h>
 * (unavailable under MSVC cl). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* pthread declarations under -std=c17 */
#endif
#include "cf_thread.h"

#include <stdlib.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <process.h> /* _beginthreadex */
#else
#include <pthread.h>
#endif

/* ---------------- threads ---------------- */
#if defined(_WIN32)
typedef struct {
  CfThreadFunc func;
  void* arg;
  void* result;
} CfThreadStart;

struct CfThread {
  HANDLE handle;
  CfThreadStart* start;
};

static unsigned __stdcall cf_thread_trampoline(void* arg) {
  CfThreadStart* start = (CfThreadStart*)arg;
  start->result = start->func(start->arg);
  return 0;
}
#else
struct CfThread {
  pthread_t thread;
};
#endif

bool cf_thread_create(CfThread** out, CfThreadFunc func, void* arg) {
  CfThread* thread;
  if (out != NULL) *out = NULL;
  if (out == NULL || func == NULL) return false;
  thread = (CfThread*)calloc(1, sizeof(CfThread));
  if (thread == NULL) return false;
#if defined(_WIN32)
  {
    CfThreadStart* start = (CfThreadStart*)calloc(1, sizeof(CfThreadStart));
    uintptr_t handle_id;
    if (start == NULL) {
      free(thread);
      return false;
    }
    start->func = func;
    start->arg = arg;
    handle_id = _beginthreadex(NULL, 0, cf_thread_trampoline, start, 0, NULL);
    if (handle_id == 0) {
      free(start);
      free(thread);
      return false;
    }
    thread->handle = (HANDLE)handle_id;
    thread->start = start;
  }
#else
  if (pthread_create(&thread->thread, NULL, func, arg) != 0) {
    free(thread);
    return false;
  }
#endif
  *out = thread;
  return true;
}

bool cf_thread_join(CfThread* thread, void** out_result) {
  bool ok = true;
  if (out_result != NULL) *out_result = NULL;
  if (thread == NULL) return false;
#if defined(_WIN32)
  if (WaitForSingleObject(thread->handle, INFINITE) != WAIT_OBJECT_0) ok = false;
  if (ok && out_result != NULL) *out_result = thread->start->result;
  CloseHandle(thread->handle);
  free(thread->start);
#else
  {
    void* result = NULL;
    if (pthread_join(thread->thread, &result) != 0) ok = false;
    if (ok && out_result != NULL) *out_result = result;
  }
#endif
  free(thread);
  return ok;
}

/* ---------------- mutexes ---------------- */
#if defined(_WIN32)
struct CfMutex {
  SRWLOCK lock; /* zero-initialized by calloc = SRWLOCK_INIT */
};
#else
struct CfMutex {
  pthread_mutex_t mutex;
};
#endif

bool cf_mutex_create(CfMutex** out) {
  CfMutex* mutex;
  if (out != NULL) *out = NULL;
  if (out == NULL) return false;
  mutex = (CfMutex*)calloc(1, sizeof(CfMutex));
  if (mutex == NULL) return false;
#if !defined(_WIN32)
  if (pthread_mutex_init(&mutex->mutex, NULL) != 0) {
    free(mutex);
    return false;
  }
#endif
  *out = mutex;
  return true;
}

bool cf_mutex_lock(CfMutex* mutex) {
  if (mutex == NULL) return false;
#if defined(_WIN32)
  AcquireSRWLockExclusive(&mutex->lock);
  return true;
#else
  return pthread_mutex_lock(&mutex->mutex) == 0;
#endif
}

bool cf_mutex_unlock(CfMutex* mutex) {
  if (mutex == NULL) return false;
#if defined(_WIN32)
  ReleaseSRWLockExclusive(&mutex->lock);
  return true;
#else
  return pthread_mutex_unlock(&mutex->mutex) == 0;
#endif
}

void cf_mutex_destroy(CfMutex* mutex) {
  if (mutex == NULL) return;
#if !defined(_WIN32)
  (void)pthread_mutex_destroy(&mutex->mutex);
#endif
  free(mutex);
}

/* ---------------- atomic flag ---------------- */
void cf_atomic_flag_init(CfAtomicFlag* flag) {
  if (flag == NULL) return;
#if defined(_WIN32)
  flag->flag = 0;
#else
  atomic_init(&flag->flag, false);
#endif
}

bool cf_atomic_flag_load(const CfAtomicFlag* flag) {
  if (flag == NULL) return false;
#if defined(_WIN32)
  /* cf_cancel_is_set / watchdog load: exchange-with-self is the
   * tree's acquire-equivalent atomic read on Windows. */
  return InterlockedCompareExchange((volatile LONG*)&flag->flag, 0, 0) != 0;
#else
  return atomic_load_explicit(&flag->flag, memory_order_acquire);
#endif
}

void cf_atomic_flag_store(CfAtomicFlag* flag, bool value) {
  if (flag == NULL) return;
#if defined(_WIN32)
  InterlockedExchange(&flag->flag, value ? 1 : 0);
#else
  atomic_store_explicit(&flag->flag, value, memory_order_release);
#endif
}

bool cf_atomic_flag_exchange(CfAtomicFlag* flag, bool value) {
  if (flag == NULL) return false;
#if defined(_WIN32)
  return InterlockedExchange(&flag->flag, value ? 1 : 0) != 0;
#else
  return atomic_exchange_explicit(&flag->flag, value, memory_order_acq_rel);
#endif
}

/* ---------------- atomic int64 ---------------- */
void cf_atomic_i64_init(CfAtomicI64* counter, int64_t value) {
  if (counter == NULL) return;
#if defined(_WIN32)
  counter->value = value;
#else
  atomic_init(&counter->value, value);
#endif
}

int64_t cf_atomic_i64_load(const CfAtomicI64* counter) {
  if (counter == NULL) return 0;
#if defined(_WIN32)
  return (int64_t)InterlockedCompareExchange64((volatile LONG64*)&counter->value, 0, 0);
#else
  return atomic_load_explicit(&counter->value, memory_order_acquire);
#endif
}

void cf_atomic_i64_store(CfAtomicI64* counter, int64_t value) {
  if (counter == NULL) return;
#if defined(_WIN32)
  InterlockedExchange64((volatile LONG64*)&counter->value, (LONG64)value);
#else
  atomic_store_explicit(&counter->value, value, memory_order_release);
#endif
}

int64_t cf_atomic_i64_exchange(CfAtomicI64* counter, int64_t value) {
  if (counter == NULL) return 0;
#if defined(_WIN32)
  return (int64_t)InterlockedExchange64((volatile LONG64*)&counter->value, (LONG64)value);
#else
  return atomic_exchange_explicit(&counter->value, value, memory_order_acq_rel);
#endif
}

int64_t cf_atomic_i64_fetch_add(CfAtomicI64* counter, int64_t delta) {
  if (counter == NULL) return 0;
#if defined(_WIN32)
  return (int64_t)InterlockedExchangeAdd64((volatile LONG64*)&counter->value, (LONG64)delta);
#else
  return atomic_fetch_add_explicit(&counter->value, delta, memory_order_acq_rel);
#endif
}
