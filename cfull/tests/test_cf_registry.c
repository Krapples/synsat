/* test_cf_registry.c - Phase 2b structural invariants for the C CLI
 * option registry (cfull/cf_registry.h, generated from
 * cdcl/synsat_options.hpp kSynsatHelpTable/kSynsatHelpSections).
 *
 * This re-pins, against the C table, the invariants of
 * tests/test_synsat_options.cpp: exact 93-name parser inventory (no
 * duplicates), per-entry field agreement (arg kind/display, usage and
 * section pieces present-or-absent together), contiguous usage and
 * per-section orders, and the assembled --help shape (usage synopsis,
 * exit-codes line, --stats=json alias, 131 lines, section headers,
 * 100-column wrap, the three stage-1 flags absent from --help text).
 * Byte-identity of --help against the C++ solver is verified outside
 * CTest (captured oracle diff; see the Phase 2b report). The extra
 * c_status field pins cf_main.c's accepted/deferred split (76/17). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cf_registry.h"

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    ++checks;                                                                \
    if (!(cond)) {                                                           \
      ++fails;                                                               \
      printf("  FAIL line %d: ", __LINE__);                                  \
      printf(__VA_ARGS__);                                                   \
      putchar('\n');                                                         \
    }                                                                        \
  } while (0)

/* Sorted distinct `--name` spellings of the cdcl/main.cpp parser chain
 * (same inventory as tests/test_synsat_options.cpp kExpectedNames;
 * `--stats=json` is an alias spelling of --stats-json, not an entry). */
static const char* const kExpectedNames[] = {
    "--binary-factor",           "--binary-factor-bound",
    "--binary-factor-gate",      "--binary-implication-simplification",
    "--binary-strengthen",       "--binary-strengthen-budget",
    "--binary-strengthen-glucose", "--binary-strengthen-lbd",
    "--binary-strengthen-size",  "--blocking-literals",
    "--bump-reasons",            "--certified",
    "--check-proof",             "--clause-subsumption",
    "--cold-restart-interval",   "--competitive",
    "--competitive-threads",     "--conflicts",
    "--cube-depth",              "--cube-inprocess",
    "--cube-lookahead",          "--cube-lrup",
    "--cube-memory",             "--cube-split-seconds",
    "--cubes",                   "--diagnose",
    "--dump-transformed-cnf",    "--eliminate",
    "--eliminate-per-round",     "--feature-transform",
    "--help",                    "--initial-phases",
    "--initial-polarity",        "--inprocess",
    "--inprocess-anytime",       "--inprocess-interval",
    "--iterative-symmetry",      "--kissat",
    "--kissat-wrapper",          "--lrup",
    "--lrup-binary",             "--modes",
    "--modes-stable",            "--modes-vmtf",
    "--modes-vsids",             "--no-arena-order",
    "--no-binary-strengthen",    "--no-blocking-literals",
    "--no-cube-root",            "--no-cube-share",
    "--no-eliminate",            "--no-model",
    "--no-modes",                "--no-probe",
    "--no-progress",             "--no-rephase-kissat",
    "--no-shrink",               "--no-substitute",
    "--no-subsume",              "--no-vivify",
    "--phase-timing",            "--preprocess-race",
    "--print-config",            "--probe",
    "--progress",                "--proof",
    "--reduce",                  "--reduce-increment",
    "--reduce-interval",         "--rephase-kissat",
    "--require-proof",           "--restart",
    "--reuse-trail",             "--router-shadow",
    "--satsuma",                 "--seed",
    "--sharing-portfolio",       "--shrink",
    "--specialists",             "--stall-inprocess",
    "--stats",                   "--stats-json",
    "--strategy",                "--substitute",
    "--subsume",                 "--symmetry",
    "--symmetry-limit",          "--synthesis-branching",
    "--time-limit",              "--version",
    "--vivify",                  "--vmtf",
    "--xor-gauss"};

/* Insertion sort (avoids a qsort comparator signature cast). */
static void sort_names(const char** names, size_t n) {
  size_t i;
  for (i = 1; i < n; i++) {
    const char* key = names[i];
    size_t j = i;
    while (j > 0 && strcmp(names[j - 1], key) > 0) {
      names[j] = names[j - 1];
      j--;
    }
    names[j] = key;
  }
}

static int cmp_int(const void* a, const void* b) {
  int ia = *(const int*)a;
  int ib = *(const int*)b;
  return (ia > ib) - (ia < ib);
}

static int contains_n(const char* haystack, const char* needle) {
  return strstr(haystack, needle) != NULL;
}

/* Collapse whitespace runs to single spaces (the grouped --help wraps
 * body lines at spaces, so piece presence is checked modulo
 * whitespace), mirroring collapse_whitespace in the C++ test. */
static char* collapse_whitespace(const char* text) {
  size_t len = strlen(text);
  char* out = (char*)malloc(len + 1);
  size_t o = 0;
  size_t i;
  int pending_space = 0;
  if (out == NULL) return NULL;
  for (i = 0; i < len; i++) {
    char c = text[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pending_space = o > 0;
    } else {
      if (pending_space) out[o++] = ' ';
      pending_space = 0;
      out[o++] = c;
    }
  }
  out[o] = '\0';
  return out;
}

static void test_name_inventory(void) {
  const char* got[CF_REGISTRY_COUNT];
  size_t n_expected = sizeof(kExpectedNames) / sizeof(kExpectedNames[0]);
  size_t i;
  int accepted = 0;
  int deferred = 0;
  printf("test_name_inventory\n");
  CHECK(CF_REGISTRY_COUNT == (int)n_expected,
        "registry count %d != expected inventory %zu", CF_REGISTRY_COUNT,
        n_expected);
  for (i = 0; i < (size_t)CF_REGISTRY_COUNT; i++) {
    got[i] = cf_registry_table[i].name;
    if (cf_registry_table[i].status == CF_OPT_ACCEPTED)
      accepted++;
    else
      deferred++;
    CHECK(cf_registry_table[i].status == CF_OPT_ACCEPTED ||
              cf_registry_table[i].status == CF_OPT_DEFERRED,
          "entry %s has unknown status", cf_registry_table[i].name);
  }
  sort_names(got, CF_REGISTRY_COUNT);
  for (i = 1; i < (size_t)CF_REGISTRY_COUNT; i++)
    CHECK(strcmp(got[i - 1], got[i]) != 0, "duplicate name %s in registry",
          got[i]);
  for (i = 0; i < (size_t)CF_REGISTRY_COUNT && i < n_expected; i++)
    CHECK(strcmp(got[i], kExpectedNames[i]) == 0,
          "registry names differ from the parser inventory at %zu: %s vs %s",
          i, got[i], kExpectedNames[i]);
  /* cf_main.c accepted/deferred split pinned by the registry status. */
  CHECK(accepted == 81, "accepted count %d != 81", accepted);
  CHECK(deferred == 12, "deferred count %d != 12", deferred);
  CHECK(cf_registry_find("--inprocess") != NULL &&
            cf_registry_find("--inprocess")->status == CF_OPT_ACCEPTED,
        "--inprocess accepted (Phase 9)");
  CHECK(cf_registry_find("--inprocess-interval") != NULL &&
            cf_registry_find("--inprocess-interval")->status == CF_OPT_ACCEPTED,
        "--inprocess-interval accepted (Phase 9)");
  CHECK(cf_registry_find("--inprocess-anytime") != NULL &&
            cf_registry_find("--inprocess-anytime")->status == CF_OPT_ACCEPTED,
        "--inprocess-anytime accepted (Phase 9)");
  CHECK(cf_registry_find("--probe") != NULL &&
            cf_registry_find("--probe")->status == CF_OPT_ACCEPTED,
        "--probe accepted (Phase 9)");
  CHECK(cf_registry_find("--vivify") != NULL &&
            cf_registry_find("--vivify")->status == CF_OPT_ACCEPTED,
        "--vivify accepted (Phase 9)");
  CHECK(cf_registry_find("--subsume") != NULL &&
            cf_registry_find("--subsume")->status == CF_OPT_ACCEPTED,
        "--subsume accepted (Phase 9)");
  CHECK(cf_registry_find("--eliminate") != NULL &&
            cf_registry_find("--eliminate")->status == CF_OPT_ACCEPTED,
        "--eliminate accepted (Phase 9)");
  CHECK(cf_registry_find("--eliminate-per-round") != NULL &&
            cf_registry_find("--eliminate-per-round")->status == CF_OPT_ACCEPTED,
        "--eliminate-per-round accepted (Phase 9)");
  CHECK(cf_registry_find("--substitute") != NULL &&
            cf_registry_find("--substitute")->status == CF_OPT_ACCEPTED,
        "--substitute accepted (Phase 9)");
  CHECK(cf_registry_find("--stall-inprocess") != NULL &&
            cf_registry_find("--stall-inprocess")->status == CF_OPT_ACCEPTED,
        "--stall-inprocess accepted (Phase 9)");
  CHECK(cf_registry_find("--diagnose") != NULL &&
            cf_registry_find("--diagnose")->status == CF_OPT_ACCEPTED,
        "--diagnose accepted (Phase 9)");
  CHECK(cf_registry_find("--strategy") != NULL &&
            cf_registry_find("--strategy")->status == CF_OPT_ACCEPTED,
        "--strategy status (accepted for the cdcl/binary-factor/"
        "feature-transform/xor-gauss/symmetry values)");
  CHECK(cf_registry_find("--xor-gauss") != NULL &&
            cf_registry_find("--xor-gauss")->status == CF_OPT_ACCEPTED,
        "--xor-gauss accepted (Phase 9)");
  CHECK(cf_registry_find("--feature-transform") != NULL &&
            cf_registry_find("--feature-transform")->status == CF_OPT_ACCEPTED,
        "--feature-transform accepted (Phase 9)");
  CHECK(cf_registry_find("--binary-factor") != NULL &&
            cf_registry_find("--binary-factor")->status == CF_OPT_ACCEPTED,
        "--binary-factor accepted (Phase 9)");
  CHECK(cf_registry_find("--binary-factor-bound") != NULL &&
            cf_registry_find("--binary-factor-bound")->status == CF_OPT_ACCEPTED,
        "--binary-factor-bound accepted (Phase 9)");
  CHECK(cf_registry_find("--binary-factor-gate") != NULL &&
            cf_registry_find("--binary-factor-gate")->status == CF_OPT_ACCEPTED,
        "--binary-factor-gate accepted (Phase 9)");
  CHECK(cf_registry_find("--proof") != NULL &&
            cf_registry_find("--proof")->status == CF_OPT_ACCEPTED,
        "--proof accepted (Phase 5)");
  CHECK(cf_registry_find("--lrup") != NULL &&
            cf_registry_find("--lrup")->status == CF_OPT_ACCEPTED,
        "--lrup accepted (Phase 5)");
  CHECK(cf_registry_find("--lrup-binary") != NULL &&
            cf_registry_find("--lrup-binary")->status == CF_OPT_ACCEPTED,
        "--lrup-binary accepted (Phase 5)");
  CHECK(cf_registry_find("--symmetry") != NULL &&
            cf_registry_find("--symmetry")->status == CF_OPT_ACCEPTED,
        "--symmetry accepted (Phase 10b)");
  CHECK(cf_registry_find("--satsuma") != NULL &&
            cf_registry_find("--satsuma")->status == CF_OPT_ACCEPTED,
        "--satsuma accepted (Phase 10b)");
  CHECK(cf_registry_find("--symmetry-limit") != NULL &&
            cf_registry_find("--symmetry-limit")->status == CF_OPT_ACCEPTED,
        "--symmetry-limit accepted (Phase 10b)");
  CHECK(cf_registry_find("--dump-transformed-cnf") != NULL &&
            cf_registry_find("--dump-transformed-cnf")->status == CF_OPT_ACCEPTED,
        "--dump-transformed-cnf accepted (Phase 10b)");
  CHECK(cf_registry_find("--kissat") != NULL &&
            cf_registry_find("--kissat")->status == CF_OPT_ACCEPTED,
        "--kissat accepted (Phase 10b)");
  CHECK(cf_registry_find("--kissat-wrapper") != NULL &&
            cf_registry_find("--kissat-wrapper")->status == CF_OPT_ACCEPTED,
        "--kissat-wrapper accepted (Phase 10b)");
  CHECK(cf_registry_find("--certified") != NULL &&
            cf_registry_find("--certified")->status == CF_OPT_ACCEPTED,
        "--certified accepted (Phase 12)");
  CHECK(cf_registry_find("--require-proof") != NULL &&
            cf_registry_find("--require-proof")->status == CF_OPT_ACCEPTED,
        "--require-proof accepted (Phase 12)");
  CHECK(cf_registry_find("--check-proof") != NULL &&
            cf_registry_find("--check-proof")->status == CF_OPT_ACCEPTED,
        "--check-proof accepted (Phase 12)");
  CHECK(cf_registry_find("--progress") != NULL &&
            cf_registry_find("--progress")->status == CF_OPT_ACCEPTED,
        "--progress accepted");
  CHECK(cf_registry_find("--cubes") != NULL &&
            cf_registry_find("--cubes")->status == CF_OPT_DEFERRED,
        "--cubes deferred");
  CHECK(cf_registry_find("--competitive") != NULL &&
            cf_registry_find("--competitive")->status == CF_OPT_ACCEPTED,
        "--competitive accepted (Phase 11A)");
  CHECK(cf_registry_find("--competitive-threads") != NULL &&
            cf_registry_find("--competitive-threads")->status ==
                CF_OPT_ACCEPTED,
        "--competitive-threads accepted (Phase 11A)");
  CHECK(cf_registry_find("--specialists") != NULL &&
            cf_registry_find("--specialists")->status == CF_OPT_ACCEPTED,
        "--specialists accepted (Phase 11A)");
  CHECK(cf_registry_find("--preprocess-race") != NULL &&
            cf_registry_find("--preprocess-race")->status == CF_OPT_ACCEPTED,
        "--preprocess-race accepted (Phase 11A)");
  CHECK(cf_registry_find("--router-shadow") != NULL &&
            cf_registry_find("--router-shadow")->status == CF_OPT_ACCEPTED,
        "--router-shadow accepted (Phase 11A)");
  CHECK(cf_registry_find("--sharing-portfolio") != NULL &&
            cf_registry_find("--sharing-portfolio")->status ==
                CF_OPT_DEFERRED,
        "--sharing-portfolio deferred (Phase 11B)");
  CHECK(cf_registry_find("--iterative-symmetry") != NULL &&
            cf_registry_find("--iterative-symmetry")->status ==
                CF_OPT_DEFERRED,
        "--iterative-symmetry deferred (lane flag; set by --competitive)");
  CHECK(cf_registry_find("--stats=json") == NULL,
        "--stats=json is an alias, not a registry entry");
  CHECK(cf_registry_find("--no-such-flag") == NULL, "unknown lookup NULL");
  CHECK(cf_registry_find(NULL) == NULL, "NULL lookup NULL");
}

static void test_entry_fields(void) {
  int i;
  printf("test_entry_fields\n");
  for (i = 0; i < CF_REGISTRY_COUNT; i++) {
    const CfOption* e = &cf_registry_table[i];
    int action_only =
        strcmp(e->name, "--help") == 0 || strcmp(e->name, "--version") == 0;
    CHECK(strlen(e->name) > 2 && strncmp(e->name, "--", 2) == 0,
          "entry %d name is not a --flag spelling", i);
    CHECK(e->help[0] != '\0', "entry %s help text is empty", e->name);
    CHECK(strchr(e->help, '\n') == NULL,
          "entry %s help text contains a newline", e->name);
    CHECK(strchr(e->default_display, '\n') == NULL,
          "entry %s default_display contains a newline", e->name);
    CHECK(strchr(e->usage_piece, '\n') == NULL,
          "entry %s usage_piece contains a newline", e->name);
    CHECK(strchr(e->help_piece, '\n') == NULL,
          "entry %s help_piece contains a newline", e->name);
    CHECK(action_only || e->default_display[0] != '\0',
          "entry %s default_display empty for a non-action flag", e->name);
    if (e->arg_kind == CF_ARG_NONE) {
      CHECK(e->arg_display[0] == '\0',
            "entry %s kNone carries an arg_display", e->name);
    } else {
      CHECK(e->arg_display[0] != '\0',
            "entry %s arg-taking entry has no arg_display", e->name);
    }
    CHECK(cf_option_arg_kind_name(e->arg_kind)[0] != '\0',
          "entry %s arg kind name is empty", e->name);
    CHECK((e->usage_piece[0] == '\0') == (e->usage_order < 0),
          "entry %s usage_piece and usage_order disagree", e->name);
    CHECK((e->section[0] == '\0') == (e->help_piece[0] == '\0'),
          "entry %s section and help_piece disagree", e->name);
    CHECK((e->help_piece[0] == '\0') == (e->section_order < 0),
          "entry %s help_piece and section_order disagree", e->name);
  }
}

static void test_orders_and_sections(void) {
  int orders[CF_REGISTRY_COUNT];
  int n_orders = 0;
  int i;
  int si;
  printf("test_orders_and_sections\n");
  for (i = 0; i < CF_REGISTRY_COUNT; i++)
    if (cf_registry_table[i].usage_order >= 0)
      orders[n_orders++] = cf_registry_table[i].usage_order;
  qsort(orders, (size_t)n_orders, sizeof(orders[0]), cmp_int);
  CHECK(n_orders == 54, "unexpected number of usage pieces %d", n_orders);
  for (i = 0; i < n_orders; i++)
    CHECK(orders[i] == i, "usage_order is not contiguous at %d", i);
  CHECK(CF_REGISTRY_SECTION_COUNT > 0, "no help sections");
  for (si = 0; si < CF_REGISTRY_SECTION_COUNT; si++) {
    const CfHelpSection* s = &cf_registry_sections[si];
    int sorders[CF_REGISTRY_COUNT];
    int n_sorders = 0;
    int sj;
    CHECK(s->id[0] != '\0', "empty section id");
    CHECK(strchr(s->prefix, '\n') == NULL && strchr(s->suffix, '\n') == NULL,
          "section %s prefix/suffix contains a newline", s->id);
    for (sj = 0; sj < si; sj++)
      CHECK(strcmp(cf_registry_sections[sj].id, s->id) != 0,
            "duplicate section id %s", s->id);
    for (i = 0; i < CF_REGISTRY_COUNT; i++)
      if (strcmp(cf_registry_table[i].section, s->id) == 0)
        sorders[n_sorders++] = cf_registry_table[i].section_order;
    CHECK(n_sorders > 0, "help section %s has no pieces", s->id);
    qsort(sorders, (size_t)n_sorders, sizeof(sorders[0]), cmp_int);
    for (i = 0; i < n_sorders; i++)
      CHECK(sorders[i] == i,
            "section_order is not contiguous within section %s", s->id);
  }
  for (i = 0; i < CF_REGISTRY_COUNT; i++) {
    const CfOption* e = &cf_registry_table[i];
    int found = 0;
    if (e->section[0] == '\0') continue;
    for (si = 0; si < CF_REGISTRY_SECTION_COUNT; si++)
      if (strcmp(cf_registry_sections[si].id, e->section) == 0) found = 1;
    CHECK(found, "entry %s section is not defined in cf_registry_sections",
          e->name);
  }
}

static void test_help_text(void) {
  char* help = cf_registry_help_text();
  char* flat = NULL;
  size_t len;
  int i;
  printf("test_help_text\n");
  CHECK(help != NULL, "cf_registry_help_text returned NULL");
  if (help == NULL) return;
  len = strlen(help);
  CHECK(strncmp(help, "usage: synsat [--reduce ", 23) == 0,
        "--help does not start with the usage synopsis");
  CHECK(contains_n(help, " [DIMACS.cnf]\n"), "--help lacks the usage trailer");
  CHECK(contains_n(help, "\nexit codes: "), "--help lacks the exit-codes line");
  CHECK(contains_n(help, "--stats=json"),
        "--help lost the --stats=json alias spelling");
  CHECK(len > 0 && help[len - 1] == '\n', "--help is not newline-terminated");
  {
    size_t nl = 0;
    size_t k;
    for (k = 0; k < len; k++)
      if (help[k] == '\n') nl++;
    CHECK(nl == 131, "--help does not have the expected 131 lines (%zu)", nl);
  }
  flat = collapse_whitespace(help);
  CHECK(flat != NULL, "collapse_whitespace allocation");
  if (flat != NULL) {
    for (i = 0; i < CF_REGISTRY_COUNT; i++) {
      const CfOption* e = &cf_registry_table[i];
      if (e->usage_piece[0] != '\0') {
        char* piece = collapse_whitespace(e->usage_piece);
        CHECK(piece != NULL && contains_n(flat, piece),
              "entry %s usage_piece missing from --help", e->name);
        free(piece);
      }
      if (e->help_piece[0] != '\0') {
        char* piece = collapse_whitespace(e->help_piece);
        CHECK(piece != NULL && contains_n(flat, piece),
              "entry %s help_piece missing from --help", e->name);
        free(piece);
      }
    }
    free(flat);
  }
  /* Grouped layout: every section header on its own line. */
  for (i = 0; i < CF_REGISTRY_SECTION_COUNT; i++) {
    const CfHelpSection* s = &cf_registry_sections[i];
    char header[256];
    size_t hlen = strlen(s->prefix);
    while (hlen > 0 && s->prefix[hlen - 1] == ' ') hlen--;
    CHECK(hlen > 0 && hlen + 2 < sizeof(header), "section %s header size",
          s->id);
    if (hlen >= sizeof(header)) continue;
    memcpy(header, s->prefix, hlen);
    header[hlen] = '\0';
    if (header[0] >= 'a' && header[0] <= 'z')
      header[0] = (char)(header[0] - 'a' + 'A');
    {
      char needle[300];
      /* needle = "\n" + header + "\n" (header fits, checked above) */
      size_t hl = strlen(header);
      needle[0] = '\n';
      memcpy(needle + 1, header, hl);
      needle[1 + hl] = '\n';
      needle[2 + hl] = '\0';
      CHECK(contains_n(help, needle), "section header %s missing from --help",
            header);
    }
  }
  /* Body lines (after the unwrapped usage and exit-codes lines) fit
   * the 100-column wrap width, unless the overflow is a single
   * unsplittable token (the --kissat-wrapper refusal list). */
  {
    size_t pos = 0;
    int line_no = 0;
    while (pos < len) {
      size_t nl = pos;
      while (nl < len && help[nl] != '\n') nl++;
      if (line_no >= 2 && nl - pos > 100) {
        int long_token = 0;
        size_t tp = pos;
        while (tp < nl) {
          size_t ts = tp;
          while (ts < nl && help[ts] != ' ') ts++;
          if (ts - tp > 92) long_token = 1;
          tp = ts + 1;
        }
        CHECK(long_token,
              "--help body line exceeds 100 columns without a long token");
      }
      line_no++;
      pos = nl + 1;
    }
  }
  /* Flags absent from --help text: exactly the three baseline
   * omissions pinned by the C++ test. */
  {
    const char* absent[CF_REGISTRY_COUNT];
    int n_absent = 0;
    static const char* const expected_absent[] = {
        "--blocking-literals", "--no-shrink", "--no-substitute"};
    for (i = 0; i < CF_REGISTRY_COUNT; i++)
      if (!contains_n(help, cf_registry_table[i].name))
        absent[n_absent++] = cf_registry_table[i].name;
    sort_names(absent, (size_t)n_absent);
    CHECK(n_absent == 3, "absent-from-help count %d != 3", n_absent);
    for (i = 0; i < n_absent && i < 3; i++)
      CHECK(strcmp(absent[i], expected_absent[i]) == 0,
            "set of flags absent from --help differs from the baseline");
  }
  free(help);
}

int main(void) {
  test_name_inventory();
  test_entry_fields();
  test_orders_and_sections();
  test_help_text();
  printf("test_cf_registry: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
