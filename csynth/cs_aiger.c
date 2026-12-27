/* cs_aiger.c - mechanical port of synthesis/aiger_export.cpp. */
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

typedef struct {
  int lhs;
  int rhs0;
  int rhs1;
} CsAndLine;

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  int oom;
} StrBuf;

static void sb_puts(StrBuf *sb, const char *s) {
  size_t need = strlen(s);
  if (sb->oom) return;
  if (sb->len + need + 1 > sb->cap) {
    size_t cap = sb->cap ? sb->cap : 256;
    char *next;
    while (sb->len + need + 1 > cap) cap *= 2;
    next = (char *)realloc(sb->buf, cap);
    if (!next) { sb->oom = 1; return; }
    sb->buf = next;
    sb->cap = cap;
  }
  memcpy(sb->buf + sb->len, s, need);
  sb->len += need;
  sb->buf[sb->len] = '\0';
}

static void sb_printf_int(StrBuf *sb, int value) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%d", value);
  sb_puts(sb, tmp);
}

static int render_aag(int n, const CsAndLine *ands, size_t and_count,
                      int output_literal, char **out_text) {
  StrBuf sb;
  int variables = n + (int)and_count;
  size_t i;
  int input;
  memset(&sb, 0, sizeof(sb));
  sb_puts(&sb, "aag ");
  sb_printf_int(&sb, variables);
  sb_puts(&sb, " ");
  sb_printf_int(&sb, n);
  sb_puts(&sb, " 0 1 ");
  sb_printf_int(&sb, (int)and_count);
  sb_puts(&sb, "\n");
  for (input = 0; input < n; ++input) {
    sb_printf_int(&sb, 2 * (input + 1));
    sb_puts(&sb, "\n");
  }
  sb_printf_int(&sb, output_literal);
  sb_puts(&sb, "\n");
  for (i = 0; i < and_count; ++i) {
    sb_printf_int(&sb, ands[i].lhs);
    sb_puts(&sb, " ");
    sb_printf_int(&sb, ands[i].rhs0);
    sb_puts(&sb, " ");
    sb_printf_int(&sb, ands[i].rhs1);
    sb_puts(&sb, "\n");
  }
  for (input = 0; input < n; ++input) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "i%d in%d\n", input, input);
    sb_puts(&sb, tmp);
  }
  sb_puts(&sb, "o0 out\n");
  sb_puts(&sb, "c\n");
  sb_puts(&sb, "synsat_aiger_export\n");
  if (sb.oom) {
    free(sb.buf);
    return 2;
  }
  *out_text = sb.buf;
  return 0;
}

static int negate_literal(int literal) { return literal ^ 1; }

static int emit_and(CsAndLine **ands, size_t *count, size_t cap, int n, int rhs0, int rhs1);

int cs_format_aiger_aag(int n, const CsGate *gates, size_t gate_count,
                        int output_node, int output_inverted, char **out_text) {
  int *node_literal = NULL;
  CsAndLine *ands = NULL;
  size_t and_count = 0;
  size_t and_cap = 0;
  size_t index;
  int input;
  int result = 1;

  if (!out_text) return 1;
  *out_text = NULL;
  if (n < 0) return 1;
  if (gate_count > 0 && !gates) return 1;

  node_literal = (int *)malloc(sizeof(int) * ((size_t)n + gate_count + 1));
  ands = (CsAndLine *)malloc(sizeof(CsAndLine) * (3 * gate_count + 1));
  if (!node_literal || !ands) { result = 2; goto done; }
  and_cap = 3 * gate_count + 1;

  for (input = 0; input < n; ++input) node_literal[input] = 2 * (input + 1);

  for (index = 0; index < gate_count; ++index) {
    const CsGate *gate = &gates[index];
    const int node = n + (int)index;
    int a, b, not_a, not_b, literal = 0;
    if (gate->truth_table < 0 || gate->truth_table > 15 ||
        gate->fanin0 < 0 || gate->fanin1 < 0 || gate->fanin0 >= node || gate->fanin1 >= node) {
      result = 1;
      goto done;
    }
    a = node_literal[gate->fanin0];
    b = node_literal[gate->fanin1];
    not_a = negate_literal(a);
    not_b = negate_literal(b);
#define EMIT_AND(R0, R1) (emit_and(&ands, &and_count, and_cap, n, (R0), (R1)))
    switch (gate->truth_table) {
      case 0: literal = 0; break;
      case 15: literal = 1; break;
      case 10: literal = a; break;
      case 5: literal = not_a; break;
      case 12: literal = b; break;
      case 3: literal = not_b; break;
      case 8: literal = EMIT_AND(a, b); break;
      case 2: literal = EMIT_AND(a, not_b); break;
      case 4: literal = EMIT_AND(not_a, b); break;
      case 1: literal = EMIT_AND(not_a, not_b); break;
      case 7: literal = negate_literal(EMIT_AND(a, b)); break;
      case 13: literal = negate_literal(EMIT_AND(a, not_b)); break;
      case 11: literal = negate_literal(EMIT_AND(not_a, b)); break;
      case 14: literal = negate_literal(EMIT_AND(not_a, not_b)); break;
      case 6:
      case 9: {
        const int left = EMIT_AND(a, not_b);
        const int right = EMIT_AND(not_a, b);
        const int either = EMIT_AND(negate_literal(left), negate_literal(right));
        literal = gate->truth_table == 6 ? negate_literal(either) : either;
        break;
      }
      default: result = 1; goto done;
    }
#undef EMIT_AND
    node_literal[node] = literal;
  }

  {
    const int nodes = n + (int)gate_count;
    int output_literal;
    if (output_node < 0 || output_node >= nodes) { result = 1; goto done; }
    output_literal = node_literal[output_node];
    if (output_inverted) output_literal = negate_literal(output_literal);
    result = render_aag(n, ands, and_count, output_literal, out_text);
  }

done:
  free(node_literal);
  free(ands);
  return result;
}

static int emit_and(CsAndLine **ands, size_t *count, size_t cap, int n, int rhs0, int rhs1) {
  const int variable = n + (int)*count + 1;
  const int lhs = 2 * variable;
  (void)cap;
  (*ands)[*count].lhs = lhs;
  (*ands)[*count].rhs0 = rhs0;
  (*ands)[*count].rhs1 = rhs1;
  *count += 1;
  return lhs;
}

int cs_format_aiger_aag_constant(int n, int constant_value, char **out_text) {
  if (!out_text) return 1;
  *out_text = NULL;
  if (n < 0) return 1;
  if (constant_value != 0 && constant_value != 1) return 1;
  return render_aag(n, NULL, 0, constant_value, out_text);
}

int cs_write_aiger_aag(const char *path, const char *text) {
  FILE *out;
  size_t len;
  if (!path || !text || !*path) return 1;
  len = strlen(text);
  out = cs_fopen(path, "wb");
  if (!out) return 2;
  if (len > 0 && fwrite(text, 1, len, out) != len) {
    fclose(out);
    return 2;
  }
  if (fclose(out) != 0) return 2;
  return 0;
}
