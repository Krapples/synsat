/* cf_vec.h - typed vector growth helpers for cfull (plan 3.2).
 * Owning storage with checked growth; callers re-fetch data pointers
 * after any reserve (no pointer held across growth). */
#ifndef CFULL_CF_VEC_H
#define CFULL_CF_VEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* cport propagate.c precedent: raw-pointer vec idiom trips these
 * clang lints on the idiom, not on defects. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif

/* Propagate return codes (plan 3.4): conflict clause id >= 0 on conflict. */
enum { CF_NO_CONFLICT = -1, CF_ABORTED = -2, CF_PROP_OOM = -3, CF_PROP_CONFIG = -4 };

typedef enum { CF_OK = 0, CF_INVALID = 1, CF_OOM = 2, CF_CONFIG = 3 } CfStatus;

#include "cf_allocator.h" /* cfp_malloc/calloc/realloc/free (defined cf_allocator.c) */

/* Allocator indirection (cfullharden Stage A): defaults are the stdlib
 * functions; the OOM-injection test repoints them at a countdown
 * wrapper. Only cold growth paths call through them; the hot
 * propagate loop never allocates through here. Vec storage is grown
 * through cfp_realloc, so Name##_free releases through cfp_free -
 * the pairing a future allocator swap (mimalloc) relies on. */

/* Grow *cap (elements) to at least need, doubling from 16. Returns data
 * (possibly moved) or NULL on failure/overflow with *cap unchanged. */
static inline void* cf_grow_bytes(void* data, size_t* cap, size_t need, size_t elem) {
  if (*cap >= need) return data;
  if (elem != 0 && need > SIZE_MAX / elem) return NULL;
  size_t grown = *cap != 0 ? *cap : 16;
  while (grown < need) {
    if (grown > SIZE_MAX / 2) { grown = need; break; }
    grown *= 2;
  }
  if (elem != 0 && grown > SIZE_MAX / elem) return NULL;
  void* next = cfp_realloc(data, grown * elem);
  if (next == NULL) return NULL;
  *cap = grown;
  return next;
}

/* Typed vec: reserve(need) ensures capacity; push appends (checked). */
#define CF_VEC_TYPE(Name, Elem)                                                       \
  typedef struct { Elem* data; size_t len, cap; } Name;                               \
  static inline bool Name##_reserve(Name* v, size_t need) {                           \
    void* next = cf_grow_bytes(v->data, &v->cap, need, sizeof(Elem));                 \
    if (next == NULL) return false;                                                   \
    v->data = (Elem*)next;                                                            \
    return true;                                                                      \
  }                                                                                   \
  static inline bool Name##_push(Name* v, Elem value) {                               \
    if (!Name##_reserve(v, v->len + 1)) return false;                                 \
    v->data[v->len++] = value;                                                        \
    return true;                                                                      \
  }                                                                                   \
  static inline void Name##_free(Name* v) { cfp_free(v->data); v->data = NULL; v->len = 0; v->cap = 0; }

CF_VEC_TYPE(CfIntVec, int32_t)
CF_VEC_TYPE(CfU32Vec, uint32_t)
CF_VEC_TYPE(CfU64Vec, uint64_t)
CF_VEC_TYPE(CfDoubleVec, double)
CF_VEC_TYPE(CfI8Vec, int8_t)
CF_VEC_TYPE(CfU8Vec, uint8_t)

/* Resize to n value-initializing the gap with elem_zero (a typed zero
 * bit pattern supplied by caller via memset of new region). */
static inline bool cf_vec_resize_zero(void* data_holder, size_t* len, size_t* cap,
                                      size_t n, size_t elem) {
  (void)data_holder; (void)len; (void)cap; (void)n; (void)elem;
  return true; /* placeholder; typed resizes below are used instead */
}

/* Resize helpers per concrete type (value-initialize new elements). */
static inline bool cf_intvec_resize(CfIntVec* v, size_t n) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfIntVec_reserve(v, n)) return false;
  memset(v->data + v->len, 0, (n - v->len) * sizeof(int32_t));
  v->len = n;
  return true;
}
static inline bool cf_u32vec_resize(CfU32Vec* v, size_t n) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfU32Vec_reserve(v, n)) return false;
  memset(v->data + v->len, 0, (n - v->len) * sizeof(uint32_t));
  v->len = n;
  return true;
}
static inline bool cf_u64vec_resize(CfU64Vec* v, size_t n) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfU64Vec_reserve(v, n)) return false;
  memset(v->data + v->len, 0, (n - v->len) * sizeof(uint64_t));
  v->len = n;
  return true;
}
static inline bool cf_doublevec_resize(CfDoubleVec* v, size_t n) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfDoubleVec_reserve(v, n)) return false;
  memset(v->data + v->len, 0, (n - v->len) * sizeof(double));
  v->len = n;
  return true;
}
static inline bool cf_i8vec_resize_fill(CfI8Vec* v, size_t n, int8_t fill) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfI8Vec_reserve(v, n)) return false;
  memset(v->data + v->len, fill, n - v->len);
  v->len = n;
  return true;
}
static inline bool cf_u8vec_resize(CfU8Vec* v, size_t n) {
  if (n <= v->len) { v->len = n; return true; }
  if (!CfU8Vec_reserve(v, n)) return false;
  memset(v->data + v->len, 0, n - v->len);
  v->len = n;
  return true;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif /* CFULL_CF_VEC_H */
