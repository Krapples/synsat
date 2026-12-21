// test_synsat_options.cpp -- structural invariants for the stage-1 synsat
// CLI option registry (cdcl/synsat_options.hpp, kSynsatHelpTable).
//
// The expected-name set below is the inventory of the hand-written parser
// in cdcl/main.cpp at stage 1 (every distinct `--name` in the
// `arg == "--..."` chain, eb02f0d). The parser is unchanged in stage 1, so
// this set is the drift guard a reviewer checks when a parser flag is
// added: add the name here and in kSynsatHelpTable together, or this test
// fails. Byte-identity of --help against the pre-registry output is
// verified outside CTest (captured baseline diff; see the stage-1 report).
#include "synsat_options.hpp"

#include <algorithm>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "test_synsat_options: FAIL: " << message << '\n';
    ++failures;
  }
}

bool contains(std::string_view haystack, std::string_view needle) {
  return haystack.find(needle) != std::string_view::npos;
}

// Collapse whitespace runs to single spaces: the grouped --help wraps
// body lines at spaces, so piece presence is checked modulo whitespace.
std::string collapse_whitespace(std::string_view text) {
  std::string out;
  bool pending_space = false;
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pending_space = !out.empty();
    } else {
      if (pending_space) out += ' ';
      pending_space = false;
      out += c;
    }
  }
  return out;
}

// Sorted distinct `--name` spellings accepted by the cdcl/main.cpp parser
// chain at stage 1 (90 names, 91 with --diagnose, 92 with --require-proof;
// `--stats=json` is an alias spelling of --stats-json, not a separate entry).
constexpr std::string_view kExpectedNames[] = {
      "--binary-factor",
      "--binary-factor-bound",
      "--binary-factor-gate",
      "--binary-implication-simplification",
      "--binary-strengthen",
      "--binary-strengthen-budget",
      "--binary-strengthen-glucose",
      "--binary-strengthen-lbd",
      "--binary-strengthen-size",
      "--blocking-literals",
      "--bump-reasons",
      "--certified",
      "--check-proof",
      "--clause-subsumption",
      "--cold-restart-interval",
      "--competitive",
      "--competitive-threads",
      "--conflicts",
      "--cube-depth",
      "--cube-inprocess",
      "--cube-lookahead",
      "--cube-lrup",
      "--cube-memory",
      "--cube-split-seconds",
      "--cubes",
      "--diagnose",
      "--dump-transformed-cnf",
      "--eliminate",
      "--eliminate-per-round",
      "--feature-transform",
      "--help",
      "--initial-phases",
      "--initial-polarity",
      "--inprocess",
      "--inprocess-anytime",
      "--inprocess-interval",
      "--iterative-symmetry",
      "--kissat",
      "--kissat-wrapper",
      "--lrup",
      "--lrup-binary",
      "--modes",
      "--modes-stable",
      "--modes-vmtf",
      "--modes-vsids",
      "--no-arena-order",
      "--no-binary-strengthen",
      "--no-blocking-literals",
      "--no-cube-root",
      "--no-cube-share",
      "--no-eliminate",
      "--no-model",
      "--no-modes",
      "--no-probe",
      "--no-progress",
      "--no-rephase-kissat",
      "--no-shrink",
      "--no-substitute",
      "--no-subsume",
      "--no-vivify",
      "--phase-timing",
      "--preprocess-race",
      "--print-config",
      "--probe",
      "--progress",
      "--proof",
      "--reduce",
      "--reduce-increment",
      "--reduce-interval",
      "--rephase-kissat",
      "--require-proof",
      "--restart",
      "--reuse-trail",
      "--router-shadow",
      "--satsuma",
      "--seed",
      "--sharing-portfolio",
      "--shrink",
      "--specialists",
      "--stall-inprocess",
      "--stats",
      "--stats-json",
      "--strategy",
      "--substitute",
      "--subsume",
      "--symmetry",
      "--symmetry-limit",
      "--synthesis-branching",
      "--time-limit",
      "--version",
      "--vivify",
      "--vmtf",
      "--xor-gauss"
};

}  // namespace

int main() {
  const auto& table = kSynsatHelpTable;

  // Exact parser-name inventory, no duplicates.
  std::vector<std::string_view> got;
  got.reserve(table.size());
  for (const auto& e : table) got.push_back(e.name);
  std::sort(got.begin(), got.end());
  expect(std::adjacent_find(got.begin(), got.end()) == got.end(),
         "duplicate names in kSynsatHelpTable");
  expect(got.size() == std::size(kExpectedNames),
         "kSynsatHelpTable size differs from the parser inventory");
  for (std::size_t i = 0; i < got.size() && i < std::size(kExpectedNames); ++i)
    expect(got[i] == kExpectedNames[i],
           "kSynsatHelpTable names differ from the parser inventory");

  // Per-entry field invariants.
  for (const auto& e : table) {
    expect(e.name.size() > 2 && e.name.substr(0, 2) == "--",
           "entry name is not a --flag spelling");
    expect(!e.help.empty(), "entry help text is empty");
    expect(!contains(e.help, "\n"), "entry help text contains a newline");
    expect(!contains(e.default_display, "\n"),
           "entry default_display contains a newline");
    expect(!contains(e.usage_piece, "\n"), "usage_piece contains a newline");
    expect(!contains(e.help_piece, "\n"), "help_piece contains a newline");
    const bool action_only = (e.name == "--help" || e.name == "--version");
    expect(action_only || !e.default_display.empty(),
           "default_display empty for a non-action flag");
    if (e.arg_kind == SynsatOptionArgKind::kNone) {
      expect(e.arg_display.empty(), "kNone entry carries an arg_display");
    } else {
      expect(!e.arg_display.empty(), "arg-taking entry has no arg_display");
    }
    expect(!synsat_option_arg_kind_name(e.arg_kind).empty(),
           "arg kind name is empty");
    // usage_piece / usage_order and section / help_piece / section_order
    // must be present or absent together.
    expect(e.usage_piece.empty() == (e.usage_order < 0),
           "usage_piece and usage_order disagree");
    expect(e.section.empty() == e.help_piece.empty(),
           "section and help_piece disagree");
    expect(e.help_piece.empty() == (e.section_order < 0),
           "help_piece and section_order disagree");
  }

  // Usage orders are a contiguous 0..N-1 range (54 pieces at stage 1).
  {
    std::vector<int> orders;
    for (const auto& e : table)
      if (e.usage_order >= 0) orders.push_back(e.usage_order);
    std::sort(orders.begin(), orders.end());
    expect(orders.size() == 54, "unexpected number of usage pieces");
    for (std::size_t i = 0; i < orders.size(); ++i)
      expect(orders[i] == static_cast<int>(i), "usage_order is not contiguous");
  }
  expect(!kSynsatHelpSections.empty(), "no help sections");

  // Each section's piece orders are contiguous and every section is used;
  // every entry section names a defined section.
  {
    std::set<std::string_view> section_ids;
    for (const auto& s : kSynsatHelpSections) {
      expect(!s.id.empty(), "empty section id");
      expect(section_ids.insert(s.id).second, "duplicate section id");
      expect(!contains(s.prefix, "\n") && !contains(s.suffix, "\n"),
             "section prefix/suffix contains a newline");
      std::vector<int> orders;
      for (const auto& e : table)
        if (e.section == s.id) orders.push_back(e.section_order);
      expect(!orders.empty(), "help section has no pieces");
      std::sort(orders.begin(), orders.end());
      for (std::size_t i = 0; i < orders.size(); ++i)
        expect(orders[i] == static_cast<int>(i),
               "section_order is not contiguous within its section");
    }
    for (const auto& e : table)
      if (!e.section.empty())
        expect(section_ids.count(e.section) != 0,
               "entry section is not defined in kSynsatHelpSections");
  }

  // Generated --help shape: the doc-level byte-identity check lives
  // outside this test, but the structural anchors must hold.
  const std::string help = synsat_help_text();
  expect(help.rfind("usage: synsat [--reduce ", 0) == 0,
         "--help does not start with the usage synopsis");
  expect(contains(help, " [DIMACS.cnf]\n"), "--help lacks the usage trailer");
  expect(contains(help, "\nexit codes: "), "--help lacks the exit-codes line");
  expect(contains(help, "--stats=json"),
         "--help lost the --stats=json alias spelling");
  expect(!help.empty() && help.back() == '\n', "--help is not newline-terminated");
  expect(std::count(help.begin(), help.end(), '\n') == 131,
         "--help does not have the expected 131 lines");
  const std::string flat = collapse_whitespace(help);
  for (const auto& e : table) {
    if (!e.usage_piece.empty())
      expect(contains(flat, collapse_whitespace(e.usage_piece)),
             "usage_piece missing from --help");
    if (!e.help_piece.empty())
      expect(contains(flat, collapse_whitespace(e.help_piece)),
             "help_piece missing from --help");
  }

  // Grouped layout: every section header (prefix, trailing blank
  // trimmed, first letter capitalized) appears on its own line.
  for (const auto& s : kSynsatHelpSections) {
    std::string header(s.prefix);
    while (!header.empty() && header.back() == ' ') header.pop_back();
    if (!header.empty() && header.front() >= 'a' && header.front() <= 'z')
      header.front() = static_cast<char>(header.front() - 'a' + 'A');
    expect(!header.empty() && contains(help, "\n" + header + "\n"),
           "section header missing from --help");
  }

  // Body lines (after the unwrapped usage and exit-codes lines) fit
  // the 100-column wrap width, unless the overflow is a single
  // unsplittable token (the --kissat-wrapper refusal list).
  {
    std::size_t pos = 0;
    int line_no = 0;
    while (pos < help.size()) {
      std::size_t nl = help.find('\n', pos);
      if (nl == std::string::npos) nl = help.size();
      if (line_no >= 2) {
        const std::string_view line(help.data() + pos, nl - pos);
        if (line.size() > 100) {
          bool long_token = false;
          std::size_t tp = 0;
          while (tp < line.size()) {
            std::size_t ts = line.find(' ', tp);
            if (ts == std::string_view::npos) ts = line.size();
            if (ts - tp > 92) long_token = true;
            tp = ts + 1;
          }
          expect(long_token,
                 "--help body line exceeds 100 columns without a long token");
        }
      }
      ++line_no;
      pos = nl + 1;
    }
  }

  // Flags absent from --help text: exactly the three baseline omissions
  // pinned at stage 1 (every other flag appears in the synopsis or a
  // paragraph). Adding one of these to --help is a deliberate, reviewed
  // change: update this set (and the captured-baseline diff) together.
  {
    std::vector<std::string_view> absent;
    for (const auto& e : table)
      if (!contains(help, e.name)) absent.push_back(e.name);
    std::sort(absent.begin(), absent.end());
    const std::vector<std::string_view> expected_absent = {
        "--blocking-literals", "--no-shrink", "--no-substitute"};
    expect(absent == expected_absent,
           "set of flags absent from --help differs from the stage-1 baseline");
  }

  if (failures != 0) {
    std::cerr << "test_synsat_options: " << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "test_synsat_options: ok (" << table.size() << " entries, "
            << kSynsatHelpSections.size() << " sections)\n";
  return 0;
}
