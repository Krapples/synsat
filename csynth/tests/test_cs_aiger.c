/* test_cs_aiger.c - C equivalent of tests/test_aiger_export.cpp.
 * Independent ASCII-AIGER parser/evaluator (shares no logic with the
 * production writer), all 16 two-input truth tables plain and inverted,
 * XOR/XNOR 3-AND expansion, constants, malformed-circuit rejection, and
 * the binary-mode ("wb") file writer round-trip. */
#include "cs_aiger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *cs_fopen(const char *path, const char *mode) {
#if defined(_WIN32)
  FILE *f = NULL;
  if (fopen_s(&f, path, mode) != 0) return NULL;
  return f;
#else
  return fopen(path, mode);
#endif
}

static int failures = 0;

#define REQUIRE(cond, what)                                                     \
  do {                                                                          \
    if (!(cond)) {                                                              \
      printf("FAIL: %s (line %d)\n", (what), __LINE__);                         \
      failures += 1;                                                            \
      return;                                                                   \
    }                                                                           \
  } while (0)

typedef struct {
  int max_variable, inputs, latches, outputs, ands;
  int *input_literals;
  int *output_literals;
  int (*and_lines)[3];
  char first_line[128];
} ParsedAag;

static void parsed_free(ParsedAag *p) {
  free(p->input_literals);
  free(p->output_literals);
  free(p->and_lines);
  memset(p, 0, sizeof(*p));
}

/* Split text into lines (malloc'd copies, CR tolerated at line ends). */
static char **split_lines(const char *text, size_t *count_out) {
  size_t cap = 16, count = 0;
  char **lines = (char **)malloc(cap * sizeof(char *));
  const char *p = text;
  if (!lines) return NULL;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    char *line;
    /* trim a trailing CR (CRLF tolerance, like the C++ line reader fed
     * through a text stream on Windows) */
    while (len > 0 && p[len - 1] == '\r') --len;
    if (len == 0) { if (!nl) break; p = nl + 1; continue; }
    if (count == cap) {
      cap *= 2;
      lines = (char **)realloc(lines, cap * sizeof(char *));
      if (!lines) return NULL;
    }
    line = (char *)malloc(len + 1);
    if (!line) return NULL;
    memcpy(line, p, len);
    line[len] = '\0';
    lines[count++] = line;
    if (!nl) break;
    p = nl + 1;
  }
  *count_out = count;
  return lines;
}

static int parse_int_line(const char *line, int *out) {
  char *end = NULL;
  long v = strtol(line, &end, 10);
  if (end == line) return 0;
  while (*end == ' ' || *end == '\t') ++end;
  if (*end != '\0') return 0;
  *out = (int)v;
  return 1;
}

static int parse_aag(const char *text, ParsedAag *out) {
  size_t nlines = 0, cursor = 1;
  char **lines;
  int i;
  memset(out, 0, sizeof(*out));
  lines = split_lines(text, &nlines);
  if (!lines || nlines < 2) return 0;
  snprintf(out->first_line, sizeof(out->first_line), "%s", lines[0]);
  {
    char tag[32];
    char extra[32];
    int matched = 0;
#if defined(_WIN32)
    matched = sscanf_s(lines[0], "%31s %d %d %d %d %d %31s", tag,
                       (unsigned)sizeof(tag), &out->max_variable, &out->inputs,
                       &out->latches, &out->outputs, &out->ands, extra,
                       (unsigned)sizeof(extra));
#else
    matched = sscanf(lines[0], "%31s %d %d %d %d %d %31s", tag, &out->max_variable,
                     &out->inputs, &out->latches, &out->outputs, &out->ands,
                     extra);
#endif
    if (matched != 6 || strcmp(tag, "aag") != 0 || out->latches != 0 ||
        out->outputs != 1 || out->max_variable < 0 || out->inputs < 0 ||
        out->ands < 0) {
      goto fail;
    }
  }
  out->input_literals = (int *)malloc(sizeof(int) * (size_t)(out->inputs > 0 ? out->inputs : 1));
  out->output_literals = (int *)malloc(sizeof(int));
  out->and_lines = (int (*)[3])malloc(sizeof(int[3]) * (size_t)(out->ands > 0 ? out->ands : 1));
  if (!out->input_literals || !out->output_literals || !out->and_lines) goto fail;
  for (i = 0; i < out->inputs; ++i) {
    if (cursor >= nlines || !parse_int_line(lines[cursor++], &out->input_literals[i]))
      goto fail;
  }
  for (i = 0; i < out->outputs; ++i) {
    if (cursor >= nlines || !parse_int_line(lines[cursor++], &out->output_literals[i]))
      goto fail;
  }
  for (i = 0; i < out->ands; ++i) {
    char extra[32];
    int matched;
    if (cursor >= nlines) goto fail;
#if defined(_WIN32)
    matched = sscanf_s(lines[cursor], "%d %d %d %31s", &out->and_lines[i][0],
                       &out->and_lines[i][1], &out->and_lines[i][2], extra,
                       (unsigned)sizeof(extra));
#else
    matched = sscanf(lines[cursor],
                     "%d %d %d %31s", &out->and_lines[i][0], &out->and_lines[i][1],
                     &out->and_lines[i][2], extra);
#endif
    ++cursor;
    if (matched != 3 || out->and_lines[i][0] <= 1 || out->and_lines[i][0] % 2 != 0)
      goto fail;
  }
  for (; cursor < nlines; ++cursor) {
    if (strcmp(lines[cursor], "c") == 0) break;
    if (!(strlen(lines[cursor]) > 2 &&
          (lines[cursor][0] == 'i' || lines[cursor][0] == 'o')))
      goto fail;
  }
  {
    size_t q;
    for (q = 0; q < nlines; ++q) free(lines[q]);
    free(lines);
  }
  return 1;
fail:
  {
    size_t q;
    for (q = 0; q < nlines; ++q) free(lines[q]);
    free(lines);
  }
  parsed_free(out);
  return 0;
}

static int literal_value(const ParsedAag *p, const int *value, const int *defined,
                         int literal) {
  int variable = literal / 2;
  int bit;
  if (literal < 0 || variable > p->max_variable || !defined[variable]) return -1;
  bit = value[variable];
  return (literal % 2 == 0) ? bit : 1 - bit;
}

static int evaluate_parsed(const ParsedAag *p, uint8_t *rows_out) {
  const int rows = 1 << p->inputs;
  int *value = (int *)calloc((size_t)p->max_variable + 1, sizeof(int));
  int *defined = (int *)calloc((size_t)p->max_variable + 1, sizeof(int));
  int row, i;
  if (!value || !defined) { free(value); free(defined); return 0; }
  for (row = 0; row < rows; ++row) {
    memset(value, 0, sizeof(int) * ((size_t)p->max_variable + 1));
    memset(defined, 0, sizeof(int) * ((size_t)p->max_variable + 1));
    defined[0] = 1;
    for (i = 0; i < p->inputs; ++i) {
      const int lit = p->input_literals[i];
      if (!(lit > 1 && lit % 2 == 0)) { free(value); free(defined); return 0; }
      value[lit / 2] = (row >> i) & 1;
      defined[lit / 2] = 1;
    }
    for (i = 0; i < p->ands; ++i) {
      const int var = p->and_lines[i][0] / 2;
      const int a = literal_value(p, value, defined, p->and_lines[i][1]);
      const int b = literal_value(p, value, defined, p->and_lines[i][2]);
      if (a < 0 || b < 0) { free(value); free(defined); return 0; }
      value[var] = a & b;
      defined[var] = 1;
    }
    {
      const int o = literal_value(p, value, defined, p->output_literals[0]);
      if (o < 0) { free(value); free(defined); return 0; }
      rows_out[row] = (uint8_t)o;
    }
  }
  free(value);
  free(defined);
  return 1;
}

static void expect_rows(const char *text, const char *expected_bits, const char *label) {
  ParsedAag p;
  uint8_t rows[64];
  size_t row;
  if (!parse_aag(text, &p)) {
    printf("FAIL: %s: parse failed\n", label);
    failures += 1;
    return;
  }
  if ((int)strlen(expected_bits) != (1 << p.inputs) || !evaluate_parsed(&p, rows)) {
    printf("FAIL: %s: evaluate failed / size mismatch\n", label);
    failures += 1;
    parsed_free(&p);
    return;
  }
  for (row = 0; row < strlen(expected_bits); ++row) {
    if (rows[row] != (uint8_t)(expected_bits[row] - '0')) {
      printf("FAIL: %s: row %zu mismatch\n", label, row);
      failures += 1;
      break;
    }
  }
  parsed_free(&p);
}

static char *format_or_fail(int n, const CsGate *gates, size_t count,
                            int out_node, int inverted, const char *label) {
  char *text = NULL;
  int rc = cs_format_aiger_aag(n, gates, count, out_node, inverted, &text);
  if (rc != 0 || !text) {
    printf("FAIL: %s: format rc=%d\n", label, rc);
    failures += 1;
    return NULL;
  }
  return text;
}

static void test_tiny_and(void) {
  CsGate gate = {8, 0, 1};
  char *text = format_or_fail(2, &gate, 1, 2, 0, "AND");
  ParsedAag p;
  if (!text) return;
  REQUIRE(parse_aag(text, &p), "AND parse");
  REQUIRE(strcmp(p.first_line, "aag 3 2 0 1 1") == 0, "AND header mismatch");
  parsed_free(&p);
  expect_rows(text, "0001", "AND gate");
  free(text);
  text = format_or_fail(2, &gate, 1, 2, 1, "AND inverted");
  if (!text) return;
  expect_rows(text, "1110", "AND with inverted output");
  free(text);
}

static void test_all_truth_tables(void) {
  int tt, row;
  for (tt = 0; tt <= 15; ++tt) {
    char expected[8], flipped[8];
    CsGate gate;
    char *text;
    char label[64];
    for (row = 0; row < 4; ++row) {
      const int a = row & 1, b = (row >> 1) & 1;
      expected[row] = ((tt >> (a | (b << 1))) & 1) ? '1' : '0';
      flipped[row] = expected[row] == '0' ? '1' : '0';
    }
    expected[4] = flipped[4] = '\0';
    gate.truth_table = tt;
    gate.fanin0 = 0;
    gate.fanin1 = 1;
    snprintf(label, sizeof(label), "tt %d", tt);
    text = format_or_fail(2, &gate, 1, 2, 0, label);
    if (!text) return;
    expect_rows(text, expected, "single-gate truth table");
    free(text);
    text = format_or_fail(2, &gate, 1, 2, 1, label);
    if (!text) return;
    expect_rows(text, flipped, "single-gate truth table, inverted");
    free(text);
  }
}

static void test_xor_xnor(void) {
  CsGate xor_gate = {6, 0, 1};
  CsGate xnor_gate = {9, 0, 1};
  char *text = format_or_fail(2, &xor_gate, 1, 2, 0, "XOR");
  ParsedAag p;
  if (!text) return;
  REQUIRE(parse_aag(text, &p), "XOR parse");
  REQUIRE(p.ands == 3, "XOR must expand to three ANDs");
  parsed_free(&p);
  expect_rows(text, "0110", "XOR gate");
  free(text);
  text = format_or_fail(2, &xnor_gate, 1, 2, 0, "XNOR");
  if (!text) return;
  expect_rows(text, "1001", "XNOR gate");
  free(text);
}

static void test_bare_inputs(void) {
  char *text = format_or_fail(2, NULL, 0, 0, 0, "input0");
  if (!text) return;
  expect_rows(text, "0101", "input 0 output");
  free(text);
  text = format_or_fail(2, NULL, 0, 0, 1, "input0 inv");
  if (!text) return;
  expect_rows(text, "1010", "inverted input 0 output");
  free(text);
  text = format_or_fail(2, NULL, 0, 1, 0, "input1");
  if (!text) return;
  expect_rows(text, "0011", "input 1 output");
  free(text);
}

static void test_constants_downstream(void) {
  CsGate gates1[2] = {{15, 0, 1}, {8, 2, 0}};
  CsGate gates2[2] = {{0, 0, 1}, {14, 2, 1}};
  char *text = format_or_fail(2, gates1, 2, 3, 0, "true gate");
  if (!text) return;
  expect_rows(text, "0101", "true gate consumed by AND");
  free(text);
  text = format_or_fail(2, gates2, 2, 3, 0, "false gate");
  if (!text) return;
  expect_rows(text, "0011", "false gate consumed by OR");
  free(text);
}

static void test_three_input(void) {
  CsGate gates[2] = {{8, 0, 1}, {14, 3, 2}};
  char expected[16];
  int row;
  char *text;
  ParsedAag p;
  for (row = 0; row < 8; ++row) {
    const int v = (((row & 1) & ((row >> 1) & 1)) | ((row >> 2) & 1)) ? 1 : 0;
    expected[row] = v ? '1' : '0';
  }
  expected[8] = '\0';
  text = format_or_fail(3, gates, 2, 4, 0, "three-input");
  if (!text) return;
  REQUIRE(parse_aag(text, &p), "three-input parse");
  REQUIRE(strcmp(p.first_line, "aag 5 3 0 1 2") == 0, "three-input header");
  parsed_free(&p);
  expect_rows(text, expected, "three-input (x0&x1)|x2");
  free(text);
}

static void test_dead_gate(void) {
  CsGate gates[2] = {{8, 0, 1}, {2, 0, 1}};
  char *text = format_or_fail(2, gates, 2, 2, 0, "dead gate");
  ParsedAag p;
  if (!text) return;
  REQUIRE(parse_aag(text, &p), "dead gate parse");
  REQUIRE(p.ands == 2, "dead gate must still be emitted");
  parsed_free(&p);
  expect_rows(text, "0001", "circuit with a dead gate");
  free(text);
}

static void test_constant_form(void) {
  char *text = NULL;
  ParsedAag p;
  REQUIRE(cs_format_aiger_aag_constant(2, 0, &text) == 0 && text, "format const 0");
  REQUIRE(parse_aag(text, &p), "const parse");
  REQUIRE(strcmp(p.first_line, "aag 2 2 0 1 0") == 0, "false-constant header");
  parsed_free(&p);
  expect_rows(text, "0000", "false constant output");
  free(text);
  text = NULL;
  REQUIRE(cs_format_aiger_aag_constant(2, 1, &text) == 0 && text, "format const 1");
  expect_rows(text, "1111", "true constant output");
  free(text);
  text = NULL;
  REQUIRE(cs_format_aiger_aag_constant(0, 1, &text) == 0 && text, "format const n0");
  REQUIRE(parse_aag(text, &p), "const n0 parse");
  REQUIRE(strcmp(p.first_line, "aag 0 0 0 1 0") == 0, "zero-input constant header");
  parsed_free(&p);
  expect_rows(text, "1", "zero-input true constant");
  free(text);
  text = NULL;
  REQUIRE(cs_format_aiger_aag_constant(0, 0, &text) == 0 && text, "format const n0 f");
  expect_rows(text, "0", "zero-input false constant");
  free(text);
}

static void expect_invalid(int n, const CsGate *gates, size_t count, int out_node,
                           const char *label) {
  char *text = NULL;
  int rc = cs_format_aiger_aag(n, gates, count, out_node, 0, &text);
  if (rc == 0) {
    printf("FAIL: %s accepted (text=%s)\n", label, text ? text : "(null)");
    failures += 1;
  }
  free(text);
}

static void test_malformed(void) {
  CsGate g16 = {16, 0, 1};
  CsGate gneg = {-1, 0, 1};
  CsGate self_fanin = {8, 2, 1};
  CsGate forward = {8, 0, 3};
  CsGate neg_fanin = {8, -1, 1};
  CsGate ok = {8, 0, 1};
  char *text = NULL;
  expect_invalid(2, &g16, 1, 2, "truth table 16");
  expect_invalid(2, &gneg, 1, 2, "negative truth table");
  expect_invalid(2, &self_fanin, 1, 2, "self-fanin gate");
  expect_invalid(2, &forward, 1, 3, "forward-fanin gate");
  expect_invalid(2, &neg_fanin, 1, 2, "negative fanin");
  expect_invalid(2, &ok, 1, 3, "output node past last gate");
  expect_invalid(2, NULL, 0, -1, "negative output node");
  expect_invalid(-1, NULL, 0, 0, "negative input count");
  if (cs_format_aiger_aag_constant(2, 2, &text) == 0) {
    printf("FAIL: constant value 2 accepted\n");
    failures += 1;
  }
  free(text);
}

static void test_file_writer(void) {
  CsGate gate = {8, 0, 1};
  char *text = format_or_fail(2, &gate, 1, 2, 0, "writer");
  const char *path = "test_cs_aiger_roundtrip.aag";
  FILE *in;
  char buf[1024];
  size_t got;
  if (!text) return;
  REQUIRE(cs_write_aiger_aag(path, text) == 0, "write_aiger_aag failed");
  in = cs_fopen(path, "rb");
  REQUIRE(in != NULL, "cannot reopen written AAG");
  got = fread(buf, 1, sizeof(buf) - 1, in);
  fclose(in);
  buf[got] = '\0';
  REQUIRE(strcmp(buf, text) == 0, "written AAG file differs from formatted text");
  REQUIRE(remove(path) == 0, "written AAG file could not be removed");
  if (cs_write_aiger_aag("synsat_no_such_directory/test.aag", text) == 0) {
    printf("FAIL: AAG write to a missing directory must fail\n");
    failures += 1;
  }
  free(text);
}

int main(void) {
  test_tiny_and();
  test_all_truth_tables();
  test_xor_xnor();
  test_bare_inputs();
  test_constants_downstream();
  test_three_input();
  test_dead_gate();
  test_constant_form();
  test_malformed();
  test_file_writer();
  if (failures) {
    printf("test_cs_aiger: %d failure(s)\n", failures);
    return 1;
  }
  printf("test_cs_aiger: all checks passed\n");
  return 0;
}
