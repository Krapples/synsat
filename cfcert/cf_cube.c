/* cf_cube.c - C port of certificates/cube_certificate.cpp. Error
 * strings, format selection, coverage/flattening algorithms and their
 * checks mirror the C++ (invalid_argument messages verbatim); the
 * structural differences are the C error channel (bool + err buffer)
 * and streaming readers (see cf_cube.h for the memory design). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "cf_cube.h"

#include "cf_util.h"

#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static void cf_cube_set_err(char* err, size_t err_cap, const char* fmt, ...) {
  if (err == NULL || err_cap == 0) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err, err_cap, fmt, ap);
  va_end(ap);
}

static bool cf_cube_fail(char* err, size_t err_cap, const char* message) {
  cf_cube_set_err(err, err_cap, "%s", message);
  return false;
}

/* ---------------- clause lists (CfCnf as a flat clause list) ---------------- */

static bool cf_clauses_append(CfCnf* list, const int32_t* clause, size_t n) {
  if (n > SIZE_MAX - list->nlits) return false;
  if (!cfcert_grow((void**)&list->lits, &list->lits_cap, list->nlits + n, sizeof(int32_t)))
    return false;
  if (!cfcert_grow((void**)&list->offsets, &list->offsets_cap, list->nclauses + 2,
                   sizeof(uint64_t)))
    return false;
  list->offsets[list->nclauses] = (uint64_t)list->nlits;
  if (n != 0) memcpy(list->lits + list->nlits, clause, n * sizeof(int32_t));
  list->nlits += n;
  list->nclauses++;
  list->offsets[list->nclauses] = (uint64_t)list->nlits;
  return true;
}

static bool cf_clauses_finish(CfCnf* list) {
  if (list->offsets != NULL) return true;
  if (!cfcert_grow((void**)&list->offsets, &list->offsets_cap, 1, sizeof(uint64_t)))
    return false;
  list->offsets[0] = 0;
  return true;
}

static bool cf_clauses_append_cnf(CfCnf* dst, const CfCnf* src) {
  for (size_t i = 0; i < src->nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(src, i, &len);
    if (!cf_clauses_append(dst, clause, len)) return false;
  }
  return true;
}

static int32_t* cf_sorted_copy(const int32_t* clause, size_t n, bool dedup, size_t* out_n) {
  int32_t* copy = NULL;
  if (n != 0) {
    copy = (int32_t*)malloc(n * sizeof(int32_t));
    if (copy == NULL) return NULL;
    memcpy(copy, clause, n * sizeof(int32_t));
    if (n > 1) qsort(copy, n, sizeof(int32_t), cfcert_cmp_i32);
  }
  size_t len = n;
  if (dedup) cfcert_sort_dedup_i32(copy, n, &len);
  *out_n = len;
  return copy;
}

static bool cf_var_of(int32_t literal, int32_t* out) {
  if (literal == 0 || literal == INT32_MIN) return false;
  *out = literal < 0 ? -literal : literal;
  return true;
}

/* ---------------- small hash maps ---------------- */

typedef struct {
  int32_t* key;
  size_t len;
  uint64_t value;
  bool used;
} CfClauseMapEntry;

typedef struct {
  CfClauseMapEntry* entries;
  size_t cap;
  size_t count;
} CfClauseMap;

static uint64_t cf_clause_hash(const int32_t* clause, size_t n) {
  uint64_t hash = 0x9e3779b97f4a7c15ULL ^ (uint64_t)n;
  for (size_t i = 0; i < n; i++) {
    uint64_t lit = (uint64_t)(uint32_t)clause[i];
    hash ^= lit + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  }
  return hash;
}

static void cf_clause_map_init(CfClauseMap* map) { memset(map, 0, sizeof(*map)); }

static void cf_clause_map_free(CfClauseMap* map) {
  for (size_t i = 0; i < map->cap; i++)
    if (map->entries[i].used) free(map->entries[i].key);
  free(map->entries);
  cf_clause_map_init(map);
}

static bool cf_clause_map_reserve(CfClauseMap* map, size_t need) {
  if (map->cap != 0 && (map->count + 1) * 10 <= map->cap * 7) return true;
  size_t new_cap = map->cap != 0 ? map->cap * 2 : 16;
  while ((need + 1) * 10 > new_cap * 7) new_cap *= 2;
  CfClauseMapEntry* next = (CfClauseMapEntry*)calloc(new_cap, sizeof(CfClauseMapEntry));
  if (next == NULL) return false;
  for (size_t i = 0; i < map->cap; i++) {
    if (!map->entries[i].used) continue;
    size_t at = (size_t)cf_clause_hash(map->entries[i].key, map->entries[i].len) & (new_cap - 1);
    while (next[at].used) at = (at + 1) & (new_cap - 1);
    next[at] = map->entries[i];
  }
  free(map->entries);
  map->entries = next;
  map->cap = new_cap;
  return true;
}

static CfClauseMapEntry* cf_clause_map_find(CfClauseMap* map, const int32_t* key, size_t n) {
  if (map->cap == 0) return NULL;
  size_t at = (size_t)cf_clause_hash(key, n) & (map->cap - 1);
  while (map->entries[at].used) {
    if (map->entries[at].len == n &&
        (n == 0 || memcmp(map->entries[at].key, key, n * sizeof(int32_t)) == 0))
      return &map->entries[at];
    at = (at + 1) & (map->cap - 1);
  }
  return NULL;
}

/* Insert a copy of key unless present (first wins, like emplace). */
static bool cf_clause_map_emplace(CfClauseMap* map, const int32_t* key, size_t n,
                                  uint64_t value) {
  if (cf_clause_map_find(map, key, n) != NULL) return true;
  if (!cf_clause_map_reserve(map, map->count + 1)) return false;
  int32_t* copy = NULL;
  if (n != 0) {
    copy = (int32_t*)malloc(n * sizeof(int32_t));
    if (copy == NULL) return false;
    memcpy(copy, key, n * sizeof(int32_t));
  }
  size_t at = (size_t)cf_clause_hash(key, n) & (map->cap - 1);
  while (map->entries[at].used) at = (at + 1) & (map->cap - 1);
  map->entries[at].key = copy;
  map->entries[at].len = n;
  map->entries[at].value = value;
  map->entries[at].used = true;
  map->count++;
  return true;
}

typedef struct {
  uint64_t key;
  uint64_t value;
  int32_t* clause; /* exported-clause storage (may be NULL) */
  size_t clause_len;
  bool filled;
  bool used;
} CfU64MapEntry;

typedef struct {
  CfU64MapEntry* entries;
  size_t cap;
  size_t count;
} CfU64Map;

static void cf_u64_map_init(CfU64Map* map) { memset(map, 0, sizeof(*map)); }

static void cf_u64_map_free(CfU64Map* map) {
  for (size_t i = 0; i < map->cap; i++)
    if (map->entries[i].used) free(map->entries[i].clause);
  free(map->entries);
  cf_u64_map_init(map);
}

static uint64_t cf_u64_hash(uint64_t key) {
  key ^= key >> 33;
  key *= 0xff51afd7ed558ccdULL;
  key ^= key >> 33;
  key *= 0xc4ceb9fe1a85ec53ULL;
  key ^= key >> 33;
  return key;
}

static bool cf_u64_map_reserve(CfU64Map* map) {
  if (map->cap != 0 && (map->count + 1) * 10 <= map->cap * 7) return true;
  size_t new_cap = map->cap != 0 ? map->cap * 2 : 16;
  CfU64MapEntry* next = (CfU64MapEntry*)calloc(new_cap, sizeof(CfU64MapEntry));
  if (next == NULL) return false;
  for (size_t i = 0; i < map->cap; i++) {
    if (!map->entries[i].used) continue;
    size_t at = (size_t)cf_u64_hash(map->entries[i].key) & (new_cap - 1);
    while (next[at].used) at = (at + 1) & (new_cap - 1);
    next[at] = map->entries[i];
  }
  free(map->entries);
  map->entries = next;
  map->cap = new_cap;
  return true;
}

static CfU64MapEntry* cf_u64_map_find(CfU64Map* map, uint64_t key) {
  if (map->cap == 0) return NULL;
  size_t at = (size_t)cf_u64_hash(key) & (map->cap - 1);
  while (map->entries[at].used) {
    if (map->entries[at].key == key) return &map->entries[at];
    at = (at + 1) & (map->cap - 1);
  }
  return NULL;
}

static CfU64MapEntry* cf_u64_map_slot(CfU64Map* map, uint64_t key, bool* ok) {
  *ok = false;
  CfU64MapEntry* found = cf_u64_map_find(map, key);
  if (found != NULL) {
    *ok = true;
    return found;
  }
  if (!cf_u64_map_reserve(map)) return NULL;
  size_t at = (size_t)cf_u64_hash(key) & (map->cap - 1);
  while (map->entries[at].used) at = (at + 1) & (map->cap - 1);
  map->entries[at].key = key;
  map->entries[at].used = true;
  map->count++;
  *ok = true;
  return &map->entries[at];
}

static bool cf_u64_map_put(CfU64Map* map, uint64_t key, uint64_t value) {
  bool ok = false;
  CfU64MapEntry* entry = cf_u64_map_slot(map, key, &ok);
  if (!ok) return false;
  entry->value = value;
  return true;
}

static bool cf_u64_map_set_clause(CfU64Map* map, uint64_t key, const int32_t* clause,
                                  size_t n) {
  bool ok = false;
  CfU64MapEntry* entry = cf_u64_map_slot(map, key, &ok);
  if (!ok) return false;
  int32_t* copy = NULL;
  if (n != 0) {
    copy = (int32_t*)malloc(n * sizeof(int32_t));
    if (copy == NULL) return false;
    memcpy(copy, clause, n * sizeof(int32_t));
  }
  free(entry->clause);
  entry->clause = copy;
  entry->clause_len = n;
  entry->filled = true;
  return true;
}

/* ---------------- certificate/part plumbing ---------------- */

void cf_cube_part_init(CfCubePart* part) {
  memset(part, 0, sizeof(*part));
  cf_cnf_init(&part->extension);
  cf_lrup_log_init(&part->proof);
}

void cf_cube_part_free(CfCubePart* part) {
  cf_cnf_free(&part->extension);
  cf_lrup_log_free(&part->proof);
  free(part->cubes);
  free(part->cube_depths);
  free(part->imports);
  cf_cube_part_init(part);
}

void cf_cube_certificate_init(CfCubeCertificate* certificate) {
  memset(certificate, 0, sizeof(*certificate));
  cf_cnf_init(&certificate->base);
  cf_cnf_init(&certificate->selectors);
}

void cf_cube_certificate_free(CfCubeCertificate* certificate) {
  cf_cnf_free(&certificate->base);
  cf_cnf_free(&certificate->selectors);
  for (size_t i = 0; i < certificate->n_parts; i++) cf_cube_part_free(&certificate->parts[i]);
  free(certificate->parts);
  cf_cube_certificate_init(certificate);
}

void cf_flattened_cube_init(CfFlattenedCube* flattened) {
  memset(flattened, 0, sizeof(*flattened));
  cf_cnf_init(&flattened->cnf);
  cf_lrup_log_init(&flattened->proof);
}

void cf_flattened_cube_free(CfFlattenedCube* flattened) {
  cf_cnf_free(&flattened->cnf);
  cf_lrup_log_free(&flattened->proof);
  cf_flattened_cube_init(flattened);
}

bool cf_cube_part_append_cube(CfCubePart* part, size_t cube, bool has_depth, size_t depth) {
  if (!cfcert_grow((void**)&part->cubes, &part->cubes_cap, part->n_cubes + 1, sizeof(size_t)))
    return false;
  part->cubes[part->n_cubes++] = cube;
  if (has_depth) {
    if (!cfcert_grow((void**)&part->cube_depths, &part->depths_cap, part->n_depths + 1,
                     sizeof(size_t)))
      return false;
    part->cube_depths[part->n_depths++] = depth;
  }
  return true;
}

bool cf_cube_part_append_import(CfCubePart* part, CfCubeImport import) {
  if (!cfcert_grow((void**)&part->imports, &part->imports_cap, part->n_imports + 1,
                   sizeof(CfCubeImport)))
    return false;
  part->imports[part->n_imports++] = import;
  return true;
}

bool cf_cube_certificate_append_part(CfCubeCertificate* certificate, CfCubePart* part) {
  if (!cfcert_grow((void**)&certificate->parts, &certificate->parts_cap,
                   certificate->n_parts + 1, sizeof(CfCubePart)))
    return false;
  certificate->parts[certificate->n_parts++] = *part;
  cf_cube_part_init(part);
  return true;
}

bool cf_cube_make_part(const CfCnf* base, const CfCnf* cnf, const size_t* cubes,
                       size_t n_cubes, const size_t* depths, size_t n_depths,
                       CfCubePart* out, char* err, size_t err_cap) {
  cf_cube_part_init(out);
  bool prefix = cnf->nclauses >= base->nclauses;
  if (prefix) {
    for (size_t i = 0; i < base->nclauses && prefix; i++) {
      size_t blen = 0;
      size_t clen = 0;
      const int32_t* b = cf_cnf_clause(base, i, &blen);
      const int32_t* c = cf_cnf_clause(cnf, i, &clen);
      prefix = blen == clen && (blen == 0 || memcmp(b, c, blen * sizeof(int32_t)) == 0);
    }
  }
  if (!prefix) {
    cf_cube_part_free(out);
    return cf_cube_fail(err, err_cap, "worker CNF has a different common base");
  }
  if (n_depths != 0 && n_depths != n_cubes) {
    cf_cube_part_free(out);
    return cf_cube_fail(err, err_cap, "cube depth list does not match the cube list");
  }
  for (size_t i = base->nclauses; i < cnf->nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(cnf, i, &len);
    if (!cf_clauses_append(&out->extension, clause, len)) {
      cf_cube_part_free(out);
      return cf_cube_fail(err, err_cap, "out of memory");
    }
  }
  if (!cf_clauses_finish(&out->extension)) {
    cf_cube_part_free(out);
    return cf_cube_fail(err, err_cap, "out of memory");
  }
  for (size_t i = 0; i < n_cubes; i++) {
    if (!cf_cube_part_append_cube(out, cubes[i], n_depths != 0,
                                  n_depths != 0 ? depths[i] : 0)) {
      cf_cube_part_free(out);
      return cf_cube_fail(err, err_cap, "out of memory");
    }
  }
  return true;
}

/* ---------------- selector product / exclusions ---------------- */

static bool cf_cube_product(const CfCnf* selectors, uint64_t* out, char* err,
                            size_t err_cap) {
  if (selectors->nclauses == 0)
    return cf_cube_fail(err, err_cap, "cube certificate has no selector groups");
  uint64_t count = 1;
  for (size_t i = 0; i < selectors->nclauses; i++) {
    size_t len = 0;
    (void)cf_cnf_clause(selectors, i, &len);
    if (len == 0 || (uint64_t)len > CF_CUBE_MAX_PRODUCT / count)
      return cf_cube_fail(err, err_cap, "invalid cube product");
    count *= (uint64_t)len;
  }
  *out = count;
  return true;
}

static size_t cf_cube_depth_at(const CfCubePart* part, size_t at, size_t groups) {
  return part->n_depths == 0 ? groups : part->cube_depths[at];
}

bool cf_cube_exclusions(const CfCubeCertificate* certificate, const CfCubePart* part,
                        CfCnf* out, char* err, size_t err_cap) {
  cf_cnf_init(out);
  uint64_t count = 0;
  if (!cf_cube_product(&certificate->selectors, &count, err, err_cap)) return false;
  if (part->n_depths != 0 && part->n_depths != part->n_cubes) {
    cf_cnf_free(out);
    return cf_cube_fail(err, err_cap, "cube depth list does not match the cube list");
  }
  int32_t* clause = NULL;
  size_t clause_cap = 0;
  bool ok = true;
  for (size_t at = 0; ok && at < part->n_cubes; at++) {
    size_t depth = cf_cube_depth_at(part, at, certificate->selectors.nclauses);
    if (depth < 1 || depth > certificate->selectors.nclauses) {
      cf_cube_fail(err, err_cap, "invalid cube depth");
      ok = false;
      break;
    }
    size_t cube = part->cubes[at];
    if (!cfcert_grow((void**)&clause, &clause_cap, depth, sizeof(int32_t))) {
      cf_cube_fail(err, err_cap, "out of memory");
      ok = false;
      break;
    }
    for (size_t group = 0; group < depth; group++) {
      size_t len = 0;
      const int32_t* choices = cf_cnf_clause(&certificate->selectors, group, &len);
      int32_t selector = choices[cube % len];
      if (selector <= 0) {
        cf_cube_fail(err, err_cap, "invalid cube selector");
        ok = false;
        break;
      }
      clause[group] = -selector;
      cube /= len;
    }
    if (!ok) break;
    if (cube != 0) {
      cf_cube_fail(err, err_cap, "cube index out of range");
      ok = false;
      break;
    }
    if (!cf_clauses_append(out, clause, depth)) {
      cf_cube_fail(err, err_cap, "out of memory");
      ok = false;
    }
  }
  free(clause);
  if (!ok) {
    cf_cnf_free(out);
    return false;
  }
  if (!cf_clauses_finish(out)) {
    cf_cnf_free(out);
    return cf_cube_fail(err, err_cap, "out of memory");
  }
  return true;
}

/* ---------------- cube tree / coverage ---------------- */

typedef struct {
  uint64_t key;
  size_t value;
  bool used;
} CfLeafEntry;

typedef struct {
  CfLeafEntry* entries;
  size_t cap;
  size_t count;
} CfLeafMap;

static void cf_leaf_map_init(CfLeafMap* map) { memset(map, 0, sizeof(*map)); }
static void cf_leaf_map_free(CfLeafMap* map) {
  free(map->entries);
  cf_leaf_map_init(map);
}

static bool cf_leaf_map_grow(CfLeafMap* map) {
  size_t new_cap = map->cap != 0 ? map->cap * 2 : 16;
  CfLeafEntry* next = (CfLeafEntry*)calloc(new_cap, sizeof(CfLeafEntry));
  if (next == NULL) return false;
  for (size_t i = 0; i < map->cap; i++) {
    if (!map->entries[i].used) continue;
    size_t at = (size_t)cf_u64_hash(map->entries[i].key) & (new_cap - 1);
    while (next[at].used) at = (at + 1) & (new_cap - 1);
    next[at] = map->entries[i];
  }
  free(map->entries);
  map->entries = next;
  map->cap = new_cap;
  return true;
}

static CfLeafEntry* cf_leaf_map_find(CfLeafMap* map, uint64_t key) {
  if (map->cap == 0) return NULL;
  size_t at = (size_t)cf_u64_hash(key) & (map->cap - 1);
  while (map->entries[at].used) {
    if (map->entries[at].key == key) return &map->entries[at];
    at = (at + 1) & (map->cap - 1);
  }
  return NULL;
}

static bool cf_leaf_map_insert(CfLeafMap* map, uint64_t key, size_t value, bool* inserted) {
  *inserted = false;
  if (cf_leaf_map_find(map, key) != NULL) return true;
  if (map->cap == 0 || (map->count + 1) * 10 > map->cap * 7) {
    if (!cf_leaf_map_grow(map)) return false;
  }
  size_t at = (size_t)cf_u64_hash(key) & (map->cap - 1);
  while (map->entries[at].used) at = (at + 1) & (map->cap - 1);
  map->entries[at].key = key;
  map->entries[at].value = value;
  map->entries[at].used = true;
  map->count++;
  *inserted = true;
  return true;
}

typedef struct {
  uint64_t* radix; /* groups + 1 entries */
  CfLeafMap* leaves; /* groups + 1 maps */
  size_t listed;
} CfCubeTree;

static void cf_cube_tree_init(CfCubeTree* tree) { memset(tree, 0, sizeof(*tree)); }

typedef uint64_t (*CfCubeLeafFn)(void* ctx, size_t cube);
typedef uint64_t (*CfCubeNodeFn)(void* ctx, size_t depth, size_t index,
                                 const uint64_t* children, size_t n_children);

static bool cf_check_import_tables(const CfCubeCertificate* certificate, bool* exporters,
                                   char* err, size_t err_cap) {
  for (size_t at = 0; at < certificate->n_parts; at++) {
    uint64_t previous = 0;
    const CfCubePart* part = &certificate->parts[at];
    for (size_t i = 0; i < part->n_imports; i++) {
      const CfCubeImport* import = &part->imports[i];
      if (import->addition <= previous)
        return cf_cube_fail(err, err_cap, "cube part imports must follow addition order");
      if (import->source_part >= certificate->n_parts || import->source_part == at)
        return cf_cube_fail(err, err_cap, "cube part import names an invalid source part");
      if (import->source_addition == 0)
        return cf_cube_fail(err, err_cap,
                            "cube part import names an invalid source addition");
      previous = import->addition;
      exporters[import->source_part] = true;
    }
  }
  return true;
}

static bool cf_build_cube_tree(const CfCubeCertificate* certificate, CfCubeTree* tree,
                               char* err, size_t err_cap) {
  cf_cube_tree_init(tree);
  size_t groups = certificate->selectors.nclauses;
  uint64_t prod = 0;
  if (!cf_cube_product(&certificate->selectors, &prod, err, err_cap)) return false;
  tree->radix = (uint64_t*)malloc((groups + 1) * sizeof(uint64_t));
  tree->leaves = (CfLeafMap*)calloc(groups + 1, sizeof(CfLeafMap));
  if (tree->radix == NULL || tree->leaves == NULL) {
    free(tree->radix);
    free(tree->leaves);
    cf_cube_tree_init(tree);
    return cf_cube_fail(err, err_cap, "out of memory");
  }
  tree->radix[0] = 1;
  for (size_t i = 0; i < groups; i++) {
    size_t len = 0;
    (void)cf_cnf_clause(&certificate->selectors, i, &len);
    tree->radix[i + 1] = tree->radix[i] * (uint64_t)len;
  }
  if (certificate->n_parts == 0) {
    cf_cube_fail(err, err_cap, "cube certificate has no worker parts");
    goto fail;
  }
  {
    bool* exporters = (bool*)calloc(certificate->n_parts, sizeof(bool));
    if (exporters == NULL) {
      cf_cube_fail(err, err_cap, "out of memory");
      goto fail;
    }
    bool ok = cf_check_import_tables(certificate, exporters, err, err_cap);
    for (size_t part_index = 0; ok && part_index < certificate->n_parts; part_index++) {
      const CfCubePart* part = &certificate->parts[part_index];
      if (part->n_cubes == 0 && !exporters[part_index]) {
        cf_cube_fail(err, err_cap, "worker supplies no cube exclusions");
        ok = false;
        break;
      }
      if (part->n_depths != 0 && part->n_depths != part->n_cubes) {
        cf_cube_fail(err, err_cap, "cube depth list does not match the cube list");
        ok = false;
        break;
      }
      for (size_t at = 0; at < part->n_cubes; at++) {
        size_t depth = cf_cube_depth_at(part, at, groups);
        if (depth < 1 || depth > groups) {
          cf_cube_fail(err, err_cap, "invalid cube depth");
          ok = false;
          break;
        }
        if ((uint64_t)part->cubes[at] >= tree->radix[depth]) {
          cf_cube_fail(err, err_cap, "cube index out of range");
          ok = false;
          break;
        }
        if (tree->listed >= CF_CUBE_MAX_CUBES) {
          cf_cube_fail(err, err_cap, "too many cubes in certificate");
          ok = false;
          break;
        }
        bool inserted = false;
        if (!cf_leaf_map_insert(&tree->leaves[depth], (uint64_t)part->cubes[at], tree->listed,
                                &inserted)) {
          cf_cube_fail(err, err_cap, "out of memory");
          ok = false;
          break;
        }
        if (!inserted) {
          cf_cube_fail(err, err_cap, "duplicate cube in certificate");
          ok = false;
          break;
        }
        tree->listed++;
      }
    }
    free(exporters);
    if (!ok) goto fail;
  }
  return true;
fail:
  for (size_t i = 0; i <= groups; i++) cf_leaf_map_free(&tree->leaves[i]);
  free(tree->leaves);
  free(tree->radix);
  cf_cube_tree_init(tree);
  return false;
}

static void cf_cube_tree_release(CfCubeTree* tree, size_t groups) {
  free(tree->radix);
  if (tree->leaves != NULL) {
    for (size_t i = 0; i <= groups; i++) cf_leaf_map_free(&tree->leaves[i]);
    free(tree->leaves);
  }
  cf_cube_tree_init(tree);
}

typedef struct {
  size_t depth;
  size_t index;
  size_t choices;
  size_t next_choice;
  uint64_t* children;
  size_t n_children;
  size_t children_cap;
} CfWalkFrame;

static bool cf_walk_cube_tree(const CfCubeTree* tree, size_t groups, size_t depth,
                              size_t index, CfCubeLeafFn on_leaf, void* leaf_ctx,
                              CfCubeNodeFn on_node, void* node_ctx, uint64_t* out,
                              char* err, size_t err_cap) {
  if (depth > 0) {
    CfLeafMap* map = (CfLeafMap*)&tree->leaves[depth];
    CfLeafEntry* leaf = cf_leaf_map_find(map, (uint64_t)index);
    if (leaf != NULL) {
      *out = on_leaf(leaf_ctx, leaf->value);
      return true;
    }
  }
  if (!(depth + 1 < groups + 1))
    return cf_cube_fail(err, err_cap, "cube certificate does not cover the selector product");
  CfWalkFrame* stack = NULL;
  size_t n_stack = 0;
  size_t stack_cap = 0;
  bool ok = true;
  if (!cfcert_grow((void**)&stack, &stack_cap, 1, sizeof(CfWalkFrame))) {
    cf_cube_fail(err, err_cap, "out of memory");
    return false;
  }
  memset(&stack[0], 0, sizeof(stack[0]));
  stack[0].depth = depth;
  stack[0].index = index;
  stack[0].choices = (size_t)(tree->radix[depth + 1] / tree->radix[depth]);
  n_stack = 1;
  while (ok && n_stack > 0) {
    CfWalkFrame* frame = &stack[n_stack - 1];
    if (frame->next_choice < frame->choices) {
      size_t choice = frame->next_choice++;
      size_t child_depth = frame->depth + 1;
      size_t child_index = frame->index + choice * (size_t)tree->radix[frame->depth];
      CfLeafMap* map = (CfLeafMap*)&tree->leaves[child_depth];
      CfLeafEntry* leaf = cf_leaf_map_find(map, (uint64_t)child_index);
      if (leaf != NULL) {
        uint64_t value = on_leaf(leaf_ctx, leaf->value);
        if (!cfcert_grow((void**)&frame->children, &frame->children_cap,
                         frame->n_children + 1, sizeof(uint64_t))) {
          cf_cube_fail(err, err_cap, "out of memory");
          ok = false;
          break;
        }
        frame->children[frame->n_children++] = value;
        continue;
      }
      if (!(child_depth + 1 < groups + 1)) {
        cf_cube_fail(err, err_cap,
                     "cube certificate does not cover the selector product");
        ok = false;
        break;
      }
      size_t child_choices = (size_t)(tree->radix[child_depth + 1] / tree->radix[child_depth]);
      if (!cfcert_grow((void**)&stack, &stack_cap, n_stack + 1, sizeof(CfWalkFrame))) {
        cf_cube_fail(err, err_cap, "out of memory");
        ok = false;
        break;
      }
      /* frame may have moved; re-derive the new frame slot. */
      CfWalkFrame* child = &stack[n_stack++];
      memset(child, 0, sizeof(*child));
      child->depth = child_depth;
      child->index = child_index;
      child->choices = child_choices;
      continue;
    }
    uint64_t result = on_node(node_ctx, frame->depth, frame->index, frame->children,
                              frame->n_children);
    free(frame->children);
    n_stack--;
    if (n_stack == 0) {
      *out = result;
      break;
    }
    CfWalkFrame* parent = &stack[n_stack - 1];
    if (!cfcert_grow((void**)&parent->children, &parent->children_cap,
                     parent->n_children + 1, sizeof(uint64_t))) {
      cf_cube_fail(err, err_cap, "out of memory");
      ok = false;
      break;
    }
    parent->children[parent->n_children++] = result;
  }
  for (size_t i = 0; i < n_stack; i++) free(stack[i].children);
  free(stack);
  return ok;
}

static uint64_t cf_zero_leaf(void* ctx, size_t cube) {
  (void)ctx;
  (void)cube;
  return 0;
}

static uint64_t cf_zero_node(void* ctx, size_t depth, size_t index, const uint64_t* children,
                             size_t n_children) {
  (void)ctx;
  (void)depth;
  (void)index;
  (void)children;
  (void)n_children;
  return 0;
}

static bool cf_build_base_index(const CfCnf* base, CfClauseMap* index, char* err,
                                size_t err_cap) {
  cf_clause_map_init(index);
  for (size_t i = 0; i < base->nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(base, i, &len);
    size_t sorted_len = 0;
    int32_t* sorted = cf_sorted_copy(clause, len, false, &sorted_len);
    if (sorted == NULL && len != 0) {
      cf_clause_map_free(index);
      return cf_cube_fail(err, err_cap, "out of memory");
    }
    bool ok = cf_clause_map_emplace(index, sorted, sorted_len, (uint64_t)(i + 1));
    free(sorted);
    if (!ok) {
      cf_clause_map_free(index);
      return cf_cube_fail(err, err_cap, "out of memory");
    }
  }
  return true;
}

static bool cf_check_coverage_tree(const CfCubeCertificate* certificate, CfCubeTree* tree,
                                   char* err, size_t err_cap) {
  if (certificate->n_parts == 0 || certificate->base.nclauses == 0 ||
      certificate->base_variables <= 0)
    return cf_cube_fail(err, err_cap, "cube certificate has no common base");
  int32_t max_base_variable = 0;
  for (size_t i = 0; i < certificate->base.nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(&certificate->base, i, &len);
    for (size_t j = 0; j < len; j++) {
      int32_t lit = clause[j];
      int32_t var = 0;
      if (lit == 0 || !cf_var_of(lit, &var) || var > certificate->base_variables)
        return cf_cube_fail(err, err_cap,
                            "base clause uses a variable outside the shared range");
      if (var > max_base_variable) max_base_variable = var;
    }
  }
  if (max_base_variable != certificate->base_variables)
    return cf_cube_fail(
        err, err_cap, "base_variables does not match the highest variable in the common base");
  CfClauseMap base_index;
  if (!cf_build_base_index(&certificate->base, &base_index, err, err_cap)) return false;
  CfU64Map seen;
  cf_u64_map_init(&seen);
  bool ok = true;
  for (size_t g = 0; ok && g < certificate->selectors.nclauses; g++) {
    size_t len = 0;
    const int32_t* group = cf_cnf_clause(&certificate->selectors, g, &len);
    for (size_t j = 0; j < len; j++) {
      int32_t selector = group[j];
      bool bad = !(selector > 0 && selector <= certificate->base_variables) ||
                 cf_u64_map_find(&seen, (uint64_t)selector) != NULL ||
                 !cf_u64_map_put(&seen, (uint64_t)(selector > 0 ? selector : 0), 1);
      if (bad) {
        cf_cube_fail(err, err_cap,
                     "selector groups must use distinct positive shared variables");
        ok = false;
        break;
      }
    }
    if (!ok) break;
    size_t sorted_len = 0;
    int32_t* sorted = cf_sorted_copy(group, len, false, &sorted_len);
    if (sorted == NULL && len != 0) {
      cf_cube_fail(err, err_cap, "out of memory");
      ok = false;
      break;
    }
    if (cf_clause_map_find(&base_index, sorted, sorted_len) == NULL) {
      cf_cube_fail(err, err_cap, "the common CNF does not require a selector from a group");
      ok = false;
    }
    free(sorted);
  }
  cf_u64_map_free(&seen);
  cf_clause_map_free(&base_index);
  if (!ok) return false;
  if (!cf_build_cube_tree(certificate, tree, err, err_cap)) return false;
  uint64_t ignored = 0;
  if (!cf_walk_cube_tree(tree, certificate->selectors.nclauses, 0, 0, cf_zero_leaf, NULL,
                         cf_zero_node, NULL, &ignored, err, err_cap)) {
    cf_cube_tree_release(tree, certificate->selectors.nclauses);
    return false;
  }
  return true;
}

bool cf_cube_check_coverage(const CfCubeCertificate* certificate, size_t* listed_out,
                            char* err, size_t err_cap) {
  CfCubeTree tree;
  if (!cf_check_coverage_tree(certificate, &tree, err, err_cap)) return false;
  *listed_out = tree.listed;
  cf_cube_tree_release(&tree, certificate->selectors.nclauses);
  return true;
}

/* ---------------- per-part check ---------------- */

static bool cf_log_step_source_next(void* ctx, CfLrupStep* out) {
  return cf_lrup_log_iter_next((CfLrupLogIter*)ctx, out);
}

CfLrupResult cf_cube_check_part(const CfCubeCertificate* certificate,
                                const CfCubePart* part) {
  CfLrupResult result;
  cf_lrup_result_init(&result);
  char err[256];
  err[0] = '\0';
  CfCnf exclusions;
  if (!cf_cube_exclusions(certificate, part, &exclusions, err, sizeof(err))) {
    snprintf(result.message, sizeof(result.message), "%s", err);
    return result;
  }
  CfCnf concat;
  cf_cnf_init(&concat);
  bool built = cf_clauses_append_cnf(&concat, &certificate->base) &&
               cf_clauses_append_cnf(&concat, &part->extension) &&
               cf_clauses_finish(&concat);
  if (!built) {
    cf_cnf_free(&exclusions);
    cf_cnf_free(&concat);
    snprintf(result.message, sizeof(result.message), "%s", "out of memory");
    return result;
  }
  CfClauseRef* required = NULL;
  if (exclusions.nclauses != 0) {
    required = (CfClauseRef*)malloc(exclusions.nclauses * sizeof(CfClauseRef));
    if (required == NULL) {
      cf_cnf_free(&exclusions);
      cf_cnf_free(&concat);
      snprintf(result.message, sizeof(result.message), "%s", "out of memory");
      return result;
    }
    for (size_t i = 0; i < exclusions.nclauses; i++) {
      size_t len = 0;
      required[i].lits = cf_cnf_clause(&exclusions, i, &len);
      required[i].len = len;
    }
  }
  uint64_t* assumed = NULL;
  if (part->n_imports != 0) {
    assumed = (uint64_t*)malloc(part->n_imports * sizeof(uint64_t));
    if (assumed == NULL) {
      free(required);
      cf_cnf_free(&exclusions);
      cf_cnf_free(&concat);
      snprintf(result.message, sizeof(result.message), "%s", "out of memory");
      return result;
    }
    for (size_t i = 0; i < part->n_imports; i++) assumed[i] = part->imports[i].addition;
  }
  CfLrupLogIter iter;
  cf_lrup_log_iter_init(&iter, &part->proof);
  CfLrupStepSource source;
  source.ctx = &iter;
  source.next = cf_log_step_source_next;
  result = cf_check_lrup_steps_source(&concat, source, required, exclusions.nclauses, assumed,
                                      part->n_imports, CF_NO_DEADLINE);
  if (cf_lrup_log_iter_error(&iter) && result.ok) {
    result.ok = false;
    result.refuted = false;
    snprintf(result.message, sizeof(result.message), "%s", "failed reading LRUP log");
  }
  cf_lrup_log_iter_free(&iter);
  free(assumed);
  free(required);
  cf_cnf_free(&exclusions);
  cf_cnf_free(&concat);
  return result;
}

/* ---------------- writers ---------------- */

static bool cf_has_depths(const CfCubeCertificate* certificate) {
  for (size_t i = 0; i < certificate->n_parts; i++)
    if (certificate->parts[i].n_depths != 0) return true;
  return false;
}

static bool cf_has_imports(const CfCubeCertificate* certificate) {
  for (size_t i = 0; i < certificate->n_parts; i++)
    if (certificate->parts[i].n_imports != 0) return true;
  return false;
}

static bool cf_write_clause_text(FILE* output, const int32_t* clause, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (fprintf(output, "%d ", (int)clause[i]) < 0) return false;
  return fputs("0\n", output) != EOF;
}

static bool cf_write_clause_list_text(FILE* output, const CfCnf* list) {
  for (size_t i = 0; i < list->nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(list, i, &len);
    if (!cf_write_clause_text(output, clause, len)) return false;
  }
  return true;
}

bool cf_cube_write_text(FILE* output, const CfCubeCertificate* certificate, char* err,
                        size_t err_cap) {
  if (certificate->n_parts == 0 || certificate->base.nclauses == 0)
    return cf_cube_fail(err, err_cap, "cube certificate has no common base");
  bool imports = cf_has_imports(certificate);
  bool depths = imports || cf_has_depths(certificate);
  bool ok = fprintf(output, "%s\n%d %zu %zu %zu\n",
                    imports ? "SYNSAT-CUBE-LRUP-3"
                            : depths ? "SYNSAT-CUBE-LRUP-2" : "SYNSAT-CUBE-LRUP-1",
                    (int)certificate->base_variables, certificate->base.nclauses,
                    certificate->selectors.nclauses, certificate->n_parts) >= 0;
  if (ok) ok = cf_write_clause_list_text(output, &certificate->selectors);
  if (ok) ok = cf_write_clause_list_text(output, &certificate->base);
  for (size_t p = 0; ok && p < certificate->n_parts; p++) {
    const CfCubePart* part = &certificate->parts[p];
    ok = fprintf(output, "%zu %zu %zu\n", part->n_cubes, part->extension.nclauses,
                 cf_lrup_log_size(&part->proof)) >= 0;
    for (size_t at = 0; ok && at < part->n_cubes; at++) {
      if (depths)
        ok = fprintf(output, "%zu ", cf_cube_depth_at(part, at,
                                                      certificate->selectors.nclauses)) >= 0;
      if (ok) ok = fprintf(output, "%zu ", part->cubes[at]) >= 0;
    }
    if (ok) ok = fputc('\n', output) != EOF;
    if (ok && imports) {
      ok = fprintf(output, "%zu", part->n_imports) >= 0;
      for (size_t i = 0; ok && i < part->n_imports; i++)
        ok = fprintf(output, " %llu %zu %llu",
                     (unsigned long long)part->imports[i].addition,
                     part->imports[i].source_part,
                     (unsigned long long)part->imports[i].source_addition) >= 0;
      if (ok) ok = fputc('\n', output) != EOF;
    }
    if (ok) ok = cf_write_clause_list_text(output, &part->extension);
    if (ok) {
      char step_err[128];
      ok = cf_lrup_log_write_text(output,
                                  (uint64_t)certificate->base.nclauses +
                                      (uint64_t)part->extension.nclauses,
                                  &part->proof, step_err, sizeof(step_err));
      if (!ok) cf_cube_set_err(err, err_cap, "%s", step_err);
    }
  }
  if (ok && ferror(output)) ok = false;
  if (!ok && err != NULL && err_cap != 0 && err[0] == '\0')
    cf_cube_fail(err, err_cap, "failed writing cube LRUP package");
  return ok;
}

typedef struct {
  FILE* output;
  unsigned char buffer[65536];
  size_t len;
  char* err;
  size_t err_cap;
} CfCubeBinWriter;

static bool cf_bin_writer_flush(CfCubeBinWriter* w) {
  if (w->len == 0) return true;
  if (fwrite(w->buffer, 1, w->len, w->output) != w->len) {
    cf_cube_fail(w->err, w->err_cap, "failed writing binary cube LRUP package");
    return false;
  }
  w->len = 0;
  return true;
}

static bool cf_bin_writer_byte(CfCubeBinWriter* w, unsigned char byte) {
  if (w->len == sizeof(w->buffer)) {
    if (!cf_bin_writer_flush(w)) return false;
  }
  w->buffer[w->len++] = byte;
  return true;
}

static bool cf_bin_writer_unsigned(CfCubeBinWriter* w, uint64_t value) {
  while (value >= 128) {
    if (!cf_bin_writer_byte(w, (unsigned char)(128u | (value & 127u)))) return false;
    value >>= 7;
  }
  return cf_bin_writer_byte(w, (unsigned char)value);
}

static bool cf_bin_writer_signed(CfCubeBinWriter* w, int64_t value) {
  if (value == INT64_MIN)
    return cf_cube_fail(w->err, w->err_cap,
                        "cube certificate integer is too large for binary encoding");
  return cf_bin_writer_unsigned(w, value >= 0 ? (uint64_t)value * 2u
                                              : (uint64_t)(-(value + 1)) * 2u + 3u);
}

static bool cf_bin_writer_clause(CfCubeBinWriter* w, const int32_t* clause, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (!cf_bin_writer_signed(w, (int64_t)clause[i])) return false;
  return cf_bin_writer_byte(w, 0);
}

static bool cf_bin_writer_clause_list(CfCubeBinWriter* w, const CfCnf* list) {
  for (size_t i = 0; i < list->nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(list, i, &len);
    if (!cf_bin_writer_clause(w, clause, len)) return false;
  }
  return true;
}

bool cf_cube_write_binary(FILE* output, const CfCubeCertificate* certificate, char* err,
                          size_t err_cap) {
  if (certificate->n_parts == 0 || certificate->base.nclauses == 0)
    return cf_cube_fail(err, err_cap, "cube certificate has no common base");
  if (certificate->base_variables < 0)
    return cf_cube_fail(err, err_cap, "invalid cube certificate variable count");
  bool imports = cf_has_imports(certificate);
  bool depths = imports || cf_has_depths(certificate);
  if (fprintf(output, "%s\n",
              imports ? "SYNSAT-CUBE-LRUP-B3"
                      : depths ? "SYNSAT-CUBE-LRUP-B2" : "SYNSAT-CUBE-LRUP-B1") < 0)
    return cf_cube_fail(err, err_cap, "failed writing binary cube LRUP package");
  CfCubeBinWriter w;
  memset(&w, 0, sizeof(w));
  w.output = output;
  w.err = err;
  w.err_cap = err_cap;
  bool ok = cf_bin_writer_unsigned(&w, (uint64_t)certificate->base_variables);
  if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)certificate->base.nclauses);
  if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)certificate->selectors.nclauses);
  if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)certificate->n_parts);
  if (ok) ok = cf_bin_writer_clause_list(&w, &certificate->selectors);
  if (ok) ok = cf_bin_writer_clause_list(&w, &certificate->base);
  for (size_t p = 0; ok && p < certificate->n_parts; p++) {
    const CfCubePart* part = &certificate->parts[p];
    ok = cf_bin_writer_unsigned(&w, (uint64_t)part->n_cubes);
    if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)part->extension.nclauses);
    if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)cf_lrup_log_size(&part->proof));
    for (size_t at = 0; ok && at < part->n_cubes; at++) {
      if (depths)
        ok = cf_bin_writer_unsigned(&w, (uint64_t)cf_cube_depth_at(
                                            part, at, certificate->selectors.nclauses));
      if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)part->cubes[at]);
    }
    if (ok && imports) {
      ok = cf_bin_writer_unsigned(&w, (uint64_t)part->n_imports);
      for (size_t i = 0; ok && i < part->n_imports; i++) {
        ok = cf_bin_writer_unsigned(&w, part->imports[i].addition);
        if (ok) ok = cf_bin_writer_unsigned(&w, (uint64_t)part->imports[i].source_part);
        if (ok) ok = cf_bin_writer_unsigned(&w, part->imports[i].source_addition);
      }
    }
    if (ok) ok = cf_bin_writer_clause_list(&w, &part->extension);
    if (ok) ok = cf_bin_writer_flush(&w);
    for (size_t c = 0; ok && c < cf_lrup_log_chunk_count(&part->proof); c++) {
      const unsigned char* data = NULL;
      size_t size = 0;
      if (!cf_lrup_log_chunk(&part->proof, c, &data, &size)) {
        ok = false;
        break;
      }
      if (size != 0 && fwrite(data, 1, size, output) != size) {
        cf_cube_fail(err, err_cap, "failed writing binary cube LRUP package");
        ok = false;
      }
    }
  }
  if (ok) ok = cf_bin_writer_flush(&w);
  return ok;
}

/* ---------------- parsers ---------------- */

typedef struct {
  FILE* in;
  bool error;
} CfCubeTextReader;

static int cf_text_getc(CfCubeTextReader* r) {
  int c = fgetc(r->in);
  if (c == EOF && ferror(r->in)) r->error = true;
  return c;
}

static bool cf_text_is_space(int c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* operator>>-shaped token read: leading whitespace skipped, the
 * terminating whitespace is pushed back (ungetc) so callers can
 * still observe the end-of-line after a token, like the C++ stream. */
static bool cf_text_token(CfCubeTextReader* r, char* buf, size_t cap, size_t* len_out,
                          bool* too_long) {
  int c;
  do {
    c = cf_text_getc(r);
    if (c == EOF) return false;
  } while (cf_text_is_space(c));
  size_t len = 0;
  *too_long = false;
  while (c != EOF && !cf_text_is_space(c)) {
    if (len + 1 < cap)
      buf[len] = (char)c;
    else
      *too_long = true;
    len++;
    c = cf_text_getc(r);
  }
  if (c != EOF) ungetc(c, r->in);
  if (len < cap)
    buf[len] = '\0';
  else
    buf[cap - 1] = '\0';
  *len_out = len;
  return true;
}

static bool cf_text_next_u64(CfCubeTextReader* r, uint64_t* out) {
  char buf[64];
  size_t len = 0;
  bool too_long = false;
  if (!cf_text_token(r, buf, sizeof(buf), &len, &too_long) || too_long) return false;
  return cfcert_parse_u64(buf, len, out);
}

static bool cf_text_next_i64(CfCubeTextReader* r, int64_t* out) {
  char buf[64];
  size_t len = 0;
  bool too_long = false;
  if (!cf_text_token(r, buf, sizeof(buf), &len, &too_long) || too_long) return false;
  return cfcert_parse_i64(buf, len, out);
}

/* read_clause: integers to the terminating 0, appended to a reusable
 * scratch; returns the scratch via out params (owned by caller). */
static bool cf_text_read_clause(CfCubeTextReader* r, int32_t** scratch, size_t* cap,
                                size_t* n_out, char* err, size_t err_cap) {
  size_t n = 0;
  for (;;) {
    int64_t literal = 0;
    if (!cf_text_next_i64(r, &literal)) {
      /* Distinguish a clean EOF mid-clause (either way the C++ throws
       * the truncated message once extraction fails). */
      return cf_cube_fail(err, err_cap, "truncated cube certificate clause");
    }
    if (literal == 0) break;
    if (literal == (int64_t)INT32_MIN)
      return cf_cube_fail(err, err_cap, "invalid cube certificate literal");
    if (literal < (int64_t)INT32_MIN || literal > (int64_t)INT32_MAX)
      return cf_cube_fail(err, err_cap, "truncated cube certificate clause");
    if (!cfcert_grow((void**)scratch, cap, n + 1, sizeof(int32_t)))
      return cf_cube_fail(err, err_cap, "out of memory");
    (*scratch)[n++] = (int32_t)literal;
  }
  *n_out = n;
  return true;
}

static bool cf_text_expect_eof(CfCubeTextReader* r, char* err, size_t err_cap) {
  int c;
  do {
    c = cf_text_getc(r);
  } while (c != EOF && cf_text_is_space(c));
  if (c != EOF || r->error)
    return cf_cube_fail(err, err_cap, "unexpected data after cube LRUP certificate");
  return true;
}

typedef struct {
  FILE* in;
  unsigned char buffer[65536];
  size_t position;
  size_t length;
  bool done;
  bool error;
  char* err;
  size_t err_cap;
} CfCubeBinReader;

static bool cf_bin_fail(CfCubeBinReader* r, const char* message) {
  cf_cube_set_err(r->err, r->err_cap, "%s", message);
  return false;
}

static bool cf_bin_byte(CfCubeBinReader* r, unsigned char* out) {
  if (r->position >= r->length) {
    if (r->done || r->error) return cf_bin_fail(r, "truncated binary cube LRUP package");
    size_t n = fread(r->buffer, 1, sizeof(r->buffer), r->in);
    if (n == 0) {
      if (ferror(r->in)) r->error = true;
      r->done = true;
      return cf_bin_fail(r, "truncated binary cube LRUP package");
    }
    r->length = n;
    r->position = 0;
  }
  *out = r->buffer[r->position++];
  return true;
}

static bool cf_bin_unsigned(CfCubeBinReader* r, uint64_t* out) {
  uint64_t value = 0;
  for (int shift = 0;; shift += 7) {
    unsigned char byte = 0;
    if (!cf_bin_byte(r, &byte)) return false;
    if (shift >= 63 && !(shift == 63 && byte <= 1))
      return cf_bin_fail(r, "binary cube LRUP varint overflows");
    value |= (uint64_t)(byte & 127) << shift;
    if (byte < 128) {
      if (shift != 0 && (byte & 127) == 0)
        return cf_bin_fail(r, "binary cube LRUP varint is not canonical");
      *out = value;
      return true;
    }
  }
}

static bool cf_bin_signed(CfCubeBinReader* r, int64_t* out) {
  uint64_t encoded = 0;
  if (!cf_bin_unsigned(r, &encoded)) return false;
  int64_t magnitude = (int64_t)(encoded >> 1);
  *out = (encoded & 1) ? -magnitude : magnitude;
  return true;
}

static bool cf_bin_clause(CfCubeBinReader* r, int32_t** scratch, size_t* cap, size_t* n_out) {
  size_t n = 0;
  for (;;) {
    int64_t literal = 0;
    if (!cf_bin_signed(r, &literal)) return false;
    if (literal == 0) break;
    if (literal < -(int64_t)INT32_MAX || literal > (int64_t)INT32_MAX)
      return cf_bin_fail(r, "binary cube LRUP literal out of range");
    if (!cfcert_grow((void**)scratch, cap, n + 1, sizeof(int32_t))) {
      cf_bin_fail(r, "out of memory");
      return false;
    }
    (*scratch)[n++] = (int32_t)literal;
  }
  *n_out = n;
  return true;
}

static bool cf_bin_at_end(CfCubeBinReader* r) {
  if (r->position < r->length) return false;
  if (r->done) return true;
  size_t n = fread(r->buffer, 1, sizeof(r->buffer), r->in);
  if (n == 0) {
    r->done = true;
    return !r->error && !ferror(r->in);
  }
  r->length = n;
  r->position = 0;
  return false;
}

static bool cf_parse_binary(CfCubeBinReader* r, CfCubeCertificate* cert, bool with_depths,
                            bool with_imports, char* err, size_t err_cap) {
  uint64_t variables = 0;
  if (!cf_bin_unsigned(r, &variables)) return false;
  if (variables > (uint64_t)INT32_MAX) return cf_bin_fail(r, "invalid cube LRUP header");
  cert->base_variables = (int32_t)variables;
  uint64_t base_clauses = 0;
  uint64_t groups = 0;
  uint64_t parts = 0;
  if (!cf_bin_unsigned(r, &base_clauses) || !cf_bin_unsigned(r, &groups) ||
      !cf_bin_unsigned(r, &parts))
    return false;
  if (groups == 0 || groups > CF_CUBE_MAX_CUBES || parts == 0 ||
      parts > CF_CUBE_MAX_CUBES)
    return cf_bin_fail(r, "invalid cube LRUP header");
  int32_t* scratch = NULL;
  size_t scratch_cap = 0;
  size_t n = 0;
  bool ok = true;
  for (uint64_t i = 0; ok && i < groups; i++) {
    ok = cf_bin_clause(r, &scratch, &scratch_cap, &n) &&
         cf_clauses_append(&cert->selectors, scratch, n);
    if (!ok && r->err != NULL && r->err_cap != 0 && r->err[0] == '\0' && !r->error)
      cf_bin_fail(r, "out of memory");
  }
  uint64_t prod = 0;
  if (ok) ok = cf_cube_product(&cert->selectors, &prod, err, err_cap);
  for (uint64_t i = 0; ok && i < base_clauses; i++) {
    ok = cf_bin_clause(r, &scratch, &scratch_cap, &n) &&
         cf_clauses_append(&cert->base, scratch, n);
    if (!ok && !r->error && r->err != NULL && r->err_cap != 0 && r->err[0] == '\0')
      cf_bin_fail(r, "out of memory");
  }
  int64_t* hints = NULL;
  size_t hints_cap = 0;
  size_t n_hints = 0;
  for (uint64_t p = 0; ok && p < parts; p++) {
    CfCubePart part;
    cf_cube_part_init(&part);
    uint64_t cubes = 0;
    uint64_t extension = 0;
    uint64_t steps = 0;
    ok = cf_bin_unsigned(r, &cubes) && cf_bin_unsigned(r, &extension) &&
         cf_bin_unsigned(r, &steps);
    if (ok && !((cubes > 0 || with_imports) && cubes <= CF_CUBE_MAX_CUBES)) {
      cf_bin_fail(r, "invalid cube LRUP worker header");
      ok = false;
    }
    for (uint64_t j = 0; ok && j < cubes; j++) {
      uint64_t depth = 0;
      uint64_t cube = 0;
      if (with_depths) {
        ok = cf_bin_unsigned(r, &depth);
        if (ok && (depth < 1 || depth > groups)) {
          cf_bin_fail(r, "invalid cube depth");
          ok = false;
        }
      }
      if (ok) ok = cf_bin_unsigned(r, &cube);
      if (ok && cube >= prod) {
        cf_bin_fail(r, "cube index out of range");
        ok = false;
      }
      if (ok)
        ok = cf_cube_part_append_cube(&part, (size_t)cube, with_depths, (size_t)depth);
    }
    if (ok && with_imports) {
      uint64_t n_imports = 0;
      ok = cf_bin_unsigned(r, &n_imports);
      for (uint64_t j = 0; ok && j < n_imports; j++) {
        CfCubeImport import;
        memset(&import, 0, sizeof(import));
        uint64_t source = 0;
        ok = cf_bin_unsigned(r, &import.addition) && cf_bin_unsigned(r, &source) &&
             cf_bin_unsigned(r, &import.source_addition);
        if (ok && source >= parts) {
          cf_bin_fail(r, "cube part import names an invalid source part");
          ok = false;
        }
        if (ok) {
          import.source_part = (size_t)source;
          ok = cf_cube_part_append_import(&part, import);
        }
      }
    }
    for (uint64_t j = 0; ok && j < extension; j++) {
      ok = cf_bin_clause(r, &scratch, &scratch_cap, &n) &&
           cf_clauses_append(&part.extension, scratch, n);
    }
    if (ok && !cf_clauses_finish(&part.extension)) {
      cf_bin_fail(r, "out of memory");
      ok = false;
    }
    for (uint64_t j = 0; ok && j < steps; j++) {
      unsigned char tag = 0;
      ok = cf_bin_byte(r, &tag);
      if (!ok) break;
      if (tag == (unsigned char)'d') {
        int64_t deletion = 0;
        ok = cf_bin_signed(r, &deletion);
        if (ok && deletion == 0) {
          cf_bin_fail(r, "invalid zero LRUP deletion reference");
          ok = false;
        }
        if (ok) ok = cf_lrup_log_add_deletion(&part.proof, deletion);
      } else {
        if (tag != (unsigned char)'a') {
          cf_bin_fail(r, "invalid binary cube LRUP step tag");
          ok = false;
          break;
        }
        ok = cf_bin_clause(r, &scratch, &scratch_cap, &n);
        n_hints = 0;
        while (ok) {
          int64_t hint = 0;
          ok = cf_bin_signed(r, &hint);
          if (!ok || hint == 0) break;
          if (!cfcert_grow((void**)&hints, &hints_cap, n_hints + 1, sizeof(int64_t))) {
            cf_bin_fail(r, "out of memory");
            ok = false;
            break;
          }
          hints[n_hints++] = hint;
        }
        if (ok) ok = cf_lrup_log_add(&part.proof, scratch, n, hints, n_hints);
      }
    }
    if (ok) {
      ok = cf_cube_certificate_append_part(cert, &part);
      if (!ok) cf_bin_fail(r, "out of memory");
    } else {
      cf_cube_part_free(&part);
    }
  }
  if (ok && !cf_bin_at_end(r)) {
    cf_bin_fail(r, "unexpected data after cube LRUP certificate");
    ok = false;
  }
  if (ok) {
    if (!cf_clauses_finish(&cert->selectors) || !cf_clauses_finish(&cert->base)) {
      cf_bin_fail(r, "out of memory");
      ok = false;
    }
  }
  free(scratch);
  free(hints);
  return ok;
}

bool cf_cube_parse(FILE* input, CfCubeCertificate* out, char* err, size_t err_cap) {
  cf_cube_certificate_init(out);
  if (err != NULL && err_cap != 0) err[0] = '\0';
  CfCubeTextReader reader;
  reader.in = input;
  reader.error = false;
  char magic[64];
  size_t magic_len = 0;
  bool too_long = false;
  bool ok = cf_text_token(&reader, magic, sizeof(magic), &magic_len, &too_long) && !too_long;
  if (!ok) {
    cf_cube_fail(err, err_cap, "invalid cube LRUP header");
    cf_cube_certificate_free(out);
    return false;
  }
  bool is_binary1 = strcmp(magic, "SYNSAT-CUBE-LRUP-B1") == 0;
  bool is_binary2 = strcmp(magic, "SYNSAT-CUBE-LRUP-B2") == 0;
  bool is_binary3 = strcmp(magic, "SYNSAT-CUBE-LRUP-B3") == 0;
  if (is_binary1 || is_binary2 || is_binary3) {
    if (cf_text_getc(&reader) != '\n') {
      cf_cube_fail(err, err_cap, "invalid binary cube LRUP header");
      cf_cube_certificate_free(out);
      return false;
    }
    CfCubeBinReader bin;
    memset(&bin, 0, sizeof(bin));
    bin.in = input;
    bin.err = err;
    bin.err_cap = err_cap;
    ok = cf_parse_binary(&bin, out, is_binary2 || is_binary3, is_binary3, err, err_cap);
    if (!ok) {
      if (err != NULL && err_cap != 0 && err[0] == '\0')
        cf_cube_fail(err, err_cap, "out of memory");
      cf_cube_certificate_free(out);
      return false;
    }
    return true;
  }
  bool imports = strcmp(magic, "SYNSAT-CUBE-LRUP-3") == 0;
  bool depths = imports || strcmp(magic, "SYNSAT-CUBE-LRUP-2") == 0;
  bool known = imports || depths || strcmp(magic, "SYNSAT-CUBE-LRUP-1") == 0;
  int64_t base_variables = 0;
  uint64_t base_clauses = 0;
  uint64_t groups = 0;
  uint64_t parts = 0;
  ok = known && cf_text_next_i64(&reader, &base_variables) &&
       cf_text_next_u64(&reader, &base_clauses) && cf_text_next_u64(&reader, &groups) &&
       cf_text_next_u64(&reader, &parts) && base_variables >= 0 && groups > 0 &&
       groups <= CF_CUBE_MAX_CUBES && parts > 0 && parts <= CF_CUBE_MAX_CUBES &&
       base_variables <= INT32_MAX;
  if (!ok) {
    cf_cube_fail(err, err_cap, "invalid cube LRUP header");
    cf_cube_certificate_free(out);
    return false;
  }
  out->base_variables = (int32_t)base_variables;
  int32_t* scratch = NULL;
  size_t scratch_cap = 0;
  size_t n = 0;
  for (uint64_t i = 0; ok && i < groups; i++) {
    ok = cf_text_read_clause(&reader, &scratch, &scratch_cap, &n, err, err_cap) &&
         cf_clauses_append(&out->selectors, scratch, n);
    if (!ok && err != NULL && err_cap != 0 && err[0] == '\0')
      cf_cube_fail(err, err_cap, "out of memory");
  }
  uint64_t prod = 0;
  if (ok) ok = cf_cube_product(&out->selectors, &prod, err, err_cap);
  (void)prod;
  for (uint64_t i = 0; ok && i < base_clauses; i++) {
    ok = cf_text_read_clause(&reader, &scratch, &scratch_cap, &n, err, err_cap) &&
         cf_clauses_append(&out->base, scratch, n);
  }
  for (uint64_t p = 0; ok && p < parts; p++) {
    CfCubePart part;
    cf_cube_part_init(&part);
    uint64_t cubes = 0;
    uint64_t extension = 0;
    uint64_t lines = 0;
    ok = cf_text_next_u64(&reader, &cubes) && cf_text_next_u64(&reader, &extension) &&
         cf_text_next_u64(&reader, &lines) &&
         (cubes > 0 || imports) && cubes <= CF_CUBE_MAX_CUBES;
    if (!ok) cf_cube_fail(err, err_cap, "invalid cube LRUP worker header");
    for (uint64_t j = 0; ok && j < cubes; j++) {
      uint64_t depth = 0;
      uint64_t cube = 0;
      if (depths) {
        if (!cf_text_next_u64(&reader, &depth)) {
          cf_cube_fail(err, err_cap, "truncated cube index list");
          ok = false;
          break;
        }
      }
      if (!cf_text_next_u64(&reader, &cube)) {
        cf_cube_fail(err, err_cap, "truncated cube index list");
        ok = false;
        break;
      }
      ok = cf_cube_part_append_cube(&part, (size_t)cube, depths, (size_t)depth);
    }
    if (ok && imports) {
      uint64_t count = 0;
      if (!cf_text_next_u64(&reader, &count) || count > (uint64_t)INT32_MAX) {
        cf_cube_fail(err, err_cap, "invalid cube part import list");
        ok = false;
      }
      for (uint64_t j = 0; ok && j < count; j++) {
        CfCubeImport import;
        uint64_t source = 0;
        memset(&import, 0, sizeof(import));
        if (!cf_text_next_u64(&reader, &import.addition) ||
            !cf_text_next_u64(&reader, &source) ||
            !cf_text_next_u64(&reader, &import.source_addition) || source >= parts) {
          cf_cube_fail(err, err_cap, "invalid cube part import");
          ok = false;
          break;
        }
        import.source_part = (size_t)source;
        ok = cf_cube_part_append_import(&part, import);
      }
    }
    for (uint64_t j = 0; ok && j < extension; j++) {
      ok = cf_text_read_clause(&reader, &scratch, &scratch_cap, &n, err, err_cap) &&
           cf_clauses_append(&part.extension, scratch, n);
    }
    if (ok && !cf_clauses_finish(&part.extension)) {
      cf_cube_fail(err, err_cap, "out of memory");
      ok = false;
    }
    if (ok) {
      /* Remainder of the current line must be blank (C++ getline). */
      bool blank = false;
      int c = cf_text_getc(&reader);
      while (c != EOF) {
        if (c == '\n') {
          blank = true;
          break;
        }
        if (c != ' ' && c != '\t' && c != '\r') break;
        c = cf_text_getc(&reader);
      }
      if (!blank) {
        cf_cube_fail(err, err_cap, "unexpected text before worker LRUP log");
        ok = false;
      }
    }
    if (ok) {
      if (lines > (uint64_t)INT64_MAX) {
        cf_cube_fail(err, err_cap, "invalid cube LRUP worker header");
        ok = false;
      } else {
        ok = cf_read_lrup_steps(input, (uint64_t)out->base.nclauses +
                                            (uint64_t)part.extension.nclauses,
                                (int64_t)lines, &part.proof, err, err_cap);
      }
    }
    if (ok) {
      ok = cf_cube_certificate_append_part(out, &part);
      if (!ok) cf_cube_fail(err, err_cap, "out of memory");
    } else {
      cf_cube_part_free(&part);
    }
  }
  if (ok) ok = cf_text_expect_eof(&reader, err, err_cap);
  if (ok) {
    if (!cf_clauses_finish(&out->selectors) || !cf_clauses_finish(&out->base)) {
      cf_cube_fail(err, err_cap, "out of memory");
      ok = false;
    }
  }
  free(scratch);
  if (!ok) {
    if (err != NULL && err_cap != 0 && err[0] == '\0')
      cf_cube_fail(err, err_cap, "out of memory");
    cf_cube_certificate_free(out);
    return false;
  }
  return true;
}

/* ---------------- flattening ---------------- */

static bool cf_remap_literal(int32_t literal, int32_t base_variables,
                             size_t private_offset, int32_t* out, char* err,
                             size_t err_cap) {
  int32_t variable = 0;
  if (!cf_var_of(literal, &variable))
    return cf_cube_fail(err, err_cap, "invalid literal while flattening cube LRUP");
  if (variable <= base_variables) {
    *out = literal;
    return true;
  }
  uint64_t mapped = (uint64_t)base_variables + (uint64_t)private_offset +
                    (uint64_t)(variable - base_variables);
  if (mapped > (uint64_t)INT32_MAX)
    return cf_cube_fail(err, err_cap, "flattened cube LRUP variable range overflows int");
  *out = literal < 0 ? -(int32_t)mapped : (int32_t)mapped;
  return true;
}

typedef struct {
  size_t input_clause_count;
  size_t extension_offset;
  size_t private_variable_offset;
} CfPartLayout;

typedef struct {
  CfLrupLogIter iter;
  bool started;
  bool active;
  bool done;
  uint64_t local_additions;
  uint64_t* run_first;
  uint64_t* run_global;
  size_t n_runs;
  size_t runs_cap;
  size_t runs_global_cap;
  CfU64Map imported;
  size_t next_import;
  CfU64Map coverage_additions;
  CfClauseMap required_by_clause;
} CfPartCursor;

static void cf_cursor_free(CfPartCursor* cursor) {
  cf_lrup_log_iter_free(&cursor->iter);
  free(cursor->run_first);
  free(cursor->run_global);
  cf_u64_map_free(&cursor->imported);
  cf_u64_map_free(&cursor->coverage_additions);
  cf_clause_map_free(&cursor->required_by_clause);
}

static bool cf_global_of(const CfPartCursor* cursor, uint64_t local, uint64_t* out,
                         char* err, size_t err_cap) {
  CfU64Map* imported = (CfU64Map*)&cursor->imported;
  CfU64MapEntry* found = cf_u64_map_find(imported, local);
  if (found != NULL) {
    *out = found->value;
    return true;
  }
  size_t lo = 0;
  size_t hi = cursor->n_runs;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (cursor->run_first[mid] <= local)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo == 0)
    return cf_cube_fail(err, err_cap, "worker LRUP reference has no flattened addition");
  size_t run = lo - 1;
  *out = cursor->run_global[run] + (local - cursor->run_first[run]);
  return true;
}

typedef struct {
  size_t part_index;
  uint64_t target;
  bool resume_import;
  CfCubeImport import;
  uint64_t import_local;
  int32_t* import_normalized;
  size_t n_import_normalized;
} CfAdvanceFrame;

typedef struct {
  CfFlattenedCube* flattened;
  const CfCubeCertificate* certificate;
  uint64_t* selector_clause_ids;
  uint64_t global_additions;
  char* err;
  size_t err_cap;
  bool failed;
} CfCoverageCtx;

static uint64_t cf_bits_from_i64(int64_t value) {
  uint64_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static int64_t cf_i64_from_bits(uint64_t bits) {
  int64_t value = 0;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

typedef struct {
  const int64_t* exclusion_references;
} CfExclusionLeafCtx;

static uint64_t cf_exclusion_leaf(void* ctx, size_t cube) {
  const CfExclusionLeafCtx* leaf_ctx = (const CfExclusionLeafCtx*)ctx;
  return cf_bits_from_i64(leaf_ctx->exclusion_references[cube]);
}

static uint64_t cf_coverage_node(void* raw_ctx, size_t depth, size_t index,
                                 const uint64_t* children, size_t n_children) {
  CfCoverageCtx* ctx = (CfCoverageCtx*)raw_ctx;
  if (ctx->failed) return 0;
  if (ctx->global_additions >= (uint64_t)INT64_MAX) {
    cf_cube_fail(ctx->err, ctx->err_cap, "too many LRUP additions in flattened cube proof");
    ctx->failed = true;
    return 0;
  }
  int32_t* clause = NULL;
  size_t clause_cap = 0;
  int64_t* hints = NULL;
  size_t hints_cap = 0;
  bool ok = cfcert_grow((void**)&clause, &clause_cap, depth != 0 ? depth : 1,
                        sizeof(int32_t)) &&
            cfcert_grow((void**)&hints, &hints_cap, n_children + 1, sizeof(int64_t));
  size_t at = index;
  for (size_t group = 0; ok && group < depth; group++) {
    size_t len = 0;
    const int32_t* choices = cf_cnf_clause(&ctx->certificate->selectors, group, &len);
    clause[group] = -choices[at % len];
    at /= len;
  }
  for (size_t i = 0; ok && i < n_children; i++) hints[i] = cf_i64_from_bits(children[i]);
  if (ok) {
    hints[n_children] = (int64_t)ctx->selector_clause_ids[depth];
    ok = cf_lrup_log_add(&ctx->flattened->proof, clause, depth, hints, n_children + 1);
  }
  free(clause);
  free(hints);
  if (!ok) {
    if (!ctx->failed) {
      cf_cube_fail(ctx->err, ctx->err_cap,
                   "too many LRUP additions in flattened cube proof");
      ctx->failed = true;
    }
    return 0;
  }
  ctx->global_additions++;
  return cf_bits_from_i64(-(int64_t)ctx->global_additions);
}

bool cf_cube_flatten(const CfCubeCertificate* certificate, bool check_worker_logs,
                     CfFlattenedCube* out, char* err, size_t err_cap) {
  cf_flattened_cube_init(out);
  if (err != NULL && err_cap != 0) err[0] = '\0';
  CfCubeTree tree;
  if (!cf_check_coverage_tree(certificate, &tree, err, err_cap)) {
    cf_flattened_cube_free(out);
    return false;
  }
  size_t groups = certificate->selectors.nclauses;
  out->covered_cubes = tree.listed;
  size_t base_size = certificate->base.nclauses;
  bool ok = cf_clauses_append_cnf(&out->cnf, &certificate->base);
  if (!ok) cf_cube_fail(err, err_cap, "out of memory");

  CfClauseMap base_index;
  cf_clause_map_init(&base_index);
  if (ok) ok = cf_build_base_index(&certificate->base, &base_index, err, err_cap);
  uint64_t* selector_clause_ids = NULL;
  CfPartLayout* layouts = NULL;
  CfU64Map* exported = NULL;
  CfPartCursor* cursors = NULL;
  int64_t* exclusion_references = NULL;
  CfAdvanceFrame* advance_stack = NULL;
  size_t advance_cap = 0;
  size_t n_advance = 0;

  if (ok) {
    selector_clause_ids =
        (uint64_t*)malloc((groups != 0 ? groups : 1) * sizeof(uint64_t));
    if (selector_clause_ids == NULL) ok = cf_cube_fail(err, err_cap, "out of memory");
  }
  for (size_t group = 0; ok && group < groups; group++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(&certificate->selectors, group, &len);
    size_t sorted_len = 0;
    int32_t* sorted = cf_sorted_copy(clause, len, false, &sorted_len);
    CfClauseMapEntry* found =
        sorted != NULL || len == 0 ? cf_clause_map_find(&base_index, sorted, sorted_len)
                                   : NULL;
    free(sorted);
    if (found == NULL) {
      ok = cf_cube_fail(err, err_cap, "common CNF is missing a selector group clause");
      break;
    }
    selector_clause_ids[group] = found->value;
  }

  if (ok) {
    layouts = (CfPartLayout*)calloc(certificate->n_parts != 0 ? certificate->n_parts : 1,
                                    sizeof(CfPartLayout));
    if (layouts == NULL) ok = cf_cube_fail(err, err_cap, "out of memory");
  }
  size_t extension_offset = 0;
  size_t private_variable_offset = 0;
  for (size_t p = 0; ok && p < certificate->n_parts; p++) {
    const CfCubePart* part = &certificate->parts[p];
    if (check_worker_logs) {
      CfLrupResult local = cf_cube_check_part(certificate, part);
      if (!local.ok) {
        cf_cube_set_err(err, err_cap, "worker LRUP check failed: %s", local.message);
        ok = false;
        break;
      }
    }
    int32_t max_variable = certificate->base_variables;
    for (size_t i = 0; i < part->extension.nclauses && ok; i++) {
      size_t len = 0;
      const int32_t* clause = cf_cnf_clause(&part->extension, i, &len);
      for (size_t j = 0; j < len; j++) {
        int32_t var = 0;
        if (!cf_var_of(clause[j], &var)) {
          ok = cf_cube_fail(err, err_cap,
                            "invalid literal while flattening cube LRUP");
          break;
        }
        if (var > max_variable) max_variable = var;
      }
    }
    if (ok) {
      CfLrupLogIter scan;
      cf_lrup_log_iter_init(&scan, &part->proof);
      CfLrupStep step;
      while (ok && cf_lrup_log_iter_next(&scan, &step)) {
        for (size_t j = 0; j < step.n_literals; j++) {
          int32_t var = 0;
          if (!cf_var_of(step.literals[j], &var)) {
            ok = cf_cube_fail(err, err_cap,
                              "invalid literal while flattening cube LRUP");
            break;
          }
          if (var > max_variable) max_variable = var;
        }
      }
      if (ok && cf_lrup_log_iter_error(&scan))
        ok = cf_cube_fail(err, err_cap, "failed reading LRUP log");
      cf_lrup_log_iter_free(&scan);
    }
    if (!ok) break;
    size_t private_width =
        max_variable > certificate->base_variables
            ? (size_t)(max_variable - certificate->base_variables)
            : 0;
    uint64_t private_limit = (uint64_t)(INT32_MAX - certificate->base_variables);
    if ((uint64_t)private_variable_offset > private_limit ||
        (uint64_t)private_width > private_limit - (uint64_t)private_variable_offset) {
      ok = cf_cube_fail(err, err_cap, "flattened cube LRUP variable range overflows int");
      break;
    }
    size_t extension_count = part->extension.nclauses;
    layouts[p].input_clause_count = base_size + extension_count;
    layouts[p].extension_offset = extension_offset;
    layouts[p].private_variable_offset = private_variable_offset;
    if (extension_count > SIZE_MAX - extension_offset) {
      ok = cf_cube_fail(err, err_cap, "too many cube extension clauses");
      break;
    }
    uint64_t clause_limit = (uint64_t)INT64_MAX;
    if ((uint64_t)out->cnf.nclauses > clause_limit ||
        (uint64_t)extension_count > clause_limit - (uint64_t)out->cnf.nclauses) {
      ok = cf_cube_fail(err, err_cap, "flattened cube LRUP has too many input clauses");
      break;
    }
    for (size_t i = 0; ok && i < extension_count; i++) {
      size_t len = 0;
      const int32_t* clause = cf_cnf_clause(&part->extension, i, &len);
      int32_t* remapped = NULL;
      if (len != 0) {
        remapped = (int32_t*)malloc(len * sizeof(int32_t));
        if (remapped == NULL) {
          ok = cf_cube_fail(err, err_cap, "out of memory");
          break;
        }
        for (size_t j = 0; j < len; j++) {
          ok = cf_remap_literal(clause[j], certificate->base_variables,
                                private_variable_offset, &remapped[j], err, err_cap);
          if (!ok) break;
        }
      }
      if (ok) ok = cf_clauses_append(&out->cnf, remapped, len);
      free(remapped);
      if (!ok && err != NULL && err_cap != 0 && err[0] == '\0')
        cf_cube_fail(err, err_cap, "out of memory");
    }
    extension_offset += extension_count;
    private_variable_offset += private_width;
  }
  if (ok) {
    out->variables = certificate->base_variables + (int32_t)private_variable_offset;
    if (!cf_clauses_finish(&out->cnf)) ok = cf_cube_fail(err, err_cap, "out of memory");
  }

  if (ok) {
    exclusion_references =
        (int64_t*)calloc(tree.listed != 0 ? tree.listed : 1, sizeof(int64_t));
    exported = (CfU64Map*)calloc(certificate->n_parts != 0 ? certificate->n_parts : 1,
                                 sizeof(CfU64Map));
    cursors = (CfPartCursor*)calloc(certificate->n_parts != 0 ? certificate->n_parts : 1,
                                    sizeof(CfPartCursor));
    if (exclusion_references == NULL || exported == NULL || cursors == NULL)
      ok = cf_cube_fail(err, err_cap, "out of memory");
  }
  if (ok) {
    for (size_t i = 0; i < certificate->n_parts; i++) {
      cf_u64_map_init(&exported[i]);
      CfPartCursor* cursor = &cursors[i];
      memset(cursor, 0, sizeof(*cursor));
      cf_lrup_log_iter_init(&cursor->iter, &certificate->parts[i].proof);
      cf_u64_map_init(&cursor->imported);
      cf_u64_map_init(&cursor->coverage_additions);
      cf_clause_map_init(&cursor->required_by_clause);
    }
    for (size_t p = 0; ok && p < certificate->n_parts; p++) {
      const CfCubePart* part = &certificate->parts[p];
      for (size_t i = 0; i < part->n_imports; i++) {
        bool existed = cf_u64_map_find(&exported[part->imports[i].source_part],
                                       part->imports[i].source_addition) != NULL;
        if (!existed) {
          ok = cf_u64_map_set_clause(&exported[part->imports[i].source_part],
                                     part->imports[i].source_addition, NULL, 0);
          if (ok) {
            /* Registered but not yet derived: the slot starts unfilled. */
            CfU64MapEntry* entry = cf_u64_map_find(
                &exported[part->imports[i].source_part],
                part->imports[i].source_addition);
            if (entry != NULL) entry->filled = false;
          }
          if (!ok) break;
        }
      }
    }
  }

  size_t first_listed_cube = 0;
  for (size_t p = 0; ok && p < certificate->n_parts; p++) {
    const CfCubePart* part = &certificate->parts[p];
    CfCnf exclusions;
    if (!cf_cube_exclusions(certificate, part, &exclusions, err, err_cap)) {
      ok = false;
      break;
    }
    for (size_t i = 0; i < part->n_cubes; i++) {
      size_t len = 0;
      const int32_t* clause = cf_cnf_clause(&exclusions, i, &len);
      size_t norm_len = 0;
      int32_t* normalized = cf_sorted_copy(clause, len, true, &norm_len);
      if (normalized == NULL && len != 0) {
        free(normalized);
        cf_cnf_free(&exclusions);
        ok = cf_cube_fail(err, err_cap, "out of memory");
        break;
      }
      bool duplicate =
          cf_clause_map_find(&cursors[p].required_by_clause, normalized, norm_len) != NULL;
      bool inserted_ok =
          !duplicate && cf_clause_map_emplace(&cursors[p].required_by_clause, normalized,
                                              norm_len, first_listed_cube + i);
      free(normalized);
      if (duplicate) {
        cf_cube_fail(err, err_cap, "duplicate cube exclusion clause in worker");
        ok = false;
        break;
      }
      if (!inserted_ok) {
        ok = cf_cube_fail(err, err_cap, "out of memory");
        break;
      }
    }
    cf_cnf_free(&exclusions);
    first_listed_cube += part->n_cubes;
  }

  uint64_t global_additions = 0;
  bool refuted = false;

  /* Iterative import-resolving advance (explicit stack, mirroring the
   * C++ AdvanceFrame machine). */
  for (size_t part_index = 0; ok && part_index < certificate->n_parts && !refuted;
       part_index++) {
    /* push_frame(part_index, UINT64_MAX) */
    {
      CfPartCursor* cursor = &cursors[part_index];
      if (cursor->done || cursor->local_additions >= UINT64_MAX) continue;
      if (cursor->active) {
        ok = cf_cube_fail(err, err_cap, "cube part imports are cyclic");
        break;
      }
      cursor->active = true;
      if (!cfcert_grow((void**)&advance_stack, &advance_cap, n_advance + 1,
                       sizeof(CfAdvanceFrame))) {
        ok = cf_cube_fail(err, err_cap, "out of memory");
        break;
      }
      CfAdvanceFrame* frame = &advance_stack[n_advance++];
      memset(frame, 0, sizeof(*frame));
      frame->part_index = part_index;
      frame->target = UINT64_MAX;
    }
    while (ok && n_advance > 0) {
      CfAdvanceFrame* frame = &advance_stack[n_advance - 1];
      if (frame->resume_import) {
        CfCubeImport import = frame->import;
        uint64_t local = frame->import_local;
        int32_t* normalized = frame->import_normalized;
        size_t n_normalized = frame->n_import_normalized;
        frame->import_normalized = NULL;
        frame->n_import_normalized = 0;
        frame->resume_import = false;
        if (refuted) {
          free(normalized);
          while (n_advance > 0) {
            cursors[advance_stack[n_advance - 1].part_index].active = false;
            free(advance_stack[n_advance - 1].import_normalized);
            advance_stack[n_advance - 1].import_normalized = NULL;
            n_advance--;
          }
          break;
        }
        CfPartCursor* cursor = &cursors[frame->part_index];
        CfPartCursor* source = &cursors[import.source_part];
        if (source->local_additions < import.source_addition) {
          free(normalized);
          ok = cf_cube_fail(err, err_cap,
                            "cube part import names a missing source addition");
          break;
        }
        if (source->active && source->local_additions == import.source_addition) {
          free(normalized);
          ok = cf_cube_fail(err, err_cap, "cube part imports are cyclic");
          break;
        }
        CfU64MapEntry* exported_entry =
            cf_u64_map_find(&exported[import.source_part], import.source_addition);
        bool matches = exported_entry != NULL && exported_entry->filled &&
                       exported_entry->clause_len == n_normalized &&
                       (n_normalized == 0 ||
                        memcmp(exported_entry->clause, normalized,
                               n_normalized * sizeof(int32_t)) == 0);
        if (!matches && exported_entry != NULL && !exported_entry->filled) {
          /* An unfilled slot reached here means the source stopped at
           * its own unresolved import (the C++ compares against the
           * empty placeholder and reports a differing clause). */
          matches = false;
        }
        if (!matches) {
          free(normalized);
          ok = cf_cube_fail(err, err_cap,
                            "imported cube LRUP clause differs from its source");
          break;
        }
        uint64_t global = 0;
        ok = cf_global_of(source, import.source_addition, &global, err, err_cap);
        if (ok) ok = cf_u64_map_put(&cursor->imported, local, global);
        if (ok) {
          CfU64MapEntry* own = cf_u64_map_find(&exported[frame->part_index], local);
          if (own != NULL)
            ok = cf_u64_map_set_clause(&exported[frame->part_index], local, normalized,
                                       n_normalized);
        }
        if (ok) {
          CfClauseMapEntry* required =
              cf_clause_map_find(&cursor->required_by_clause, normalized, n_normalized);
          if (required != NULL && exclusion_references[required->value] == 0) {
            exclusion_references[required->value] = -(int64_t)global;
            ok = cf_u64_map_put(&cursor->coverage_additions, local, 1);
          }
        }
        free(normalized);
        continue;
      }
      size_t current_part = frame->part_index;
      uint64_t target = frame->target;
      CfPartCursor* cursor = &cursors[current_part];
      CfPartLayout* layout = &layouts[current_part];
      bool suspended = false;
      CfLrupStep step;
      while (ok && !refuted && cursor->local_additions < target &&
             cf_lrup_log_iter_next(&cursor->iter, &step)) {
        if (step.deletion != 0) {
          int64_t new_deletion = 0;
          if (step.deletion > 0) {
            uint64_t local_clause = (uint64_t)step.deletion;
            if (local_clause <= base_size) continue;
            if (local_clause > layout->input_clause_count) {
              ok = cf_cube_fail(err, err_cap,
                                "worker deletion refers past its input CNF");
              break;
            }
            if ((uint64_t)layout->extension_offset >
                (uint64_t)INT64_MAX - local_clause) {
              ok = cf_cube_fail(err, err_cap,
                                "flattened LRUP deletion ID overflows int64");
              break;
            }
            new_deletion = (int64_t)(local_clause + layout->extension_offset);
          } else {
            if (step.deletion == INT64_MIN) {
              ok = cf_cube_fail(err, err_cap,
                                "invalid negative LRUP deletion reference");
              break;
            }
            uint64_t local_addition = (uint64_t)(-step.deletion);
            if (local_addition == 0 || local_addition > cursor->local_additions) {
              ok = cf_cube_fail(err, err_cap,
                                "worker deletion refers to a future LRUP addition");
              break;
            }
            if (cf_u64_map_find(&cursor->coverage_additions, local_addition) != NULL ||
                cf_u64_map_find(&exported[current_part], local_addition) != NULL ||
                cf_u64_map_find(&cursor->imported, local_addition) != NULL)
              continue;
            uint64_t global = 0;
            ok = cf_global_of(cursor, local_addition, &global, err, err_cap);
            if (!ok) break;
            new_deletion = -(int64_t)global;
          }
          if (!cf_lrup_log_add_deletion(&out->proof, new_deletion)) {
            ok = cf_cube_fail(err, err_cap, "failed writing flattened LRUP log");
            break;
          }
          continue;
        }
        if (cursor->local_additions == (uint64_t)INT64_MAX ||
            global_additions == (uint64_t)INT64_MAX) {
          ok = cf_cube_fail(err, err_cap,
                            "too many LRUP additions while flattening cube proofs");
          break;
        }
        uint64_t local = ++cursor->local_additions;
        const CfCubePart* part = &certificate->parts[current_part];
        if (cursor->next_import < part->n_imports &&
            part->imports[cursor->next_import].addition == local) {
          CfCubeImport import = part->imports[cursor->next_import++];
          if (step.n_hints != 0) {
            ok = cf_cube_fail(err, err_cap, "an imported cube LRUP clause carries hints");
            break;
          }
          if (step.n_literals == 0) {
            ok = cf_cube_fail(err, err_cap, "an imported cube LRUP clause is empty");
            break;
          }
          bool invalid = false;
          for (size_t j = 0; j < step.n_literals; j++) {
            int32_t var = 0;
            if (!cf_var_of(step.literals[j], &var)) {
              ok = cf_cube_fail(err, err_cap,
                                "invalid literal while flattening cube LRUP");
              invalid = true;
              break;
            }
            if (var > certificate->base_variables) {
              ok = cf_cube_fail(err, err_cap,
                                "an imported cube LRUP clause uses private variables");
              invalid = true;
              break;
            }
          }
          if (invalid) break;
          size_t norm_len = 0;
          int32_t* normalized =
              cf_sorted_copy(step.literals, step.n_literals, true, &norm_len);
          if (normalized == NULL && step.n_literals != 0) {
            ok = cf_cube_fail(err, err_cap, "out of memory");
            break;
          }
          /* The frame pointer may move on grow below; write through
           * the stack slot by index. */
          CfAdvanceFrame* top = &advance_stack[n_advance - 1];
          top->import = import;
          top->import_local = local;
          free(top->import_normalized);
          top->import_normalized = normalized;
          top->n_import_normalized = norm_len;
          top->resume_import = true;
          suspended = true;
          /* push_frame(source, source_addition) */
          {
            CfPartCursor* source_cursor = &cursors[import.source_part];
            if (!(source_cursor->done ||
                  source_cursor->local_additions >= import.source_addition)) {
              if (source_cursor->active) {
                ok = cf_cube_fail(err, err_cap, "cube part imports are cyclic");
                break;
              }
              source_cursor->active = true;
              if (!cfcert_grow((void**)&advance_stack, &advance_cap, n_advance + 1,
                               sizeof(CfAdvanceFrame))) {
                ok = cf_cube_fail(err, err_cap, "out of memory");
                break;
              }
              CfAdvanceFrame* child = &advance_stack[n_advance++];
              memset(child, 0, sizeof(*child));
              child->part_index = import.source_part;
              child->target = import.source_addition;
              frame = &advance_stack[n_advance - 2];
            }
          }
          break;
        }
        /* Remap the decoded step in place (the iterator owns the
         * arrays; the flattened log re-encodes them). */
        for (size_t j = 0; ok && j < step.n_literals; j++) {
          int32_t mapped = 0;
          ok = cf_remap_literal(step.literals[j], certificate->base_variables,
                                layout->private_variable_offset, &mapped, err, err_cap);
          if (ok) ((int32_t*)step.literals)[j] = mapped;
        }
        for (size_t j = 0; ok && j < step.n_hints; j++) {
          int64_t hint = step.hints[j];
          if (hint == 0) {
            ok = cf_cube_fail(err, err_cap,
                              "zero LRUP hint while flattening cube proofs");
            break;
          }
          if (hint > 0) {
            uint64_t local_clause = (uint64_t)hint;
            if (local_clause > layout->input_clause_count) {
              ok = cf_cube_fail(err, err_cap, "worker hint refers past its input CNF");
              break;
            }
            uint64_t global_clause = local_clause;
            if (local_clause > base_size) {
              if ((uint64_t)layout->extension_offset >
                  (uint64_t)INT64_MAX - global_clause) {
                ok = cf_cube_fail(err, err_cap,
                                  "flattened LRUP input clause ID overflows int64");
                break;
              }
              global_clause += layout->extension_offset;
            }
            ((int64_t*)step.hints)[j] = (int64_t)global_clause;
          } else {
            if (hint == INT64_MIN) {
              ok = cf_cube_fail(err, err_cap, "invalid negative LRUP hint");
              break;
            }
            uint64_t local_addition = (uint64_t)(-hint);
            if (local_addition >= local) {
              ok = cf_cube_fail(err, err_cap,
                                "worker hint refers to a future LRUP addition");
              break;
            }
            uint64_t global = 0;
            ok = cf_global_of(cursor, local_addition, &global, err, err_cap);
            if (ok) ((int64_t*)step.hints)[j] = -(int64_t)global;
          }
        }
        if (!ok) break;
        size_t norm_len = 0;
        int32_t* normalized =
            cf_sorted_copy(step.literals, step.n_literals, true, &norm_len);
        if (normalized == NULL && step.n_literals != 0) {
          ok = cf_cube_fail(err, err_cap, "out of memory");
          break;
        }
        if (!cf_lrup_log_add(&out->proof, step.literals, step.n_literals, step.hints,
                             step.n_hints)) {
          free(normalized);
          ok = cf_cube_fail(err, err_cap, "failed writing flattened LRUP log");
          break;
        }
        uint64_t global = ++global_additions;
        if (cursor->n_runs == 0 ||
            cursor->run_global[cursor->n_runs - 1] +
                    (local - cursor->run_first[cursor->n_runs - 1]) !=
                global) {
          if (!cfcert_grow((void**)&cursor->run_first, &cursor->runs_cap,
                           cursor->n_runs + 1, sizeof(uint64_t)) ||
              !cfcert_grow((void**)&cursor->run_global, &cursor->runs_global_cap,
                           cursor->n_runs + 1, sizeof(uint64_t))) {
            free(normalized);
            ok = cf_cube_fail(err, err_cap, "out of memory");
            break;
          }
          cursor->run_first[cursor->n_runs] = local;
          cursor->run_global[cursor->n_runs] = global;
          cursor->n_runs++;
        }
        {
          CfClauseMapEntry* required =
              cf_clause_map_find(&cursor->required_by_clause, normalized, norm_len);
          if (required != NULL && exclusion_references[required->value] == 0) {
            exclusion_references[required->value] = -(int64_t)global;
            if (!cf_u64_map_put(&cursor->coverage_additions, local, 1)) {
              free(normalized);
              ok = cf_cube_fail(err, err_cap, "out of memory");
              break;
            }
          }
        }
        if (cf_u64_map_find(&exported[current_part], local) != NULL) {
          if (!cf_u64_map_set_clause(&exported[current_part], local, normalized,
                                     norm_len)) {
            free(normalized);
            ok = cf_cube_fail(err, err_cap, "out of memory");
            break;
          }
        }
        free(normalized);
        if (step.n_literals == 0) refuted = true;
      }
      if (!ok) break;
      if (cf_lrup_log_iter_error(&cursor->iter)) {
        ok = cf_cube_fail(err, err_cap, "failed reading LRUP log");
        break;
      }
      if (suspended) continue;
      cursor->active = false;
      if (!refuted && cf_lrup_log_iter_at_end(&cursor->iter)) {
        const CfCubePart* part = &certificate->parts[current_part];
        if (cursor->next_import != part->n_imports) {
          ok = cf_cube_fail(err, err_cap, "cube part import names a missing addition");
          break;
        }
        cursor->done = true;
      }
      free(frame->import_normalized);
      n_advance--;
      if (refuted) {
        while (n_advance > 0) {
          cursors[advance_stack[n_advance - 1].part_index].active = false;
          free(advance_stack[n_advance - 1].import_normalized);
          advance_stack[n_advance - 1].import_normalized = NULL;
          n_advance--;
        }
        break;
      }
    }
  }

  if (ok && !refuted) {
    for (size_t i = 0; i < tree.listed; i++) {
      if (exclusion_references[i] == 0) {
        ok = cf_cube_fail(err, err_cap,
                          "cube package is missing a derived exclusion clause");
        break;
      }
    }
  }
  if (ok && !refuted) {
    CfCoverageCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.flattened = out;
    ctx.certificate = certificate;
    ctx.selector_clause_ids = selector_clause_ids;
    ctx.global_additions = global_additions;
    ctx.err = err;
    ctx.err_cap = err_cap;
    CfExclusionLeafCtx leaf_ctx;
    leaf_ctx.exclusion_references = exclusion_references;
    uint64_t ignored = 0;
    if (!cf_walk_cube_tree(&tree, groups, 0, 0, cf_exclusion_leaf, &leaf_ctx,
                           cf_coverage_node, &ctx, &ignored, err, err_cap) ||
        ctx.failed)
      ok = false;
  }

  for (size_t i = 0; i < n_advance; i++) free(advance_stack[i].import_normalized);
  free(advance_stack);
  if (cursors != NULL) {
    for (size_t i = 0; i < certificate->n_parts; i++) cf_cursor_free(&cursors[i]);
    free(cursors);
  }
  if (exported != NULL) {
    for (size_t i = 0; i < certificate->n_parts; i++) cf_u64_map_free(&exported[i]);
    free(exported);
  }
  free(exclusion_references);
  free(selector_clause_ids);
  free(layouts);
  cf_clause_map_free(&base_index);
  cf_cube_tree_release(&tree, groups);
  if (!ok) {
    if (err != NULL && err_cap != 0 && err[0] == '\0')
      cf_cube_fail(err, err_cap, "out of memory");
    cf_flattened_cube_free(out);
    return false;
  }
  return true;
}

/* ---------------- whole-package replay ---------------- */

static bool cf_replay_cube(const CfCubeCertificate* certificate, size_t* covered_out,
                           char* err, size_t err_cap) {
  if (cf_has_imports(certificate)) {
    CfFlattenedCube flattened;
    if (!cf_cube_flatten(certificate, true, &flattened, err, err_cap)) return false;
    CfLrupLogIter iter;
    cf_lrup_log_iter_init(&iter, &flattened.proof);
    CfLrupStepSource source;
    source.ctx = &iter;
    source.next = cf_log_step_source_next;
    CfLrupResult check = cf_check_lrup_steps_source(&flattened.cnf, source, NULL, 0, NULL,
                                                     0, CF_NO_DEADLINE);
    cf_lrup_log_iter_free(&iter);
    size_t covered = flattened.covered_cubes;
    cf_flattened_cube_free(&flattened);
    if (!check.ok || !check.refuted) {
      cf_cube_set_err(err, err_cap, "flattened cube LRUP check failed: %s",
                      check.message);
      return false;
    }
    *covered_out = covered;
    return true;
  }
  for (size_t i = 0; i < certificate->n_parts; i++) {
    CfLrupResult check = cf_cube_check_part(certificate, &certificate->parts[i]);
    if (!check.ok) {
      cf_cube_set_err(err, err_cap, "worker LRUP check failed: %s", check.message);
      return false;
    }
  }
  return cf_cube_check_coverage(certificate, covered_out, err, err_cap);
}

bool cf_cube_check(FILE* input, size_t* covered_out, char* err, size_t err_cap) {
  CfCubeCertificate certificate;
  if (!cf_cube_parse(input, &certificate, err, err_cap)) return false;
  bool ok = cf_replay_cube(&certificate, covered_out, err, err_cap);
  cf_cube_certificate_free(&certificate);
  return ok;
}

typedef struct {
  uint64_t key;
  int32_t pivot;
  unsigned arms;
  bool used;
} CfSplitEntry;

typedef struct {
  CfSplitEntry* entries;
  size_t cap;
  size_t count;
} CfSplitMap;

static CfSplitEntry* cf_split_find(CfSplitMap* map, uint64_t key) {
  if (map->cap == 0) return NULL;
  size_t at = (size_t)cf_u64_hash(key) & (map->cap - 1);
  while (map->entries[at].used) {
    if (map->entries[at].key == key) return &map->entries[at];
    at = (at + 1) & (map->cap - 1);
  }
  return NULL;
}

static bool cf_split_put(CfSplitMap* map, uint64_t key, int32_t pivot, unsigned arm_bit,
                         bool* conflict) {
  *conflict = false;
  CfSplitEntry* found = cf_split_find(map, key);
  if (found != NULL) {
    if (found->pivot != pivot) {
      *conflict = true;
      return true;
    }
    found->arms |= arm_bit;
    return true;
  }
  if (map->cap == 0 || (map->count + 1) * 10 > map->cap * 7) {
    size_t new_cap = map->cap != 0 ? map->cap * 2 : 16;
    CfSplitEntry* next = (CfSplitEntry*)calloc(new_cap, sizeof(CfSplitEntry));
    if (next == NULL) return false;
    for (size_t i = 0; i < map->cap; i++) {
      if (!map->entries[i].used) continue;
      size_t at = (size_t)cf_u64_hash(map->entries[i].key) & (new_cap - 1);
      while (next[at].used) at = (at + 1) & (new_cap - 1);
      next[at] = map->entries[i];
    }
    free(map->entries);
    map->entries = next;
    map->cap = new_cap;
  }
  size_t at = (size_t)cf_u64_hash(key) & (map->cap - 1);
  while (map->entries[at].used) at = (at + 1) & (map->cap - 1);
  map->entries[at].key = key;
  map->entries[at].pivot = pivot;
  map->entries[at].arms = arm_bit;
  map->entries[at].used = true;
  map->count++;
  return true;
}

bool cf_cube_check_cnf(FILE* input, const CfCnf* original, int32_t original_variables,
                       size_t* covered_out, char* err, size_t err_cap) {
  CfCubeCertificate certificate;
  if (!cf_cube_parse(input, &certificate, err, err_cap)) return false;
  size_t groups = certificate.selectors.nclauses;
  bool ok = groups > 0 && groups <= 40 && original_variables >= 0 &&
            original_variables <= INT32_MAX - 2 * (int32_t)groups;
  if (!ok) {
    cf_cube_fail(err, err_cap, "invalid CNF cube selector range");
    cf_cube_certificate_free(&certificate);
    return false;
  }
  if (certificate.base_variables != original_variables + 2 * (int32_t)groups) {
    cf_cube_fail(err, err_cap,
                 "cube selectors are not fresh variables after the original CNF");
    cf_cube_certificate_free(&certificate);
    return false;
  }
  for (size_t i = 0; ok && i < original->nclauses; i++) {
    size_t len = 0;
    const int32_t* clause = cf_cnf_clause(original, i, &len);
    for (size_t j = 0; j < len; j++) {
      int32_t lit = clause[j];
      int32_t var = 0;
      if (!cf_var_of(lit, &var) || var > original_variables) {
        ok = cf_cube_fail(err, err_cap, "invalid literal in the original CNF");
        break;
      }
    }
  }
  if (ok) {
    bool match = certificate.base.nclauses == original->nclauses + 2 * groups;
    for (size_t i = 0; match && i < original->nclauses; i++) {
      size_t blen = 0;
      size_t olen = 0;
      const int32_t* b = cf_cnf_clause(&certificate.base, i, &blen);
      const int32_t* o = cf_cnf_clause(original, i, &olen);
      match = blen == olen && (blen == 0 || memcmp(b, o, blen * sizeof(int32_t)) == 0);
    }
    if (!match)
      ok = cf_cube_fail(err, err_cap, "cube proof base does not match the supplied CNF");
  }
  const int32_t selector_base = original_variables;
  for (size_t depth = 0; ok && depth < groups; depth++) {
    int32_t a = selector_base + 1 + 2 * (int32_t)depth;
    int32_t b = a + 1;
    size_t slen = 0;
    size_t blen = 0;
    size_t blen2 = 0;
    const int32_t* sel = cf_cnf_clause(&certificate.selectors, depth, &slen);
    const int32_t* c0 = cf_cnf_clause(&certificate.base, original->nclauses + 2 * depth, &blen);
    const int32_t* c1 =
        cf_cnf_clause(&certificate.base, original->nclauses + 2 * depth + 1, &blen2);
    bool good = slen == 2 && sel[0] == a && sel[1] == b && blen == 2 && c0[0] == a &&
                c0[1] == b && blen2 == 2 && c1[0] == -a && c1[1] == -b;
    if (!good)
      ok = cf_cube_fail(err, err_cap, "invalid CNF cube selector definition");
  }
  CfSplitMap splits;
  memset(&splits, 0, sizeof(splits));
  for (size_t p = 0; ok && p < certificate.n_parts; p++) {
    const CfCubePart* part = &certificate.parts[p];
    for (size_t i = 0; ok && i < part->extension.nclauses; i++) {
      size_t len = 0;
      const int32_t* clause = cf_cnf_clause(&part->extension, i, &len);
      if (len < 2 || len - 2 >= groups) {
        ok = cf_cube_fail(err, err_cap, "invalid CNF cube split clause");
        break;
      }
      size_t depth = len - 2;
      uint64_t path = 0;
      for (size_t g = 0; g < depth; g++) {
        int32_t want1 = -(selector_base + 1 + 2 * (int32_t)g + 1);
        unsigned arm = clause[g] == want1 ? 1u : 0u;
        int32_t want = -(selector_base + 1 + 2 * (int32_t)g + (int32_t)arm);
        if (clause[g] != want) {
          ok = cf_cube_fail(err, err_cap, "invalid CNF cube split path");
          break;
        }
        path |= (uint64_t)arm << g;
      }
      if (!ok) break;
      unsigned arm = clause[depth] == -(selector_base + 1 + 2 * (int32_t)depth + 1) ? 1u : 0u;
      if (clause[depth] != -(selector_base + 1 + 2 * (int32_t)depth + (int32_t)arm)) {
        ok = cf_cube_fail(err, err_cap, "invalid CNF cube split selector");
        break;
      }
      int32_t lit = clause[len - 1];
      int32_t var = 0;
      if (!cf_var_of(lit, &var) || var > original_variables) {
        ok = cf_cube_fail(err, err_cap,
                          "CNF cube split pivot is outside the input variables");
        break;
      }
      int32_t pivot = arm ? -lit : lit;
      uint64_t key = (path << 6) | (uint64_t)depth;
      bool conflict = false;
      if (!cf_split_put(&splits, key, pivot, 1u << arm, &conflict)) {
        ok = cf_cube_fail(err, err_cap, "out of memory");
        break;
      }
      if (conflict) {
        ok = cf_cube_fail(err, err_cap, "conflicting CNF cube split definitions");
        break;
      }
    }
  }
  for (size_t i = 0; ok && i < splits.cap; i++) {
    if (splits.entries[i].used && splits.entries[i].arms != 3u) {
      ok = cf_cube_fail(err, err_cap, "incomplete CNF cube split definition");
      break;
    }
  }
  free(splits.entries);
  if (ok) ok = cf_replay_cube(&certificate, covered_out, err, err_cap);
  cf_cube_certificate_free(&certificate);
  return ok;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif


