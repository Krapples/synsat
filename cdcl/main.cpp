#include "synsat.hpp"
#include "binary_factor.hpp"
#include "competitive_search.hpp"
#include "cube_search.hpp"
#include "decompress.hpp"
#include "drup_check.hpp"
#include "external_process.hpp"
#include "farkas.hpp"
#include "formula_id.hpp"
#include "gf2_dep_check.hpp"
#include "lrup_binary.hpp"
#include "lrup_check.hpp"
#include "lp_guide.hpp"
#include "progress_output.hpp"
#include "synsat_options.hpp"
#include "temp_file.hpp"
#include "xor_gauss.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <climits>
#include <unistd.h>
#endif

// Injected by CMake for --version (synsat target only); fallbacks keep
// main.cpp buildable when they are not defined.
#ifndef SYNSAT_PROJECT_VERSION
#define SYNSAT_PROJECT_VERSION "unknown"
#endif
#ifndef SYNSAT_GIT_HASH
#define SYNSAT_GIT_HASH "unknown"
#endif
#ifndef SYNSAT_BUILD_TYPE
#define SYNSAT_BUILD_TYPE "unknown"
#endif

namespace {
// Pre-sizing dense solver state from a DIMACS header is only an optimization;
// clamp it so a tiny header cannot force a large allocation. Clauses whose
// literals exceed the clamp grow storage as their literals actually appear
// (Solver enforces its own dense-storage budget for those).
constexpr int kHeaderReserveCap = 1 << 20;

// Mirrors the solver's dense-storage budget (kMaxDenseVariable in
// synsat.cpp). The SAT model is printed through the declared variable
// count up to this cap; kHeaderReserveCap above only limits pre-sizing,
// which is why a declared count above 1<<20 used to truncate the model.
constexpr int kMaxDenseVariable = 1 << 24;

// R12/F13 parse-time dense-cap diagnostic: note the cap when a DIMACS
// header declares more variables than the dense budget, instead of only
// downgrading the tier after a truncated-model solve. Diagnostic only:
// plain paths keep their clamped reserve/verdicts, and competitive lanes
// still refuse over-cap scopes in Solver::ensure_variable (making them
// succeed would be sparse-model work). Once per process, because
// read_dimacs also re-reads the input (formula ids, enc_* summary).
void note_dense_cap_declared(int declared_variables) {
  if (declared_variables <= kMaxDenseVariable) return;
  static bool noted = false;
  if (noted) return;
  noted = true;
  std::cerr << "c dense-cap: declared variables " << declared_variables
            << " exceeds the dense-variable cap " << kMaxDenseVariable
            << " (1<<24); dense storage/model emission capped at "
            << kMaxDenseVariable << ", verdict/exit semantics unchanged\n";
}

// getenv without the MSVC C4996 deprecation (and without leaking the buffer
// _dupenv_s allocates). Empty means unset or set-but-empty.
std::string environment_string(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || !value) return {};
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
#endif
}

bool environment_is_set(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  std::size_t size = 0;
  const bool present = _dupenv_s(&value, &size, name) == 0 && value != nullptr;
  std::free(value);
  return present;
#else
  return std::getenv(name) != nullptr;
#endif
}

bool stderr_is_terminal() {
#ifdef _WIN32
  return _isatty(_fileno(stderr)) != 0;
#else
  return isatty(fileno(stderr)) != 0;
#endif
}

// Minimal JSON string escaping (mirrors the checker executables): quotes,
// backslashes and control characters are escaped; everything else passes.
std::string json_escape(std::string_view text) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(text.size() + 8);
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (ch < 0x20) {
          out += "\\u00";
          out.push_back(kHex[ch >> 4]);
          out.push_back(kHex[ch & 0x0f]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  return out;
}

// Typed verdict provenance: every solved/unknown outcome of this binary
// is summarized in one Verdict record -- which formulas it binds to
// (cdcl/formula_id.hpp), a transform flag, the raw inputs the trust tier
// is derived from, and the derived tier itself. derive_trust_tier() is
// the ONLY place the tier is computed; the scattered path conditions
// that used to spell it out inline (and that produced the Wave-100
// symmetry proof-backed bug) now only fill in VerdictInputs below.
struct VerdictInputs {
  synsat::Result result = synsat::Result::Unknown;
  // A proof was recorded by synsat against the clauses of the winning
  // path (plain CDCL recording, xor-gauss self-checked builders, a cube
  // LRUP certificate, or a proof-requested competitive re-solve).
  bool proof_recorded = false;
  // An external proof was transcoded and verified in-core against the
  // original clauses (kissat-proof-lane). Proof-backed tier, but no
  // synsat-recorded/emitted proof exists.
  bool proof_verified_external = false;
  bool cube_proof_won = false;
  // The sequential satsuma --symmetry rewrite was applied: the solved
  // formula is not the original, so no proof minted against it can back
  // the verdict (Wave 100).
  bool symmetry_applied = false;
  // The winning UNSAT came from a transformed/refuted path with no proof
  // against the original clauses (sequential xor-gauss/feature/binary
  // refutations and the kissat-wrapper satsuma/kissat slices).
  bool transformed_refutation = false;
  bool model_emitted = false;
  bool model_truncated = false;
  bool no_model = false;
  // Partition-Farkas native-checker result (certificates/farkas.hpp):
  // settable only from a checker PASS bound to formula_id_original
  // (farkas/report.md 3.5). The competitive farkas lane sets its
  // CnfSearchResult fields on an in-lane checker PASS
  // (competitive_search.cpp), and the verdict-assembly construction
  // site copies them into these fields ONLY for a farkas-lane win
  // whose bound ids both equal verdict_formula_id_original;
  // derive_trust_tier re-checks the predicate. Every other path
  // leaves them false/empty.
  bool farkas_verified = false;
  bool farkas_rounded = false;  // v1 partition Farkas never rounds
  std::string farkas_formula_id;
  std::string farkas_formula_id_original;
  // GF(2) Tier-C dependency-certificate result (certificates/
  // gf2_dep_check.hpp): settable only from an in-process checker PASS
  // bound to formula_id_original, at the two xor-gauss construction sites
  // (sequential --xor-gauss no-proof branch and the competitive xor-gauss
  // specialist win). Detector output alone never sets these. A Tier-C
  // PASS is the ONLY path by which an xor-gauss refutation verdict
  // becomes proof-backed without an LRUP/DEFINE+GAUSS proof.
  bool gf2_verified = false;
  std::string gf2_formula_id;
  std::string gf2_formula_id_original;
};

enum class TrustTier { ProofBacked, Unverified, Unknown };

// The single trust-tier derivation. Truth table:
//   Unknown                                  -> unknown
//   Sat, complete model emitted              -> proof-backed
//   Sat, model suppressed/truncated/absent   -> unverified
//   Unsat, symmetry rewrite applied          -> unverified (Wave 100:
//     a proof against the rewritten clauses does not back the original)
//   Unsat, transformed refutation            -> unverified
//   Unsat, any recorded/external/cube proof  -> proof-backed
//   Unsat, otherwise                         -> unverified
//   Unsat, original-bound verified Farkas    -> proof-backed (checked
//     FIRST: the Farkas derivation never touched transformed clauses,
//     so it backs the verdict even if another lane applied satsuma)
//   Unsat, original-bound verified GF(2) Tier-C -> proof-backed (same
//     ordering rationale: the certificate re-derives from the original
//     CNF clauses only)
TrustTier derive_trust_tier(const VerdictInputs& inputs) {
  if (inputs.result == synsat::Result::Unknown) return TrustTier::Unknown;
  if (inputs.result == synsat::Result::Sat) {
    return (inputs.no_model || inputs.model_truncated || !inputs.model_emitted)
               ? TrustTier::Unverified
               : TrustTier::ProofBacked;
  }
  if (synsat::farkas_backs_proof_backed_tier(inputs.farkas_verified,
                                             inputs.farkas_formula_id,
                                             inputs.farkas_formula_id_original))
    return TrustTier::ProofBacked;
  if (synsat::gf2_backs_proof_backed_tier(inputs.gf2_verified,
                                          inputs.gf2_formula_id,
                                          inputs.gf2_formula_id_original))
    return TrustTier::ProofBacked;
  if (inputs.symmetry_applied || inputs.transformed_refutation)
    return TrustTier::Unverified;
  return (inputs.proof_recorded || inputs.proof_verified_external ||
          inputs.cube_proof_won)
             ? TrustTier::ProofBacked
             : TrustTier::Unverified;
}

const char* trust_tier_name(TrustTier tier) {
  switch (tier) {
    case TrustTier::ProofBacked: return "proof-backed";
    case TrustTier::Unverified: return "unverified";
    case TrustTier::Unknown: return "unknown";
  }
  return "unknown";
}

// The typed verdict record assembled once per run in main() and reported
// in --stats-json. formula_id_original binds the user's parsed input;
// formula_id_solved binds the formula the winning path actually solved
// (equal to the original unless a satsuma/transform rewrite was solved);
// transform_applied is exactly (solved id != original id) -- a
// canonical-content statement, so a rewrite that reproduces the
// identical CNF reports false even though a transform ran.
struct Verdict {
  std::string formula_id_original;
  std::string formula_id_solved;
  bool transform_applied = false;
  VerdictInputs inputs;
  TrustTier tier = TrustTier::Unknown;
};

// Finds an executable by name on PATH, skipping empty and "." entries: a
// bare name handed to CreateProcess on Windows would otherwise also resolve
// in the current directory, letting a planted binary run.
std::string find_on_path(const char* name) {
  const std::string path = environment_string("PATH");
#ifdef _WIN32
  constexpr char separator = ';';
#else
  constexpr char separator = ':';
#endif
  std::error_code ignored;
  std::size_t begin = 0;
  while (begin <= path.size()) {
    const std::size_t end = path.find(separator, begin);
    const std::string directory =
        path.substr(begin, (end == std::string::npos ? path.size() : end) - begin);
    if (!directory.empty() && directory != ".") {
      const auto candidate = std::filesystem::path(directory) / name;
      if (std::filesystem::exists(candidate, ignored)) return candidate.string();
    }
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  return {};
}

// Directory containing this executable via the OS module path (never CWD):
// beside-exe helper resolution must not fall back to a CWD-relative name
// when invoked by bare name through PATH (planted-binary execution).
std::filesystem::path executable_directory(const char* argv0) {
#ifdef _WIN32
  char buffer[MAX_PATH];
  const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
  if (length > 0 && length < MAX_PATH)
    return std::filesystem::path(buffer).parent_path();
#elif defined(__linux__)
  char buffer[PATH_MAX];
  const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (length > 0) {
    buffer[length] = '\0';
    return std::filesystem::path(buffer).parent_path();
  }
#endif
  const std::filesystem::path invoked(argv0 ? argv0 : "");
  return invoked.has_parent_path() ? invoked.parent_path()
                                   : std::filesystem::path{};
}

std::filesystem::path beside_executable(const char* argv0, const char* name) {
  const auto directory = executable_directory(argv0);
  return directory.empty() ? std::filesystem::path{} : directory / name;
}

// Single-source helper resolution shared by --print-config (preview) and
// the wiring sites below: explicit flag, then beside-exe (only when that
// file exists), then the env var, then PATH. An explicit or env value is
// returned as given even when it does not exist (wiring diagnoses bogus
// paths); empty means nothing resolved.
std::string resolve_helper_path(const std::string& explicit_path, const char* env_name,
                                const char* helper_name, const char* argv0) {
  if (!explicit_path.empty()) return explicit_path;
  std::error_code ignored;
  const auto beside = beside_executable(argv0, helper_name);
  if (!beside.empty() && std::filesystem::exists(beside, ignored))
    return beside.string();
  const std::string environment = environment_string(env_name);
  if (!environment.empty()) return environment;
  return find_on_path(helper_name);
}

const char* satsuma_helper_name() {
#ifdef _WIN32
  return "satsuma.exe";
#else
  return "satsuma";
#endif
}

const char* kissat_helper_name() {
#ifdef _WIN32
  return "kissat.exe";
#else
  return "kissat";
#endif
}

std::uint64_t parse_interval(const std::string& option, std::string_view text) {
  std::uint64_t value = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument(option + " requires a nonnegative decimal integer");
  return value;
}

// Buffered DIMACS reader: reads 1 MiB blocks and parses integers by hand.
// The token-by-token iostream parser dominated loading of large CNFs.
class DimacsReader {
public:
  explicit DimacsReader(std::istream& input) : input_(input), buffer_(1 << 20) {}
  int peek() {
    if (position_ == length_ && !refill()) return -1;
    return static_cast<unsigned char>(buffer_[position_]);
  }
  int get() {
    const int c = peek();
    if (c >= 0) ++position_;
    return c;
  }
  bool bad() const { return input_.bad(); }

private:
  bool refill() {
    if (done_) return false;
    input_.read(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
    length_ = static_cast<std::size_t>(input_.gcount());
    position_ = 0;
    if (length_ == 0) done_ = true;
    return length_ != 0;
  }
  std::istream& input_;
  std::vector<char> buffer_;
  std::size_t position_ = 0, length_ = 0;
  bool done_ = false;
};

bool is_space(int c) { return c == ' ' || (c >= 9 && c <= 13); }

// Parses an optionally signed decimal integer that must end at whitespace
// or end of input.
bool read_integer(DimacsReader& reader, long long& value) {
  int c = reader.get();
  bool negative = false;
  if (c == '-' || c == '+') {
    negative = c == '-';
    c = reader.get();
  }
  if (c < '0' || c > '9') return false;
  long long magnitude = 0;
  while (c >= '0' && c <= '9') {
    magnitude = magnitude * 10 + (c - '0');
    if (magnitude > std::numeric_limits<int>::max()) return false;
    c = reader.get();
  }
  if (c >= 0 && !is_space(c)) return false;
  value = negative ? -magnitude : magnitude;
  return true;
}

int skip_space(DimacsReader& reader) {
  int c = reader.peek();
  while (c >= 0 && is_space(c)) {
    reader.get();
    c = reader.peek();
  }
  return c;
}

template <class Reserve, class Add>
bool read_dimacs(std::istream& input, int& declared_variables, Reserve reserve, Add add) {
  DimacsReader reader(input);
  long long declared_clauses = -1;
  long long actual_clauses = 0;
  std::vector<int> clause;
  bool have_header = false;

  while (true) {
    const int c = skip_space(reader);
    if (c < 0) break;
    if (c == 'c') {  // "c", and also comments written without a space
      int d = reader.get();
      while (d >= 0 && d != 10) d = reader.get();
      continue;
    }
    if (c == 'p') {
      if (have_header) return false;
      reader.get();
      if (!is_space(reader.peek())) return false;
      skip_space(reader);
      std::string format;
      while (reader.peek() >= 0 && !is_space(reader.peek()))
        format.push_back(static_cast<char>(reader.get()));
      long long variables = -1;
      skip_space(reader);
      if (format != "cnf" || !read_integer(reader, variables)) return false;
      skip_space(reader);
      if (!read_integer(reader, declared_clauses)) return false;
      if (variables < 0 || declared_clauses < 0) return false;
      declared_variables = static_cast<int>(variables);
      note_dense_cap_declared(declared_variables);
      reserve(declared_variables);
      have_header = true;
      continue;
    }
    if (!have_header) return false;
    if (c == '%') break;  // DIMACS end-of-clauses marker: the checks below
                          // still reject a truncated clause or clause count
    long long literal = 0;
    if (!read_integer(reader, literal)) return false;
    if (literal == 0) {
      if (actual_clauses == declared_clauses) return false;
      add(clause);
      clause.clear();
      ++actual_clauses;
    } else {
      const long long variable = literal < 0 ? -literal : literal;
      if (variable > declared_variables) return false;
      clause.push_back(static_cast<int>(literal));
    }
  }
  if (reader.bad() || !have_header || !clause.empty() || actual_clauses != declared_clauses)
    return false;
  return true;
}

// Streaming formula id for a DIMACS stream (see cdcl/formula_id.hpp for
// the canonical serialization). Empty when the stream does not parse;
// callers that already parsed the same formula through a materialized
// clause vector use synsat::formula_id_hex instead, and both routes
// produce the identical id for the same (declared variables, clauses).
std::string formula_id_from_stream(std::istream& stream) {
  synsat::FormulaIdBuilder builder;
  int declared_variables = 0;
  if (!read_dimacs(stream, declared_variables,
                   [&](int count) { builder.reset(count); },
                   [&](const auto& clause) { builder.add_clause(clause); }))
    return {};
  return builder.seeded() ? builder.finish_hex() : std::string{};
}

// Original-path passthrough eligibility for the kissat lanes (see
// CompetitiveSearchOptions::kissat_input_path): true when `path` is a
// plain, uncompressed DIMACS file, so a kissat subprocess can read it
// directly with the same semantics synsat's reader parsed. Fallbacks
// (false = historical temp DIMACS copy in each kissat lane):
//  - gzip magic (1f 8b) / xz magic: open_cnf transparently decompresses
//    .gz to a private temp file whose path never reaches this wiring
//    (and kissat cannot parse compressed bytes); .xz is rejected by
//    open_cnf before the race, its magic listed for completeness.
//  - any '%' byte: synsat's reader stops at the DIMACS '%' terminator
//    and ignores the rest, but kissat rejects '%' files outright
//    (measured on kissat 4.0.4: exit 1, no verdict, on a
//    synsat-SATISFIABLE '%'-terminated file), so a '%' file must go
//    through the temp copy to keep the lane functional and identical.
// The scan reads the file once (memchr over 64KiB chunks); that is
// orders of magnitude cheaper than the per-literal ostream temp
// formatting it replaces in each kissat lane (~1-2s on the
// constraints_16 diagnostic instance). Callers must additionally
// guarantee the file is the very file parsed into the `cnf` handed to
// the race (solve_path == input_path, no sequential transform).
bool is_plain_dimacs_passthrough_path(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::array<char, 64 * 1024> buffer;
  unsigned char magic[6] = {};
  std::size_t magic_count = 0;
  while (in) {
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize got = in.gcount();
    if (got <= 0) break;
    if (magic_count < sizeof(magic)) {
      const std::size_t take =
          std::min<std::size_t>(sizeof(magic) - magic_count,
                                static_cast<std::size_t>(got));
      std::memcpy(magic + magic_count, buffer.data(), take);
      magic_count += take;
    }
    if (std::memchr(buffer.data(), '%', static_cast<std::size_t>(got)))
      return false;
  }
  if (in.bad() || magic_count == 0) return false;
  static constexpr unsigned char kXzMagic[6] = {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00};
  if (magic_count == sizeof(kXzMagic) &&
      std::memcmp(magic, kXzMagic, sizeof(kXzMagic)) == 0)
    return false;
  if (magic_count >= 2 && magic[0] == 0x1f && magic[1] == 0x8b) return false;
  return true;
}

// Strict Kissat-model parser for --initial-phases (spec E1-E6 here; E7, the
// model-vs-declared check, needs the CNF header and runs in the plain branch).
// Accepts blank lines, whole-line 'c' comments, one optional leading
// 's SATISFIABLE' line, and data lines led by 'v' (bare integer lines are the
// lenient fallback). On success `phases` is dense 1..max with +/-1 entries;
// on failure `error` names the reason and phases is unspecified.
bool read_initial_phases(const std::string& path, std::vector<std::int8_t>& phases,
                         std::string& error) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    error = "cannot open file (E1)";
    return false;
  }
  phases.clear();
  bool terminated = false;
  bool seen_s = false;
  bool seen_data = false;
  std::string line;
  const auto fail = [&](const std::string& reason) {
    error = reason;
    return false;
  };
  while (std::getline(input, line)) {
    std::size_t begin = 0;
    while (begin < line.size() &&
           is_space(static_cast<unsigned char>(line[begin])))
      ++begin;
    if (begin == line.size()) continue;  // blank line (allowed even after 0)
    if (line[begin] == 'c') continue;    // whole-line comment (also after 0)
    if (terminated)
      return fail("tokens after terminator 0 (E5)");
    if (line[begin] == 's') {
      std::size_t end = line.size();
      while (end > begin &&
             is_space(static_cast<unsigned char>(line[end - 1])))
        --end;
      if (seen_s || seen_data)
        return fail("misplaced 's' line (E2)");
      if (std::string_view(line).substr(begin, end - begin) != "s SATISFIABLE")
        return fail("expected a single 's SATISFIABLE' line (E2)");
      seen_s = true;
      continue;
    }
    std::string_view body(line.data() + begin, line.size() - begin);
    if (body.front() == 'v') {
      if (body.size() > 1 && !is_space(static_cast<unsigned char>(body[1])))
        return fail("malformed 'v' line (E2)");
      body.remove_prefix(1);
    } else if (!(body.front() >= '0' && body.front() <= '9') &&
               body.front() != '+' && body.front() != '-') {
      return fail("unexpected line in model file (E2)");
    }
    std::size_t pos = 0;
    while (pos < body.size()) {
      while (pos < body.size() &&
             is_space(static_cast<unsigned char>(body[pos])))
        ++pos;
      if (pos == body.size()) break;
      if (terminated)
        return fail("tokens after terminator 0 (E5)");
      std::size_t end = pos;
      while (end < body.size() &&
             !is_space(static_cast<unsigned char>(body[end])))
        ++end;
      const std::string_view token = body.substr(pos, end - pos);
      pos = end;
      bool negative = false;
      std::size_t digit = 0;
      if (token.front() == '+' || token.front() == '-') {
        negative = token.front() == '-';
        digit = 1;
      }
      if (digit == token.size())
        return fail("non-integer token '" + std::string(token) + "' (E2)");
      long long magnitude = 0;
      bool bad_token = false;
      for (; digit < token.size(); ++digit) {
        const char ch = token[digit];
        if (ch < '0' || ch > '9') {
          bad_token = true;
          break;
        }
        magnitude = magnitude * 10 + (ch - '0');
        if (magnitude > std::numeric_limits<int>::max()) {
          bad_token = true;
          break;
        }
      }
      if (bad_token)
        return fail("non-integer or out-of-range token '" + std::string(token) +
                    "' (E2)");
      if (magnitude == 0) {
        if (token != "0")  // rejects -0 / +0 / 00 style signed zeros
          return fail("non-integer or out-of-range token '" + std::string(token) +
                      "' (E2)");
        terminated = true;
        continue;
      }
      seen_data = true;
      const int variable = static_cast<int>(magnitude);
      if (variable > kMaxDenseVariable)
        return fail("variable " + std::to_string(variable) +
                    " out of range (E2)");
      if (static_cast<std::size_t>(variable) > phases.size())
        phases.resize(static_cast<std::size_t>(variable), 0);
      const std::size_t index = static_cast<std::size_t>(variable - 1);
      if (phases[index] != 0)
        return fail("duplicate variable " + std::to_string(variable) + " (E3)");
      phases[index] = negative ? -1 : 1;
    }
  }
  if (input.bad())
    return fail("cannot read file (E1)");
  if (!terminated)
    return fail("missing terminator 0 (E5)");
  if (phases.empty())
    return fail("empty model (E6)");
  for (std::size_t i = 0; i < phases.size(); ++i)
    if (phases[i] == 0)
      return fail("missing variable " + std::to_string(i + 1) + " (E4)");
  return true;
}

class ProgressReporter {
 public:
  ProgressReporter(std::chrono::steady_clock::time_point started, double time_limit,
                   bool no_color)
      : started_(started), time_limit_(time_limit), no_color_(no_color),
        last_publish_(started) {}

  void allow_deadline_extension() {
    std::lock_guard<std::mutex> lock(mutex_);
    deadline_extension_allowed_ = true;
  }

  void publish(const synsat::Stats& stats) {
    // Each callback reads its solver's Stats on that solver's own search
    // thread. The reporter mutex serializes formatting/state, and the shared
    // stderr mutex serializes output across portfolio/cube workers. This is
    // race-freedom by construction; this Windows/MSVC build was not TSan-tested.
    std::lock_guard<std::mutex> state_lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - started_).count();
    if ((!published_ && elapsed < 1.0) ||
        (published_ && now - last_publish_ < std::chrono::seconds(5)))
      return;
    const double since_last =
        std::chrono::duration<double>(now - last_publish_).count();

    std::ostringstream line;
    line << std::fixed << std::setprecision(1) << "c progress ";
    if (time_limit_ > 0) {
      const double consumed = std::clamp(elapsed / time_limit_, 0.0, 1.0);
      const int percent = static_cast<int>(consumed * 100.0);
      constexpr int bar_width = 20;
      const int filled = percent * bar_width / 100;
      line << "budget_consumed=" << percent << "% budget_bar=";
      if (!no_color_) line << '[';
      for (int i = 0; i < bar_width; ++i) line << (i < filled ? '#' : '-');
      if (!no_color_) line << ']';
      line << " elapsed=" << elapsed << "s limit=" << time_limit_ << 's';
      if (elapsed > time_limit_ && deadline_extension_allowed_ &&
          !extended_noted_) {
        line << " extended note=deadline_extended";
        extended_noted_ = true;
      }
    } else {
      line << "elapsed=" << elapsed << 's';
    }
    line << " conflicts=" << stats.conflicts
         << " decisions=" << stats.decisions
         << " restarts=" << stats.restarts
         << " learnt=" << stats.learned
         << " since_last_publish=" << since_last << 's';

    std::string text = line.str();
    text.push_back('\n');
    synsat::write_stderr_synchronized(text);
    last_publish_ = now;
    published_ = true;
  }

 private:
  std::chrono::steady_clock::time_point started_;
  double time_limit_ = 0;
  bool no_color_ = false;
  std::mutex mutex_;
  std::chrono::steady_clock::time_point last_publish_;
  bool published_ = false;
  bool deadline_extension_allowed_ = false;
  bool extended_noted_ = false;
};

// analyze_xor_gauss (OR-pair XOR detection + GF(2) elimination) is declared
// in xor_gauss.hpp and shared with competitive_search.cpp.

// --kissat-wrapper slice budgets from the environment (operator input,
// read once when the wrapper is selected; wrapper-off runs never consult
// these names). A set value must be a finite nonnegative number of
// seconds (0 disables that slice); anything else is a usage error.
double parse_kwrap_slice_env(const char* name, double fallback) {
  const std::string raw = environment_string(name);
  if (raw.empty()) return fallback;
  char* end = nullptr;
  const double value = std::strtod(raw.c_str(), &end);
  if (end == raw.c_str() || *end != '\0' || !std::isfinite(value) || value < 0)
    throw std::invalid_argument(std::string(name) +
                                " requires a nonnegative number of seconds");
  return value;
}

// SYNSAT_KWRAP_GF2_PROOF (default on): slice-A proof-by-default kill switch.
// "0" restores the Wave-92 behaviour bit-for-bit in the same binary (a GF(2)
// refutation with no proof requested is accepted unverified at once, no
// builder run); "1"/unset keeps the new behaviour (builders run inside the
// remaining GF(2) slice budget and only a self-checked proof is accepted
// from slice A, otherwise fall through). Like the slice budgets it is only
// consulted when the wrapper is selected; anything else is a usage error.
bool parse_kwrap_gf2_proof_env() {
  const std::string raw = environment_string("SYNSAT_KWRAP_GF2_PROOF");
  if (raw.empty() || raw == "1") return true;
  if (raw == "0") return false;
  throw std::invalid_argument("SYNSAT_KWRAP_GF2_PROOF requires 0 or 1");
}

// SYNSAT_KISSAT_SEED for the kissat-seed-lane (default 1, distinct
// from kissat's own default seed 0): the seed the seeded subprocess
// lane runs with. Empty/unset is 1. A set value must be a decimal
// integer in kissat's documented range [0, 2147483647] with no
// trailing characters; anything else returns nullopt, which the
// wiring treats as "seed lane disabled (invalid ...)" -- a bad
// experiment knob must never abort a race the other lanes could
// still solve, and must never silently run with a different seed
// than the operator asked for.
std::optional<std::int64_t> parse_kissat_seed_env(const std::string& raw) {
  if (raw.empty()) return std::int64_t{1};
  try {
    std::size_t consumed = 0;
    const long long value = std::stoll(raw, &consumed);
    if (consumed != raw.size() || value < 0 || value > 2147483647LL)
      return std::nullopt;
    return static_cast<std::int64_t>(value);
  } catch (...) {
    return std::nullopt;
  }
}

// Strict parser for captured stock-kissat `-q` stdout, mirroring
// parse_kissat_output in competitive_search.cpp (which is file-local
// there): exactly one `s SATISFIABLE|UNSATISFIABLE|UNKNOWN` verdict, and
// for SAT a complete model over 1..variables terminated by a 0 literal
// (no duplicates/conflicts/gaps, no model on a non-SAT verdict, no
// trailing tokens). The model is returned dense (index var-1 holds the
// signed literal); the caller still verifies it against the original
// clauses before trusting a SAT verdict.
bool parse_kissat_wrapper_output(const std::string& output, int variables,
                                 synsat::Result& status,
                                 std::vector<int>& model) {
  status = synsat::Result::Unknown;
  model.clear();
  bool have_verdict = false;
  bool model_started = false;
  bool model_done = false;
  std::vector<int> parsed_model;
  const auto parse_literal = [](const std::string& token, int& literal) {
    try {
      std::size_t consumed = 0;
      const long long value = std::stoll(token, &consumed);
      if (consumed != token.size() || value < std::numeric_limits<int>::min() ||
          value > std::numeric_limits<int>::max())
        return false;
      literal = static_cast<int>(value);
      return true;
    } catch (...) {
      return false;
    }
  };
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    std::istringstream tokens(line);
    std::string tag;
    if (!(tokens >> tag)) continue;
    if (tag == "c") continue;
    if (tag == "s") {
      if (have_verdict) return false;
      have_verdict = true;
      std::string verdict;
      if (!(tokens >> verdict)) return false;
      if (verdict == "SATISFIABLE") status = synsat::Result::Sat;
      else if (verdict == "UNSATISFIABLE") status = synsat::Result::Unsat;
      else if (verdict == "UNKNOWN") status = synsat::Result::Unknown;
      else return false;
      std::string extra;
      if (tokens >> extra) return false;
      continue;
    }
    if (tag == "v") {
      if (model_done) return false;
      model_started = true;
      std::string token;
      while (tokens >> token) {
        int literal = 0;
        if (!parse_literal(token, literal)) return false;
        if (literal == 0) {
          model_done = true;
          std::string trailing;
          if (tokens >> trailing) return false;
          break;
        }
        const long long var =
            literal < 0 ? -static_cast<long long>(literal) : literal;
        if (var < 1 || var > variables) return false;
        if (parsed_model.empty())
          parsed_model.assign(static_cast<std::size_t>(variables), 0);
        int& slot = parsed_model[static_cast<std::size_t>(var - 1)];
        if (slot != 0 && slot != literal) return false;
        slot = literal;
      }
      continue;
    }
    return false;
  }
  if (!have_verdict) return false;
  if (status == synsat::Result::Sat) {
    if (!model_started || !model_done) return false;
    if (parsed_model.size() != static_cast<std::size_t>(variables)) return false;
    if (std::any_of(parsed_model.begin(), parsed_model.end(),
                    [](int lit) { return lit == 0; }))
      return false;
    model = std::move(parsed_model);
  } else if (model_started) {
    return false;
  }
  return true;
}

// Dense-model check for the wrapper's kissat SAT verdict: model[var-1]
// holds the signed literal for var; every clause must contain its
// literal. An empty clause is never satisfied.
bool kwrap_model_satisfies(const synsat::CnfFormula& cnf,
                           const std::vector<int>& model) {
  for (const auto& clause : cnf) {
    bool hit = false;
    for (const int literal : clause) {
      const int variable = literal < 0 ? -literal : literal;
      if (variable >= 1 &&
          static_cast<std::size_t>(variable) <= model.size() &&
          model[static_cast<std::size_t>(variable - 1)] == literal) {
        hit = true;
        break;
      }
    }
    if (!hit) return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// --diagnose router fingerprint: a verbatim replica of the file-local
// RouterFingerprint / eval_router_tier / compute_router_fingerprint in
// cdcl/competitive_search.cpp (Wave 41+), renamed Diag*, minus the
// wall-clock `seconds` field (diagnose output is deterministic).
// Same caps: 4M pair emissions, GF(2) 30000 equations / 30000 variables /
// 50M work. competitive_search.cpp is NOT callable without a race, so
// the replica is labelled method=router_fingerprint_replicated.
// ---------------------------------------------------------------------------
struct DiagRouterFingerprint {
  std::uint64_t vars = 0;
  std::uint64_t clauses = 0;
  std::uint64_t lits = 0;
  double avglen = 0;
  double fracbin = 0;
  std::uint64_t xor2 = 0;
  std::uint64_t xor3 = 0;
  std::uint64_t occmax = 0;
  std::uint64_t occmed = 0;
  std::uint64_t dom_len = 0;
  double dom_frac = 0;
  std::uint64_t pairmax = 0;
  bool paircapped = false;
  bool small = false;
  bool gf2_inconsistent = false;
  // H1: true when the census GF(2) elimination bailed on its work cap or
  // deadline/cancel poll; gf2_inconsistent is then "unavailable" (false),
  // exactly like the >30000-equation/variable prototype skips.
  bool gf2_capped = false;
};

struct DiagRouterTier {
  const char* rule;
  const char* tier;
  const char* reason;
};

// Tier rules in prototype order. `prim_inconsistent` is the census GF(2)
// result OR the xor-gauss detector's prim inconsistency (byproduct); a
// proof request forces ABSTAIN before any rule is consulted.
DiagRouterTier diag_eval_router_tier(const DiagRouterFingerprint& f, bool prim_inconsistent,
                            bool proof_requested) {
  if (proof_requested) return {"R-PLAIN", "ABSTAIN", "proof_request"};
  if (prim_inconsistent) return {"R-XOR-REFUTE", "COMMIT", "gf2_inconsistent_census"};
  if (f.clauses >= 2'000'000 ||
      (f.avglen >= 2.9 && f.fracbin >= 0.98 && f.occmed >= 500))
    return {"R-EASY-DECLINE", "SLICE", "easy_class"};
  if (f.clauses != 0 && 4.0 * static_cast<double>(f.xor3) / static_cast<double>(f.clauses) >= 0.20 &&
      f.lits > 250'000)
    return {"R-XOR-DENSE", "LOG", "xor3_dense_logonly"};
  const std::uint64_t med = std::max<std::uint64_t>(1, f.occmed);
  if (f.dom_frac >= 0.90 && f.dom_len >= 4 && f.dom_len <= 8 && f.occmed >= 100 &&
      static_cast<double>(f.occmax) <= 1.05 * static_cast<double>(med) && f.fracbin < 0.05)
    return {"R-FEATURE", "SLICE", "dominant_len_proxy"};
  if (f.small && f.fracbin >= 0.90 &&
      static_cast<double>(f.occmax) <= 1.5 * static_cast<double>(med) && f.vars <= 2000)
    return {"R-SYM", "SLICE", "php_amo_shape"};
  if (f.fracbin >= 0.90 && f.vars >= 1000)
    return {"R-BINFACT", "SLICE", "binary_dense_proxy"};
  if (!f.paircapped && f.pairmax >= 1000 && f.avglen >= 10)
    return {"R-PAIRHUB", "LOG", "pair_hub_logonly"};
  return {"R-PLAIN", "ABSTAIN", "no_rule"};
}

DiagRouterFingerprint diag_compute_router_fingerprint(
    const synsat::CnfFormula& cnf, int variables,
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::time_point::max(),
    const std::atomic<bool>* cancel = nullptr) {
  const auto started = std::chrono::steady_clock::now();
  DiagRouterFingerprint f;
  f.vars = static_cast<std::uint64_t>(variables);
  f.clauses = cnf.size();
  std::unordered_map<int, std::uint64_t> occ;
  std::unordered_map<std::size_t, std::uint64_t> lenhist;
  std::unordered_map<std::uint64_t, std::uint64_t> pairs;
  std::uint64_t emissions = 0;
  constexpr std::uint64_t kPairEmissionCap = 4'000'000;
  struct CensusEntry {
    int v[3];
    std::uint8_t mask;
    std::uint8_t k;
  };
  std::vector<CensusEntry> census;
  const auto add_pair = [&](int a, int b) {
    if (a == b || f.paircapped) return;
    if (++emissions > kPairEmissionCap) {
      f.paircapped = true;
      return;
    }
    const std::uint64_t key =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) |
        static_cast<std::uint32_t>(b);
    const std::uint64_t count = ++pairs[key];
    if (count > f.pairmax) f.pairmax = count;
  };
  std::vector<int> distinct;
  for (const auto& clause : cnf) {
    const std::size_t len = clause.size();
    f.lits += len;
    ++lenhist[len];
    if (len == 2) ++f.fracbin;  // temporarily counts binary clauses
    for (int lit : clause) ++occ[lit < 0 ? -lit : lit];
    // Pair co-occurrence.
    if (len >= 2 && !f.paircapped) {
      if (len == 2) {
        int a = clause[0] < 0 ? -clause[0] : clause[0];
        int b = clause[1] < 0 ? -clause[1] : clause[1];
        if (a > b) std::swap(a, b);
        add_pair(a, b);
      } else if (len == 3) {
        int a[3];
        for (int i = 0; i < 3; ++i) a[i] = clause[i] < 0 ? -clause[i] : clause[i];
        for (int i = 0; i < 2; ++i)
          for (int j = i + 1; j < 3; ++j) {
            int x = a[i], y = a[j];
            if (x > y) std::swap(x, y);
            add_pair(x, y);
          }
      } else {
        distinct.clear();
        distinct.reserve(len);
        for (int lit : clause) distinct.push_back(lit < 0 ? -lit : lit);
        std::sort(distinct.begin(), distinct.end());
        distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
        if (len <= 12) {
          for (std::size_t i = 0; i + 1 < distinct.size() && !f.paircapped; ++i)
            for (std::size_t j = i + 1; j < distinct.size() && !f.paircapped; ++j)
              add_pair(distinct[i], distinct[j]);
        } else {
          for (std::size_t i = 0; i + 1 < distinct.size() && !f.paircapped; ++i)
            add_pair(distinct[i], distinct[i + 1]);
        }
      }
    }
    // XOR census (length 2/3, distinct variables only).
    if (len == 2 || len == 3) {
      std::array<std::pair<int, int>, 3> items{};  // (|var|, bit: lit > 0)
      bool duplicate = false;
      for (std::size_t i = 0; i < len; ++i) {
        const int lit = clause[i];
        items[i] = {lit < 0 ? -lit : lit, lit > 0 ? 1 : 0};
        for (std::size_t j = 0; j < i; ++j)
          if (items[j].first == items[i].first) duplicate = true;
      }
      if (!duplicate) {
        std::sort(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(len));
        CensusEntry entry{};
        entry.k = static_cast<std::uint8_t>(len);
        entry.mask = 0;
        for (std::size_t i = 0; i < len; ++i) {
          entry.v[i] = items[i].first;
          if (items[i].second) entry.mask = static_cast<std::uint8_t>(entry.mask | (1u << i));
        }
        census.push_back(entry);
      }
    }
  }
  f.fracbin = f.clauses != 0 ? static_cast<double>(f.fracbin) / static_cast<double>(f.clauses) : 0;
  f.avglen = f.clauses != 0 ? static_cast<double>(f.lits) / static_cast<double>(f.clauses) : 0;
  f.small = variables <= 250000 && f.lits <= 250000;
  // Dominant clause length (ties -> smallest length).
  std::uint64_t dom_count = 0;
  for (const auto& [len, count] : lenhist) {
    if (count > dom_count || (count == dom_count && len < f.dom_len)) {
      dom_count = count;
      f.dom_len = len;
    }
  }
  f.dom_frac = f.clauses != 0 ? static_cast<double>(dom_count) / static_cast<double>(f.clauses) : 0;
  // Occurrence max/median over occurring variables.
  if (!occ.empty()) {
    std::vector<std::uint64_t> values;
    values.reserve(occ.size());
    for (const auto& [var, count] : occ) {
      (void)var;
      values.push_back(count);
      if (count > f.occmax) f.occmax = count;
    }
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    f.occmed = n % 2 != 0 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
  }
  // Census groups -> XOR equations.
  struct Equation {
    std::array<int, 3> vars;
    std::uint8_t k;
    int rhs;
  };
  std::vector<Equation> equations;
  if (!census.empty()) {
    std::sort(census.begin(), census.end(), [](const CensusEntry& a, const CensusEntry& b) {
      if (a.k != b.k) return a.k < b.k;
      for (int i = 0; i < a.k; ++i)
        if (a.v[i] != b.v[i]) return a.v[i] < b.v[i];
      return a.mask < b.mask;
    });
    census.erase(std::unique(census.begin(), census.end(),
                             [](const CensusEntry& a, const CensusEntry& b) {
                               if (a.k != b.k || a.mask != b.mask) return false;
                               for (int i = 0; i < a.k; ++i)
                                 if (a.v[i] != b.v[i]) return false;
                               return true;
                             }),
                 census.end());
    for (std::size_t i = 0; i < census.size();) {
      std::size_t j = i + 1;
      while (j < census.size()) {
        const auto& a = census[i];
        const auto& b = census[j];
        bool same = a.k == b.k;
        for (int t = 0; same && t < a.k; ++t) same = a.v[t] == b.v[t];
        if (!same) break;
        ++j;
      }
      const CensusEntry& group = census[i];
      const std::size_t need = std::size_t{1} << (group.k - 1);
      if (j - i == need) {
        int parity = -1;
        bool constant = true;
        for (std::size_t t = i; t < j; ++t) {
          int p = 0;
          for (int bit = 0; bit < group.k; ++bit)
            p ^= 1 - ((census[t].mask >> bit) & 1);
          if (parity < 0) parity = p;
          else if (p != parity) constant = false;
        }
        if (constant) {
          Equation eq{};
          eq.k = group.k;
          eq.rhs = 1 ^ parity;
          for (int t = 0; t < group.k; ++t) eq.vars[static_cast<std::size_t>(t)] = group.v[t];
          equations.push_back(eq);
          if (group.k == 2) ++f.xor2;
          else ++f.xor3;
        }
      }
      i = j;
    }
  }
  // Sparse GF(2) elimination over the census equations (prototype caps).
  if (!equations.empty() && equations.size() <= 30000) {
    std::vector<int> all_vars;
    all_vars.reserve(equations.size() * 2);
    for (const auto& eq : equations)
      for (int t = 0; t < eq.k; ++t) all_vars.push_back(eq.vars[static_cast<std::size_t>(t)]);
    std::sort(all_vars.begin(), all_vars.end());
    all_vars.erase(std::unique(all_vars.begin(), all_vars.end()), all_vars.end());
    if (all_vars.size() <= 30000) {
      std::unordered_map<int, std::pair<std::vector<int>, int>> pivots;
      const auto symdiff = [](const std::vector<int>& a, const std::vector<int>& b) {
        std::vector<int> out;
        out.reserve(a.size() + b.size());
        std::size_t i = 0, j = 0;
        while (i < a.size() && j < b.size()) {
          if (a[i] < b[j]) out.push_back(a[i++]);
          else if (b[j] < a[i]) out.push_back(b[j++]);
          else { ++i; ++j; }
        }
        while (i < a.size()) out.push_back(a[i++]);
        while (j < b.size()) out.push_back(b[j++]);
        return out;
      };
      // H1 work/deadline cap: the 30000-equation/variable gate bounds size,
      // not work -- symdiff fill-in is worst-case cubic. Charge every
      // symdiff's literal moves (a.size()+b.size(), charged BEFORE running
      // it, so overshoot is at most one symdiff) against a hard work cap,
      // and poll the caller's deadline/cancel token every ~8192 charged
      // moves. Bail = fingerprint reports GF(2) unavailable
      // (gf2_inconsistent stays false, gf2_capped set), the same fail-open
      // path as the size gates above. The router is shadow observability
      // only (no lane/verdict selection reads gf2_inconsistent except the
      // logged tier label), so a bail degrades fingerprint quality at
      // worst; it can never flip a routing verdict to a wrong answer.
      constexpr std::uint64_t kGf2MaxWork = 50'000'000;
      constexpr std::uint64_t kGf2PollWork = 8192;
      std::uint64_t gf2_work = 0;
      std::uint64_t gf2_since_poll = 0;
      bool gf2_capped = false;
      const auto gf2_expired = [&] {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
          return true;
        return deadline != std::chrono::steady_clock::time_point::max() &&
               std::chrono::steady_clock::now() >= deadline;
      };
      for (const auto& eq : equations) {
        if (gf2_capped) break;
        std::vector<int> cur(eq.vars.begin(), eq.vars.begin() + eq.k);
        int rhs = eq.rhs;
        while (!cur.empty()) {
          const int pivot_var = cur.back();
          const auto it = pivots.find(pivot_var);
          if (it == pivots.end()) {
            pivots.emplace(pivot_var, std::make_pair(std::move(cur), rhs));
            break;
          }
          const std::uint64_t step =
              static_cast<std::uint64_t>(cur.size() + it->second.first.size());
          gf2_work += step;
          gf2_since_poll += step;
          bool over = gf2_work > kGf2MaxWork;
          if (!over && gf2_since_poll >= kGf2PollWork) {
            gf2_since_poll = 0;
            over = gf2_expired();
          }
          if (over) {
            gf2_capped = true;
            break;
          }
          cur = symdiff(cur, it->second.first);
          rhs ^= it->second.second;
        }
        if (gf2_capped) break;
        if (cur.empty() && rhs != 0) {
          f.gf2_inconsistent = true;
          break;
        }
      }
      f.gf2_capped = gf2_capped;
    }
  }
  (void)started;  // diagnose: wall-clock field dropped (deterministic output)
  return f;
}

// ---------------------------------------------------------------------------
// --diagnose AMO scout: Farkas detector internals (Bron-Kerbosch cliques)
// are file-local in certificates/farkas.cpp and expose only the partition
// outcome, so the AMO group count here is a capped greedy clique cover on
// the binary-clause graph (edge li-lj iff clause (-li v -lj) is present),
// seeded from the smallest unused literal in ascending order. Labelled
// method=greedy_binary_clique_cover; a scout count only, never a verdict.
// Caps (deterministic, clause order): 4M binary clauses scanned, 1M
// distinct literals, 20M adjacency pair checks; exceeding a cap stops the
// scout (groups counted so far stand) and reports capped=1 + abstain code.
// ---------------------------------------------------------------------------
struct DiagAmoScout {
  std::uint64_t groups_ge3 = 0;  // greedy cliques of size >= 3 (nontrivial AMO groups)
  std::uint64_t groups_ge2 = 0;  // greedy cliques of size >= 2
  std::uint64_t max_size = 0;
  std::uint64_t literals = 0;  // distinct literals incident to a binary clause
  std::uint64_t edges = 0;     // deduplicated undirected binary-graph edges
  bool capped = false;
  std::string abstain = "none";
};

DiagAmoScout diag_amo_scout(const synsat::CnfFormula& cnf) {
  constexpr std::uint64_t kMaxBinaryClauses = 4000000;
  constexpr std::uint64_t kMaxLiterals = 1000000;
  constexpr std::uint64_t kMaxWork = 20000000;
  DiagAmoScout scout;
  std::unordered_map<int, std::vector<int>> adj;
  adj.reserve(1024);
  std::uint64_t binary_seen = 0;
  bool stop = false;
  for (const auto& clause : cnf) {
    if (clause.size() != 2) continue;
    if (++binary_seen > kMaxBinaryClauses) {
      scout.capped = true;
      scout.abstain = "cap_binary_clauses";
      stop = true;
      break;
    }
    const int a = -clause[0], b = -clause[1];
    if (a == b) continue;
    adj[a].push_back(b);
    adj[b].push_back(a);
    if (adj.size() > kMaxLiterals) {
      scout.capped = true;
      scout.abstain = "cap_literals";
      stop = true;
      break;
    }
  }
  std::vector<int> literals;
  literals.reserve(adj.size());
  for (auto& [lit, nbrs] : adj) {
    std::sort(nbrs.begin(), nbrs.end());
    nbrs.erase(std::unique(nbrs.begin(), nbrs.end()), nbrs.end());
    scout.edges += nbrs.size();
    literals.push_back(lit);
  }
  scout.edges /= 2;
  scout.literals = adj.size();
  std::sort(literals.begin(), literals.end());
  std::unordered_set<int> used;
  used.reserve(literals.size() * 2 + 1);
  std::uint64_t work = 0;
  for (const int seed : literals) {
    if (stop || used.count(seed)) continue;
    std::vector<int> clique{seed};
    bool over_work = false;
    for (const int cand : adj[seed]) {
      if (used.count(cand)) continue;
      bool connected = true;
      for (const int member : clique) {
        if (++work > kMaxWork) {
          over_work = true;
          break;
        }
        const auto& nbrs = adj[member];
        if (!std::binary_search(nbrs.begin(), nbrs.end(), cand)) {
          connected = false;
          break;
        }
      }
      if (over_work) break;
      if (connected) clique.push_back(cand);
    }
    if (over_work) {
      scout.capped = true;
      scout.abstain = "cap_work";
      break;
    }
    for (const int member : clique) used.insert(member);
    if (clique.size() >= 2) ++scout.groups_ge2;
    if (clique.size() >= 3) ++scout.groups_ge3;
    if (clique.size() > scout.max_size) scout.max_size = clique.size();
  }
  return scout;
}

// --diagnose: load the input (every existing format via open_cnf, gzip
// included; stdin when no positional path is given), run NO solving, and
// print a deterministic scout report to stdout, exiting 0. Fields:
//   enc_*    clause-length histogram, same buckets as the Wave-132
//            stats-json emission inline below (that computation streams
//            input_path at emission time and cannot serve stdin, so the
//            same buckets are recomputed over the materialized clauses;
//            enc_vars is the declared header count, and a length-0 clause
//            counts toward enc_clauses/enc_lits but no length bucket).
//   fp_*/router_strategy  router fingerprint replicated above (the
//            competitive_search.cpp original needs a race context); the
//            tier's prim_inconsistent is census-GF(2) OR the xor scout's
//            prim_inconsistent, mirroring attach_router.
//   amo_scout  greedy binary-clique cover count (see diag_amo_scout).
//   xor_scout  synsat::analyze_xor_gauss read-only (its internal 2M-visit
//            budgets cap it; no proof builders run).
//   farkas_scout  synsat::detect_partition_farkas read-only with the
//            default FarkasLimits caps; detector outcome only -- a
//            "refuted_candidate" here is NOT a verdict claim (no checker
//            run, no formula-id binding in diagnose mode).
//   symmetry is not probed (see the symmetry line below).
// --stats-json is ignored in this mode (the report is printed to stdout
// only; nothing is emitted to stderr as JSON). Solving flags are likewise
// ignored: diagnose exits before any of them take effect.
int run_diagnose(const std::string& input_path, bool stats_json_requested) {
  synsat::CnfInputStream file;
  std::istream* input = &std::cin;
  if (!input_path.empty()) {
    std::string error;
    if (!synsat::open_cnf(input_path.c_str(), file, error)) {
      std::cerr << error << '\n';
      return 2;
    }
    input = &file;
  }
  synsat::CnfFormula cnf;
  int variables = 0;
  const bool parsed = read_dimacs(
      *input, variables, [](int) {},
      [&](const auto& clause) { cnf.push_back(clause); });
  if (!parsed) {
    std::cerr << "c diagnose: cannot parse DIMACS input "
              << (input_path.empty() ? "from stdin" : input_path) << '\n';
    return 2;
  }

  std::uint64_t enc_clauses = 0, enc_lits = 0, enc_len1 = 0, enc_len2 = 0,
                enc_len3 = 0, enc_len4_7 = 0, enc_len8plus = 0, enc_maxlen = 0;
  for (const auto& clause : cnf) {
    const std::size_t len = clause.size();
    ++enc_clauses;
    enc_lits += len;
    if (len == 1) ++enc_len1;
    else if (len == 2) ++enc_len2;
    else if (len == 3) ++enc_len3;
    else if (len >= 4 && len <= 7) ++enc_len4_7;
    else if (len >= 8) ++enc_len8plus;
    if (len > enc_maxlen) enc_maxlen = len;
  }
  const double enc_frac_binary =
      enc_clauses > 0 ? static_cast<double>(enc_len2) /
                            static_cast<double>(enc_clauses)
                      : 0.0;

  const DiagRouterFingerprint fp = diag_compute_router_fingerprint(cnf, variables);
  const synsat::XorGaussResult xg = synsat::analyze_xor_gauss(cnf);
  const synsat::FarkasDetection fk = synsat::detect_partition_farkas(cnf);
  const DiagAmoScout amo = diag_amo_scout(cnf);
  const bool prim_inc = fp.gf2_inconsistent || xg.prim_inconsistent;
  const DiagRouterTier tier = diag_eval_router_tier(fp, prim_inc, false);

  const auto fmt6 = [](double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(6) << value;
    return out.str();
  };
  const auto bit = [](bool value) { return value ? 1 : 0; };
  const auto token = [](std::string text) {
    for (char& ch : text)
      if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') ch = '_';
    return text;
  };
  std::string input_display = "stdin";
  if (!input_path.empty())
    input_display = input_path.find(' ') == std::string::npos
                        ? input_path
                        : "\"" + json_escape(input_path) + "\"";

  std::cout << "c diagnose input=" << input_display
            << " stats_json=" << (stats_json_requested ? "ignored" : "absent")
            << " solving=none verdict=none\n";
  std::cout << "c diagnose enc_vars=" << variables
            << " enc_clauses=" << enc_clauses << " enc_lits=" << enc_lits
            << " enc_len1=" << enc_len1 << " enc_len2=" << enc_len2
            << " enc_len3=" << enc_len3 << " enc_len4_7=" << enc_len4_7
            << " enc_len8plus=" << enc_len8plus
            << " enc_maxlen=" << enc_maxlen
            << " enc_frac_binary=" << fmt6(enc_frac_binary) << '\n';
  std::cout << "c diagnose fp_vars=" << fp.vars
            << " fp_clauses=" << fp.clauses << " fp_lits=" << fp.lits
            << " fp_avglen=" << fmt6(fp.avglen)
            << " fp_fracbin=" << fmt6(fp.fracbin) << " fp_xor2=" << fp.xor2
            << " fp_xor3=" << fp.xor3 << " fp_occmax=" << fp.occmax
            << " fp_occmed=" << fp.occmed << " fp_dom_len=" << fp.dom_len
            << " fp_dom_frac=" << fmt6(fp.dom_frac)
            << " fp_pairmax=" << fp.pairmax
            << " fp_paircapped=" << bit(fp.paircapped)
            << " fp_small=" << bit(fp.small)
            << " fp_gf2_inconsistent=" << bit(fp.gf2_inconsistent)
            << " fp_gf2_capped=" << bit(fp.gf2_capped)
            << " method=router_fingerprint_replicated\n";
  std::cout << "c diagnose router_strategy rule=" << tier.rule
            << " tier=" << tier.tier << " reason=" << tier.reason
            << " prim_inconsistent=" << bit(prim_inc)
            << " prim_source=census_or_xor_scout proof_requested=0\n";
  std::cout << "c diagnose suggested: synsat --competitive <input> "
               "(see README: Choosing a mode)\n";
  std::cout << "c diagnose amo_scout method=greedy_binary_clique_cover"
            << " groups_ge3=" << amo.groups_ge3
            << " groups_ge2=" << amo.groups_ge2
            << " max_size=" << amo.max_size
            << " literals=" << amo.literals << " edges=" << amo.edges
            << " capped=" << bit(amo.capped)
            << " abstain=" << amo.abstain << " label=scout_no_verdict\n";
  std::cout << "c diagnose xor_scout prim_blocks=" << xg.prim_blocks
            << " prim_vars=" << xg.prim_vars
            << " prim_rank=" << xg.prim_rank
            << " prim_inconsistent=" << bit(xg.prim_inconsistent)
            << " super_blocks=" << xg.blocks
            << " super_vars=" << xg.super_vars << " super_rank=" << xg.rank
            << " inconsistent=" << bit(xg.inconsistent)
            << " abstain_cap_visits_prim=" << xg.ge_abstain_cap_visits_prim
            << " abstain_cap_visits_win=" << xg.ge_abstain_cap_visits_win
            << " abstain_matrix_cap=" << xg.ge_abstain_matrix_cap
            << " label=detector_only_no_verdict\n";
  std::cout << "c diagnose farkas_scout outcome="
            << (fk.kind == synsat::FarkasDetectionKind::kRefuted
                    ? "refuted_candidate"
                    : "abstain")
            << " reason=" << token(fk.reason.empty() ? "-" : fk.reason)
            << " primary_groups=" << fk.primary_groups
            << " primary_literals=" << fk.primary_literals
            << " alo_groups=" << fk.alo_groups.size()
            << " amo_groups=" << fk.amo_groups.size()
            << " rhs_diff=" << fk.rhs_diff
            << " bk_truncated=" << bit(fk.bk_truncated)
            << " label=scout_detector_only_no_verdict_claim\n";
  std::cout << "c diagnose symmetry: not probed (use --competitive satsuma lane)\n";
  std::cout << "c diagnose end exit=0\n";
  return 0;
}

}

int main(int argc, char** argv) try {
  // Default CaDiCaL-schedule reduction (25*sqrt(conflicts) interval, ~75%
  // deletion): measured 23.9s -> 6.3s on mrpp vs the old Lbd geometric schedule.
  synsat::ReducePolicy policy = synsat::ReducePolicy::Cadical;
  synsat::RestartPolicy restart = synsat::RestartPolicy::Geometric;
  synsat::InitialPolarity initial_polarity = synsat::InitialPolarity::Positive;  // --initial-polarity
  std::string initial_phases_path;  // --initial-phases FILE (empty: flag absent)
  std::vector<std::int8_t> initial_phases;  // parsed model phases; empty = flag absent
  bool vmtf = false, bump_reasons = false;
  std::string input_path;
  std::string proof_path;
  std::string lrup_path;
  bool print_stats = false;
  bool print_stats_json = false;  // --stats-json (also --stats=json): implies --stats
  bool phase_timing = false;  // --phase-timing: per-phase ns timers (default off)
  int progress_override = -1;    // --progress / --no-progress; last occurrence wins
  bool print_config = false;      // --print-config: dump effective config, exit 0
  bool diagnose = false;           // --diagnose: scout report, exit 0 without solving
  bool certified = false;         // --certified: emitted verdict must be proof-backed (default off)
  bool require_proof = false;     // --require-proof: alias spelling of --certified (reporting only)
  bool no_model = false;          // --no-model: suppress v-lines on SAT
  bool check_proof = false;       // --check-proof CNF PROOF mode
  std::string check_proof_path;   // proof file in --check-proof mode
  std::string dump_transformed_cnf_path;  // --dump-transformed-cnf FILE
  bool dump_transformed_cnf_written = false;
  int competitive_threads_arg = 0;  // --competitive-threads N (0: auto)
  double binary_factor_gate_arg = 5;  // --binary-factor-gate PCT (0: off; CLI default 5, promoted after GATEPASS GO)
  bool router_shadow_flag = false;  // --router-shadow (fingerprint tier label only)
  std::string strategy_arg;         // --strategy NAME (empty: unset)
  bool mode_switching = true;  // CLI default only (library default stays off); --no-modes turns it off
  // Focused mode keeps VSIDS by default: the VMTF focused variant churns
  // without progress on some SAT instances (simon-r22-1: >30s UNKNOWN vs
  // 0.08s with VSIDS-focused; kissat solves it in 0.017s). --modes-vmtf
  // restores the VMTF focused variant (faster on mrpp: 6.3s vs 9.2s).
  bool mode_focused_vmtf = false;  // --modes-vmtf: focused mode uses VMTF
  bool mode_stable_only = false;   // --modes-stable: stable mode only
  bool rephase_kissat = false;     // --rephase-kissat: Kissat B,W,I,B,W,O rephasing (default off)
  bool inprocess_anytime = false;  // --inprocess-anytime: due rounds without waiting for a restart  // --modes: focused/stable alternation, target phases
  double time_limit = 0;  // --time-limit S: give up (s UNKNOWN) after S seconds
  // --symmetry: unverified mode. satsuma adds symmetry-breaking clauses, which
  // have no RUP derivation, so lrat_isa cannot check the UNSAT answers.
  bool symmetry = false;
  std::string satsuma_path;     // --satsuma PATH
  std::string kissat_path;      // --kissat PATH
  bool kissat_wrapper = false;  // --kissat-wrapper: sequential one-core wrapper (opt-in)
  double symmetry_limit = 0;    // --symmetry-limit S (0: default)
  bool xor_gauss = false;       // --xor-gauss: OR-pair XOR + GF(2) preprocessing (unverified)
  bool feature_transform = false;  // --feature-transform: pair-feature rewrite + solve (unverified)
  bool binary_factor = false;  // --binary-factor: K_{k,m} binary-clause factorization + solve (unverified)
  long long binary_factor_bound = 0;  // --binary-factor-bound N (default 0, kissat parity)
  bool blocking_literals = true;
  bool clause_shrinking = false;
  bool synthesis_branching = false;
  bool clause_subsumption = false;
  bool binary_implication_simplification = false;
  bool lrup_binary = false;  // lrat_isa reads the binary form
  std::uint64_t reduce_interval = 0, reduce_increment = 0;  // 0: solver default
  bool arena_order = true;
  bool reuse_trail = false;
  synsat::InprocessOptions inprocess;
  synsat::CompetitiveSearchOptions competitive;
  // Cube-and-conquer (--cubes N): off unless N > 0.
  synsat::CubeSearchOptions cubes;
  cubes.workers = 0;
  std::string cube_lrup_path;
  std::uint64_t inprocess_interval = 0;
  std::uint64_t seed = 0;                    // --seed N (0: legacy, unseeded)
  std::uint64_t conflict_limit = 0;
  std::uint64_t cold_restart_interval = 0;   // --cold-restart-interval K (0: off)
  bool stall_inprocess = false;              // --stall-inprocess
  // Binary strengthening of learned clauses is off by default for CNF solving:
  // on the hard competition set (2026-12-05, 19 instances, --reduce kissat)
  // off solved 16, Glucose limits 15, the full pass 12. The solver library
  // and the synthesis path keep the full pass. --binary-strengthen restores it;
  // the limit flags turn it on with that limit.
  synsat::BinaryStrengtheningLimits strengthening;
  strengthening.max_size = 0;
  const auto enable_strengthening = [&] {
    if (strengthening.max_size == 0)
      strengthening.max_size = synsat::BinaryStrengtheningLimits{}.max_size;
  };
  const auto parse_u32 = [](const std::string& option, std::string_view text) {
    const std::uint64_t value = parse_interval(option, text);
    if (value > 0xFFFFFFFFu) throw std::invalid_argument(option + " is out of range");
    return static_cast<std::uint32_t>(value);
  };
  // Pre-scan so --check-proof's two positional files are accepted wherever
  // the flag appears on the command line.
  for (int i = 1; i < argc; ++i)
    if (std::string_view(argv[i]) == "--check-proof") check_proof = true;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--reduce" && i + 1 < argc) {
      const std::string value = argv[++i];
      if (value == "lbd") policy = synsat::ReducePolicy::Lbd;
      else if (value == "size") policy = synsat::ReducePolicy::Size;
      else if (value == "scope") policy = synsat::ReducePolicy::Scope;
      else if (value == "tiered-lbd") policy = synsat::ReducePolicy::TieredLbd;
      else if (value == "cadical") policy = synsat::ReducePolicy::Cadical;
      else if (value == "kissat") policy = synsat::ReducePolicy::Kissat;
      else { std::cerr << "unknown reduction policy: " << value << '\n'; return 2; }
    } else if (arg == "--reduce-interval" && i + 1 < argc) {
      reduce_interval = parse_interval(arg, argv[++i]);
    } else if (arg == "--reduce-increment" && i + 1 < argc) {
      reduce_increment = parse_interval(arg, argv[++i]);
    } else if (arg == "--proof" && i + 1 < argc) {
      if (!proof_path.empty()) throw std::invalid_argument("choose one DRUP output");
      proof_path = argv[++i];
      if (proof_path.empty()) throw std::invalid_argument(arg + " needs an output path");
    } else if ((arg == "--lrup" || arg == "--lrup-binary") && i + 1 < argc) {
      if (!lrup_path.empty()) { std::cerr << "choose one LRUP output\n"; return 2; }
      lrup_path = argv[++i];
      lrup_binary = arg == "--lrup-binary";
      if (lrup_path.empty()) throw std::invalid_argument(arg + " needs an output path");
    } else if (arg == "--restart" && i + 1 < argc) {
      const std::string value = argv[++i];
      if (value == "geometric") restart = synsat::RestartPolicy::Geometric;
      else if (value == "luby") restart = synsat::RestartPolicy::Luby;
      else if (value == "dynamic-lbd") restart = synsat::RestartPolicy::DynamicLbd;
      else { std::cerr << "unknown restart policy: " << value << '\n'; return 2; }
    } else if (arg == "--initial-polarity" && i + 1 < argc) {
      const std::string value = argv[++i];
      if (value == "positive") initial_polarity = synsat::InitialPolarity::Positive;
      else if (value == "negative") initial_polarity = synsat::InitialPolarity::Negative;
      else { std::cerr << "unknown initial polarity: " << value << '\n'; return 2; }
    } else if (arg == "--initial-phases" && i + 1 < argc) {
      if (!initial_phases_path.empty())
        throw std::invalid_argument("choose one initial-phases file");
      initial_phases_path = argv[++i];
      if (initial_phases_path.empty())
        throw std::invalid_argument(arg + " needs a phases file");
    } else if (arg == "--stats") {
      print_stats = true;
    } else if (arg == "--stats-json" || arg == "--stats=json") {
      print_stats_json = true;
      print_stats = true;  // implies --stats
    } else if (arg == "--phase-timing") {
      phase_timing = true;
    } else if (arg == "--progress") {
      progress_override = 1;
    } else if (arg == "--no-progress") {
      progress_override = 0;
    } else if (arg == "--certified") {
      certified = true;
    } else if (arg == "--require-proof") {
      certified = true;
      require_proof = true;
    } else if (arg == "--print-config") {
      print_config = true;
    } else if (arg == "--diagnose") {
      diagnose = true;
    } else if (arg == "--no-model") {
      no_model = true;
    } else if (arg == "--check-proof") {
      check_proof = true;
    } else if (arg == "--dump-transformed-cnf" && i + 1 < argc) {
      dump_transformed_cnf_path = argv[++i];
      if (dump_transformed_cnf_path.empty())
        throw std::invalid_argument(arg + " needs an output path");
    } else if (arg == "--competitive-threads" && i + 1 < argc) {
      const std::uint64_t threads = parse_interval(arg, argv[++i]);
      if (threads > 1024) throw std::invalid_argument(arg + " is out of range");
      competitive_threads_arg = static_cast<int>(threads);
      competitive.max_threads = competitive_threads_arg;
    } else if (arg == "--binary-factor-gate" && i + 1 < argc) {
      const char* text = argv[++i];
      char* end = nullptr;
      const double value = std::strtod(text, &end);
      if (end == text || *end != '\0' || !std::isfinite(value) || value < 0 ||
          value >= 1000)
        throw std::invalid_argument(arg + " requires a percentage in [0,1000)");
      binary_factor_gate_arg = value;
    } else if (arg == "--router-shadow") {
      router_shadow_flag = true;
    } else if (arg == "--strategy" && i + 1 < argc) {
      strategy_arg = argv[++i];
      if (strategy_arg != "auto" && strategy_arg != "cdcl" &&
          strategy_arg != "competitive" && strategy_arg != "cubes" &&
          strategy_arg != "symmetry" && strategy_arg != "feature-transform" &&
          strategy_arg != "binary-factor" && strategy_arg != "xor-gauss")
        throw std::invalid_argument(
            "--strategy needs one of auto|cdcl|competitive|cubes|symmetry|"
            "feature-transform|binary-factor|xor-gauss");
    } else if (arg == "--no-modes") {
      mode_switching = false;
    } else if (arg == "--modes") {
      // Last --modes* flag wins, fully: reset the variant sub-options.
      mode_switching = true;
      mode_focused_vmtf = false;
      mode_stable_only = false;
    } else if (arg == "--modes-vsids") {
      mode_switching = true;
      mode_focused_vmtf = false;
      mode_stable_only = false;
    } else if (arg == "--modes-vmtf") {
      mode_switching = true;
      mode_focused_vmtf = true;
      mode_stable_only = false;
    } else if (arg == "--modes-stable") {
      mode_switching = true;
      mode_stable_only = true;
    } else if (arg == "--rephase-kissat") {
      rephase_kissat = true;
    } else if (arg == "--no-rephase-kissat") {
      rephase_kissat = false;
    } else if (arg == "--inprocess-anytime") {
      inprocess_anytime = true;
    } else if (arg == "--seed" && i + 1 < argc) {
      seed = parse_interval(arg, argv[++i]);
    } else if (arg == "--conflicts" && i + 1 < argc) {
      conflict_limit = parse_interval(arg, argv[++i]);
    } else if (arg == "--cold-restart-interval" && i + 1 < argc) {
      cold_restart_interval = parse_interval(arg, argv[++i]);
    } else if (arg == "--stall-inprocess") {
      stall_inprocess = true;
    } else if (arg == "--time-limit" && i + 1 < argc) {
      const std::string value = argv[++i];
      std::size_t used = 0;
      double seconds = -1;
      try { seconds = std::stod(value, &used); } catch (...) {}
      if (used != value.size() || !std::isfinite(seconds) || seconds <= 0)
        throw std::invalid_argument("--time-limit needs a positive number of seconds");
      time_limit = seconds;
    } else if (arg == "--symmetry") {
      symmetry = true;
    } else if (arg == "--xor-gauss") {
      xor_gauss = true;
    } else if (arg == "--feature-transform") {
      feature_transform = true;
    } else if (arg == "--binary-factor") {
      binary_factor = true;
    } else if (arg == "--binary-factor-bound" && i + 1 < argc) {
      binary_factor_bound = static_cast<long long>(parse_u32(arg, argv[++i]));
    } else if (arg == "--satsuma" && i + 1 < argc) {
      satsuma_path = argv[++i];
      if (satsuma_path.empty()) throw std::invalid_argument("--satsuma needs a path");
    } else if (arg == "--kissat" && i + 1 < argc) {
      kissat_path = argv[++i];
      if (kissat_path.empty()) throw std::invalid_argument("--kissat needs a path");
    } else if (arg == "--kissat-wrapper") {
      kissat_wrapper = true;
    } else if (arg == "--symmetry-limit" && i + 1 < argc) {
      const std::string value = argv[++i];
      std::size_t used = 0;
      double seconds = -1;
      try { seconds = std::stod(value, &used); } catch (...) {}
      if (used != value.size() || !std::isfinite(seconds) || seconds <= 0)
        throw std::invalid_argument("--symmetry-limit needs a positive number of seconds");
      symmetry_limit = seconds;
    } else if (arg == "--specialists") {
      competitive.specialists = true;
    } else if (arg == "--iterative-symmetry") {
      competitive.iterative_symmetry = true;
    } else if (arg == "--preprocess-race") {
      competitive.cascade = true;
    } else if (arg == "--sharing-portfolio") {
      competitive.sharing_portfolio = true;
    } else if (arg == "--competitive") {
      competitive = {true, true, true, true};
      competitive.max_threads = competitive_threads_arg;
      competitive.xor_gauss = true;  // OR-pair XOR specialist joins the portfolio
      competitive.feature_transform = true;  // pair-feature transform specialist too
      competitive.binary_factor = true;  // binary-clause factorization lane too
    } else if (arg == "--cubes" && i + 1 < argc) {
      const std::uint64_t workers = parse_interval(arg, argv[++i]);
      if (workers > 1024) throw std::invalid_argument("--cubes is out of range");
      cubes.workers = static_cast<int>(workers);
    } else if (arg == "--cube-split-seconds" && i + 1 < argc) {
      const std::string text = argv[++i];
      std::size_t used = 0;
      const double seconds = std::stod(text, &used);
      if (used != text.size() || !std::isfinite(seconds) || seconds < 0.0)
        throw std::invalid_argument("--cube-split-seconds needs a nonnegative number");
      cubes.split_seconds = seconds;
    } else if (arg == "--cube-depth" && i + 1 < argc) {
      const std::uint32_t depth = parse_u32(arg, argv[++i]);
      if (depth < 1 || depth > 40) throw std::invalid_argument("--cube-depth needs 1..40");
      cubes.max_depth = static_cast<int>(depth);
    } else if (arg == "--cube-lookahead" && i + 1 < argc) {
      const std::uint32_t candidates = parse_u32(arg, argv[++i]);
      if (candidates < 1 || candidates > 1024)
        throw std::invalid_argument("--cube-lookahead needs 1..1024");
      cubes.lookahead_candidates = static_cast<int>(candidates);
    } else if (arg == "--cube-memory" && i + 1 < argc) {
      // Gigabytes for the whole process; 0 keeps the automatic budget.
      const std::string text = argv[++i];
      std::size_t used = 0;
      const double gigabytes = std::stod(text, &used);
      if (used != text.size() || !(gigabytes >= 0.0) || gigabytes > 1e6)
        throw std::invalid_argument("--cube-memory needs a nonnegative number of GB");
      cubes.memory_limit_bytes = static_cast<std::uint64_t>(gigabytes * 1073741824.0);
    } else if (arg == "--no-cube-share") {
      cubes.share = false;
    } else if (arg == "--no-cube-root") {
      cubes.root_worker = false;
    } else if (arg == "--cube-inprocess") {
      cubes.cube_inprocessing = true;
    } else if (arg == "--cube-lrup" && i + 1 < argc) {
      if (!cube_lrup_path.empty()) throw std::invalid_argument("choose one cube LRUP output");
      cube_lrup_path = argv[++i];
      if (cube_lrup_path.empty()) throw std::invalid_argument(arg + " needs an output path");
    } else if (arg == "--blocking-literals") {
      blocking_literals = true;  // the default; kept for old scripts
    } else if (arg == "--no-blocking-literals") {
      blocking_literals = false;
    } else if (arg == "--reuse-trail") {
      reuse_trail = true;
    } else if (arg == "--no-arena-order") {
      arena_order = false;
    } else if (arg == "--inprocess") {
      inprocess.probe = inprocess.vivify = inprocess.subsume = inprocess.eliminate = true;
    } else if (arg == "--inprocess-interval" && i + 1 < argc) {
      inprocess_interval = parse_interval(arg, argv[++i]);
    } else if (arg == "--probe") {
      inprocess.probe = true;
    } else if (arg == "--vivify") {
      inprocess.vivify = true;
    } else if (arg == "--subsume") {
      inprocess.subsume = true;
    } else if (arg == "--eliminate-per-round" && i + 1 < argc) {
      inprocess.eliminate_per_round = parse_interval(arg, argv[++i]);
    } else if (arg == "--eliminate") {
      inprocess.eliminate = true;
    } else if (arg == "--substitute") {
      inprocess.substitute = true;
    } else if (arg == "--no-substitute") {
      inprocess.substitute = false;
    } else if (arg == "--no-probe") {
      inprocess.probe = false;
    } else if (arg == "--no-vivify") {
      inprocess.vivify = false;
    } else if (arg == "--no-subsume") {
      inprocess.subsume = false;
    } else if (arg == "--no-eliminate") {
      inprocess.eliminate = false;
    } else if (arg == "--vmtf") {
      vmtf = true;
    } else if (arg == "--bump-reasons") {
      bump_reasons = true;
    } else if (arg == "--shrink") {
      clause_shrinking = true;
    } else if (arg == "--no-shrink") {
      clause_shrinking = false;
    } else if (arg == "--synthesis-branching") {
      synthesis_branching = true;
    } else if (arg == "--clause-subsumption") {
      clause_subsumption = true;
    } else if (arg == "--binary-implication-simplification") {
      binary_implication_simplification = true;
    } else if (arg == "--no-binary-strengthen") {
      strengthening.max_size = 0;  // the default
    } else if (arg == "--binary-strengthen") {
      strengthening = {};  // the full pass, no limits
    } else if (arg == "--binary-strengthen-glucose") {
      strengthening.max_size = 30;  // Glucose's lbSizeMinimizingClause
      strengthening.max_lbd = 6;    // and lbLBDMinimizingClause
    } else if (arg == "--binary-strengthen-size" && i + 1 < argc) {
      strengthening.max_size = parse_u32(arg, argv[++i]);
    } else if (arg == "--binary-strengthen-lbd" && i + 1 < argc) {
      strengthening.max_lbd = parse_u32(arg, argv[++i]);
      enable_strengthening();
    } else if (arg == "--binary-strengthen-budget" && i + 1 < argc) {
      strengthening.max_scans = parse_interval(arg, argv[++i]);
      enable_strengthening();
    } else if (arg == "--version") {
      std::cout << "synsat version " << SYNSAT_PROJECT_VERSION << " git "
                << SYNSAT_GIT_HASH << " build "
                << (SYNSAT_BUILD_TYPE[0] != '\0' ? SYNSAT_BUILD_TYPE : "unknown")
                << '\n';
      return 0;
    } else if (arg == "--help") {
      // Option registry: --help is assembled grouped by section from
      // kSynsatHelpTable in cdcl/synsat_options.hpp.
      std::cout << synsat_help_text();
      return 0;
    } else if (!arg.empty() && arg[0] == '-') {
      std::cerr << "unknown option: " << arg << '\n'; return 2;
    } else if (input_path.empty()) {
      input_path = arg;
    } else if (check_proof && check_proof_path.empty()) {
      check_proof_path = arg;
    } else {
      std::cerr << "only one input file is supported\n"; return 2;
    }
  }

  // --diagnose: load + scout only, exit before any solving-flag wiring
  // (strategy/env lanes, --print-config, proofs, symmetry) can fire.
  // --stats-json is ignored in this mode (see run_diagnose). Combining
  // with --check-proof is refused: the second positional there is a proof
  // file, not a CNF diagnose could load.
  if (diagnose) {
    if (check_proof) {
      std::cerr << "--diagnose cannot be combined with --check-proof\n";
      return 2;
    }
    return run_diagnose(input_path, print_stats_json);
  }

  // --strategy / --router-shadow (wave 41): auto = competitive race with
  // the router shadow label ON; competitive = the same race with it OFF
  // (A/B control); the specialist names enable exactly their sequential
  // mode; cdcl clears the race fields. Explicit specialist flags force
  // the router off so a shadow label never accompanies a hand-picked
  // strategy. Only the shadow exists today: tiers are logged, never
  // acted on.
  const bool explicit_specialist = symmetry || xor_gauss || feature_transform ||
                                   binary_factor || cubes.workers > 0;
  if (!strategy_arg.empty()) {
    const auto enable_competitive = [&] {
      competitive = synsat::CompetitiveSearchOptions{};
      competitive.specialists = true;
      competitive.iterative_symmetry = true;
      competitive.cascade = true;
      competitive.sharing_portfolio = true;
      competitive.xor_gauss = true;  // OR-pair XOR specialist joins the portfolio
      competitive.feature_transform = true;  // pair-feature transform specialist too
      competitive.binary_factor = true;  // binary-clause factorization lane too
    };
    if (strategy_arg == "auto" || strategy_arg == "competitive") {
      enable_competitive();
    } else if (strategy_arg == "cdcl") {
      competitive.specialists = false;
      competitive.iterative_symmetry = false;
      competitive.cascade = false;
      competitive.sharing_portfolio = false;
      competitive.xor_gauss = false;
      competitive.feature_transform = false;
      competitive.binary_factor = false;
      competitive.satsuma_lane = false;
      competitive.kissat_lane = false;
      competitive.kissat_proof_lane = false;
      competitive.kissat_seed_lane = false;
    } else if (strategy_arg == "cubes") {
      if (cubes.workers == 0) cubes.workers = 8;
    } else if (strategy_arg == "symmetry") {
      symmetry = true;
    } else if (strategy_arg == "feature-transform") {
      feature_transform = true;
    } else if (strategy_arg == "binary-factor") {
      binary_factor = true;
    } else if (strategy_arg == "xor-gauss") {
      xor_gauss = true;
    }
  }
  competitive.router_shadow =
      (router_shadow_flag || strategy_arg == "auto") &&
      !explicit_specialist && strategy_arg != "cdcl" && strategy_arg != "cubes" &&
      strategy_arg != "symmetry" && strategy_arg != "feature-transform" &&
      strategy_arg != "binary-factor" && strategy_arg != "xor-gauss";
  competitive.max_threads = competitive_threads_arg;
  competitive.binary_factor_gate_pct = binary_factor_gate_arg;
  competitive.seed = seed;
  // EXPERIMENT (wave 46): SYNSAT_EXPERIMENT_COMBO_LANE=1 configures the
  // preprocessed-cdcl lane as the FLAG-ABL combo (see
  // CompetitiveSearchOptions::combo_lane). Scratch gate only; a
  // promotion would replace this with a --competitive-* CLI flag or
  // make the lane unconditional.
  competitive.combo_lane =
      environment_string("SYNSAT_EXPERIMENT_COMBO_LANE") == "1";
  // EXPERIMENT (wave 47): SYNSAT_EXPERIMENT_FACTOR_ELIM=1 enables the
  // binary-factor-inprocess lane (see CompetitiveSearchOptions::
  // binary_factor_inprocess_lane). Not gated on proof_requested: like the
  // stock binary-factor lane it is proof-ineligible, and main.cpp's
  // method-agnostic competitive fallback discards a proof-requested UNSAT
  // from it and re-solves with proof recording.
  competitive.binary_factor_inprocess_lane =
      environment_string("SYNSAT_EXPERIMENT_FACTOR_ELIM") == "1";
  if (competitive.binary_factor_inprocess_lane)
    std::cerr << "c binary-factor-inprocess lane enabled "
                 "(SYNSAT_EXPERIMENT_FACTOR_ELIM=1)\n";
  // EXPERIMENT (elimsub race lane): SYNSAT_EXPERIMENT_ELIMSUB_LANE=1
  // enables the elimsub-cdcl race lane (see
  // CompetitiveSearchOptions::elimsub_lane). Not gated on
  // proof_requested: the lane is a plain CDCL lane on the original
  // CNF (like preprocessed-cdcl, not a fenced specialist), it records
  // no proof, and main.cpp's method-agnostic competitive fallback
  // discards a proof-requested UNSAT from it and re-solves with proof
  // recording. The lane only runs inside a competitive race
  // (cascade/sharing portfolio); sequential paths are unaffected.
  competitive.elimsub_lane =
      environment_string("SYNSAT_EXPERIMENT_ELIMSUB_LANE") == "1";
  if (competitive.elimsub_lane)
    std::cerr << "c elimsub-cdcl lane enabled "
                 "(SYNSAT_EXPERIMENT_ELIMSUB_LANE=1)\n";
  // Partition-Farkas lane: detector+checker inside competitive_search
  // (only within a competitive race, or as a sequential detector stage;
  // plain CDCL paths never see it). Default ON in competitive after the
  // frozen30 panel gate (solved 26=26, +3 proof-backed UNSAT conversions,
  // zero flips, fast-set median 0.95; reps on tail instances ~1.0).
  // SYNSAT_NO_FARKAS_LANE=1 kills it; SYNSAT_FARKAS_LANE=1 is accepted
  // as an explicit no-op for A/B scripts.
  competitive.farkas_lane =
      environment_string("SYNSAT_NO_FARKAS_LANE") != "1";
  // The enabled banner prints below, once competitive_race is known:
  // it must not appear on plain (non-race) invocations.
  // EXPERIMENT (auto satsuma lane): a competitive race also requests the
  // external satsuma lane when no explicit --symmetry was given, unless
  // SYNSAT_NO_SATSUMA_LANE=1 (alias SYNSAT_EXPERIMENT_NO_SATSUMA_LANE=1)
  // kills it, so A/B is env on/off on the same binary. Explicit
  // --symmetry is untouched: its lane shape stays (cascade||sharing) at
  // the wiring point below and its sequential shape (no cascade/sharing)
  // still runs satsuma up front, so `symmetry` itself is
  // deliberately not set here (router-shadow fencing, the sequential
  // certified fencing and the transform-conflict refusals all key off
  // it). This widens only `satsuma_as_lane` below; resolution reuses
  // resolve_satsuma, proof/certified gating stays at that wiring point,
  // and small_formula + thread-budget admission stays in
  // competitive_search. With the kill switch set, the flags consulted
  // here reproduce the pre-change values exactly.
  const bool satsuma_lane_killed =
      environment_string("SYNSAT_NO_SATSUMA_LANE") == "1" ||
      environment_string("SYNSAT_EXPERIMENT_NO_SATSUMA_LANE") == "1";
  const bool competitive_race = competitive.specialists ||
                                competitive.iterative_symmetry ||
                                competitive.cascade || competitive.sharing_portfolio;
  if (competitive.farkas_lane && competitive_race)
    std::cerr << "c farkas-lane enabled (competitive default; "
                 "SYNSAT_NO_FARKAS_LANE=1 kills)\n";
  const bool auto_satsuma_lane =
      !symmetry && competitive_race && !satsuma_lane_killed;
  // EXPERIMENT (auto kissat lane, kissat-lane v1): a competitive race also
  // requests the external kissat lane unless SYNSAT_NO_KISSAT_LANE=1 (alias
  // SYNSAT_EXPERIMENT_NO_KISSAT_LANE=1) kills it, so A/B is env on/off on
  // the same binary -- with the kill switch set, the flags consulted here
  // reproduce the pre-lane values exactly. Unlike auto-satsuma the lane
  // is not tied to `symmetry` (kissat needs no --symmetry request; it
  // solves the original CNF) and is not disabled by proof options: SAT
  // is verified against the original CNF in the lane, and an UNSAT win
  // is unverified and discarded + re-solved with proof recording by the
  // method-agnostic competitive fallback below. Resolution reuses the
  // resolve below (explicit --kissat, beside-exe, $SYNSAT_KISSAT, PATH);
  // thread-budget admission stays in competitive_search.
  const bool kissat_lane_killed =
      environment_string("SYNSAT_NO_KISSAT_LANE") == "1" ||
      environment_string("SYNSAT_EXPERIMENT_NO_KISSAT_LANE") == "1";
  const bool auto_kissat_lane = competitive_race && !kissat_lane_killed;
  // Kissat proof lane (v2, appended after the factored kissat lane):
  // a competitive race also requests the --factor=false proof lane
  // (same resolved binary) unless SYNSAT_NO_KISSAT_PROOF_LANE=1 (alias
  // SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE=1) kills it. The kill
  // switches are independent: killing the factored lane leaves the
  // proof lane racing (the A/B configuration that isolates the
  // proof-backed tier), and killing the proof lane reproduces the
  // Wave 86 behavior exactly. Thread-budget admission stays in
  // competitive_search (appended after kissat-lane; tight budgets
  // queue/abort it cleanly).
  const bool kissat_proof_lane_killed =
      environment_string("SYNSAT_NO_KISSAT_PROOF_LANE") == "1" ||
      environment_string("SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_LANE") == "1";
  const bool auto_kissat_proof_lane =
      competitive_race && !kissat_proof_lane_killed;
  // Kissat seed lane (appended after the kissat proof lane): same
  // resolved binary, factored configuration plus --seed=N, unless
  // SYNSAT_NO_KISSAT_SEED_LANE=1 (alias
  // SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE=1) kills it independently.
  // N comes from SYNSAT_KISSAT_SEED (default 1; kissat's own default
  // is 0, so the seeded lane is a second draw, not a duplicate). An
  // invalid N disables only this lane (logged below at wiring time);
  // the parked value 1 is never wired in that case because
  // auto_kissat_seed_lane is false. With the kill switch set, the
  // flags consulted here reproduce the pre-seed-lane values exactly.
  // Thread-budget admission stays in competitive_search (appended
  // after kissat-proof-lane; tight budgets queue/abort it cleanly).
  const bool kissat_seed_lane_killed =
      environment_string("SYNSAT_NO_KISSAT_SEED_LANE") == "1" ||
      environment_string("SYNSAT_EXPERIMENT_NO_KISSAT_SEED_LANE") == "1";
  const std::string kissat_seed_raw = environment_string("SYNSAT_KISSAT_SEED");
  const std::optional<std::int64_t> kissat_seed_parsed =
      parse_kissat_seed_env(kissat_seed_raw);
  const bool auto_kissat_seed_lane =
      competitive_race && !kissat_seed_lane_killed && kissat_seed_parsed.has_value();
  const std::int64_t kissat_seed_env = kissat_seed_parsed.value_or(1);
  // Kissat proof-lane preference: when the factored kissat lane wins
  // UNSAT unverified while the proof lane is still running within its
  // budget partition, the race waits for the proof lane (bounded by
  // the race deadline) instead of declaring the factored verdict at
  // once. On by default for a both-lanes race; SYNSAT_NO_KISSAT_
  // PROOF_PREFERENCE=1 (alias SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_
  // PREFERENCE=1) restores the immediate factored win on the same
  // binary (A/B). competitive_search also checks the env var and
  // fences the preference off under proof_backed_required.
  const bool kissat_proof_preference_killed =
      environment_string("SYNSAT_NO_KISSAT_PROOF_PREFERENCE") == "1" ||
      environment_string("SYNSAT_EXPERIMENT_NO_KISSAT_PROOF_PREFERENCE") == "1";
  competitive.kissat_proof_preference =
      auto_kissat_lane && auto_kissat_proof_lane && !kissat_proof_preference_killed;
  // --kissat-wrapper slice budgets (seconds; 0 disables a slice). Only
  // consulted when the wrapper is selected, so wrapper-off runs never
  // read these names and stay bit-identical; a malformed value with the
  // wrapper on is a usage error (fail closed, like the decompress cap).
  double kwrap_gf2_slice = 1.0;
  double kwrap_satsuma_slice = 0.5;
  double kwrap_feature_slice = 2.0;
  bool kwrap_gf2_proof = true;  // slice-A proof-by-default (see env helper)
  if (kissat_wrapper) {
    kwrap_gf2_slice = parse_kwrap_slice_env("SYNSAT_KWRAP_GF2_S", 1.0);
    kwrap_satsuma_slice = parse_kwrap_slice_env("SYNSAT_KWRAP_SATSUMA_S", 0.5);
    kwrap_feature_slice = parse_kwrap_slice_env("SYNSAT_KWRAP_FEATURE_S", 2.0);
    kwrap_gf2_proof = parse_kwrap_gf2_proof_env();
  }
  cubes.seed = seed;
  if (conflict_limit &&
      (kissat_wrapper || symmetry || xor_gauss || feature_transform || binary_factor ||
       cubes.workers > 0 || competitive.specialists || competitive.iterative_symmetry ||
       competitive.cascade || competitive.sharing_portfolio))
    throw std::invalid_argument("--conflicts requires plain CDCL search");
  if (!initial_phases_path.empty() &&
      (check_proof || kissat_wrapper || symmetry || xor_gauss || feature_transform ||
       binary_factor || cubes.workers > 0 || competitive.specialists ||
       competitive.iterative_symmetry || competitive.cascade ||
       competitive.sharing_portfolio || (!strategy_arg.empty() && strategy_arg != "cdcl")))
    throw std::invalid_argument("--initial-phases requires plain CDCL search");
  if (!initial_phases_path.empty()) {
    std::string phases_error;
    if (!read_initial_phases(initial_phases_path, initial_phases, phases_error)) {
      std::cerr << "--initial-phases: " << initial_phases_path << ": " << phases_error
                << '\n';
      return 2;
    }
  }

  const bool progress_terminal =
      stderr_is_terminal() && environment_string("TERM") != "dumb";
  const std::string progress_environment = environment_string("SYNSAT_PROGRESS");
  bool progress_enabled = progress_terminal;
  std::string progress_source = "tty";
  if (progress_override >= 0) {
    progress_enabled = progress_override != 0;
    progress_source = "cli";
  } else if (progress_environment == "force") {
    progress_enabled = true;
    progress_source = "env";
  } else if (progress_environment == "off") {
    progress_enabled = false;
    progress_source = "env";
  } else if (progress_environment == "auto") {
    progress_enabled = progress_terminal;
    progress_source = "env";
  }  // Unrecognized values deliberately fall back to automatic TTY behavior.

  if (check_proof) {
    if (input_path.empty() || check_proof_path.empty()) {
      std::cerr << "usage: synsat --check-proof <cnf> <proof>\n";
      return 2;
    }
    const auto check_started = std::chrono::steady_clock::now();
    std::ifstream cnf_input(input_path, std::ios::binary);
    if (!cnf_input) {
      std::cerr << "cannot open CNF: " << input_path << '\n';
      return 2;
    }
    std::vector<std::vector<int>> cnf;
    try {
      cnf = synsat::read_dimacs(cnf_input);
    } catch (const std::exception& error) {
      std::cerr << "cannot read CNF: " << error.what() << '\n';
      return 2;
    }
    std::ifstream proof_input(check_proof_path, std::ios::binary);
    if (!proof_input) {
      std::cerr << "cannot open proof: " << check_proof_path << '\n';
      return 2;
    }
    const std::string proof_bytes{std::istreambuf_iterator<char>(proof_input),
                                  std::istreambuf_iterator<char>()};
    if (proof_input.bad()) {
      std::cerr << "cannot read proof: " << check_proof_path << '\n';
      return 2;
    }
    struct ProofAttempt {
      std::string format;
      bool ok = false;
      bool refuted = false;
      std::size_t lemmas = 0;
      std::size_t deletions = 0;
      std::size_t failed_lemma = 0;
      std::size_t failed_line = 0;
      std::size_t checked_lemmas = 0;
      std::size_t rat_steps = 0;
      std::string message;
    };
    const auto try_format = [&](const std::string& format) {
      ProofAttempt attempt;
      attempt.format = format;
      try {
        std::istringstream proof_stream(proof_bytes);
        if (format == "drup") {
          const auto result = synsat::check_drup(cnf, proof_stream);
          attempt.ok = result.ok;
          attempt.refuted = result.refuted;
          attempt.lemmas = result.lemmas;
          attempt.deletions = result.deletions;
          attempt.failed_lemma = result.failed_lemma;
          attempt.checked_lemmas = result.checked_lemmas;
          attempt.rat_steps = result.rat_steps;
          attempt.message = result.message;
        } else if (format == "lrup") {
          const auto result = synsat::check_lrup(cnf, proof_stream);
          attempt.ok = result.ok;
          attempt.refuted = result.refuted;
          attempt.lemmas = result.lemmas;
          attempt.deletions = result.deletions;
          attempt.failed_line = result.failed_line;
          attempt.checked_lemmas = result.lemmas;
          attempt.message = result.message;
        } else if (format == "farkas") {
          // Step-1 companion (D1c): a Farkas v1 certificate emitted to a
          // --proof/--lrup path by the competitive retain. The checker
          // re-derives every row from the CNF, so refutation against
          // THIS cnf is the claim (no expected id is available here).
          const auto result = synsat::check_farkas(cnf, proof_stream);
          attempt.ok = result.ok;
          attempt.refuted = result.refuted;
          attempt.lemmas = result.rows;
          attempt.checked_lemmas = result.rows;
          attempt.message = result.message;
        } else if (format == "farkas-staged") {
          const auto result = synsat::check_farkas_staged(cnf, proof_stream);
          attempt.ok = result.ok;
          attempt.refuted = result.refuted;
          attempt.lemmas = result.rows;
          attempt.checked_lemmas = result.rows;
          attempt.message = result.message;
        } else {
          const auto result = synsat::check_lrup_binary(cnf, proof_stream);
          attempt.ok = result.ok;
          attempt.refuted = result.refuted;
          attempt.lemmas = result.lemmas;
          attempt.deletions = result.deletions;
          attempt.failed_line = result.failed_line;
          attempt.checked_lemmas = result.lemmas;
          attempt.message = result.message;
        }
      } catch (const std::exception& error) {
        attempt.ok = false;
        attempt.refuted = false;
        attempt.message = error.what();
      }
      return attempt;
    };
    // Binary LRUP has no text magic; control/high bytes betray it. Try the
    // detected format first, then the others, and report the first success;
    // if none verifies, report the primary format's (failed) verdict.
    bool binary_like = false;
    for (const unsigned char ch : proof_bytes) {
      if (ch < 9 || (ch >= 11 && ch <= 31 && ch != 13) || ch >= 127) {
        binary_like = true;
        break;
      }
    }
    // Farkas cert-text retain (D1c): header-sniffed formats first -- a
    // v1/weighted cert starts "c farkas-cert v1", a staged cert starts
    // "c farkas-cert v2-staged" (serializers in certificates/farkas.hpp).
    const bool farkas_staged_like =
        proof_bytes.rfind("c farkas-cert v2-staged", 0) == 0;
    const bool farkas_v1_like = proof_bytes.rfind("c farkas-cert v1", 0) == 0;
    const std::vector<std::string> order =
        farkas_staged_like
            ? std::vector<std::string>{"farkas-staged", "farkas", "drup", "lrup",
                                       "lrup-binary"}
            : farkas_v1_like
                  ? std::vector<std::string>{"farkas", "farkas-staged", "drup",
                                             "lrup", "lrup-binary"}
                  : binary_like
                        ? std::vector<std::string>{"lrup-binary", "drup", "lrup"}
                        : std::vector<std::string>{"drup", "lrup", "lrup-binary"};
    ProofAttempt primary;
    bool have_primary = false;
    ProofAttempt chosen;
    bool verified = false;
    for (const auto& format : order) {
      ProofAttempt attempt = try_format(format);
      if (!have_primary) {
        primary = attempt;
        have_primary = true;
      }
      if (attempt.ok && attempt.refuted) {
        chosen = attempt;
        verified = true;
        break;
      }
    }
    const ProofAttempt& report = verified ? chosen : primary;
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - check_started).count();
    std::cout << "{\"ok\":" << (report.ok ? "true" : "false")
              << ",\"refuted\":" << (report.refuted ? "true" : "false")
              << ",\"verified\":" << (verified ? "true" : "false")
              << ",\"format\":\"" << json_escape(report.format) << "\""
              << ",\"mode\":\"" << json_escape(report.format) << "\""
              << ",\"clauses\":" << cnf.size() << ",\"lemmas\":" << report.lemmas
              << ",\"deletions\":" << report.deletions
              << ",\"failed_lemma\":" << report.failed_lemma
              << ",\"failed_line\":" << report.failed_line
              << ",\"checked_lemmas\":" << report.checked_lemmas
              << ",\"rat_steps\":" << report.rat_steps
              << ",\"seconds\":" << seconds
              << ",\"message\":\"" << json_escape(report.message) << "\"}\n";
    return verified ? 0 : 1;
  }

  if (print_config) {
    const auto cfg_bool = [](bool value) { return value ? "true" : "false"; };
    const auto cfg_onoff = [](bool value) { return value ? "on" : "off"; };
    const auto cfg_double = [](double value) {
      std::ostringstream out;
      out << std::setprecision(15) << value;
      return out.str();
    };
    const char* const reduce_name =
        policy == synsat::ReducePolicy::Lbd ? "lbd"
        : policy == synsat::ReducePolicy::Size ? "size"
        : policy == synsat::ReducePolicy::Scope ? "scope"
        : policy == synsat::ReducePolicy::TieredLbd ? "tiered-lbd"
        : policy == synsat::ReducePolicy::Kissat ? "kissat"
                                                  : "cadical";
    const char* const restart_name =
        restart == synsat::RestartPolicy::Luby ? "luby"
        : restart == synsat::RestartPolicy::DynamicLbd ? "dynamic-lbd"
                                                       : "geometric";
    const char* const polarity_name =
        initial_polarity == synsat::InitialPolarity::Negative ? "negative" : "positive";
    const char* const modes_variant =
        !mode_switching ? "off"
        : mode_stable_only ? "stable"
        : mode_focused_vmtf ? "vmtf"
                             : "vsids";
    const bool any_inprocess = inprocess.probe || inprocess.vivify || inprocess.subsume ||
                               inprocess.eliminate || inprocess.substitute;
    const bool any_competitive = competitive.specialists || competitive.iterative_symmetry ||
                                 competitive.cascade || competitive.sharing_portfolio;
    // Preview of the sequential-transform fencing below: a proof file
    // (--proof/--lrup/--lrup-binary) or --certified fences the sequential
    // --symmetry/--feature-transform/--binary-factor transforms off and
    // proof-solves the original CNF (--cube-lrup alone never fences), so
    // the preview must not claim a transform lane the run will not take.
    // The competitive satsuma-lane shape of --symmetry is not fenced
    // here: the flag stays set and the lane preview below already
    // accounts for its proof/certified disabling.
    const bool transform_fence_preview =
        (!proof_path.empty() || !lrup_path.empty() || certified) &&
        cube_lrup_path.empty();
    const bool symmetry_preview =
        symmetry && !(transform_fence_preview &&
                      !(competitive.cascade || competitive.sharing_portfolio));
    const bool feature_transform_preview =
        feature_transform && !transform_fence_preview;
    const bool binary_factor_preview =
        binary_factor && !transform_fence_preview;
    const char* strategy = "cdcl";
    if (kissat_wrapper) strategy = "kissat-wrapper";
    else if (cubes.workers > 0) strategy = "cubes";
    else if (any_competitive) strategy = "competitive";
    else if (symmetry_preview) strategy = "symmetry";
    else if (feature_transform_preview) strategy = "feature-transform";
    else if (binary_factor_preview) strategy = "binary-factor";
    else if (xor_gauss) strategy = "xor-gauss";
    // Helper paths are previewed resolved (explicit, beside-exe, env,
    // PATH; see resolve_helper_path) so --print-config reports the
    // helpers this build tree actually carries (e.g. a packaged
    // satsuma.exe beside synsat.exe) instead of the raw flag text.
    // Lane booleans below remain requested-previews: admission (thread
    // budget, resolved binary) is decided at wiring time after this exit.
    const std::string satsuma_resolved_path =
        resolve_helper_path(satsuma_path, "SYNSAT_SATSUMA", satsuma_helper_name(),
                            argv[0]);
    const std::string kissat_resolved_path =
        resolve_helper_path(kissat_path, "SYNSAT_KISSAT", kissat_helper_name(), argv[0]);
    std::cout << "input_file=" << input_path << '\n';
    std::cout << "reduce=" << reduce_name << '\n';
    std::cout << "reduce_interval=" << reduce_interval << '\n';
    std::cout << "reduce_increment=" << reduce_increment << '\n';
    std::cout << "restart=" << restart_name << '\n';
    std::cout << "initial_polarity=" << polarity_name << '\n';
    std::cout << "initial_phases=" << initial_phases_path << '\n';
    std::cout << "blocking_literals=" << cfg_bool(blocking_literals) << '\n';
    std::cout << "arena_watch_order=" << cfg_bool(arena_order) << '\n';
    std::cout << "arena_order=" << cfg_bool(arena_order) << '\n';
    std::cout << "reuse_trail=" << cfg_bool(reuse_trail) << '\n';
    std::cout << "vmtf=" << cfg_bool(vmtf) << '\n';
    std::cout << "bump_reasons=" << cfg_bool(bump_reasons) << '\n';
    std::cout << "clause_shrinking=" << cfg_bool(clause_shrinking) << '\n';
    std::cout << "shrink=" << cfg_bool(clause_shrinking) << '\n';
    std::cout << "synthesis_branching=" << cfg_bool(synthesis_branching) << '\n';
    std::cout << "clause_subsumption=" << cfg_bool(clause_subsumption) << '\n';
    std::cout << "binary_implication_simplification="
              << cfg_bool(binary_implication_simplification) << '\n';
    std::cout << "binary_strengthening_max_size=" << strengthening.max_size << '\n';
    std::cout << "binary_strengthening_max_lbd=" << strengthening.max_lbd << '\n';
    std::cout << "binary_strengthening_max_scans=" << strengthening.max_scans << '\n';
    std::cout << "binary_strengthen=" << cfg_onoff(strengthening.max_size != 0) << '\n';
    std::cout << "modes=" << cfg_onoff(mode_switching) << '\n';
    std::cout << "mode_switching=" << cfg_bool(mode_switching) << '\n';
    std::cout << "modes_variant=" << modes_variant << '\n';
    std::cout << "mode_focused_vmtf=" << cfg_bool(mode_focused_vmtf) << '\n';
    std::cout << "mode_stable_only=" << cfg_bool(mode_stable_only) << '\n';
    std::cout << "rephase_kissat=" << cfg_bool(rephase_kissat) << '\n';
    std::cout << "inprocess=" << cfg_onoff(any_inprocess) << '\n';
    std::cout << "inprocess_probe=" << cfg_bool(inprocess.probe) << '\n';
    std::cout << "inprocess_vivify=" << cfg_bool(inprocess.vivify) << '\n';
    std::cout << "inprocess_subsume=" << cfg_bool(inprocess.subsume) << '\n';
    std::cout << "inprocess_eliminate=" << cfg_bool(inprocess.eliminate) << '\n';
    std::cout << "inprocess_substitute=" << cfg_bool(inprocess.substitute) << '\n';
    std::cout << "eliminate_per_round=" << inprocess.eliminate_per_round << '\n';
    std::cout << "inprocess_interval=" << inprocess_interval << '\n';
    std::cout << "inprocess_anytime=" << cfg_bool(inprocess_anytime) << '\n';
    std::cout << "seed=" << seed << '\n';
    std::cout << "conflict_limit=" << conflict_limit << '\n';
    std::cout << "cold_restart_interval=" << cold_restart_interval << '\n';
    std::cout << "stall_inprocess=" << cfg_bool(stall_inprocess) << '\n';
    std::cout << "time_limit=" << cfg_double(time_limit) << '\n';
    std::cout << "symmetry=" << cfg_bool(symmetry_preview) << '\n';
    std::cout << "satsuma=" << satsuma_resolved_path << '\n';
    std::cout << "symmetry_limit=" << cfg_double(symmetry_limit) << '\n';
    std::cout << "xor_gauss=" << cfg_bool(xor_gauss) << '\n';
    std::cout << "feature_transform=" << cfg_bool(feature_transform_preview) << '\n';
    std::cout << "binary_factor=" << cfg_bool(binary_factor_preview) << '\n';
    std::cout << "binary_factor_bound=" << binary_factor_bound << '\n';
    std::cout << "cubes=" << cubes.workers << '\n';
    std::cout << "cube_split_seconds=" << cfg_double(cubes.split_seconds) << '\n';
    std::cout << "cube_depth=" << cubes.max_depth << '\n';
    std::cout << "cube_lookahead=" << cubes.lookahead_candidates << '\n';
    std::cout << "cube_memory_bytes=" << cubes.memory_limit_bytes << '\n';
    std::cout << "cube_share=" << cfg_bool(cubes.share) << '\n';
    std::cout << "cube_root_worker=" << cfg_bool(cubes.root_worker) << '\n';
    std::cout << "cube_inprocess=" << cfg_bool(cubes.cube_inprocessing) << '\n';
    std::cout << "cube_lrup=" << cube_lrup_path << '\n';
    std::cout << "competitive=" << cfg_bool(any_competitive) << '\n';
    std::cout << "competitive_specialists=" << cfg_bool(competitive.specialists) << '\n';
    std::cout << "competitive_iterative_symmetry=" << cfg_bool(competitive.iterative_symmetry)
              << '\n';
    std::cout << "competitive_cascade=" << cfg_bool(competitive.cascade) << '\n';
    std::cout << "competitive_preprocess_race=" << cfg_bool(competitive.cascade) << '\n';
    std::cout << "competitive_sharing_portfolio=" << cfg_bool(competitive.sharing_portfolio)
              << '\n';
    std::cout << "competitive_xor_gauss=" << cfg_bool(competitive.xor_gauss) << '\n';
    std::cout << "competitive_feature_transform=" << cfg_bool(competitive.feature_transform)
              << '\n';
    std::cout << "competitive_binary_factor=" << cfg_bool(competitive.binary_factor) << '\n';
    // Preview only: the actual wiring (proof gating, thread-budget
    // admission) runs below, after --print-config exits; the path shown
    // is the resolved helper (see satsuma_resolved_path above),
    // mirroring the satsuma= line.
    std::cout << "competitive_satsuma_lane="
              << cfg_bool(((symmetry &&
                            (competitive.cascade || competitive.sharing_portfolio)) ||
                           auto_satsuma_lane) &&
                          proof_path.empty() && lrup_path.empty() && cube_lrup_path.empty() &&
                          !certified)
              << '\n';
    std::cout << "competitive_satsuma_path=" << satsuma_resolved_path << '\n';
    // Preview only (same caveat as satsuma above): the proof and seed
    // lanes resolve the same binary, hence the same preview path. No
    // proof gating in the preview formula: all kissat lanes run under
    // proof options too (SAT verified in-lane, UNSAT discarded +
    // re-solved by the caller). The seed preview shows the raw env text
    // (or the default 1 when unset); an invalid value previews the lane
    // as off above, exactly as wiring disables it.
    std::cout << "competitive_kissat_lane=" << cfg_bool(auto_kissat_lane) << '\n';
    std::cout << "competitive_kissat_path=" << kissat_resolved_path << '\n';
    std::cout << "competitive_kissat_proof_lane=" << cfg_bool(auto_kissat_proof_lane)
              << '\n';
    std::cout << "competitive_kissat_proof_path=" << kissat_resolved_path << '\n';
    std::cout << "competitive_kissat_seed_lane=" << cfg_bool(auto_kissat_seed_lane)
              << '\n';
    std::cout << "competitive_kissat_seed_path=" << kissat_resolved_path << '\n';
    std::cout << "competitive_kissat_seed="
              << (kissat_seed_raw.empty() ? "1" : kissat_seed_raw) << '\n';
    // Preview only (same caveat): the preference additionally needs a
    // finite race deadline and a still-running proof lane at factored
    // decision time, and never fires under proof_backed_required.
    std::cout << "competitive_kissat_proof_preference="
              << cfg_bool(auto_kissat_lane && auto_kissat_proof_lane &&
                          !kissat_proof_preference_killed)
              << '\n';
    // --kissat-wrapper preview (same caveat as the lane keys above:
    // solve-time fencing of competing modes runs below; the path shown
    // is the resolved helper, slice budgets are the parsed env/default
    // seconds before any remaining-budget capping).
    std::cout << "kissat_wrapper=" << cfg_bool(kissat_wrapper) << '\n';
    std::cout << "kissat_wrapper_path=" << kissat_resolved_path << '\n';
    std::cout << "kwrap_gf2_slice_seconds=" << cfg_double(kwrap_gf2_slice) << '\n';
    std::cout << "kwrap_gf2_proof=" << cfg_bool(kwrap_gf2_proof) << '\n';
    std::cout << "kwrap_satsuma_slice_seconds=" << cfg_double(kwrap_satsuma_slice) << '\n';
    std::cout << "kwrap_feature_slice_seconds=" << cfg_double(kwrap_feature_slice) << '\n';
    std::cout << "competitive_threads=" << competitive.max_threads << '\n';
    std::cout << "competitive_combo_lane=" << cfg_bool(competitive.combo_lane) << '\n';
    std::cout << "competitive_binary_factor_inprocess_lane="
              << cfg_bool(competitive.binary_factor_inprocess_lane) << '\n';
    std::cout << "competitive_elimsub_lane=" << cfg_bool(competitive.elimsub_lane) << '\n';
    std::cout << "binary_factor_gate=" << binary_factor_gate_arg << '\n';
    std::cout << "router=" << cfg_onoff(competitive.router_shadow) << '\n';
    std::cout << "strategy_requested=" << (strategy_arg.empty() ? "none" : strategy_arg)
              << '\n';
    std::cout << "strategy=" << strategy << '\n';
    std::cout << "proof=" << proof_path << '\n';
    std::cout << "lrup=" << lrup_path << '\n';
    std::cout << "lrup_binary=" << cfg_bool(lrup_binary) << '\n';
    std::cout << "certified=" << cfg_bool(certified) << '\n';
    std::cout << "require_proof=" << cfg_bool(require_proof) << '\n';
    // Pre-solve requirement, not the verdict tier (that is known only after
    // solving and is reported as trust_tier in --stats-json): a proof file
    // request or --certified requires a proof-backed emitted verdict.
    std::cout << "trust_tier_required="
              << ((!proof_path.empty() || !lrup_path.empty() || !cube_lrup_path.empty() ||
                   certified)
                      ? "proof-backed"
                      : "any")
              << '\n';
    std::cout << "stats=" << cfg_bool(print_stats) << '\n';
    std::cout << "stats_json=" << cfg_bool(print_stats_json) << '\n';
    std::cout << "phase_timing=" << cfg_bool(phase_timing) << '\n';
    std::cout << "print_config=" << cfg_bool(print_config) << '\n';
    std::cout << "no_model=" << cfg_bool(no_model) << '\n';
    std::cout << "progress=" << cfg_onoff(progress_enabled) << '\n';
    std::cout << "progress_source=" << progress_source << '\n';
    std::cout << "dump_transformed_cnf=" << dump_transformed_cnf_path << '\n';
    std::cout << "check_proof=" << cfg_bool(check_proof) << '\n';
    std::cout << "diagnose=" << cfg_bool(diagnose) << '\n';
    return 0;
  }

  if (!proof_path.empty() && !lrup_path.empty()) {
    std::cerr << "choose either --proof or --lrup/--lrup-binary\n";
    return 2;
  }
  bool use_cubes = cubes.workers > 0;  // mutable: --certified may fence cubes off below
  if ((competitive.specialists || competitive.iterative_symmetry ||
       competitive.cascade || competitive.sharing_portfolio) &&
      (xor_gauss || feature_transform || binary_factor)) {
    std::cerr << "--competitive already runs --xor-gauss/--feature-transform/"
                 "--binary-factor as lanes; drop the explicit sequential flag(s)\n";
    return 2;
  }
  if (use_cubes && (competitive.specialists || competitive.iterative_symmetry ||
                    competitive.cascade || competitive.sharing_portfolio)) {
    std::cerr << "choose either --cubes or the competitive strategies\n";
    return 2;
  }
  if (use_cubes && (!proof_path.empty() || !lrup_path.empty())) {
    std::cerr << "--cubes certifies UNSAT with --cube-lrup FILE, not --proof/--lrup\n";
    return 2;
  }
  if (!cube_lrup_path.empty() && !use_cubes) {
    std::cerr << "--cube-lrup needs --cubes N\n";
    return 2;
  }
  cubes.lrup = !cube_lrup_path.empty();

  // --kissat-wrapper fencing: the wrapper is a sequential one-core mode
  // (bounded pre-slices, then stock kissat, then plain CDCL fallback on
  // the same core), so every multi-lane / rewriting / explicit-specialist
  // selector is refused up front rather than raced or chained. --proof
  // (DRUP) is refused exactly as for --xor-gauss below (the slice-A
  // builders produce LRUP-family certificates, not DRUP); --lrup /
  // --lrup-binary / --certified are allowed: slice-A verified proofs are
  // then emitted as for --xor-gauss, and any unverified slice UNSAT
  // (satsuma/feature/kissat) is discarded and re-solved with proof
  // recording by the wrapper branch, mirroring the competitive
  // method-agnostic discard. --cube-lrup never reaches here with the
  // wrapper (the needs---cubes check above already refuses it).
  if (kissat_wrapper &&
      (competitive.specialists || competitive.iterative_symmetry ||
       competitive.cascade || competitive.sharing_portfolio || !strategy_arg.empty())) {
    std::cerr << "--kissat-wrapper is a sequential one-core mode; drop "
                 "--competitive/--specialists/--preprocess-race/"
                 "--sharing-portfolio/--iterative-symmetry/--strategy\n";
    return 2;
  }
  if (kissat_wrapper && use_cubes) {
    std::cerr << "--kissat-wrapper uses the sequential solver; drop --cubes\n";
    return 2;
  }
  if (kissat_wrapper && (symmetry || xor_gauss || feature_transform || binary_factor)) {
    std::cerr << "--kissat-wrapper runs its slices internally; drop the explicit "
                 "--symmetry/--xor-gauss/--feature-transform/--binary-factor flag(s)\n";
    return 2;
  }
  if (kissat_wrapper && !proof_path.empty()) {
    std::cerr << "--kissat-wrapper supports only LRUP proofs (slice-A prim/super "
                 "builders, as for --xor-gauss); drop --proof (use --lrup/"
                 "--lrup-binary/--certified)\n";
    return 2;
  }

  // --xor-gauss: a prim-affine refutation can be certified with an LRUP
  // resolution proof (build_xor_gauss_prim_proof, text or binary), and a
  // super-only (window) refutation with a text DEFINE+GAUSS certificate
  // (--lrup only; the binary format cannot express it, so --lrup-binary
  // super-only answers fall through to a proof-recording solve).
  // --lrup/--lrup-binary are therefore allowed; --proof (DRUP) and
  // --cube-lrup stay refused. It also uses the sequential in-memory path,
  // not cube-and-conquer search.
  if (xor_gauss && (!proof_path.empty() || !cube_lrup_path.empty())) {
    std::cerr << "--xor-gauss supports only LRUP proofs (prim-affine, or "
                 "super DEFINE+GAUSS with --lrup); drop --proof/--cube-lrup "
                 "(use --lrup/--lrup-binary)\n";
    return 2;
  }
  if (xor_gauss && use_cubes) {
    std::cerr << "--xor-gauss uses the sequential solver; drop --cubes\n";
    return 2;
  }

  // --feature-transform: like --xor-gauss/--symmetry, an unverified path (a
  // proof over the transformed CNF would key to the wrong clauses), so it
  // uses the sequential solver only. A --proof/--lrup/--lrup-binary request
  // or --certified fences it off below (proof-recording solve on the
  // original CNF) instead of refusing; --cube-lrup stays refused (it needs
  // the --cubes path, which the transform also refuses below).
  if (feature_transform && !cube_lrup_path.empty()) {
    std::cerr << "--feature-transform is unverified (the transformed CNF has no proof "
                 "against the original clauses); drop --cube-lrup (use --proof/"
                 "--lrup/--lrup-binary, which fence the transform off)\n";
    return 2;
  }
  if (feature_transform && use_cubes) {
    std::cerr << "--feature-transform uses the sequential solver; drop --cubes\n";
    return 2;
  }
  if (feature_transform && symmetry) {
    std::cerr << "--feature-transform and --symmetry both rewrite the formula; choose one\n";
    return 2;
  }

  // --binary-factor: same unverified sequential shape as
  // --feature-transform (a proof over the transformed CNF would key to
  // the wrong clauses): a --proof/--lrup/--lrup-binary request or
  // --certified fences it off below instead of refusing, while
  // --cube-lrup stays refused. Combining with --xor-gauss is refused
  // for v1 simplicity: both paths rewrite/refute the formula on their
  // own terms, and chaining the GF(2) refutation over factored clauses
  // is not wired up.
  if (binary_factor && !cube_lrup_path.empty()) {
    std::cerr << "--binary-factor is unverified (the transformed CNF has no proof "
                 "against the original clauses); drop --cube-lrup (use --proof/"
                 "--lrup/--lrup-binary, which fence the transform off)\n";
    return 2;
  }
  if (binary_factor && use_cubes) {
    std::cerr << "--binary-factor uses the sequential solver; drop --cubes\n";
    return 2;
  }
  if (binary_factor && symmetry) {
    std::cerr << "--binary-factor and --symmetry both rewrite the formula; choose one\n";
    return 2;
  }
  if (binary_factor && xor_gauss) {
    std::cerr << "--binary-factor and --xor-gauss both rewrite the formula; choose one\n";
    return 2;
  }
  if (binary_factor && feature_transform) {
    std::cerr << "--binary-factor and --feature-transform both rewrite the formula; choose one\n";
    return 2;
  }

  // Proof-backed fencing for the sequential specialist transforms: they
  // have no proof against the original clauses (and no self-certifying
  // builder, unlike --xor-gauss below), so when a proof is requested --
  // an explicit --proof/--lrup/--lrup-binary file or --certified -- they
  // are fenced off and the run falls through to the plain proof-recording
  // CDCL solve on the original CNF (writing the requested proof file when
  // one was named) instead of refusing the combination. --cube-lrup alone
  // does not trigger fencing: it needs the --cubes path, and the
  // --cube-lrup / --cubes / transform-conflict refusals above already ran,
  // so those combinations still exit 2 exactly as before (as do
  // --kissat-wrapper and competitive-explicit transform combinations).
  // --symmetry in the competitive satsuma-lane shape is handled by the
  // lane wiring below (lane disabled under proof_backed_required); only
  // the sequential satsuma shape is fenced here. A fenced transform never
  // reaches its branch, so --dump-transformed-cnf takes the existing
  // "skipped (no transform)" reporting path below.
  const bool fence_sequential_transforms =
      (!proof_path.empty() || !lrup_path.empty() || certified) &&
      cube_lrup_path.empty();
  if (fence_sequential_transforms) {
    const char* const fence_prefix = certified ? "c certified: " : "c proof-backed: ";
    if (feature_transform) {
      feature_transform = false;
      std::cerr << fence_prefix << "--feature-transform fenced off (no proof "
                   "against the original clauses); solving with proof-recording CDCL\n";
    }
    if (binary_factor) {
      binary_factor = false;
      std::cerr << fence_prefix << "--binary-factor fenced off (no proof "
                   "against the original clauses); solving with proof-recording CDCL\n";
    }
    if (symmetry && !(competitive.cascade || competitive.sharing_portfolio)) {
      symmetry = false;
      std::cerr << fence_prefix << "--symmetry (sequential) fenced off (no proof "
                   "against the original clauses); solving with proof-recording CDCL\n";
    }
  }
  if (certified && use_cubes && cube_lrup_path.empty()) {
    cubes.workers = 0;
    use_cubes = false;
    std::cerr << "c certified: --cubes without --cube-lrup fenced off "
                 "(no checkable certificate); solving with proof-recording CDCL\n";
  }

  // --dump-transformed-cnf helpers: write the transformed CNF (DIMACS text)
  // for the --symmetry / --feature-transform / --binary-factor paths, before
  // solving. Failures are usage/io errors (exit 2 via the main catch, as for
  // proof outputs); the skipped case is reported centrally after dispatch.
  const auto guard_dump_path = [&] {
    if (dump_transformed_cnf_path.empty() || input_path.empty()) return;
    std::error_code ignored;
    if (std::filesystem::exists(dump_transformed_cnf_path, ignored) &&
        std::filesystem::exists(input_path, ignored) &&
        std::filesystem::equivalent(dump_transformed_cnf_path, input_path, ignored))
      throw std::invalid_argument("dump_transformed_cnf would overwrite the input CNF");
  };
  const auto dump_transformed_clauses = [&](const synsat::CnfFormula& clauses, int vars_count) {
    guard_dump_path();
    std::ofstream out(dump_transformed_cnf_path, std::ios::binary);
    if (!out) throw std::runtime_error("cannot open dump_transformed_cnf output: " +
                                       dump_transformed_cnf_path);
    out << "p cnf " << vars_count << ' ' << clauses.size() << '\n';
    for (const auto& clause : clauses) {
      for (const int literal : clause) out << literal << ' ';
      out << "0\n";
    }
    out.close();
    if (!out) throw std::runtime_error("cannot finish dump_transformed_cnf output: " +
                                       dump_transformed_cnf_path);
    dump_transformed_cnf_written = true;
  };
  const auto dump_transformed_file = [&](const std::string& source_path) {
    guard_dump_path();
    std::ifstream in(source_path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read transformed CNF: " + source_path);
    std::ofstream out(dump_transformed_cnf_path, std::ios::binary);
    if (!out) throw std::runtime_error("cannot open dump_transformed_cnf output: " +
                                       dump_transformed_cnf_path);
    out << in.rdbuf();
    out.close();
    if (!out) throw std::runtime_error("cannot finish dump_transformed_cnf output: " +
                                       dump_transformed_cnf_path);
    dump_transformed_cnf_written = true;
  };

  // --symmetry: run satsuma fix on the input and solve its output instead.
  // Its clauses are a superset of the original ones (sometimes with extra
  // variables), so a model is projected onto the original variables and
  // checked against the original clauses before it is printed.
  std::string solve_path = input_path;
  bool symmetry_applied = false;
  bool symmetry_refuted = false;
  struct TemporaryFile {
    std::filesystem::path path;
    ~TemporaryFile() {
      std::error_code ignored;
      if (!path.empty()) std::filesystem::remove(path, ignored);
    }
  } symmetry_output;
  // Competitive satsuma lane: with a cascade/sharing race running,
  // --symmetry does not preprocess the input sequentially; instead the
  // resolved satsuma path is handed to competitive_search and the lane
  // runs concurrently (proof-ineligible: a proof request disables the
  // lane outright rather than refusing the run, so the race's other
  // lanes / the proof fallback still produce the proof). Without a race
  // the sequential path below is fenced off by a proof request (see the
  // fencing block above) and only its --cube-lrup refusal remains.
  // --symmetry-limit is a sequential-path budget only;
  // the lane derives its external timeout from the race time limit.
  // Auto lane (see auto_satsuma_lane above): a competitive race without
  // explicit --symmetry takes this same lane shape, subject to the same
  // resolve_satsuma resolution below and the same proof gating; the
  // explicit --symmetry disjunct is unchanged.
  const bool satsuma_as_lane =
      (symmetry && (competitive.cascade || competitive.sharing_portfolio)) ||
      auto_satsuma_lane;
  const bool proof_requested =
      !proof_path.empty() || !lrup_path.empty() || !cube_lrup_path.empty();
  // --certified extends the existing proof-requested eligibility matrix by
  // exactly one disjunct: every place proof_requested gates a verdict's
  // proof eligibility (satsuma lane, competitive UNSAT discard, router
  // ABSTAIN, lane fencing) also fires under --certified, with internal
  // proof recording enabled even when no proof file was requested.
  const bool proof_backed_required = proof_requested || certified;
  const auto resolve_satsuma = [&]() -> bool {
    if (!satsuma_path.empty()) return true;
    const char* const satsuma_name = satsuma_helper_name();
    satsuma_path = resolve_helper_path({}, "SYNSAT_SATSUMA", satsuma_name, argv[0]);
    const bool resolved = !satsuma_path.empty();
    if (!resolved) satsuma_path = satsuma_name;  // for the log line only
    return resolved;
  };
  // Kissat resolution, mirroring resolve_satsuma (order per the lane
  // spec): explicit --kissat PATH first, then kissat.exe beside this
  // exe, then $SYNSAT_KISSAT, then PATH.
  const auto resolve_kissat = [&]() -> bool {
    if (!kissat_path.empty()) return true;
    const char* const kissat_name = kissat_helper_name();
    kissat_path = resolve_helper_path({}, "SYNSAT_KISSAT", kissat_name, argv[0]);
    const bool resolved = !kissat_path.empty();
    if (!resolved) kissat_path = kissat_name;  // for the log line only
    return resolved;
  };
  if (symmetry && !satsuma_as_lane) {
    // A --proof/--lrup/--lrup-binary request or --certified already
    // fenced the sequential shape off above, so only --cube-lrup can
    // still reach this refusal (unchanged exit 2).
    if (!cube_lrup_path.empty()) {
      std::cerr << "--symmetry is unverified (symmetry-breaking clauses have no RUP proof); "
                   "drop --cube-lrup (use --proof/--lrup/--lrup-binary, which fence "
                   "--symmetry off)\n";
      return 2;
    }
    if (input_path.empty()) {
      std::cerr << "--symmetry needs an input file\n";
      return 2;
    }
    const bool satsuma_resolved = resolve_satsuma();
    // Exclusive-create (temp_file.hpp): pre-create the symmetry output
    // empty-exclusive so a pre-planted file/symlink at the guessed name
    // is rejected (fresh-name retries, bounded) and satsuma's `--out-file`
    // truncation lands on a file we created. On loop exhaustion the
    // helper leaves the last candidate in symmetry_output.path, keeping
    // the original fallback below (satsuma cannot write there and
    // symmetry is not applied).
    (void)synsat::create_exclusive_temp_file("synsat-symmetry-", ".cnf",
                                             symmetry_output.path);
    const double limit = symmetry_limit > 0
                             ? symmetry_limit
                             : time_limit > 0 ? std::min(time_limit / 4, 30.0) : 0;
    const synsat::ExternalRun run =
        satsuma_resolved
            ? synsat::run_external({satsuma_path, "fix", "--file", input_path, "--out-file",
                                    symmetry_output.path.string()},
                                   limit)
            : synsat::ExternalRun{};
    std::error_code size_error;
    const auto output_size = std::filesystem::file_size(symmetry_output.path, size_error);
    const char* why = nullptr;
    if (!run.started) why = "could not start satsuma";
    else if (run.timed_out) why = "satsuma hit its time limit";
    else if (run.exit_code != 0) why = "satsuma failed";
    else if (size_error || output_size == 0) why = "satsuma wrote no formula";
    if (why == nullptr) {
      symmetry_applied = true;
      solve_path = symmetry_output.path.string();
      // satsuma writes a lone empty clause when it refutes the formula itself.
      if (output_size < 4096) {
        std::ifstream small(solve_path, std::ios::binary);
        int declared = 0;
        bool empty = false;
        if (read_dimacs(small, declared, [](int) {},
                        [&](const auto& c) { empty = empty || c.empty(); }))
          symmetry_refuted = empty;
      }
      if (!dump_transformed_cnf_path.empty()) dump_transformed_file(solve_path);
    }
    std::cerr << "c symmetry satsuma " << satsuma_path << " seconds " << run.seconds
              << (symmetry_applied ? " applied" : " not applied: ")
              << (symmetry_applied ? "" : why) << (symmetry_refuted ? " refuted" : "") << '\n';
    if (time_limit > 0) time_limit = std::max(0.001, time_limit - run.seconds);
  }
  competitive.proof_requested = proof_backed_required;
  competitive.certified = certified;
  // Retain the kissat-proof lane's transcoded DRUP text for a pure
  // DRUP-text request (--proof with no --lrup/--lrup-binary/--cube-lrup:
  // the one format the lane's text can satisfy verbatim) and for
  // file-less --certified (no artifact is written there, but retaining
  // defers the lane's in-core check to this caller -- exactly one check
  // either way -- so the lane returns after solve+transcode and the
  // preference wait converts well inside its bound; an in-lane check
  // makes the lane finish after the bound on factorize-class proofs
  // and the win falls back to discard+re-solve). LRUP requests keep
  // the discard+re-solve path (no DRUP->LRUP conversion exists in-tree).
  competitive.kissat_proof_retain_text =
      (!proof_path.empty() && lrup_path.empty() && cube_lrup_path.empty()) ||
      (certified && proof_path.empty() && lrup_path.empty() &&
       cube_lrup_path.empty());
  // Emit-eligible is exactly the retain set: without it the proof
  // preference stays disabled under proof_backed_required, a factored
  // (or seeded) win cancels the proof lane mid-check/transcode, and no
  // verified win ever reaches the acceptance exception below.
  competitive.kissat_proof_emit_eligible =
      competitive.kissat_proof_retain_text;
  // Step-1 Farkas cert-text retain (D1): a text proof file (--proof or
  // --lrup) carries the retained Farkas certificate (format-contract
  // change: the file is a Farkas cert, not DRUP/LRUP; the stderr format
  // line names it and proof_emitted stays false). --lrup-binary keeps
  // the discard (a text cert in the binary path would be a format lie).
  // SYNSAT_NO_FARKAS_CERT_RETAIN=1 kills the retain (discard as before).
  competitive.farkas_retain_cert_text =
      !lrup_binary && (!proof_path.empty() || !lrup_path.empty()) &&
      cube_lrup_path.empty() &&
      environment_string("SYNSAT_NO_FARKAS_CERT_RETAIN") != "1";
  // Step-1 GF(2) builder retain (D2): unfence the competitive xor-gauss
  // specialist for --lrup/--lrup-binary file requests only (sequential
  // precedent matrix: prim text+binary, super text only; --proof DRUP
  // and --certified-only keep today's fencing).
  // SYNSAT_NO_GF2_PROOF_RETAIN=1 kills it (fenced as before).
  competitive.gf2_proof_mode =
      environment_string("SYNSAT_NO_GF2_PROOF_RETAIN") == "1"
          ? synsat::CompetitiveSearchOptions::Gf2ProofMode::kNone
          : (!lrup_path.empty() && cube_lrup_path.empty()
                 ? (lrup_binary
                        ? synsat::CompetitiveSearchOptions::Gf2ProofMode::kLrupBinary
                        : synsat::CompetitiveSearchOptions::Gf2ProofMode::kLrupText)
                 : synsat::CompetitiveSearchOptions::Gf2ProofMode::kNone);
  if (competitive.farkas_retain_cert_text)
    std::cerr << "c farkas-cert retain enabled (text proof file requested; "
                 "SYNSAT_NO_FARKAS_CERT_RETAIN=1 kills)\n";
  if (competitive.gf2_proof_mode !=
      synsat::CompetitiveSearchOptions::Gf2ProofMode::kNone)
    std::cerr << "c gf2-proof retain enabled (--lrup requested; "
                 "SYNSAT_NO_GF2_PROOF_RETAIN=1 kills)\n";
  if (competitive.combo_lane)
    std::cerr << "c combo-lane enabled (SYNSAT_EXPERIMENT_COMBO_LANE=1): "
                 "preprocessed-cdcl lane = FLAG-ABL combo (modes-vmtf "
                 "reuse-trail bump-reasons inprocess substitute)\n";
  if (satsuma_as_lane) {
    // No input-file requirement here (unlike the sequential path): the
    // lane writes its own temp DIMACS from the parsed CNF, so stdin works.
    const bool satsuma_resolved = resolve_satsuma();
    competitive.satsuma_path = satsuma_resolved ? satsuma_path : std::string{};
    competitive.satsuma_lane = satsuma_resolved && !proof_backed_required;
    // Deterministic bogus-path diagnostic: a path carrying a directory is
    // passed to CreateProcess as-is (see run_external), so a missing file
    // there can never start. Log it here because the lane itself may lose
    // the race (queued/stopped before it starts) and never get to log.
    {
      std::error_code ignored;
      if (satsuma_resolved &&
          satsuma_path.find_first_of("/\\") != std::string::npos &&
          !std::filesystem::exists(satsuma_path, ignored))
        std::cerr << "c satsuma-lane error: satsuma path does not exist: "
                  << satsuma_path << '\n';
    }
    // Single-source resolution outcome (resolve_satsuma above: beside
    // this exe, then $SYNSAT_SATSUMA, then PATH): show the resolved path,
    // or say plainly that no searched location produced one. Without
    // this the bare fallback name would read as if a path had resolved.
    std::cerr << "c satsuma-lane "
              << (competitive.satsuma_lane
                      ? "requested (admission pending: small_formula + thread "
                        "budget in competitive_search)"
                      : proof_requested ? "disabled (proof requested)"
                      : certified     ? "disabled (certified)"
                                      : "disabled (satsuma not resolved)")
              << " satsuma " << satsuma_path
              << (satsuma_resolved
                      ? ""
                      : " (not found (searched beside exe, $SYNSAT_SATSUMA, PATH))")
              << '\n';
  }
  // Kissat-lane wiring (auto_kissat_lane / auto_kissat_proof_lane /
  // auto_kissat_seed_lane above): a competitive race with the
  // respective kill switch off. Unlike the satsuma lane none is
  // disabled under proof_backed_required: all verify SAT models
  // against the original CNF themselves, and any UNSAT winner (the
  // factored/seeded lanes' unverified verdicts, or the proof lane's
  // verified one) is discarded + re-solved with proof recording by
  // the method-agnostic competitive fallback below, so proof runs
  // keep a checkable emitted verdict -- except a verified proof-lane
  // win a pure DRUP --proof request can emit (retained text,
  // re-checked) or a --certified-only run can accept directly (see
  // the discard). One resolution serves all three lanes (the proof
  // lane runs the same binary with --factor=false, the seed lane
  // with --seed=$SYNSAT_KISSAT_SEED). The seed lane is in the block
  // condition so it still resolves and wires when both other kissat
  // lanes are killed independently.
  if (auto_kissat_lane || auto_kissat_proof_lane || auto_kissat_seed_lane) {
    const bool kissat_resolved = resolve_kissat();
    competitive.kissat_path = kissat_resolved ? kissat_path : std::string{};
    competitive.kissat_lane = auto_kissat_lane && kissat_resolved;
    competitive.kissat_proof_lane = auto_kissat_proof_lane && kissat_resolved;
    competitive.kissat_seed_lane = auto_kissat_seed_lane && kissat_resolved;
    competitive.kissat_seed = kissat_seed_env;
    // Original-path passthrough (see
    // CompetitiveSearchOptions::kissat_input_path): the race parses
    // `solve_path` below; when that is still the user's input path
    // (sequential --symmetry would have replaced it with a satsuma
    // temp output -- in a cascade/sharing race satsuma runs as a lane
    // instead and solve_path is untouched) and the file is plain
    // DIMACS without a '%' terminator, all kissat lanes read it
    // directly. Stdin (empty input_path), transformed, gzip and '%'
    // inputs keep the historical temp-copy behavior.
    competitive.kissat_input_path =
        (!input_path.empty() && solve_path == input_path && !symmetry_applied &&
         is_plain_dimacs_passthrough_path(input_path))
            ? input_path
            : std::string{};
    // Deterministic bogus-path diagnostic (same pattern as satsuma
    // above): a path carrying a directory is passed to CreateProcess
    // as-is (see run_external_capture), so a missing file there can
    // never start; log it here because a lane itself may lose the
    // race (queued/stopped before it starts) and never get to log.
    // Logged once for the shared resolution.
    {
      std::error_code ignored;
      if (kissat_resolved &&
          kissat_path.find_first_of("/\\") != std::string::npos &&
          !std::filesystem::exists(kissat_path, ignored))
        std::cerr << "c kissat-lane error: kissat path does not exist: "
                  << kissat_path << '\n';
    }
    if (auto_kissat_lane) {
      std::cerr << "c kissat-lane "
                << (competitive.kissat_lane
                        ? "requested (admission pending: thread budget in "
                          "competitive_search)"
                        : "disabled (kissat not resolved)")
                << " kissat " << kissat_path
                << (kissat_resolved
                        ? ""
                        : " (not found (searched beside exe, $SYNSAT_KISSAT, PATH))")
                << '\n';
    }
    if (auto_kissat_proof_lane) {
      std::cerr << "c kissat-proof-lane "
                << (competitive.kissat_proof_lane
                        ? "requested (admission pending: thread budget in "
                          "competitive_search)"
                        : "disabled (kissat not resolved)")
                << " kissat " << kissat_path
                << (kissat_resolved
                        ? ""
                        : " (not found (searched beside exe, $SYNSAT_KISSAT, PATH))")
                << '\n';
    }
    if (auto_kissat_seed_lane) {
      std::cerr << "c kissat-seed-lane "
                << (competitive.kissat_seed_lane
                        ? "requested (admission pending: thread budget in "
                          "competitive_search)"
                        : "disabled (kissat not resolved)")
                << " kissat " << kissat_path
                << " seed " << kissat_seed_env
                << (kissat_resolved
                        ? ""
                        : " (not found (searched beside exe, $SYNSAT_KISSAT, PATH))")
                << '\n';
    }
  }
  if (competitive_race && kissat_lane_killed) {
    std::cerr << "c kissat-lane disabled (SYNSAT_NO_KISSAT_LANE=1)\n";
  }
  if (competitive_race && kissat_proof_lane_killed) {
    std::cerr << "c kissat-proof-lane disabled (SYNSAT_NO_KISSAT_PROOF_LANE=1)\n";
  }
  if (competitive_race && kissat_seed_lane_killed) {
    std::cerr << "c kissat-seed-lane disabled (SYNSAT_NO_KISSAT_SEED_LANE=1)\n";
  } else if (competitive_race && !kissat_seed_parsed.has_value()) {
    std::cerr << "c kissat-seed-lane disabled (invalid SYNSAT_KISSAT_SEED '"
              << kissat_seed_raw
              << "': expected an integer in [0, 2147483647])\n";
  }
  if (competitive_race && kissat_proof_preference_killed) {
    std::cerr << "c kissat-proof-preference disabled "
                 "(SYNSAT_NO_KISSAT_PROOF_PREFERENCE=1)\n";
  }

  synsat::CnfInputStream file;
  std::istream* input = &std::cin;
  const auto& output_path = lrup_path.empty() ? proof_path : lrup_path;
  if (!input_path.empty()) {
    std::string cnf_error;
    if (!synsat::open_cnf(solve_path.c_str(), file, cnf_error)) {
      std::cerr << cnf_error << '\n';
      return 2;
    }
    // Compare file identities so relative paths, links and case aliases
    // cannot cause the proof writer to truncate the original formula.
    if (!output_path.empty() && std::filesystem::exists(output_path) &&
        std::filesystem::equivalent(input_path, output_path))
      throw std::invalid_argument("proof output would overwrite the input CNF");
    if (!cube_lrup_path.empty() && std::filesystem::exists(cube_lrup_path) &&
        std::filesystem::equivalent(input_path, cube_lrup_path))
      throw std::invalid_argument("cube LRUP output would overwrite the input CNF");
    input = &file;
  }

  synsat::Solver solver;
  // --time-limit: interrupts the sequential solver (the interrupt flag is
  // sticky, so one raised while parsing still stops the solve); cube and
  // competitive search get the remaining time as their own deadline, and
  // this watchdog still bounds the sequential fallback after an Unknown
  // from competitive search. Declared after the solver, so the watchdog
  // thread ends before the solver goes away.
  const auto started = std::chrono::steady_clock::now();
  std::shared_ptr<ProgressReporter> progress_reporter;
  synsat::ProgressCallback progress_callback;
  if (progress_enabled) {
    progress_reporter = std::make_shared<ProgressReporter>(
        started, time_limit, environment_is_set("NO_COLOR"));
    progress_callback = [reporter = progress_reporter](const synsat::Stats& stats) {
      reporter->publish(stats);
    };
  }
  competitive.progress_callback = progress_callback;
  cubes.progress_callback = progress_callback;
  struct Watchdog {
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false;
    std::thread thread;
    void halt() {
      { std::lock_guard<std::mutex> lock(mutex); stop = true; }
      wake.notify_all();
      if (thread.joinable()) thread.join();
    }
    ~Watchdog() { halt(); }
  } watchdog;
  const auto configure = [&](synsat::Solver& target) {
    target.set_reduce_policy(policy);
    if (reduce_interval) target.set_reduce_interval(reduce_interval);
    if (reduce_increment) target.set_reduce_increment(reduce_increment);
    target.set_arena_watch_order(arena_order);
    target.set_trail_reuse(reuse_trail);
    target.set_restart_policy(restart);
    target.set_initial_polarity(initial_polarity);
    if (!initial_phases.empty()) target.set_initial_phases(initial_phases);
    if (vmtf) target.set_decision_heuristic(synsat::DecisionHeuristic::Vmtf);
    target.set_reason_bumping(bump_reasons);
    target.set_synthesis_branching(synthesis_branching);
    target.set_clause_subsumption(clause_subsumption);
    target.set_binary_implication_simplification(binary_implication_simplification);
    target.set_blocking_literals(blocking_literals);
    target.set_clause_shrinking(clause_shrinking);
    target.set_binary_strengthening_limits(strengthening);
    target.set_inprocessing(inprocess);
    if (inprocess_interval) target.set_inprocess_interval(inprocess_interval);
    target.set_rephase_kissat(rephase_kissat);
    if (mode_switching) {
      target.set_mode_variant(mode_focused_vmtf, mode_stable_only);
      target.set_mode_switching(true);
      // Longer first focused phase, VSIDS-focused variant only: measured
      // mrpp default 196,642c at 5000 vs 223,895c at 1000 (10.2s -> 6.6s;
      // randxor/clique neutral). The VMTF trajectory is measured best at
      // the library-default 1000 (296,571c at 5000 vs 162,329c pre-fc5000);
      // competitive seqbest already resets to 1000 explicitly.
      if (!mode_focused_vmtf) target.set_first_mode_phase_conflicts(5000);
    }
    // set_mode_switching recomputes vmtf_, erasing the call above; re-apply
    // so explicit --vmtf is a transient first phase (persistent if no modes).
    if (vmtf) target.set_decision_heuristic(synsat::DecisionHeuristic::Vmtf);
    if (inprocess_anytime) target.set_inprocess_anytime(true);
    if (seed) target.set_seed(seed);
    if (cold_restart_interval) target.set_cold_restart_interval(cold_restart_interval);
    if (conflict_limit) target.set_limits(conflict_limit, 0);
    if (stall_inprocess) target.set_stall_inprocess(true);
    target.set_phase_timing(phase_timing);
    if (progress_callback) target.set_progress_callback(progress_callback);
  };
  // Recording gate for the verdict tier: set by configure_proof() from the
  // exact enable condition used there, so a plain sequential UNSAT with no
  // proof file and no --certified (nothing recorded) cannot claim
  // proof-backed. Winning paths that never call configure_proof() (cube
  // search, the competitive race, transforms solving a rewritten CNF) leave
  // this false and are tiered by their own certificate/branch below.
  bool proof_recording_enabled = false;
  const auto configure_proof = [&] {
    configure(solver);
    // Internal recording under --certified even with no proof file: DRUP
    // recording is enabled and never written out (the verdict print
    // below only writes when output_path is non-empty). LRUP mode stays
    // mutually exclusive with DRUP, exactly as for an explicit --lrup.
    proof_recording_enabled = !lrup_path.empty() || !proof_path.empty() || certified;
    solver.set_proof_enabled(lrup_path.empty() && (!proof_path.empty() || certified));
    if (!lrup_path.empty()) solver.enable_lrup();
    // Time proof recording (and search, exclusive of recording) whenever
    // recording is on, so stats-json proof_record_ns/search_ns decompose
    // a proof run instead of reporting a structural 0 (the ElapsedTimer
    // sinks stay null while proof_timing_ is off). Plain bool setter:
    // safe before clauses are added, exactly like enable_lrup() above.
    solver.set_proof_timing(proof_recording_enabled);
  };
  const auto reserve = [&](int count) {
    if (count > 0) solver.set_variable_scope(std::min(count, kHeaderReserveCap), {});
  };
  int variables = 0;
  // Verdict formula binding (see Verdict above). Each dispatch branch
  // records the id of the formula it parsed/solved here: the parsed CNF
  // is formula_id_solved, and also formula_id_original unless the
  // sequential symmetry rewrite is in effect (the parsed stream is then
  // the rewritten file and the original is bound at verdict assembly
  // from input_path). Transform sub-paths that solve a rewritten CNF
  // overwrite formula_id_solved with that CNF's id. The plain sequential
  // branch streams clauses straight into the solver, so it hashes them
  // into plain_formula_id_builder as they pass instead of materializing
  // a second copy of the formula.
  std::string verdict_formula_id_original;
  std::string verdict_formula_id_solved;
  synsat::FormulaIdBuilder plain_formula_id_builder;
  synsat::CnfSearchResult candidate;
  synsat::CubeSearchResult cube_result;
  auto result = synsat::Result::Unknown;
  bool used_candidate = false;
  // Set when a verified kissat-proof-lane win was emitted to --proof in
  // the competitive branch below (file already written + re-checked):
  // the verdict print must not overwrite it with the sequential
  // solver's (empty) proof, and proof_emitted reports it.
  bool kissat_proof_emitted = false;
  // Step-1 retain emissions (competitive branch): a verified Farkas
  // certificate text, or a GF(2) builder proof, was written to the
  // requested proof path and the written bytes re-checked caller-side.
  // Both suppress the sequential-solver overwrite at emission below
  // (the sequential Solver never ran on the used-candidate path).
  // Farkas keeps proof_emitted=false (D1b: the file is a Farkas
  // certificate, not DRUP/LRUP); GF(2) extends proof_recorded.
  bool farkas_cert_emitted = false;
  bool gf2_proof_emitted = false;
  bool xor_gauss_refuted = false;
  // Sequential GF(2) Tier-C outcome (no-proof branch only): set solely
  // from a build_gf2_tierc_certificate checker PASS, bound at the branch
  // to verdict_formula_id_original and re-gated at verdict assembly. The
  // candidate (competitive) counterpart lives on CnfSearchResult.
  bool xor_gauss_gf2_verified = false;
  std::string xor_gauss_gf2_id;
  std::string xor_gauss_gf2_system;
  std::size_t xor_gauss_gf2_dependency = 0;
  std::uint64_t xor_gauss_gf2_work = 0;
  bool xor_gauss_proved = false;  // prim LRUP proof built + self-checked
  bool xor_gauss_super_proved = false;  // super DEFINE+GAUSS text, self-checked
  std::string xor_gauss_super_text;
  synsat::LrupLog xor_gauss_proof;
  std::size_t xor_gauss_proof_inputs = 0;
  bool feature_applied = false;            // a transformed CNF was actually solved
  bool feature_transformed_refuted = false;  // the transformed CNF was UNSAT
  synsat::CnfFormula feature_original_clauses;
  int feature_original_variables = 0;
  int feature_original_maxvar = 0;
  bool binary_applied = false;             // a factored CNF was actually solved
  bool binary_transformed_refuted = false;  // the factored CNF was UNSAT
  synsat::CnfFormula binary_original_clauses;
  int binary_original_variables = 0;
  int binary_original_maxvar = 0;
  int symmetry_original_variables = 0;  // declared count of the --symmetry input
  // --kissat-wrapper slice accounting (defaults keep every wrapper-off
  // path byte-identical: no line below fires unless kissat_wrapper).
  bool kwrap_satsuma_refuted = false;  // slice B accepted refutation (unverified)
  bool kwrap_kissat_refuted = false;   // main kissat accepted UNSAT (unverified)
  bool kwrap_have_model = false;       // slice C / kissat verified SAT model
  std::vector<int> kwrap_model;
  std::string kwrap_winning_slice = "none";
  std::string kwrap_gf2_outcome = "not-run";
  std::string kwrap_satsuma_outcome = "not-run";
  std::string kwrap_feature_outcome = "not-run";
  std::string kwrap_kissat_outcome = "not-run";
  std::string kwrap_plain_outcome = "not-run";
  double kwrap_gf2_budget = 0, kwrap_satsuma_budget = 0, kwrap_feature_budget = 0;
  double kwrap_gf2_seconds = 0, kwrap_satsuma_seconds = 0, kwrap_feature_seconds = 0;
  double kwrap_kissat_seconds = 0, kwrap_plain_seconds = 0;
  // GE harvest accumulator for main-direct analyze_xor_gauss calls
  // (round2-05 s2); merged into the reported stats copy at emission.
  synsat::Stats xor_gauss_ge;
  // LP-guidance prototype state (plain sequential branch only; the
  // env gate is read once here and never acted on elsewhere).
  const bool lp_guide_enabled = environment_string("SYNSAT_LP_GUIDE") == "1";
  bool lp_guide_attempted = false;
  double lp_guide_seconds = 0.0;
  std::size_t lp_guide_vars = 0, lp_guide_template_rows = 0,
              lp_guide_fractional = 0, lp_guide_phases = 0;
  std::string lp_guide_status, lp_guide_reason;
  const auto add_xor_ge = [&](const synsat::XorGaussResult& g) {
    xor_gauss_ge.ge_rows_touched += g.ge_rows_touched;
    xor_gauss_ge.ge_row_entries_scanned += g.ge_row_entries_scanned;
    xor_gauss_ge.ge_wordops += g.ge_wordops;
    xor_gauss_ge.ge_det_visits_prim += g.ge_det_visits_prim;
    xor_gauss_ge.ge_det_visits_win += g.ge_det_visits_win;
    xor_gauss_ge.ge_abstain_cap_visits_prim += g.ge_abstain_cap_visits_prim;
    xor_gauss_ge.ge_abstain_cap_visits_win += g.ge_abstain_cap_visits_win;
    xor_gauss_ge.ge_abstain_matrix_cap += g.ge_abstain_matrix_cap;
  };
  bool parsed;
  if (time_limit > 0 && !use_cubes) {
    watchdog.thread = std::thread([&] {
      std::unique_lock<std::mutex> lock(watchdog.mutex);
      if (!watchdog.wake.wait_for(lock, std::chrono::duration<double>(time_limit),
                                  [&] { return watchdog.stop; }))
        solver.interrupt();
    });
  }
  if (symmetry_refuted) {
    parsed = true;
    result = synsat::Result::Unsat;
  } else if (kissat_wrapper) {
    // Sequential one-core wrapper (see --help): slice A xor-gauss GF(2)
    // attempt, slice B satsuma refutation-only attempt, slice C
    // pair-feature attempt, then stock kissat on the ORIGINAL cnf with
    // the remaining budget, then plain sequential CDCL on the original
    // clauses. Every slice is capped by its env budget AND by the
    // remaining --time-limit (accounted from `started`); a slice that
    // produces no accepted verdict falls through to the next. Accepted
    // verdicts: slice-A verified proof (attempted by default inside the
    // remaining GF(2) slice budget when no proof is requested, and
    // unbounded exactly as the sequential --xor-gauss path under
    // --lrup/--certified) or, only when the builder could not be
    // attempted at all (SYNSAT_KWRAP_GF2_PROOF=0, or analysis consumed
    // the whole slice), the Wave-92 unverified GF(2) refutation;
    // slice-B/C
    // refutations and kissat UNSAT unverified (discarded and re-solved
    // with proof recording under proof_backed_required); slice-C and
    // kissat SAT only with a model verified against the original
    // clauses. The xor_gauss_*/feature_transformed_refuted flags are
    // reused so the existing trust-tier and proof-output logic applies.
    synsat::CnfFormula cnf;
    parsed = read_dimacs(*input, variables, [](int) {},
                         [&](const auto& c) { cnf.push_back(c); });
    if (parsed) {
      verdict_formula_id_original = synsat::formula_id_hex(variables, cnf);
      verdict_formula_id_solved = verdict_formula_id_original;
      const auto kwrap_remaining = [&]() -> double {
        if (time_limit <= 0) return std::numeric_limits<double>::infinity();
        return time_limit - std::chrono::duration<double>(
                                std::chrono::steady_clock::now() - started)
                                .count();
      };
      const auto kwrap_budget_for = [&](double slice_seconds) -> double {
        const double remaining = kwrap_remaining();
        if (remaining <= 0) return 0;
        return std::min(slice_seconds, remaining);
      };
      const auto kwrap_deadline_for = [](double budget) {
        return std::chrono::steady_clock::now() +
               std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                   std::chrono::duration<double>(budget));
      };
      struct KwrapTemporaryFile {
        std::filesystem::path path;
        ~KwrapTemporaryFile() {
          std::error_code ignored;
          if (!path.empty()) std::filesystem::remove(path, ignored);
        }
      };
      KwrapTemporaryFile kwrap_temp_input;
      KwrapTemporaryFile kwrap_satsuma_output;
      // Original CNF path for the external slices (no rewrite): the
      // decompressed temp file for gzip input, the named input file
      // otherwise. Stdin has no file, so the parsed clauses are written
      // to a temp DIMACS once and reused for both external slices.
      std::string kwrap_original_path;
      if (file.is_temporary_file()) {
        kwrap_original_path = file.temp_path().string();
      } else if (!input_path.empty()) {
        kwrap_original_path = input_path;
      } else {
        // Exclusive-create (temp_file.hpp): fresh-name retries inside
        // the helper; on exhaustion kwrap_temp_input.path holds the last
        // candidate for the error message below.
        std::FILE* kwrap_raw_input = nullptr;
        if (!synsat::create_exclusive_temp_file(
                "synsat-kwrap-input-", ".cnf", kwrap_temp_input.path,
                kwrap_raw_input))
          throw std::runtime_error("cannot write wrapper temp CNF in " +
                                   kwrap_temp_input.path.string());
        const bool kwrap_wrote =
            synsat::write_dimacs_to_file(kwrap_raw_input, variables, cnf);
        const bool kwrap_closed = std::fclose(kwrap_raw_input) == 0;
        if (!kwrap_wrote)
          throw std::runtime_error("cannot write wrapper temp CNF in " +
                                   kwrap_temp_input.path.string());
        if (!kwrap_closed)
          throw std::runtime_error("cannot finish wrapper temp CNF in " +
                                   kwrap_temp_input.path.string());
        kwrap_original_path = kwrap_temp_input.path.string();
      }
      bool kwrap_done = false;
      // Slice A: xor-gauss GF(2) attempt. analyze_xor_gauss has a hard
      // cooperative deadline (expiry discards partial results); the proof
      // builders share the same cooperative deadline
      // (XorGaussProofOptions::deadline: polls in their hot loops and in
      // the in-core self-check), so with no proof requested a refutation
      // is now proof-backed whenever build+check fit the REMAINING slice
      // budget (SYNSAT_KWRAP_GF2_S totals analysis + build). A builder
      // that times out or fails yields NO verdict from slice A and falls
      // through to slice B, exactly as an unproved refutation does under
      // a proof request. The only unverified accept left in default mode
      // is a builder that could not be ATTEMPTED at all
      // (SYNSAT_KWRAP_GF2_PROOF=0, or analysis consumed the whole slice):
      // the Wave-92 fast accept, still hard-bounded. Under a proof
      // request (--lrup*/--certified) the builders run with NO deadline
      // exactly as in Wave 92, so those semantics/outputs are unchanged.
      {
        kwrap_gf2_budget = kwrap_budget_for(kwrap_gf2_slice);
        if (kwrap_gf2_budget <= 0) {
          kwrap_gf2_outcome = "skipped-budget";
        } else {
          const auto slice_started = std::chrono::steady_clock::now();
          const auto slice_deadline = kwrap_deadline_for(kwrap_gf2_budget);
          const synsat::XorGaussResult gauss =
              synsat::analyze_xor_gauss(cnf, 0, 6, 200000, slice_deadline);
          kwrap_gf2_seconds = std::chrono::duration<double>(
                                  std::chrono::steady_clock::now() - slice_started)
                                  .count();
          add_xor_ge(gauss);
          if (gauss.inconsistent) {
            bool proved = false;
            bool builder_attempted = false;
            bool builder_timed_out = false;
            bool builder_unavailable = false;
            std::string builder_failure;
            const bool try_builder = proof_backed_required || kwrap_gf2_proof;
            synsat::XorGaussProofOptions proof_options;
            if (try_builder && !proof_backed_required) {
              if (std::chrono::steady_clock::now() >= slice_deadline) {
                builder_unavailable = true;  // analysis consumed the slice
              } else {
                proof_options.deadline = slice_deadline;
              }
            }
            if (try_builder && !builder_unavailable && gauss.prim_inconsistent) {
              builder_attempted = true;
              const auto proof_started = std::chrono::steady_clock::now();
              synsat::XorGaussProofResult built =
                  synsat::build_xor_gauss_prim_proof(cnf, proof_options);
              const double proof_seconds =
                  std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                proof_started)
                      .count();
              kwrap_gf2_seconds += proof_seconds;
              std::cerr << "c kissat-wrapper gf2 prim proof available="
                        << (built.proof_available ? 1 : 0)
                        << " seconds=" << proof_seconds << '\n';
              if (built.proof_available) {
                xor_gauss_proof = std::move(built.proof);
                xor_gauss_proved = true;
                xor_gauss_proof_inputs = cnf.size();
                proved = true;
              } else {
                builder_timed_out = built.deadline_exceeded;
                builder_failure = built.failure;
              }
            } else if (try_builder && !builder_unavailable &&
                       !gauss.prim_inconsistent && !lrup_binary) {
              builder_attempted = true;
              const auto proof_started = std::chrono::steady_clock::now();
              synsat::XorGaussSuperProofResult built =
                  synsat::build_xor_gauss_super_proof(cnf, proof_options, variables);
              const double proof_seconds =
                  std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                proof_started)
                      .count();
              kwrap_gf2_seconds += proof_seconds;
              std::cerr << "c kissat-wrapper gf2 super proof available="
                        << (built.proof_available ? 1 : 0)
                        << " seconds=" << proof_seconds << '\n';
              if (built.proof_available) {
                xor_gauss_super_text = std::move(built.text);
                xor_gauss_super_proved = true;
                proved = true;
              } else {
                builder_timed_out = built.deadline_exceeded;
                builder_failure = built.failure;
              }
            } else if (try_builder && !proof_backed_required &&
                       !gauss.prim_inconsistent && lrup_binary) {
              // Super-only refutation, binary LRUP selected but no proof
              // actually required (bare --lrup-binary): no applicable
              // in-core builder result can be claimed as a binary proof,
              // so this takes the builder-unavailable fast accept below.
              builder_unavailable = true;
            }
            if (proved) {
              result = synsat::Result::Unsat;
              kwrap_gf2_outcome = gauss.prim_inconsistent ? "proved-prim" : "proved-super";
              kwrap_winning_slice = "gf2";
              kwrap_done = true;
            } else if (proof_backed_required) {
              kwrap_gf2_outcome = "refuted-unproved-discarded";
              std::cerr << "c kissat-wrapper gf2 refutation discarded (proof "
                           "required, no verified proof built)\n";
            } else if (!builder_attempted) {
              // Wave-92 unverified accept: proof-by-default env-killed, or
              // no slice budget remained to attempt the builder.
              xor_gauss_refuted = true;
              result = synsat::Result::Unsat;
              kwrap_gf2_outcome = "refuted";
              kwrap_winning_slice = "gf2";
              kwrap_done = true;
            } else {
              kwrap_gf2_outcome = builder_timed_out
                                      ? "refuted-proof-timeout-discarded"
                                      : "refuted-proof-discarded";
              std::cerr << "c kissat-wrapper gf2 refutation discarded "
                           "(proof-by-default builder "
                        << (builder_timed_out ? "timed out in slice budget"
                                              : "failed");
              if (!builder_failure.empty())
                std::cerr << ": " << builder_failure;
              std::cerr << ")\n";
            }
          } else {
            kwrap_gf2_outcome = "no-refutation";
          }
        }
        std::cerr << "c kissat-wrapper slice=gf2 outcome=" << kwrap_gf2_outcome
                  << " seconds=" << kwrap_gf2_seconds
                  << " budget=" << kwrap_gf2_budget << '\n';
      }
      // Slice B: satsuma fix, refutation-only. Hard external timeout
      // (run_external kills the subprocess tree); success iff satsuma
      // started cleanly and its output contains an empty clause (the
      // sequential --symmetry detection: a lone empty clause written
      // when satsuma refutes the formula itself). Unverified tier;
      // discarded under a proof requirement.
      if (!kwrap_done) {
        kwrap_satsuma_budget = kwrap_budget_for(kwrap_satsuma_slice);
        if (kwrap_satsuma_budget <= 0) {
          kwrap_satsuma_outcome = "skipped-budget";
        } else if (!resolve_satsuma()) {
          kwrap_satsuma_outcome = "unavailable";
        } else {
          // Exclusive pre-create (temp_file.hpp), as for the sequential
          // --symmetry output above; on loop exhaustion the last
          // candidate stays in the path and the run below fails/logs
          // exactly as the old unconditional assignment did.
          (void)synsat::create_exclusive_temp_file(
              "synsat-kwrap-satsuma-", ".cnf", kwrap_satsuma_output.path);
          const synsat::ExternalRun run =
              synsat::run_external({satsuma_path, "fix", "--file",
                                    kwrap_original_path, "--out-file",
                                    kwrap_satsuma_output.path.string()},
                                   kwrap_satsuma_budget);
          kwrap_satsuma_seconds = run.seconds;
          bool refuted = false;
          if (!run.started) kwrap_satsuma_outcome = "could-not-start";
          else if (run.timed_out) kwrap_satsuma_outcome = "timeout";
          else if (run.exit_code != 0) kwrap_satsuma_outcome = "failed";
          else {
            std::error_code size_error;
            const auto output_size =
                std::filesystem::file_size(kwrap_satsuma_output.path, size_error);
            if (!size_error && output_size < 4096) {
              std::ifstream small(kwrap_satsuma_output.path, std::ios::binary);
              int declared = 0;
              bool empty = false;
              if (read_dimacs(small, declared, [](int) {},
                              [&](const auto& c) { empty = empty || c.empty(); }))
                refuted = empty;
            }
            kwrap_satsuma_outcome = refuted ? "refuted" : "no-refutation";
          }
          if (refuted && !proof_backed_required) {
            kwrap_satsuma_refuted = true;
            result = synsat::Result::Unsat;
            kwrap_winning_slice = "satsuma";
            kwrap_done = true;
            // The solved formula here is satsuma's rewritten output
            // (still on disk in kwrap_satsuma_output), not the original.
            std::ifstream solved_stream(kwrap_satsuma_output.path,
                                        std::ios::binary);
            const std::string solved_id =
                formula_id_from_stream(solved_stream);
            if (!solved_id.empty()) verdict_formula_id_solved = solved_id;
          } else if (refuted) {
            kwrap_satsuma_outcome = "refuted-discarded-proof";
            std::cerr << "c kissat-wrapper satsuma refutation discarded (proof "
                         "required)\n";
          }
        }
        std::cerr << "c kissat-wrapper slice=satsuma outcome="
                  << kwrap_satsuma_outcome
                  << " seconds=" << kwrap_satsuma_seconds
                  << " budget=" << kwrap_satsuma_budget << '\n';
      }
      // Slice C: pair-feature attempt. analyze_feature_transform has
      // the same cooperative deadline API as slice A; the transformed
      // solve runs on a throwaway Solver interrupted at the slice
      // deadline by a timer thread (the repair pattern below), so a
      // timeout here never pollutes the plain fallback's solver. A
      // transformed SAT is accepted only with a model verified against
      // the original clauses (repair solve inside the same slice when
      // the projected model is partial); a transformed UNSAT is
      // unverified and discarded under a proof requirement.
      if (!kwrap_done) {
        kwrap_feature_budget = kwrap_budget_for(kwrap_feature_slice);
        if (kwrap_feature_budget <= 0) {
          kwrap_feature_outcome = "skipped-budget";
        } else {
          const auto slice_started = std::chrono::steady_clock::now();
          const auto slice_deadline = kwrap_deadline_for(kwrap_feature_budget);
          const synsat::FeatureTransformResult feature =
              synsat::analyze_feature_transform(cnf, variables, slice_deadline);
          kwrap_feature_seconds = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - slice_started)
                                      .count();
          kwrap_feature_outcome = "no-transform";
          if (feature.has_transform) {
            if (!dump_transformed_cnf_path.empty())
              dump_transformed_clauses(feature.transformed,
                                       feature.transformed_vars);
            const auto solve_bounded_before =
                [](synsat::Solver& target,
                   std::chrono::steady_clock::time_point deadline) {
                  if (std::chrono::steady_clock::now() >= deadline)
                    return synsat::Result::Unknown;
                  std::mutex timer_mutex;
                  std::condition_variable timer_wake;
                  bool timer_done = false;
                  std::thread timer([&] {
                    std::unique_lock<std::mutex> lock(timer_mutex);
                    if (!timer_wake.wait_until(lock, deadline,
                                               [&] { return timer_done; }))
                      target.interrupt();
                  });
                  struct KwrapTimerGuard {
                    std::thread& timer;
                    std::mutex& mutex;
                    std::condition_variable& wake;
                    bool& done;
                    ~KwrapTimerGuard() {
                      if (!timer.joinable()) return;
                      { std::lock_guard<std::mutex> lock(mutex); done = true; }
                      wake.notify_all();
                      timer.join();
                    }
                  } guard{timer, timer_mutex, timer_wake, timer_done};
                  const synsat::Result solved = target.solve();
                  { std::lock_guard<std::mutex> lock(timer_mutex); timer_done = true; }
                  timer_wake.notify_all();
                  if (timer.joinable()) timer.join();
                  return solved;
                };
            synsat::Solver feat_solver;
            configure(feat_solver);
            if (feature.transformed_vars > 0)
              feat_solver.set_variable_scope(
                  std::min(feature.transformed_vars, kHeaderReserveCap), {});
            for (const auto& clause : feature.transformed)
              feat_solver.add_clause(clause);
            const synsat::Result feature_result =
                solve_bounded_before(feat_solver, slice_deadline);
            if (feature_result == synsat::Result::Unsat) {
              if (!proof_backed_required) {
                feature_transformed_refuted = true;
                result = synsat::Result::Unsat;
                kwrap_feature_outcome = "refuted";
                kwrap_winning_slice = "feature";
                kwrap_done = true;
                verdict_formula_id_solved = synsat::formula_id_hex(
                    feature.transformed_vars, feature.transformed);
              } else {
                kwrap_feature_outcome = "refuted-discarded-proof";
              }
            } else if (feature_result == synsat::Result::Sat) {
              int orig_maxvar = 0;
              for (const auto& clause : cnf)
                for (const int literal : clause) {
                  const int variable = literal < 0 ? -literal : literal;
                  if (variable > orig_maxvar) orig_maxvar = variable;
                }
              std::vector<std::int8_t> value(
                  static_cast<std::size_t>(orig_maxvar) + 1, 0);
              std::vector<char> present(
                  static_cast<std::size_t>(orig_maxvar) + 1, 0);
              for (const auto& clause : cnf)
                for (const int literal : clause) {
                  const int variable = literal < 0 ? -literal : literal;
                  if (variable <= orig_maxvar) present[variable] = 1;
                }
              std::vector<int> projected;
              for (const int literal : feat_solver.model()) {
                const int variable = literal < 0 ? -literal : literal;
                if (variable < 1 || variable > orig_maxvar) continue;
                value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
                projected.push_back(literal);
              }
              const auto satisfies_original = [&] {
                for (const auto& clause : cnf) {
                  bool hit = false;
                  for (const int literal : clause) {
                    const std::int8_t v = value[static_cast<std::size_t>(
                        literal < 0 ? -literal : literal)];
                    if ((literal > 0 && v > 0) || (literal < 0 && v < 0)) {
                      hit = true;
                      break;
                    }
                  }
                  if (!hit) return false;
                }
                return true;
              };
              bool satisfied = satisfies_original();
              if (!satisfied &&
                  std::chrono::steady_clock::now() < slice_deadline) {
                synsat::Solver repair;
                configure(repair);
                if (variables > 0)
                  repair.set_variable_scope(
                      std::min(variables, kHeaderReserveCap), {});
                for (const auto& clause : cnf) repair.add_clause(clause);
                for (const int literal : projected) {
                  const int variable = literal < 0 ? -literal : literal;
                  if (variable >= 1 && variable <= orig_maxvar && present[variable])
                    repair.add_clause(std::vector<int>{literal});
                }
                if (solve_bounded_before(repair, slice_deadline) ==
                    synsat::Result::Sat) {
                  projected.clear();
                  std::fill(value.begin(), value.end(), 0);
                  for (const int literal : repair.model()) {
                    const int variable = literal < 0 ? -literal : literal;
                    if (variable < 1 || variable > orig_maxvar) continue;
                    value[static_cast<std::size_t>(variable)] =
                        literal > 0 ? 1 : -1;
                    projected.push_back(literal);
                  }
                  satisfied = satisfies_original();
                }
              }
              if (satisfied) {
                kwrap_model = std::move(projected);
                kwrap_have_model = true;
                result = synsat::Result::Sat;
                kwrap_feature_outcome = "sat-verified";
                kwrap_winning_slice = "feature";
                kwrap_done = true;
                verdict_formula_id_solved = synsat::formula_id_hex(
                    feature.transformed_vars, feature.transformed);
              } else {
                kwrap_feature_outcome = "sat-unverified-discarded";
              }
            } else {
              kwrap_feature_outcome = "timeout";
            }
            kwrap_feature_seconds = std::chrono::duration<double>(
                                        std::chrono::steady_clock::now() -
                                        slice_started)
                                        .count();
          }
        }
        std::cerr << "c kissat-wrapper slice=feature outcome="
                  << kwrap_feature_outcome
                  << " seconds=" << kwrap_feature_seconds
                  << " budget=" << kwrap_feature_budget << '\n';
      }
      // Main slice: stock kissat on the original CNF path (no rewrite,
      // no --factor=false proof capture), remaining budget as the
      // external timeout (0 = unlimited). Resolution shares the lane
      // resolver above (--kissat, beside exe, $SYNSAT_KISSAT, PATH).
      // SAT is accepted only with a model verified against the
      // original clauses; UNSAT is unverified (discarded + re-solved
      // with proof recording under proof_backed_required). Every
      // failure mode (unavailable/could-not-start/timeout/parse/exit
      // mismatch/UNKNOWN/invalid model) falls through to plain CDCL.
      if (!kwrap_done) {
        const bool kissat_resolved = resolve_kissat();
        const double remaining = kwrap_remaining();
        if (!kissat_resolved) {
          kwrap_kissat_outcome = "unavailable";
          std::cerr << "c kissat-wrapper kissat unavailable (not found "
                       "(searched beside exe, $SYNSAT_KISSAT, PATH)); falling "
                       "through to plain sequential CDCL\n";
        } else if (remaining <= 0) {
          kwrap_kissat_outcome = "skipped-budget";
        } else {
          std::size_t capture_cap = std::size_t{8} * 1024 * 1024;
          if (variables > 0 && variables <= (1 << 24))
            capture_cap += static_cast<std::size_t>(variables) * 16;
          const std::size_t kCaptureCapMax = std::size_t{256} * 1024 * 1024;
          if (capture_cap > kCaptureCapMax) capture_cap = kCaptureCapMax;
          const double timeout_seconds =
              std::isfinite(remaining) ? remaining : 0;
          const synsat::ExternalRun run =
              synsat::run_external_capture({kissat_path, "-q", kwrap_original_path},
                                           timeout_seconds, capture_cap);
          kwrap_kissat_seconds = run.seconds;
          if (!run.started) {
            kwrap_kissat_outcome = "could-not-start";
          } else if (run.timed_out) {
            kwrap_kissat_outcome = "timeout";
          } else if (run.stdout_truncated) {
            kwrap_kissat_outcome = "output-truncated";
          } else {
            synsat::Result status = synsat::Result::Unknown;
            std::vector<int> model;
            if (!parse_kissat_wrapper_output(run.stdout_text, variables, status,
                                             model)) {
              kwrap_kissat_outcome = "parse-failed";
            } else if (run.exit_code !=
                       (status == synsat::Result::Sat    ? 10
                        : status == synsat::Result::Unsat ? 20
                                                           : 0)) {
              kwrap_kissat_outcome = "exit-mismatch";
            } else if (status == synsat::Result::Unknown) {
              kwrap_kissat_outcome = "unknown";
            } else if (status == synsat::Result::Sat) {
              if (kwrap_model_satisfies(cnf, model)) {
                kwrap_model = std::move(model);
                kwrap_have_model = true;
                result = synsat::Result::Sat;
                kwrap_kissat_outcome = "sat-verified";
                kwrap_winning_slice = "kissat";
                kwrap_done = true;
              } else {
                kwrap_kissat_outcome = "sat-invalid-discarded";
              }
            } else if (!proof_backed_required) {
              kwrap_kissat_refuted = true;
              result = synsat::Result::Unsat;
              kwrap_kissat_outcome = "refuted";
              kwrap_winning_slice = "kissat";
              kwrap_done = true;
            } else {
              kwrap_kissat_outcome = "refuted-discarded-proof";
              std::cerr << "c kissat-wrapper kissat UNSAT discarded (proof "
                           "required); re-solving with proof recording\n";
            }
          }
        }
        std::cerr << "c kissat-wrapper slice=kissat outcome="
                  << kwrap_kissat_outcome << " seconds=" << kwrap_kissat_seconds
                  << " kissat=" << kissat_path << '\n';
      }
      // Plain sequential fallback on the original clauses with the
      // remaining budget (the global watchdog bounds this solve). This
      // is also the resolution path for a discarded unverified UNSAT
      // under proof_backed_required (configure_proof enables recording
      // exactly as on the plain sequential path).
      if (!kwrap_done) {
        if (kwrap_remaining() <= 0.001) {
          kwrap_plain_outcome = "skipped-budget";
          result = synsat::Result::Unknown;
        } else {
          configure_proof();
          reserve(variables);
          for (const auto& clause : cnf) solver.add_clause(clause);
          const auto plain_started = std::chrono::steady_clock::now();
          result = solver.solve();
          kwrap_plain_seconds = std::chrono::duration<double>(
                                    std::chrono::steady_clock::now() - plain_started)
                                    .count();
          kwrap_plain_outcome =
              result == synsat::Result::Sat    ? "sat"
              : result == synsat::Result::Unsat ? "unsat"
                                                 : "unknown";
          if (result == synsat::Result::Sat || result == synsat::Result::Unsat)
            kwrap_winning_slice = "plain";
        }
        std::cerr << "c kissat-wrapper slice=plain outcome=" << kwrap_plain_outcome
                  << " seconds=" << kwrap_plain_seconds << '\n';
      }
      std::cerr << "c kissat-wrapper winning_slice=" << kwrap_winning_slice
                << " result=" << (result == synsat::Result::Sat ? "sat"
                                       : result == synsat::Result::Unsat ? "unsat"
                                                                          : "unknown")
                << '\n';
    }
  } else if (xor_gauss || feature_transform || binary_factor) {
    synsat::CnfFormula cnf;
    parsed = read_dimacs(*input, variables, [](int) {}, [&](const auto& c) { cnf.push_back(c); });
    if (parsed) {
      // With --symmetry the parsed stream is the rewritten file: it is
      // the solved formula, and the original is bound at verdict
      // assembly. Otherwise parsed == original (transform sub-paths
      // below overwrite the solved id with their rewritten CNF).
      verdict_formula_id_solved = synsat::formula_id_hex(variables, cnf);
      if (!symmetry_applied)
        verdict_formula_id_original = verdict_formula_id_solved;
      bool gauss_inconsistent = false;
      if (xor_gauss) {
        const auto gauss_started = std::chrono::steady_clock::now();
        const synsat::XorGaussResult gauss = synsat::analyze_xor_gauss(cnf);
        const double gauss_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - gauss_started).count();
        add_xor_ge(gauss);
        std::cout << "c xor-gauss blocks=" << gauss.blocks << " super_vars=" << gauss.super_vars
                  << " rank=" << gauss.rank << " prim_blocks=" << gauss.prim_blocks
                  << " prim_vars=" << gauss.prim_vars << " prim_rank=" << gauss.prim_rank
                  << " prim_inconsistent=" << (gauss.prim_inconsistent ? 1 : 0)
                  << " inconsistent=" << (gauss.inconsistent ? 1 : 0)
                  << " seconds=" << gauss_seconds << '\n';
        if (gauss.inconsistent) {
          if ((!lrup_path.empty() || certified) && gauss.prim_inconsistent) {
            // Prim-affine LRUP proof (text or binary; the builder self-checks
            // with check_lrup_steps before trusting it). On any failure or
            // cap: fall through to the proof-recording CDCL solve below, so
            // a proof-requested answer stays verified-or-UNKNOWN.
            const auto proof_started = std::chrono::steady_clock::now();
            synsat::XorGaussProofResult built =
                synsat::build_xor_gauss_prim_proof(cnf);
            const double proof_seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - proof_started)
                                             .count();
            std::cout << "c xor-gauss proof available="
                      << (built.proof_available ? 1 : 0)
                      << " dependency=" << built.dependency_size
                      << " resolvents=" << built.resolvents
                      << " seconds=" << proof_seconds << '\n';
            if (built.proof_available) {
              xor_gauss_proof = std::move(built.proof);
              xor_gauss_proved = true;
              xor_gauss_proof_inputs = cnf.size();
              gauss_inconsistent = true;
              result = synsat::Result::Unsat;
            } else {
              if (!built.failure.empty())
                std::cout << "c xor-gauss proof unavailable: " << built.failure
                          << "; falling back to proof-recording solve\n";
            }
          } else if ((!lrup_path.empty() || certified) && !gauss.prim_inconsistent &&
                     !lrup_binary) {
            // Super-only inconsistency with a text LRUP proof requested:
            // certify with a DEFINE+GAUSS text certificate (the builder
            // self-checks with the extended text checker before trusting
            // it). On any failure or cap: fall through to the
            // proof-recording CDCL solve below, so a proof-requested
            // answer stays verified-or-UNKNOWN. The competitive xor-gauss
            // specialist is unchanged (its wins stay UNVERIFIED).
            const auto proof_started = std::chrono::steady_clock::now();
            synsat::XorGaussSuperProofResult built =
                synsat::build_xor_gauss_super_proof(cnf, {}, variables);
            const double proof_seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - proof_started)
                                             .count();
            std::cout << "c xor-gauss super proof available="
                      << (built.proof_available ? 1 : 0)
                      << " dependency=" << built.dependency_size
                      << " supers=" << built.supers
                      << " bytes=" << built.text.size()
                      << " seconds=" << proof_seconds << '\n';
            if (built.proof_available) {
              xor_gauss_super_text = std::move(built.text);
              xor_gauss_super_proved = true;
              gauss_inconsistent = true;
              result = synsat::Result::Unsat;
            } else if (!built.failure.empty()) {
              std::cout << "c xor-gauss super proof unavailable: "
                        << built.failure
                        << "; falling back to proof-recording solve\n";
            }
          } else if (lrup_path.empty() && !certified) {
            // GF(2) Tier-C (integration prototype): with no proof file
            // requested, try the Tier-C producer + in-process checker
            // before the historical unverified accept. A checker PASS
            // bound to verdict_formula_id_original (set above from this
            // exact cnf; gated again at verdict assembly) is the ONLY
            // Tier-C proof-backed path and leaves xor_gauss_refuted unset.
            // Any abstention/rejection, or a symmetry rewrite (whose cnf
            // is not the original), falls through to the unverified
            // accept unchanged.
            bool tierc_proved = false;
            if (!symmetry_applied) {
              const auto tierc_started = std::chrono::steady_clock::now();
              const synsat::Gf2TierCResult tierc =
                  synsat::build_gf2_tierc_certificate(cnf);
              const double tierc_seconds =
                  std::chrono::duration<double>(
                      std::chrono::steady_clock::now() - tierc_started)
                      .count();
              std::cout << "c xor-gauss tierc available="
                        << (tierc.available ? 1 : 0)
                        << " system="
                        << (tierc.system.empty() ? "-" : tierc.system)
                        << " dependency=" << tierc.dependency_size
                        << " W=" << tierc.work
                        << " seconds=" << tierc_seconds << '\n';
              if (tierc.available && !verdict_formula_id_original.empty()) {
                tierc_proved = true;
                xor_gauss_gf2_verified = true;
                xor_gauss_gf2_id = verdict_formula_id_original;
                xor_gauss_gf2_system = tierc.system;
                xor_gauss_gf2_dependency = tierc.dependency_size;
                xor_gauss_gf2_work = tierc.work;
                gauss_inconsistent = true;
                result = synsat::Result::Unsat;
              } else if (!tierc.failure.empty()) {
                std::cout << "c xor-gauss tierc unavailable: " << tierc.failure
                          << "; unverified refutation\n";
              }
            }
            if (!tierc_proved) {
              xor_gauss_refuted = true;
              gauss_inconsistent = true;
              result = synsat::Result::Unsat;
            }
          }
          // Remaining case: a binary LRUP proof was requested but only the
          // window (super) system is inconsistent. The binary LRUP format
          // cannot express DEFINE+GAUSS steps (text-only in v1), so the
          // proof is unavailable and control falls through to the
          // proof-recording CDCL solve below (gauss_inconsistent stays
          // false) -- never an unverified refutation claimed as verified.
        }
      }
      if (!gauss_inconsistent && feature_transform) {
        const auto feature_started = std::chrono::steady_clock::now();
        const synsat::FeatureTransformResult feature =
            synsat::analyze_feature_transform(cnf, variables);
        const double feature_seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - feature_started).count();
        std::cout << "c feature-transform blocks=" << feature.blocks
                  << " supers=" << feature.supers << " feature="
                  << (feature.feature.empty() ? "none" : feature.feature)
                  << " clauses=" << feature.clauses_before << "->" << feature.clauses_after
                  << " seconds=" << feature_seconds << '\n';
        if (feature.has_transform) {
          // Solve the transformed CNF with the normal sequential solver.
          // Proof options were refused up front, so configure() (not
          // configure_proof()) is used: a proof would key to the transformed
          // clauses, not the original ones.
          feature_applied = true;
          verdict_formula_id_solved = synsat::formula_id_hex(
              feature.transformed_vars, feature.transformed);
          if (!dump_transformed_cnf_path.empty())
            dump_transformed_clauses(feature.transformed, feature.transformed_vars);
          feature_original_clauses = cnf;
          feature_original_variables = variables;
          for (const auto& clause : cnf)
            for (const int literal : clause) {
              const int variable = literal < 0 ? -literal : literal;
              if (variable > feature_original_maxvar) feature_original_maxvar = variable;
            }
          configure(solver);
          reserve(feature.transformed_vars);
          for (const auto& clause : feature.transformed) solver.add_clause(clause);
          result = solver.solve();
          if (result == synsat::Result::Unsat) feature_transformed_refuted = true;
        } else {
          configure_proof();
          reserve(variables);
          for (const auto& clause : cnf) solver.add_clause(clause);
          result = solver.solve();
        }
      }
      if (!gauss_inconsistent && binary_factor) {
        const auto binary_started = std::chrono::steady_clock::now();
        synsat::BinaryFactorOptions binary_options;
        binary_options.bound = binary_factor_bound;
        const auto binary_deadline =
            time_limit > 0
                ? binary_started +
                      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                          std::chrono::duration<double>(time_limit * 0.5))
                : std::chrono::steady_clock::time_point::max();
        const synsat::BinaryFactorResult factored = synsat::analyze_binary_factor(
            cnf, variables, binary_options, binary_deadline);
        const double binary_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - binary_started)
                .count();
        std::cout << "c binary-factor aux=" << factored.aux_vars
                  << " binary_clauses=" << factored.binary_before << "->"
                  << factored.binary_after << " seconds=" << binary_seconds << '\n';
        if (factored.has_transform) {
          // Solve the factored CNF with the normal sequential solver.
          // Proof options were refused up front, so configure() (not
          // configure_proof()) is used: a proof would key to the factored
          // clauses, not the original ones. Divider variables sit above
          // max(declared, clause) variables, so projection below drops
          // exactly them.
          binary_applied = true;
          verdict_formula_id_solved = synsat::formula_id_hex(
              factored.transformed_vars, factored.transformed);
          if (!dump_transformed_cnf_path.empty())
            dump_transformed_clauses(factored.transformed, factored.transformed_vars);
          binary_transformed_refuted = false;
          binary_original_clauses = cnf;
          binary_original_variables = variables;
          for (const auto& clause : cnf)
            for (const int literal : clause) {
              const int variable = literal < 0 ? -literal : literal;
              if (variable > binary_original_maxvar)
                binary_original_maxvar = variable;
            }
          configure(solver);
          reserve(factored.transformed_vars);
          for (const auto& clause : factored.transformed) solver.add_clause(clause);
          result = solver.solve();
          if (result == synsat::Result::Unsat) binary_transformed_refuted = true;
        } else {
          configure_proof();
          reserve(variables);
          for (const auto& clause : cnf) solver.add_clause(clause);
          result = solver.solve();
        }
      } else if (!gauss_inconsistent && !feature_transform) {
        configure_proof();
        reserve(variables);
        // Keep the original clause order and IDs (mirrors the competitive
        // fallback); all sequential solver flags are respected via configure.
        for (const auto& clause : cnf) solver.add_clause(clause);
        result = solver.solve();
      }
    }
  } else if (use_cubes) {
    synsat::CnfFormula cnf;
    parsed = read_dimacs(*input, variables, [](int) {}, [&](const auto& c) { cnf.push_back(c); });
    if (parsed) {
      verdict_formula_id_solved = synsat::formula_id_hex(variables, cnf);
      if (!symmetry_applied)
        verdict_formula_id_original = verdict_formula_id_solved;
      if (time_limit > 0) {
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        cubes.time_limit_seconds = std::max(0.001, time_limit - elapsed);
      }
      cube_result = synsat::cube_search(cnf, variables, cubes, configure);
      result = cube_result.status;
    }
  } else if (competitive.specialists || competitive.iterative_symmetry || competitive.cascade ||
      competitive.sharing_portfolio) {
    synsat::CnfFormula cnf;
    parsed = read_dimacs(*input, variables, [](int) {}, [&](const auto& c) { cnf.push_back(c); });
    if (parsed) {
      verdict_formula_id_solved = synsat::formula_id_hex(variables, cnf);
      if (!symmetry_applied)
        verdict_formula_id_original = verdict_formula_id_solved;
      if (time_limit > 0) {
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        competitive.time_limit_seconds = std::max(0.001, time_limit - elapsed);
      }
      // Farkas binding: the exact cnf handed to competitive_search is
      // bound above (verdict_formula_id_solved = formula_id_hex over
      // this cnf, before any candidate overwrite). The lane checker
      // must pass against precisely that id; verdict assembly later
      // re-gates on formula_id_original.
      competitive.farkas_formula_id_original = verdict_formula_id_solved;
      // GF(2) Tier-C binding (xor-gauss specialist): same race-CNF id; the
      // specialist's checker must pass against precisely that CNF and
      // verdict assembly re-gates on formula_id_original.
      competitive.gf2_formula_id_original = verdict_formula_id_solved;
      candidate = synsat::competitive_search(cnf, variables, competitive, configure);
      // The method-agnostic discard: a competitive UNSAT carries no recorded
      // proof, so it is accepted as-is only when no proof is required.
      // proof_backed_required is exactly the old condition
      // (output_path.empty() && cube_lrup_path.empty()) plus --certified.
      // One exception: a kissat-proof-lane UNSAT verified in-core
      // (candidate.proof_verified), or carrying retained transcoded
      // text for this caller to check (proof_text non-empty; the lane
      // defers its check to the emission check below in retain mode,
      // so exactly one check runs on this path), may be kept without
      // the sequential re-solve when (a) only --certified was requested
      // (no file: the verified tier needs no artifact; proof_verified
      // from the lane, or retained text checked by this caller), or (b) a pure
      // DRUP-text --proof was requested and the retained text is
      // written to that path and re-checks (check_drup on the written
      // bytes, against this CNF; success sets proof_verified). LRUP /
      // --lrup-binary / cube-LRUP requests keep the discard: the lane's
      // DRUP text does not convert to those formats (no converter
      // exists in-tree). Any emit/write/re-check failure also falls
      // back to the discard below, whose sequential proof overwrites
      // any partial file.
      used_candidate = candidate.status == synsat::Result::Sat ||
                       (candidate.status == synsat::Result::Unsat && !proof_backed_required);
      // Farkas exception (kissat-proof analogue): a farkas-lane UNSAT
      // whose checker passed bound to the exact cnf handed to the race
      // (verdict_formula_id_solved above; !symmetry_applied makes that
      // the original id too) may be kept without the sequential
      // re-solve in two cases: (a) NO proof file was requested
      // (--certified only -- the verified Farkas result backs the tier
      // at verdict assembly), or (b) step-1 D1 cert-text retain: a TEXT
      // proof file (--proof/--lrup) was requested and the lane retained
      // the serialized certificate; the certificate is written to the
      // requested path and the WRITTEN BYTES are re-checked caller-side
      // (check_farkas / check_farkas_staged bound to
      // verdict_formula_id_solved) before acceptance -- two independent
      // checks, mirroring the kissat pattern. The file then holds a
      // Farkas certificate, NOT DRUP/LRUP (loud stderr format line;
      // proof_emitted stays false; --check-proof accepts the farkas /
      // farkas-staged formats). --lrup-binary keeps the discard (a text
      // cert in the binary-encoded path is a format lie), as do cube-LRUP
      // requests, over-cap/absent retained text, and any write/recheck
      // failure (fail-closed to discard + sequential re-solve).
      if (!used_candidate && candidate.status == synsat::Result::Unsat &&
          proof_backed_required && !symmetry_applied &&
          std::string_view(candidate.method) == "farkas-lane" &&
          candidate.farkas_verified &&
          !candidate.farkas_formula_id.empty() &&
          candidate.farkas_formula_id == verdict_formula_id_solved &&
          candidate.farkas_formula_id_original == verdict_formula_id_solved) {
        if (proof_path.empty() && lrup_path.empty() &&
            cube_lrup_path.empty()) {
          used_candidate = true;
          std::cerr << "c farkas-lane certified: verified UNSAT accepted "
                       "without sequential re-solve\n";
        } else if (!lrup_binary && cube_lrup_path.empty() &&
                   !candidate.farkas_cert_text.empty()) {
          bool emitted = false;
          {
            std::ofstream cert_out(output_path,
                                   std::ios::binary | std::ios::trunc);
            if (cert_out) {
              cert_out << candidate.farkas_cert_text;
              cert_out.close();
              emitted = static_cast<bool>(cert_out);
            }
          }
          bool rechecked = false;
          std::string recheck_failure;
          if (emitted) {
            std::ifstream written(output_path, std::ios::binary);
            if (written) {
              const std::string written_text{
                  std::istreambuf_iterator<char>(written),
                  std::istreambuf_iterator<char>()};
              std::istringstream written_stream(written_text);
              const bool bound_ok =
                  candidate.farkas_cert_format == "farkas-staged"
                      ? [&] {
                          const auto recheck = synsat::check_farkas_staged(
                              cnf, written_stream, verdict_formula_id_solved);
                          recheck_failure = recheck.message;
                          return recheck.ok && recheck.refuted;
                        }()
                      : [&] {
                          const auto recheck = synsat::check_farkas(
                              cnf, written_stream, verdict_formula_id_solved);
                          recheck_failure = recheck.message;
                          return recheck.ok && recheck.refuted;
                        }();
              rechecked = bound_ok;
            } else {
              recheck_failure = "cannot reopen written proof";
            }
          }
          if (emitted && rechecked) {
            used_candidate = true;
            farkas_cert_emitted = true;
            std::cerr << "c farkas-lane cert emitted to " << output_path
                      << " bytes " << candidate.farkas_cert_text.size()
                      << " format="
                      << (candidate.farkas_cert_format.empty()
                              ? "farkas-v1"
                              : candidate.farkas_cert_format)
                      << "; verified win accepted without sequential "
                         "re-solve (proof_emitted=false: Farkas cert, "
                         "not DRUP/LRUP)\n";
          } else {
            std::cerr << "c farkas-lane cert emit failed ("
                      << (!emitted ? std::string{"write error"}
                                   : recheck_failure)
                      << "); discarding win and re-solving sequentially\n";
          }
        } else {
          std::cerr << "c farkas-lane UNSAT discarded (proof file "
                       "requested; Farkas certificate is not DRUP/LRUP): "
                       "re-solving sequentially\n";
        }
      }
      if (!used_candidate && candidate.status == synsat::Result::Unsat &&
          proof_backed_required &&
          std::string_view(candidate.method) == "kissat-proof-lane" &&
          (candidate.proof_verified || !candidate.proof_text.empty())) {
        if (proof_path.empty() && lrup_path.empty() &&
            cube_lrup_path.empty()) {
          // --certified only (proof_backed_required with no requested
          // file can only come from `certified`): accept without a
          // sequential re-solve on a verified proof -- either checked
          // in-lane (proof_verified; retained runs defer instead), or
          // retained text this caller checks now (the single check on
          // this path; success sets proof_verified, and the tier then
          // derives from it via derive_trust_tier as for every other
          // verified external proof).
          if (candidate.proof_verified) {
            used_candidate = true;
            std::cerr << "c kissat-proof-lane certified: verified UNSAT "
                         "accepted without sequential re-solve\n";
          } else if (!candidate.proof_text.empty()) {
            const synsat::DrupCheckResult recheck =
                synsat::check_drup(cnf, candidate.proof_text);
            if (recheck.ok && recheck.refuted) {
              used_candidate = true;
              candidate.proof_verified = true;  // this check is the verification
              std::cerr << "c kissat-proof-lane certified: retained proof "
                           "checked by caller (lemmas "
                        << recheck.lemmas
                        << "); verified UNSAT accepted without sequential "
                           "re-solve\n";
            } else {
              std::cerr << "c kissat-proof-lane certified: retained proof "
                           "failed caller check (failed_lemma="
                        << recheck.failed_lemma << " message=" << recheck.message
                        << "); discarding win and re-solving sequentially\n";
            }
          } else {
            std::cerr << "c kissat-proof-lane certified: no verified or "
                         "retained proof (over cap or retention "
                         "unavailable); discarding win and re-solving "
                         "sequentially\n";
          }
        } else if (!proof_path.empty() && lrup_path.empty() &&
                   cube_lrup_path.empty()) {
          if (!candidate.proof_text.empty()) {
            bool emitted = false;
            {
              std::ofstream proof_out(proof_path,
                                      std::ios::binary | std::ios::trunc);
              if (proof_out) {
                proof_out << candidate.proof_text;
                proof_out.close();
                emitted = static_cast<bool>(proof_out);
              }
            }
            bool rechecked = false;
            std::size_t rechecked_lemmas = 0;
            std::string recheck_failure;
            if (emitted) {
              std::ifstream written(proof_path, std::ios::binary);
              if (written) {
                const std::string written_text{
                    std::istreambuf_iterator<char>(written),
                    std::istreambuf_iterator<char>()};
                const synsat::DrupCheckResult recheck =
                    synsat::check_drup(cnf, written_text);
                rechecked = recheck.ok && recheck.refuted;
                rechecked_lemmas = recheck.lemmas;
                if (!rechecked)
                  recheck_failure = "failed_lemma=" +
                                    std::to_string(recheck.failed_lemma) +
                                    " message=" + recheck.message;
              } else {
                recheck_failure = "cannot reopen written proof";
              }
            }
            if (emitted && rechecked) {
              used_candidate = true;
              kissat_proof_emitted = true;
              candidate.proof_verified = true;  // this check is the verification
              std::cerr << "c kissat-proof-lane proof emitted to " << proof_path
                        << " bytes " << candidate.proof_text.size()
                        << " rechecked_lemmas " << rechecked_lemmas
                        << "; verified win accepted without sequential re-solve\n";
            } else {
              std::cerr << "c kissat-proof-lane proof emit failed ("
                        << (!emitted ? std::string{"write error"}
                                     : recheck_failure)
                        << "); discarding win and re-solving sequentially\n";
            }
          } else {
            std::cerr << "c kissat-proof-lane proof emit skipped (no retained "
                         "proof text: over cap or retention unavailable); "
                         "discarding win and re-solving sequentially\n";
          }
        } else {
          std::cerr << "c kissat-proof-lane UNSAT discarded "
                       "(LRUP/cube-LRUP format requested; DRUP text does not "
                       "convert): re-solving sequentially\n";
        }
      }
      // Step-1 GF(2) builder retain acceptance (D2, kissat-mirror): an
      // xor-gauss specialist UNSAT won by a self-checked builder
      // (candidate.gf2_proof_retained, builder ran in-lane under the race
      // deadline) is kept only when the retained proof is written to the
      // requested --lrup path and the WRITTEN BYTES re-check (prim:
      // check_lrup / check_lrup_binary on the written steps; super:
      // check_lrup on the DEFINE+GAUSS text). Format matrix follows the
      // sequential precedent: prim text+binary, super text only;
      // --proof (DRUP) never reaches here (mode stays kNone there, the
      // specialist is fenced). Any write/recheck failure falls back to
      // the discard below, whose sequential proof overwrites any
      // partial file. Success sets gf2_proof_emitted, which extends
      // proof_recorded at verdict assembly and suppresses the
      // sequential-solver emission overwrite below.
      if (!used_candidate && candidate.status == synsat::Result::Unsat &&
          proof_backed_required && !symmetry_applied &&
          std::string_view(candidate.method) == "xor-gauss" &&
          candidate.gf2_proof_retained && !lrup_path.empty() &&
          proof_path.empty() && cube_lrup_path.empty()) {
        bool emitted = false;
        std::size_t emitted_bytes = 0;
        {
          std::ofstream proof_out(lrup_path,
                                  std::ios::binary | std::ios::trunc);
          if (proof_out) {
            if (candidate.gf2_proof_kind == "prim") {
              if (lrup_binary)
                synsat::write_lrup_binary_steps(
                    proof_out, candidate.gf2_proof_inputs,
                    candidate.gf2_proof_log);
              else
                synsat::write_lrup_steps(proof_out,
                                         candidate.gf2_proof_inputs,
                                         candidate.gf2_proof_log);
            } else if (candidate.gf2_proof_kind == "super" && !lrup_binary) {
              proof_out << candidate.gf2_super_text;
            }
            proof_out.close();
            emitted = static_cast<bool>(proof_out);
          }
        }
        bool rechecked = false;
        std::size_t rechecked_lemmas = 0;
        std::string recheck_failure;
        if (emitted) {
          std::ifstream written(lrup_path, std::ios::binary);
          if (written) {
            const std::string written_text{
                std::istreambuf_iterator<char>(written),
                std::istreambuf_iterator<char>()};
            emitted_bytes = written_text.size();
            std::istringstream written_stream(written_text);
            const synsat::LrupCheckResult recheck =
                (candidate.gf2_proof_kind == "prim" && lrup_binary)
                    ? synsat::check_lrup_binary(cnf, written_stream)
                    : synsat::check_lrup(cnf, written_stream);
            rechecked = recheck.ok && recheck.refuted;
            rechecked_lemmas = recheck.lemmas;
            if (!rechecked)
              recheck_failure = "failed_line=" +
                                std::to_string(recheck.failed_line) +
                                " message=" + recheck.message;
          } else {
            recheck_failure = "cannot reopen written proof";
          }
        }
        if (emitted && rechecked) {
          used_candidate = true;
          gf2_proof_emitted = true;
          std::cerr << "c xor-gauss competitive proof emitted to "
                    << lrup_path << " kind=" << candidate.gf2_proof_kind
                    << " bytes " << emitted_bytes << " rechecked_lemmas "
                    << rechecked_lemmas
                    << "; verified win accepted without sequential "
                       "re-solve\n";
        } else {
          std::cerr << "c xor-gauss competitive proof emit failed ("
                    << (!emitted ? std::string{"write error"}
                                 : recheck_failure)
                    << "); discarding win and re-solving sequentially\n";
        }
      }
      if (used_candidate) {
        // A transform lane (feature/binary/satsuma) names the rewritten
        // CNF it actually solved; every other lane solved the CNF handed
        // to the race, already bound above. A discarded candidate never
        // reaches here: the re-solve below runs on that same CNF.
        if (!candidate.formula_id_solved.empty())
          verdict_formula_id_solved = candidate.formula_id_solved;
        result = candidate.status;
      } else {
        configure_proof();
        reserve(variables);
        // Keep the original clause order and IDs for proof production.
        for (const auto& clause : cnf) solver.add_clause(clause);
        result = solver.solve();
        if (candidate.status == synsat::Result::Unsat && result == synsat::Result::Sat)
          throw std::logic_error("competitive UNSAT result disagrees with the original CNF");
      }
    }
  } else {
    configure_proof();
    // LP guidance (SYNSAT_LP_GUIDE=1, plain sequential only): retain a
    // copy of the streamed clauses for row extraction. Collecting is
    // skipped entirely when the env gate is off.
    synsat::CnfFormula lp_cnf;
    parsed = read_dimacs(
        *input, variables,
        [&](int count) {
          plain_formula_id_builder.reset(count);
          reserve(count);
        },
        [&](const auto& c) {
          plain_formula_id_builder.add_clause(c);
          if (lp_guide_enabled && !symmetry_applied) lp_cnf.push_back(c);
          solver.add_clause(c);
        });
    if (parsed && plain_formula_id_builder.seeded()) {
      // The streamed formula is the solved one; with the sequential
      // symmetry rewrite it is the rewritten file, and the original is
      // bound at verdict assembly.
      verdict_formula_id_solved = plain_formula_id_builder.finish_hex();
      if (!symmetry_applied)
        verdict_formula_id_original = verdict_formula_id_solved;
    }
    if (parsed && !initial_phases.empty() &&
        initial_phases.size() > static_cast<std::size_t>(variables)) {
      std::cerr << "--initial-phases: model covers " << initial_phases.size()
                << " variables but CNF declares " << variables << " (E7)\n";
      return 2;
    }
    if (parsed && !initial_phases.empty()) {
      std::size_t pos = 0, neg = 0;
      for (const std::int8_t phase : initial_phases)
        if (phase > 0) ++pos;
        else if (phase < 0) ++neg;
      std::cerr << "c initial-phases=" << initial_phases_path
                << " vars=" << initial_phases.size() << " pos=" << pos << " neg=" << neg
                << " declared=" << variables << '\n';
    }
    if (parsed && lp_guide_enabled) {
      lp_guide_attempted = true;
      if (symmetry_applied) {
        lp_guide_status = "abstain";
        lp_guide_reason = "symmetry_applied";
      } else if (!initial_phases.empty()) {
        lp_guide_status = "abstain";
        lp_guide_reason = "cli_initial_phases_present";
      } else {
        const synsat::LpGuideResult lp = synsat::compute_lp_guidance(lp_cnf);
        lp_guide_seconds = lp.seconds;
        lp_guide_vars = lp.vars;
        lp_guide_template_rows = lp.template_rows;
        lp_guide_fractional = lp.fractional_count;
        lp_guide_phases = lp.phases_applied;
        lp_guide_status = lp.status;
        lp_guide_reason = lp.reason;
        if (lp.engaged) solver.set_initial_phases(lp.phases);
      }
      std::cerr << "c lp_guide status=" << lp_guide_status
                << " reason=" << lp_guide_reason
                << " lp_seconds=" << lp_guide_seconds
                << " vars=" << lp_guide_vars
                << " template_rows=" << lp_guide_template_rows
                << " fractional_count=" << lp_guide_fractional
                << " phases_applied=" << lp_guide_phases << '\n';
    }
    if (parsed) result = solver.solve();
  }
  watchdog.halt();
  if (!parsed) {
    std::cerr << "invalid or incomplete DIMACS CNF input\n";
    return 2;
  }
  if (!dump_transformed_cnf_path.empty() && !dump_transformed_cnf_written)
    std::cerr << "c dump_transformed_cnf skipped (no transform)\n";

  std::vector<int> model;
  if (result == synsat::Result::Sat)
    model = kwrap_have_model ? kwrap_model
            : use_cubes        ? cube_result.model
            : used_candidate   ? candidate.model
                               : solver.model();
  if (result == synsat::Result::Sat && symmetry_applied) {
    // Project onto the original variables and check every original clause.
    synsat::CnfInputStream original;
    std::string original_error;
    if (!synsat::open_cnf(input_path.c_str(), original, original_error))
      throw std::logic_error("cannot re-read the original CNF to check the model");
    int original_variables = 0;
    std::vector<std::int8_t> value;
    bool satisfied = true;
    std::vector<std::vector<int>> clauses;
    if (!read_dimacs(original, original_variables, [](int) {},
                     [&](const auto& c) { clauses.emplace_back(c.begin(), c.end()); }))
      throw std::logic_error("cannot re-read the original CNF to check the model");
    symmetry_original_variables = original_variables;
    // Size by the variables actually present, not the declared header count:
    // the header alone must not drive a dense allocation.
    int used_variables = 0;
    for (const auto& clause : clauses)
      for (int literal : clause)
        used_variables = std::max(used_variables, literal < 0 ? -literal : literal);
    for (int literal : model)
      used_variables = std::max(used_variables, literal < 0 ? -literal : literal);
    value.assign(static_cast<std::size_t>(used_variables) + 1, 0);
    std::vector<int> projected;
    for (int literal : model) {
      const int variable = literal < 0 ? -literal : literal;
      if (variable == 0 || variable > used_variables) continue;
      value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
      projected.push_back(literal);
    }
    const auto satisfies_original = [&] {
      for (const auto& clause : clauses) {
        bool hit = false;
        for (int literal : clause) {
          const std::int8_t v = value[static_cast<std::size_t>(literal < 0 ? -literal : literal)];
          if ((literal > 0 && v > 0) || (literal < 0 && v < 0)) { hit = true; break; }
        }
        if (!hit) return false;
      }
      return true;
    };
    satisfied = satisfies_original();
    if (!satisfied) {
      // satsuma fix assigns variables using symmetry and simplifies them out,
      // so the model says nothing reliable about them. Keep its values for the
      // variables still in satsuma's output and let a solve of the original
      // formula under those units (normally propagation alone) fill in the rest.
      std::vector<char> present(static_cast<std::size_t>(used_variables) + 1, 0);
      {
        std::ifstream simplified(solve_path, std::ios::binary);
        int declared = 0;
        read_dimacs(simplified, declared, [](int) {}, [&](const auto& c) {
          for (int literal : c) {
            const int variable = literal < 0 ? -literal : literal;
            if (variable <= used_variables) present[static_cast<std::size_t>(variable)] = 1;
          }
        });
      }
       synsat::Solver repair;
       if (progress_callback) repair.set_progress_callback(progress_callback);
      if (original_variables > 0)
        repair.set_variable_scope(std::min(original_variables, kHeaderReserveCap), {});
      for (const auto& clause : clauses) repair.add_clause(clause);
      for (int literal : projected)
        if (present[static_cast<std::size_t>(literal < 0 ? -literal : literal)])
          repair.add_clause(std::vector<int>{literal});
      // Bounded by the rest of --time-limit (at least 10 s).
      std::mutex repair_mutex;
      std::condition_variable repair_wake;
      bool repair_done = false;
       const double repair_remaining = time_limit > 0
           ? time_limit - std::chrono::duration<double>(
                 std::chrono::steady_clock::now() - started).count()
           : 0;
       const double repair_seconds =
           time_limit > 0 ? std::max(10.0, repair_remaining) : 0;
       if (progress_reporter && time_limit > 0 &&
           repair_seconds > repair_remaining)
         progress_reporter->allow_deadline_extension();
      std::thread repair_timer;
      if (repair_seconds > 0) {
        repair_timer = std::thread([&] {
          std::unique_lock<std::mutex> lock(repair_mutex);
          if (!repair_wake.wait_for(lock, std::chrono::duration<double>(repair_seconds),
                                    [&] { return repair_done; }))
            repair.interrupt();
        });
      }
      // If repair.solve() throws, unwinding must stop and join the timer
      // thread instead of destroying it joinable (std::terminate).
      struct RepairTimerGuard {
        std::thread& timer;
        std::mutex& mutex;
        std::condition_variable& wake;
        bool& done;
        ~RepairTimerGuard() {
          if (!timer.joinable()) return;
          { std::lock_guard<std::mutex> lock(mutex); done = true; }
          wake.notify_all();
          timer.join();
        }
      } repair_timer_guard{repair_timer, repair_mutex, repair_wake, repair_done};
      const synsat::Result repaired = repair.solve();
      { std::lock_guard<std::mutex> lock(repair_mutex); repair_done = true; }
      repair_wake.notify_all();
      if (repair_timer.joinable()) repair_timer.join();
      std::cerr << "c symmetry model repair "
                << (repaired == synsat::Result::Sat ? "sat" : repaired == synsat::Result::Unsat
                    ? "unsat" : "unknown") << '\n';
      if (repaired == synsat::Result::Sat) {
        projected.clear();
        std::fill(value.begin(), value.end(), 0);
        for (int literal : repair.model()) {
          const int variable = literal < 0 ? -literal : literal;
          if (variable == 0 || variable >= static_cast<int>(value.size())) continue;
          value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
          projected.push_back(literal);
        }
        satisfied = satisfies_original();
      }
    }
    if (!satisfied) {
      std::cerr << "c symmetry: no model of the original formula recovered; reporting UNKNOWN\n";
      result = synsat::Result::Unknown;
    }
    model = std::move(projected);
  }
  if (result == synsat::Result::Sat && feature_applied) {
    // Project the transformed model onto the original variables and check
    // every original clause. Super-variables are fresh ids above every
    // original variable, so they drop out of the projection. The transform
    // is an exact rewrite given the super definitions, so a complete
    // transformed model already satisfies the original formula; the repair
    // solve below (mirroring the symmetry repair above) only fills in
    // variables the solver left unset, with the projected values as units.
    const int orig_limit = feature_original_maxvar;
    std::vector<std::int8_t> value(static_cast<std::size_t>(orig_limit) + 1, 0);
    std::vector<char> present(static_cast<std::size_t>(orig_limit) + 1, 0);
    for (const auto& clause : feature_original_clauses)
      for (int literal : clause) {
        const int variable = literal < 0 ? -literal : literal;
        if (variable <= orig_limit) present[static_cast<std::size_t>(variable)] = 1;
      }
    std::vector<int> projected;
    for (int literal : model) {
      const int variable = literal < 0 ? -literal : literal;
      if (variable == 0 || variable > orig_limit) continue;
      value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
      projected.push_back(literal);
    }
    const auto satisfies_feature_original = [&] {
      for (const auto& clause : feature_original_clauses) {
        bool hit = false;
        for (int literal : clause) {
          const std::int8_t v =
              value[static_cast<std::size_t>(literal < 0 ? -literal : literal)];
          if ((literal > 0 && v > 0) || (literal < 0 && v < 0)) { hit = true; break; }
        }
        if (!hit) return false;
      }
      return true;
    };
    bool satisfied = satisfies_feature_original();
    if (!satisfied) {
       synsat::Solver repair;
       if (progress_callback) repair.set_progress_callback(progress_callback);
      if (feature_original_variables > 0)
        repair.set_variable_scope(std::min(feature_original_variables, kHeaderReserveCap), {});
      for (const auto& clause : feature_original_clauses) repair.add_clause(clause);
      for (int literal : projected) {
        const int variable = literal < 0 ? -literal : literal;
        if (variable <= orig_limit && present[static_cast<std::size_t>(variable)])
          repair.add_clause(std::vector<int>{literal});
      }
      // Bounded by the rest of --time-limit (at least 10 s).
      std::mutex repair_mutex;
      std::condition_variable repair_wake;
      bool repair_done = false;
       const double repair_remaining = time_limit > 0
           ? time_limit - std::chrono::duration<double>(
                 std::chrono::steady_clock::now() - started).count()
           : 0;
       const double repair_seconds =
           time_limit > 0 ? std::max(10.0, repair_remaining) : 0;
       if (progress_reporter && time_limit > 0 &&
           repair_seconds > repair_remaining)
         progress_reporter->allow_deadline_extension();
      std::thread repair_timer;
      if (repair_seconds > 0) {
        repair_timer = std::thread([&] {
          std::unique_lock<std::mutex> lock(repair_mutex);
          if (!repair_wake.wait_for(lock, std::chrono::duration<double>(repair_seconds),
                                    [&] { return repair_done; }))
            repair.interrupt();
        });
      }
      struct RepairTimerGuard {
        std::thread& timer;
        std::mutex& mutex;
        std::condition_variable& wake;
        bool& done;
        ~RepairTimerGuard() {
          if (!timer.joinable()) return;
          { std::lock_guard<std::mutex> lock(mutex); done = true; }
          wake.notify_all();
          timer.join();
        }
      } repair_timer_guard{repair_timer, repair_mutex, repair_wake, repair_done};
      const synsat::Result repaired = repair.solve();
      { std::lock_guard<std::mutex> lock(repair_mutex); repair_done = true; }
      repair_wake.notify_all();
      if (repair_timer.joinable()) repair_timer.join();
      std::cerr << "c feature-transform model repair "
                << (repaired == synsat::Result::Sat ? "sat" : repaired == synsat::Result::Unsat
                    ? "unsat" : "unknown") << '\n';
      if (repaired == synsat::Result::Sat) {
        projected.clear();
        std::fill(value.begin(), value.end(), 0);
        for (int literal : repair.model()) {
          const int variable = literal < 0 ? -literal : literal;
          if (variable == 0 || variable > orig_limit) continue;
          value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
          projected.push_back(literal);
        }
        satisfied = satisfies_feature_original();
      }
    }
    if (!satisfied) {
      std::cerr << "c feature-transform: no model of the original formula recovered; "
                   "reporting UNKNOWN\n";
      result = synsat::Result::Unknown;
    }
    model = std::move(projected);
  }
  if (result == synsat::Result::Sat && binary_applied) {
    // Project the factored model onto the original variables and check
    // every original clause. Divider variables were allocated above
    // max(declared, clause) variables, so they (and any other id above
    // the largest original clause variable) drop out of the projection.
    // The transform is a conservative extension (e := AND_i not fi), so
    // a complete factored model already satisfies the original formula;
    // the repair solve below (mirroring the symmetry/feature repair)
    // only fills in variables the solver left unset, with the projected
    // values as units. Anything unrepairable reports UNKNOWN -- never an
    // unchecked SAT.
    const int orig_limit = binary_original_maxvar;
    std::vector<std::int8_t> value(static_cast<std::size_t>(orig_limit) + 1, 0);
    std::vector<char> present(static_cast<std::size_t>(orig_limit) + 1, 0);
    for (const auto& clause : binary_original_clauses)
      for (int literal : clause) {
        const int variable = literal < 0 ? -literal : literal;
        if (variable <= orig_limit) present[static_cast<std::size_t>(variable)] = 1;
      }
    std::vector<int> projected;
    for (int literal : model) {
      const int variable = literal < 0 ? -literal : literal;
      if (variable == 0 || variable > orig_limit) continue;
      value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
      projected.push_back(literal);
    }
    const auto satisfies_binary_original = [&] {
      for (const auto& clause : binary_original_clauses) {
        bool hit = false;
        for (int literal : clause) {
          const std::int8_t v =
              value[static_cast<std::size_t>(literal < 0 ? -literal : literal)];
          if ((literal > 0 && v > 0) || (literal < 0 && v < 0)) { hit = true; break; }
        }
        if (!hit) return false;
      }
      return true;
    };
    bool satisfied = satisfies_binary_original();
    if (!satisfied) {
       synsat::Solver repair;
       if (progress_callback) repair.set_progress_callback(progress_callback);
      if (binary_original_variables > 0)
        repair.set_variable_scope(
            std::min(binary_original_variables, kHeaderReserveCap), {});
      for (const auto& clause : binary_original_clauses) repair.add_clause(clause);
      for (int literal : projected) {
        const int variable = literal < 0 ? -literal : literal;
        if (variable <= orig_limit && present[static_cast<std::size_t>(variable)])
          repair.add_clause(std::vector<int>{literal});
      }
      // Bounded by the rest of --time-limit (at least 10 s).
      std::mutex repair_mutex;
      std::condition_variable repair_wake;
      bool repair_done = false;
       const double repair_remaining = time_limit > 0
           ? time_limit - std::chrono::duration<double>(
                 std::chrono::steady_clock::now() - started).count()
           : 0;
       const double repair_seconds =
           time_limit > 0 ? std::max(10.0, repair_remaining) : 0;
       if (progress_reporter && time_limit > 0 &&
           repair_seconds > repair_remaining)
         progress_reporter->allow_deadline_extension();
      std::thread repair_timer;
      if (repair_seconds > 0) {
        repair_timer = std::thread([&] {
          std::unique_lock<std::mutex> lock(repair_mutex);
          if (!repair_wake.wait_for(lock, std::chrono::duration<double>(repair_seconds),
                                    [&] { return repair_done; }))
            repair.interrupt();
        });
      }
      struct RepairTimerGuard {
        std::thread& timer;
        std::mutex& mutex;
        std::condition_variable& wake;
        bool& done;
        ~RepairTimerGuard() {
          if (!timer.joinable()) return;
          { std::lock_guard<std::mutex> lock(mutex); done = true; }
          wake.notify_all();
          timer.join();
        }
      } repair_timer_guard{repair_timer, repair_mutex, repair_wake, repair_done};
      const synsat::Result repaired = repair.solve();
      { std::lock_guard<std::mutex> lock(repair_mutex); repair_done = true; }
      repair_wake.notify_all();
      if (repair_timer.joinable()) repair_timer.join();
      std::cerr << "c binary-factor model repair "
                << (repaired == synsat::Result::Sat ? "sat" : repaired == synsat::Result::Unsat
                    ? "unsat" : "unknown") << '\n';
      if (repaired == synsat::Result::Sat) {
        projected.clear();
        std::fill(value.begin(), value.end(), 0);
        for (int literal : repair.model()) {
          const int variable = literal < 0 ? -literal : literal;
          if (variable == 0 || variable > orig_limit) continue;
          value[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
          projected.push_back(literal);
        }
        satisfied = satisfies_binary_original();
      }
    }
    if (!satisfied) {
      std::cerr << "c binary-factor: no model of the original formula recovered; "
                   "reporting UNKNOWN\n";
      result = synsat::Result::Unknown;
    }
    model = std::move(projected);
  }
  // ---- Verdict assembly (single derivation point) ----
  // The result is final here (the model-repair blocks above may only
  // downgrade Sat to Unknown). Bind the two formula ids, fill the typed
  // VerdictInputs from the winning path's flags, and derive the tier
  // once via derive_trust_tier(). The path-specific UNVERIFIED lines
  // below only add path detail: under the derivation's truth table
  // (see derive_trust_tier) every flag they key on yields an unverified
  // tier, and the generic marker after them covers every remaining
  // unverified solved verdict, so for solved verdicts
  //   trust_tier == "unverified"  <=>  a `c UNVERIFIED:` line is printed
  // (unknown verdicts print neither). tests/solver_cli.cmake asserts
  // this equivalence over a flag-combination matrix.
  //
  // Binding details: proof_recorded counts only proofs RECORDED BY
  // SYNSAT -- plain CDCL with recording enabled (proof file or
  // --certified), self-checked xor-gauss LRUP/DEFINE+GAUSS builders, a
  // cube-LRUP certificate win, or a proof-requested competitive re-solve
  // (sequential_recording_won gating). A verified external kissat-proof
  // is proof-backed WITHOUT proof_recorded (no proof recorded by synsat;
  // --stats-json carries proof_verified for it) -- and, on the retained-
  // text emission path (kissat_proof_emitted: the discard exception
  // wrote the lane's transcoded DRUP text to --proof and re-checked the
  // written bytes, setting candidate.proof_verified), WITH proof_emitted
  // below. The tier itself still comes only from derive_trust_tier via
  // kissat_proof_verified -> proof_verified_external; emission adds no
  // parallel tier logic.
  if (symmetry_applied && verdict_formula_id_original.empty()) {
    synsat::CnfInputStream original_stream;
    std::string original_error;
    if (synsat::open_cnf(input_path.c_str(), original_stream,
                         original_error))
      verdict_formula_id_original =
          formula_id_from_stream(original_stream);
  }
  if (symmetry_applied && verdict_formula_id_solved.empty()) {
    // Reached when satsuma itself refuted the formula (symmetry_refuted
    // bypasses every parsing branch, leaving both ids to bind here).
    synsat::CnfInputStream solved_stream;
    std::string solved_error;
    if (synsat::open_cnf(solve_path.c_str(), solved_stream, solved_error))
      verdict_formula_id_solved = formula_id_from_stream(solved_stream);
  }
  if (verdict_formula_id_original.empty())
    verdict_formula_id_original = verdict_formula_id_solved;
  if (verdict_formula_id_solved.empty())
    verdict_formula_id_solved = verdict_formula_id_original;
  const int declared_variables_for_tier =
      symmetry_applied ? symmetry_original_variables : variables;
  const bool model_truncated = result == synsat::Result::Sat &&
                               declared_variables_for_tier > kMaxDenseVariable;
  const bool model_emitted = result == synsat::Result::Sat && !no_model;
  const bool sequential_recording_won =
      result == synsat::Result::Unsat && proof_recording_enabled &&
      !used_candidate && !use_cubes && !symmetry_applied && !xor_gauss_refuted &&
      !feature_transformed_refuted && !binary_transformed_refuted &&
      !kwrap_satsuma_refuted && !kwrap_kissat_refuted;
  const bool cube_proof_won = result == synsat::Result::Unsat && use_cubes &&
                              !symmetry_applied && !cube_lrup_path.empty() &&
                              cube_result.certificate;
  // Step-1 GF(2) candidate-emitted condition: a competitive xor-gauss
  // builder proof written by the acceptance block above and re-checked
  // on the written bytes counts as recorded (mirrors the sequential
  // xor_gauss_proved builders). The Farkas cert retain deliberately does
  // NOT extend proof_recorded (D1b: no DRUP/LRUP recorded; tier comes
  // from the Farkas predicate, proof_emitted stays false).
  const bool gf2_candidate_proved =
      result == synsat::Result::Unsat && used_candidate && gf2_proof_emitted &&
      std::string_view(candidate.method) == "xor-gauss" &&
      candidate.gf2_proof_retained;
  bool proof_recorded =
      result == synsat::Result::Unsat &&
      (xor_gauss_proved || xor_gauss_super_proved || cube_proof_won ||
       sequential_recording_won || gf2_candidate_proved);
  bool proof_emitted =
      kissat_proof_emitted ||
      (proof_recorded && (use_cubes ? !cube_lrup_path.empty() : !output_path.empty()));
  const bool kissat_proof_verified =
      result == synsat::Result::Unsat && used_candidate && !symmetry_applied &&
      std::string_view(candidate.method) == "kissat-proof-lane" &&
      candidate.proof_verified;
  // Farkas construction site: the VerdictInputs farkas fields are set
  // ONLY from a farkas-lane win whose checker passed in-lane AND whose
  // bound ids both equal verdict_formula_id_original (the exact cnf
  // handed to the race; in the competitive branch !symmetry_applied
  // makes original == solved). Detector output alone never sets them,
  // and derive_trust_tier re-checks the predicate. Tamper/wrong-id
  // certificates are rejected in-lane by check_farkas and would fail
  // this gate as well.
  const bool farkas_bound_verified =
      result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "farkas-lane" &&
      candidate.farkas_verified && !verdict_formula_id_original.empty() &&
      candidate.farkas_formula_id == verdict_formula_id_original &&
      candidate.farkas_formula_id_original == verdict_formula_id_original;
  // GF(2) Tier-C construction site (mirror of the Farkas site above): the
  // VerdictInputs gf2 fields are set ONLY from (a) a competitive xor-gauss
  // specialist win whose in-lane checker passed bound to this exact race
  // CNF id, or (b) the sequential --xor-gauss no-proof branch Tier-C PASS
  // bound there to verdict_formula_id_original. Detector output alone
  // never sets them, and derive_trust_tier re-checks the predicate.
  // Tampered/wrong-id certificates are rejected in-process by
  // check_gf2_dep and would fail this gate as well.
  const bool gf2_candidate_bound =
      result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "xor-gauss" &&
      candidate.gf2_verified && !verdict_formula_id_original.empty() &&
      candidate.gf2_formula_id == verdict_formula_id_original &&
      candidate.gf2_formula_id_original == verdict_formula_id_original;
  const bool gf2_sequential_bound =
      result == synsat::Result::Unsat && xor_gauss_gf2_verified &&
      !verdict_formula_id_original.empty() &&
      xor_gauss_gf2_id == verdict_formula_id_original;
  const bool gf2_bound_verified = gf2_candidate_bound || gf2_sequential_bound;
  const std::string gf2_bound_id =
      gf2_candidate_bound ? candidate.gf2_formula_id : xor_gauss_gf2_id;
  const std::string gf2_bound_system =
      gf2_candidate_bound ? candidate.gf2_system : xor_gauss_gf2_system;
  const std::size_t gf2_bound_dependency =
      gf2_candidate_bound ? candidate.gf2_dependency_size
                          : xor_gauss_gf2_dependency;
  const std::uint64_t gf2_bound_work =
      gf2_candidate_bound ? candidate.gf2_work : xor_gauss_gf2_work;
  VerdictInputs verdict_inputs{
      result,
      proof_recorded,
      kissat_proof_verified,
      cube_proof_won,
      symmetry_applied,
      xor_gauss_refuted || feature_transformed_refuted ||
          binary_transformed_refuted || kwrap_satsuma_refuted ||
          kwrap_kissat_refuted,
      model_emitted,
      model_truncated,
      no_model,
      farkas_bound_verified,
      false,  // farkas_rounded: v1 partition Farkas never rounds
      farkas_bound_verified ? candidate.farkas_formula_id : std::string{},
      farkas_bound_verified ? verdict_formula_id_original : std::string{},
      gf2_bound_verified,
      gf2_bound_verified ? gf2_bound_id : std::string{},
      gf2_bound_verified ? verdict_formula_id_original : std::string{}};
  TrustTier verdict_tier = derive_trust_tier(verdict_inputs);
  // Demote guard (R4a): under --certified/--require-proof an UNSAT verdict
  // is emitted only with a proof-backed tier. If the derived tier is not
  // proof-backed, demote to UNKNOWN (exit 0, no proof file written) rather
  // than emitting an unverified UNSAT. Keyed on the derived tier only.
  bool require_proof_demoted = false;
  if (certified && result == synsat::Result::Unsat &&
      verdict_tier != TrustTier::ProofBacked) {
    result = synsat::Result::Unknown;
    verdict_inputs.result = synsat::Result::Unknown;
    verdict_tier = derive_trust_tier(verdict_inputs);
    require_proof_demoted = true;
    proof_recorded = false;
    proof_emitted = false;
    std::cerr << "c proof-backed-required: UNSAT without proof-backed tier; "
                 "reporting UNKNOWN\n";
  }
  const Verdict verdict{
      verdict_formula_id_original,
      verdict_formula_id_solved,
      !verdict_formula_id_original.empty() &&
          !verdict_formula_id_solved.empty() &&
          verdict_formula_id_original != verdict_formula_id_solved,
      verdict_inputs,
      verdict_tier};
  const std::string trust_tier = trust_tier_name(verdict.tier);

  if (result == synsat::Result::Unsat && symmetry_applied)
    std::cout << "c UNVERIFIED: symmetry breaking (satsuma) added clauses without a proof\n";
  if (result == synsat::Result::Unsat && xor_gauss_refuted)
    std::cout << "c UNVERIFIED: xor-gauss equations have no DRUP proof\n";
  if (result == synsat::Result::Unsat && feature_transformed_refuted)
    std::cout << "c UNVERIFIED: feature-transform (pair features) transformed clauses "
                 "have no proof against the original formula\n";
  if (result == synsat::Result::Unsat && binary_transformed_refuted)
    std::cout << "c UNVERIFIED: binary-factor (auxiliary divider variables) transformed "
                 "clauses have no proof against the original formula\n";
  // Competitive xor-gauss specialist win: mirror the sequential flow,
  // Tier-C-verified, builder-retained (step 1, --lrup only), or
  // unverified as gated above. With --proof/--certified (or a failed
  // builder) this candidate is never used under a proof request
  // (specialist fenced / abstained; the competitive branch above falls
  // back to a proof-recording sequential re-solve).
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "xor-gauss") {
    std::cout << "c xor-gauss blocks=" << candidate.xor_blocks
              << " super_vars=" << candidate.xor_super_vars
              << " rank=" << candidate.xor_rank
              << " prim_blocks=" << candidate.xor_prim_blocks
              << " prim_vars=" << candidate.xor_prim_vars
              << " prim_rank=" << candidate.xor_prim_rank << " inconsistent=1\n";
    // Tier-C verified specialist win: proof-backed via the GF(2)
    // dependency certificate (gf2_bound_verified at verdict assembly).
    // Step-1 builder-retained win: proof-backed via the builder proof
    // written and re-checked at acceptance (gf2_candidate_proved extends
    // proof_recorded). Otherwise the historical unverified marking
    // stands.
    if (gf2_candidate_proved) {
      std::cout << "c xor-gauss competitive proof verified kind="
                << candidate.gf2_proof_kind
                << " dependency=" << candidate.gf2_dependency_size
                << " formula_id_original=" << verdict_formula_id_original
                << '\n';
    } else if (gf2_bound_verified) {
      std::cout << "c xor-gauss tierc verified system=" << candidate.gf2_system
                << " dependency=" << candidate.gf2_dependency_size
                << " W=" << candidate.gf2_work
                << " formula_id_original=" << verdict_formula_id_original
                << '\n';
    } else {
      std::cout << "c UNVERIFIED: xor-gauss equations have no DRUP proof\n";
      if (!candidate.gf2_abstain_reason.empty())
        std::cout << "c xor-gauss tierc unavailable: "
                  << candidate.gf2_abstain_reason << '\n';
    }
  }
  // Sequential Tier-C verified win (competitive counterpart above):
  // proof-backed only via the bound checker PASS at verdict assembly.
  if (result == synsat::Result::Unsat && gf2_sequential_bound) {
    std::cout << "c xor-gauss tierc verified system=" << xor_gauss_gf2_system
              << " dependency=" << xor_gauss_gf2_dependency
              << " W=" << xor_gauss_gf2_work
              << " formula_id_original=" << verdict_formula_id_original
              << '\n';
  }
  // Competitive feature-transform specialist win (no proof requested):
  // mirror of the sequential --feature-transform unverified flow above.
  // Proof-requested candidates are discarded by the method-agnostic
  // used_candidate check and re-solved with proof recording, as for every
  // other competitive UNSAT, so this only fires for the no-proof win.
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "feature-transform") {
    std::cout << "c feature-transform blocks=" << candidate.feature_blocks
              << " supers=" << candidate.feature_supers << '\n';
    std::cout << "c UNVERIFIED: feature-transform (pair features) transformed clauses "
                 "have no proof against the original formula\n";
  }
  // Competitive binary-factor lane win (no proof requested): mirror of
  // the sequential --binary-factor unverified flow above.
  // Proof-requested candidates are discarded by the method-agnostic
  // used_candidate check and re-solved with proof recording, as for every
  // other competitive UNSAT, so this only fires for the no-proof win.
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "binary-factor") {
    std::cout << "c binary-factor aux=" << candidate.binary_factor_aux
              << " binary_clauses=" << candidate.binary_factor_binary_before << "->"
              << candidate.binary_factor_binary_after << '\n';
    std::cout << "c UNVERIFIED: binary-factor (auxiliary divider variables) transformed "
                 "clauses have no proof against the original formula\n";
  }
  // Competitive binary-factor-inprocess lane win (no proof requested):
  // same unverified status as the stock lane (inprocessing does not make
  // the transformed refutation proof-certifiable either).
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "binary-factor-inprocess") {
    std::cout << "c binary-factor-inprocess aux=" << candidate.binary_factor_aux
              << " binary_clauses=" << candidate.binary_factor_binary_before << "->"
              << candidate.binary_factor_binary_after << '\n';
    std::cout << "c UNVERIFIED: binary-factor + inprocessing transformed clauses "
                 "have no proof against the original formula\n";
  }
  // Competitive satsuma-lane win (no proof requested; the lane is disabled
  // when a proof is requested, and proof-requested UNSAT candidates are
  // discarded by the method-agnostic used_candidate check regardless).
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "satsuma-lane") {
    std::cout << "c UNVERIFIED: satsuma symmetry-breaking clauses have no proof "
                 "against the original formula\n";
  }
  // Competitive kissat-lane win: the external kissat verdict is captured
  // with no proof in v1, so an UNSAT win is unverified (under
  // proof_backed_required it is discarded + re-solved above and never
  // reaches here). A kissat-lane SAT win carries a model verified
  // against the original CNF in the lane, so it is proof-backed.
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "kissat-lane") {
    std::cout << "c UNVERIFIED: kissat subprocess verdict has no proof "
                 "against the original formula\n";
  }
  // Competitive kissat-proof-lane win: SAT is model-verified in-lane
  // (proof-backed, like kissat-lane). UNSAT is proof-backed only when
  // the lane's --factor=false binary proof transcoded and verified
  // in-core within budget (candidate.proof_verified); a skipped check
  // returns the verdict unverified and is marked here. (Under
  // proof_backed_required a verified win reaches here only via the
  // emit/accept exception in the competitive branch; an unverified
  // win is discarded + re-solved there and never reaches here.)
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "kissat-proof-lane" &&
      !candidate.proof_verified) {
    std::cout << "c UNVERIFIED: kissat-proof-lane UNSAT proof was not checked "
                 "within budget; no verified proof against the original formula\n";
  }
  // Competitive kissat-seed-lane win: same shape as kissat-lane (the
  // seeded subprocess captures no proof), so UNSAT is unverified and
  // SAT is proof-backed via its in-lane verified model.
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "kissat-seed-lane") {
    std::cout << "c UNVERIFIED: kissat-seed-lane subprocess verdict (seed "
              << candidate.kissat_seed
              << ") has no proof against the original formula\n";
  }
  // Competitive farkas-lane win: proof-backed only when the lane's
  // checker passed bound to formula_id_original (farkas_bound_verified
  // at verdict assembly); otherwise the win is unverified and marked.
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "farkas-lane" &&
      farkas_bound_verified) {
    std::cout << "c farkas-lane verified D=" << candidate.farkas_cited
              << " Z=" << candidate.farkas_nnz
              << " margin=" << candidate.farkas_margin
              << " seconds=" << candidate.farkas_seconds
              << " formula_id_original=" << verdict_formula_id_original
              << '\n';
  }
  if (result == synsat::Result::Unsat && used_candidate &&
      std::string_view(candidate.method) == "farkas-lane" &&
      !farkas_bound_verified) {
    std::cout << "c UNVERIFIED: farkas-lane verdict not bound to the "
                 "original formula id; no verified Farkas certificate\n";
  }
  // Kissat-wrapper accepted slice wins with no proof against the
  // original clauses: satsuma slice-B refutation and main-kissat UNSAT
  // are unverified (a slice-A win is covered by the xor-gauss lines
  // above when unverified, and is proof-backed when proved; a
  // slice-C win by the feature-transform line above). Under
  // proof_backed_required these flags are never set (the verdict was
  // discarded and re-solved with proof recording in the branch).
  if (result == synsat::Result::Unsat && kwrap_satsuma_refuted)
    std::cout << "c UNVERIFIED: satsuma fix refutation (kissat-wrapper slice) "
                 "has no proof against the original formula\n";
  if (result == synsat::Result::Unsat && kwrap_kissat_refuted)
    std::cout << "c UNVERIFIED: kissat subprocess verdict (kissat-wrapper "
                 "main slice) has no proof against the original formula\n";

  // The trust tier was derived once at verdict assembly above
  // (derive_trust_tier); the path-specific UNVERIFIED lines between
  // there and here only add path detail for unverified verdicts.

  // Single stdout marker for every unverified SOLVED verdict not already
  // covered by a path-specific UNVERIFIED line above (replicating those
  // conditions here): plain competitive lanes, specialists, symmetry
  // lanes, cubes without --cube-lrup, plain UNSAT with no recording, and
  // SAT with no/truncated model. Emitted before the `s` line.
  const bool specific_unverified_printed =
      result == synsat::Result::Unsat &&
      (symmetry_applied || xor_gauss_refuted || feature_transformed_refuted ||
       binary_transformed_refuted || kwrap_satsuma_refuted || kwrap_kissat_refuted ||
       (used_candidate &&
        (std::string_view(candidate.method) == "xor-gauss" ||
         std::string_view(candidate.method) == "feature-transform" ||
         std::string_view(candidate.method) == "binary-factor" ||
         std::string_view(candidate.method) == "binary-factor-inprocess" ||
         std::string_view(candidate.method) == "satsuma-lane" ||
         std::string_view(candidate.method) == "kissat-lane" ||
         std::string_view(candidate.method) == "kissat-seed-lane" ||
         (std::string_view(candidate.method) == "farkas-lane" &&
          !farkas_bound_verified) ||
         (std::string_view(candidate.method) == "kissat-proof-lane" &&
          !candidate.proof_verified))));
  if (trust_tier == "unverified" && !specific_unverified_printed) {
    if (result == synsat::Result::Sat && no_model)
      std::cout << "c UNVERIFIED: SAT model suppressed (--no-model); no witness "
                   "emitted to check\n";
    else if (result == synsat::Result::Sat && model_truncated)
      std::cout << "c UNVERIFIED: SAT model truncated at var cap; no complete "
                   "witness emitted to check\n";
    else if (use_cubes)
      std::cout << "c UNVERIFIED: cube search without --cube-lrup recorded no "
                   "checkable certificate against the original formula\n";
    else if (used_candidate)
      std::cout << "c UNVERIFIED: competitive search method " << candidate.method
                << " recorded no proof against the original formula\n";
    else
      std::cout << "c UNVERIFIED: UNSAT without proof recording (no --proof/"
                   "--lrup certificate emitted and --certified/--require-proof not given)\n";
  }

  if (result == synsat::Result::Sat && no_model) {
    std::cout << "s SATISFIABLE\n";
  } else if (result == synsat::Result::Sat) {
    // Print through the declared variable count (capped at the solver's
    // dense budget), not just through model.size(): the header reserve is
    // clamped to kHeaderReserveCap, so variables above it that never occur
    // in a clause are absent from the solver model. Absent variables print
    // negative, matching how unassigned variables are printed in a model
    // (value 0 is not > 0 in Solver's model generation, and the cube /
    // competitive projections default unassigned variables to false).
    const int declared_variables =
        symmetry_applied ? symmetry_original_variables : variables;
    const int print_variables =
        declared_variables < kMaxDenseVariable ? declared_variables
                                                : kMaxDenseVariable;
    if (declared_variables > kMaxDenseVariable)
      std::cout << "c model truncated at var cap (declared "
                << declared_variables << ")\n";
    std::vector<std::int8_t> assignment(
        static_cast<std::size_t>(print_variables) + 1, -1);
    for (int literal : model) {
      const int variable = literal < 0 ? -literal : literal;
      if (variable >= 1 && variable <= print_variables)
        assignment[static_cast<std::size_t>(variable)] = literal > 0 ? 1 : -1;
    }
    std::cout << "s SATISFIABLE\nv";
    int column = 0;
    for (int variable = 1; variable <= print_variables; ++variable) {
      const int literal =
          assignment[static_cast<std::size_t>(variable)] > 0 ? variable : -variable;
      std::cout << ' ' << literal;
      if (++column == 20) { std::cout << "\nv"; column = 0; }
    }
    std::cout << " 0\n";
  } else if (result == synsat::Result::Unsat) {
    std::cout << "s UNSATISFIABLE\n";
    if (!cube_lrup_path.empty()) {
      if (!cube_result.certificate) throw std::logic_error("cube search kept no certificate");
      std::ofstream package(cube_lrup_path, std::ios::binary);
      if (!package) { std::cerr << "cannot open cube LRUP output: " << cube_lrup_path << '\n'; return 2; }
      synsat::write_cube_lrup_binary(package, *cube_result.certificate);
      package.close();
      if (!package) { std::cerr << "cannot finish cube LRUP output: " << cube_lrup_path << '\n'; return 2; }
    }
    // kissat_proof_emitted / farkas_cert_emitted / gf2_proof_emitted:
    // the verified proof was already written (and re-checked on the
    // written bytes) in the competitive branch; do not overwrite it
    // with the sequential solver's proof (empty on that path).
    if (!output_path.empty() && !kissat_proof_emitted &&
        !farkas_cert_emitted && !gf2_proof_emitted) {
      std::ofstream proof(output_path, std::ios::binary);
      if (!proof) { std::cerr << "cannot open proof output: " << output_path << '\n'; return 2; }
      if (xor_gauss_proved) {
        if (lrup_binary)
          synsat::write_lrup_binary_steps(proof, xor_gauss_proof_inputs,
                                          xor_gauss_proof);
        else
          synsat::write_lrup_steps(proof, xor_gauss_proof_inputs,
                                   xor_gauss_proof);
      } else if (xor_gauss_super_proved) {
        // DEFINE+GAUSS text certificate (text-only by construction; the
        // binary path above never reaches here for super-only refutations).
        proof << xor_gauss_super_text;
      } else if (lrup_path.empty()) proof << solver.drup_proof();
      else if (lrup_binary) solver.write_lrup_binary(proof);
      else solver.write_lrup(proof);
      proof.close();
      if (!proof) { std::cerr << "cannot finish proof output: " << output_path << '\n'; return 2; }
    }
  } else {
    std::cout << "s UNKNOWN\n";
  }

  if (print_stats || print_stats_json) {
    if (used_candidate) std::cerr << "c search_method " << candidate.method << '\n';
    if (used_candidate &&
        (candidate.kissat_proof_preference_waited ||
         candidate.kissat_proof_preference_converted ||
         candidate.kissat_proof_preference_fell_back))
      std::cerr << "c kissat_proof_preference waited="
                << (candidate.kissat_proof_preference_waited ? 1 : 0)
                << " converted=" << (candidate.kissat_proof_preference_converted ? 1 : 0)
                << " fell_back=" << (candidate.kissat_proof_preference_fell_back ? 1 : 0)
                << " wait_seconds " << candidate.kissat_proof_preference_wait_seconds
                << " estimated_seconds "
                << candidate.kissat_proof_preference_estimated_seconds << '\n';
    if (use_cubes) {
      const auto& c = cube_result.cube;
      std::cerr << "c cubes workers " << cubes.workers << " nodes " << c.cubes
                << " splits " << c.splits << " refuted " << c.refuted
                << " core_pruned " << c.core_pruned << " cancelled " << c.cancelled
                << " imported " << c.imported << " max_depth " << c.max_depth
                << " root_worker " << c.root_worker << " solved_by_root " << c.solved_by_root
                << " march_splits " << c.march_splits
                << '\n';
      std::cerr << "c cube_memory workers_started " << c.workers_started
                << " workers_retired " << c.workers_retired
                << " limit_mib " << c.memory_limit_mib
                << " worker_estimate_mib " << c.worker_memory_estimate_mib
                << " peak_mib " << c.peak_memory_mib << '\n';
    }
    // Competitive UNKNOWN (deadline/stop): the sequential fallback below is
    // sticky-interrupted at ~0 conflicts, hiding all lane work. When the
    // lanes' aggregate beats it, report that aggregate instead (it is the
    // sum across workers, not a single trajectory); a fallback that did
    // real work still wins, and winner/proof paths are unchanged.
    const bool show_lane_aggregate =
        !used_candidate && !use_cubes && candidate.status == synsat::Result::Unknown &&
        !candidate.lanes.empty() && candidate.stats.conflicts > solver.stats().conflicts;
    synsat::Stats s = use_cubes ? cube_result.stats
                          : used_candidate ? candidate.stats
                          : show_lane_aggregate ? candidate.stats : solver.stats();
    // Merge main-direct GE harvest (competitive-path GE already travels
    // in candidate.stats; the two routes never both fire).
    { std::uint64_t* dst[8] = {&s.ge_rows_touched, &s.ge_row_entries_scanned, &s.ge_wordops,
                               &s.ge_det_visits_prim, &s.ge_det_visits_win,
                               &s.ge_abstain_cap_visits_prim, &s.ge_abstain_cap_visits_win,
                               &s.ge_abstain_matrix_cap};
      const synsat::Stats& src = xor_gauss_ge;
      const std::uint64_t src_v[8] = {src.ge_rows_touched, src.ge_row_entries_scanned, src.ge_wordops,
                                      src.ge_det_visits_prim, src.ge_det_visits_win,
                                      src.ge_abstain_cap_visits_prim, src.ge_abstain_cap_visits_win,
                                      src.ge_abstain_matrix_cap};
      for (int i = 0; i < 8; ++i) *dst[i] += src_v[i]; }
    if (show_lane_aggregate)
      std::cerr << "c competitive-aggregate stats are the sum across lanes, not a single "
                   "trajectory\n";
    if (!use_cubes && candidate.status == synsat::Result::Unknown && !candidate.lanes.empty()) {
      std::cerr << "c competitive-lanes";
      for (const auto& lane : candidate.lanes)
        std::cerr << ' ' << lane.method << ':' << lane.conflicts << '@'
                  << lane.wall_s << "s/"
                  << (lane.outcome.empty() ? "unknown" : lane.outcome);
      std::cerr << '\n';
    }
    std::cerr << "c conflicts " << s.conflicts << " decisions " << s.decisions
              << " propagations " << s.propagations << " restarts " << s.restarts << " reused_levels " << s.reused_levels
              << " learned " << s.learned << " deleted " << s.deleted
              << " reason_uses " << s.reason_uses
              << " blocker_hits " << s.watcher_blocker_hits
              << " watcher_visits " << s.watcher_visits
              << " clause_fetches " << s.watcher_clause_fetches
              << " stale_watchers " << s.watcher_stale_entries
              << " watch_moves " << s.watcher_relocations
              << " binary_visits " << s.binary_visits
              << " binary_propagations " << s.binary_propagations
              << " binary_conflicts " << s.binary_conflicts
              << " minimized_literals " << s.learned_literals_removed
              << " shrunk_literals " << s.learned_literals_shrunk
              << " gc_runs " << s.garbage_collections
              << " clauses_relocated " << s.clauses_relocated
              << " watcher_clause_remaps " << s.watcher_clause_remaps
              << " binary_clause_remaps " << s.binary_clause_remaps
              << " long_clause_literal_scans " << s.long_clause_literal_scans
              << " lbd_updates " << s.learned_lbd_updates
              << " subsumed_clauses " << s.subsumed_clauses
              << " binary_clauses_simplified " << s.binary_clauses_simplified << '\n';
    if (lp_guide_attempted)
      std::cerr << "c lp_guide_stats status=" << lp_guide_status
                << " reason=" << lp_guide_reason
                << " lp_seconds=" << lp_guide_seconds
                << " vars=" << lp_guide_vars
                << " template_rows=" << lp_guide_template_rows
                << " fractional_count=" << lp_guide_fractional
                << " phases_applied=" << lp_guide_phases << '\n';
    if (s.inprocess_rounds)
      std::cerr << "c inprocess rounds " << s.inprocess_rounds
                << " propagations " << s.inprocess_propagations
                << " root_simplified " << s.root_simplified_clauses
                << " probes " << s.probes << " failed " << s.failed_literals
                << " vivify_checks " << s.vivify_checks << " vivified " << s.vivified_clauses
                << " vivified_literals " << s.vivified_literals
                << " subsumed " << s.inprocess_subsumed
                << " strengthened " << s.strengthened_clauses
                << " eliminated " << s.eliminated_variables
                << " resolvents " << s.resolvents << " gates " << s.gates
                << " substituted " << s.substituted_variables << '\n';
    if (s.inprocess_rounds)
      std::cerr << "c inprocess2 subsume_steps " << s.subsume_steps
                << " eliminate_steps " << s.eliminate_steps
                << " gate_steps " << s.gate_detection_steps
                << " root_calls " << s.root_simplify_calls
                << " root_scans " << s.root_simplify_scans
                << " root_literals " << s.root_simplify_literals << '\n';
    std::cerr << "c modes switches " << s.mode_switches << " stable_conflicts " << s.stable_conflicts
              << " rephases " << s.rephases << " restarts " << s.restarts << '\n';
    // Conditional so default --stats output stays byte-identical.
    if (s.cold_restarts)
      std::cerr << "c cold_restarts " << s.cold_restarts << '\n';
    if (s.focused_vmtf_conflicts)
      std::cerr << "c focused_vmtf_conflicts " << s.focused_vmtf_conflicts << '\n';
    if (s.stall_triggers)
      std::cerr << "c stall_triggers " << s.stall_triggers << '\n';
    if (s.walk_flips || s.walk_improved)
      std::cerr << "c walk flips " << s.walk_flips << " improved " << s.walk_improved << '\n';
    if (s.focused_mode_ns || s.stable_mode_ns)
      std::cerr << "c mode_time focused_ns " << s.focused_mode_ns
                << " stable_ns " << s.stable_mode_ns
                << " focused_conflicts " << s.focused_mode_conflicts
                << " stable_conflicts_mode " << s.stable_mode_conflicts
                << " focused_props " << s.focused_mode_propagations
                << " stable_props " << s.stable_mode_propagations << '\n';
    if (s.sc_decisions || s.mc_decisions || s.clean_decisions || s.sc_learned || s.mc_learned)
      std::cerr << "c scmc decisions sc " << s.sc_decisions << " mc " << s.mc_decisions
                << " clean " << s.clean_decisions
                << " sc_learned " << s.sc_learned << " mc_learned " << s.mc_learned
                << " sc_lbd_sum " << s.sc_learned_lbd_sum
                << " mc_lbd_sum " << s.mc_learned_lbd_sum << '\n';
    std::cerr << "c stats_version 1\n";
    std::cerr << "c trust_tier " << trust_tier << '\n';
    std::cerr << "c proof_recorded " << (proof_recorded ? 1 : 0)
              << " proof_emitted " << (proof_emitted ? 1 : 0)
              << " model_emitted " << (model_emitted ? 1 : 0)
              << " model_truncated " << (model_truncated ? 1 : 0) << '\n';
    if (kissat_wrapper) {
      std::cerr << "c search_method kissat-wrapper\n";
      std::cerr << "c kissat-wrapper-stats winning_slice=" << kwrap_winning_slice
                << " slice=gf2 outcome=" << kwrap_gf2_outcome
                << " seconds=" << kwrap_gf2_seconds
                << " budget=" << kwrap_gf2_budget << '\n';
      std::cerr << "c kissat-wrapper-stats slice=satsuma outcome="
                << kwrap_satsuma_outcome << " seconds=" << kwrap_satsuma_seconds
                << " budget=" << kwrap_satsuma_budget << '\n';
      std::cerr << "c kissat-wrapper-stats slice=feature outcome="
                << kwrap_feature_outcome << " seconds=" << kwrap_feature_seconds
                << " budget=" << kwrap_feature_budget << '\n';
      std::cerr << "c kissat-wrapper-stats slice=kissat outcome="
                << kwrap_kissat_outcome << " seconds=" << kwrap_kissat_seconds
                << '\n';
      std::cerr << "c kissat-wrapper-stats slice=plain outcome="
                << kwrap_plain_outcome << " seconds=" << kwrap_plain_seconds
                << '\n';
    }
    std::cerr << "c elapsed "
              << std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
              << '\n';
    if (print_stats_json) {
      const double elapsed_s =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
      std::ostringstream json;
      json << std::setprecision(15);
      json << "{\"version\":1,\"stats_schema\":1";
      const auto jnum = [&](const char* key, const auto value) {
        json << ",\"" << key << "\":" << value;
      };
      jnum("elapsed_s", elapsed_s);
      jnum("conflicts", s.conflicts);
      jnum("decisions", s.decisions);
      jnum("propagations", s.propagations);
      jnum("restarts", s.restarts);
      jnum("reused_levels", s.reused_levels);
      jnum("learned", s.learned);
      jnum("learnt", s.learned);
      jnum("deleted", s.deleted);
      jnum("reason_uses", s.reason_uses);
      jnum("blocker_hits", s.watcher_blocker_hits);
      jnum("watcher_blocker_hits", s.watcher_blocker_hits);
      jnum("watcher_visits", s.watcher_visits);
      jnum("clause_fetches", s.watcher_clause_fetches);
      jnum("watcher_clause_fetches", s.watcher_clause_fetches);
      jnum("stale_watchers", s.watcher_stale_entries);
      jnum("watcher_stale_entries", s.watcher_stale_entries);
      jnum("watch_moves", s.watcher_relocations);
      jnum("watcher_relocations", s.watcher_relocations);
      jnum("binary_visits", s.binary_visits);
      jnum("binary_propagations", s.binary_propagations);
      jnum("binary_conflicts", s.binary_conflicts);
      jnum("learned_literals_before_minimization", s.learned_literals_before_minimization);
      jnum("minimized_literals", s.learned_literals_removed);
      jnum("learned_literals_removed", s.learned_literals_removed);
      jnum("dwarf_scans", s.dwarf_scans);
      jnum("shrunk_literals", s.learned_literals_shrunk);
      jnum("learned_literals_shrunk", s.learned_literals_shrunk);
      jnum("gc_runs", s.garbage_collections);
      jnum("garbage_collections", s.garbage_collections);
      jnum("clauses_relocated", s.clauses_relocated);
      jnum("watcher_clause_remaps", s.watcher_clause_remaps);
      jnum("binary_clause_remaps", s.binary_clause_remaps);
      jnum("native_cardinality_propagations", s.native_cardinality_propagations);
      jnum("native_cardinality_conflicts", s.native_cardinality_conflicts);
      jnum("long_clause_literal_scans", s.long_clause_literal_scans);
      jnum("lbd_updates", s.learned_lbd_updates);
      jnum("learned_lbd_updates", s.learned_lbd_updates);
      jnum("subsumed_clauses", s.subsumed_clauses);
      jnum("exported_clauses", s.exported_clauses);
      jnum("imported_clauses", s.imported_clauses);
      jnum("binary_clauses_simplified", s.binary_clauses_simplified);
      jnum("inprocess_rounds", s.inprocess_rounds);
      jnum("inprocess_propagations", s.inprocess_propagations);
      jnum("root_simplified_clauses", s.root_simplified_clauses);
      jnum("probes", s.probes);
      jnum("failed_literals", s.failed_literals);
      jnum("vivify_checks", s.vivify_checks);
      jnum("vivified_clauses", s.vivified_clauses);
      jnum("vivified_literals", s.vivified_literals);
      jnum("inprocess_subsumed", s.inprocess_subsumed);
      jnum("strengthened_clauses", s.strengthened_clauses);
      jnum("eliminated_variables", s.eliminated_variables);
      jnum("resolvents", s.resolvents);
      jnum("gates", s.gates);
      jnum("substituted_variables", s.substituted_variables);
      jnum("subsume_steps", s.subsume_steps);
      jnum("eliminate_steps", s.eliminate_steps);
      jnum("gate_detection_steps", s.gate_detection_steps);
      jnum("root_simplify_calls", s.root_simplify_calls);
      jnum("root_simplify_scans", s.root_simplify_scans);
      jnum("root_simplify_literals", s.root_simplify_literals);
      jnum("search_ns", s.search_ns);
      jnum("proof_record_ns", s.proof_record_ns);
      jnum("mode_switches", s.mode_switches);
      jnum("stable_conflicts", s.stable_conflicts);
      jnum("rephases", s.rephases);
      jnum("cold_restarts", s.cold_restarts);
      jnum("stall_triggers", s.stall_triggers);
      jnum("focused_vmtf_conflicts", s.focused_vmtf_conflicts);
      jnum("focused_mode_ns", s.focused_mode_ns);
      jnum("stable_mode_ns", s.stable_mode_ns);
      jnum("focused_mode_conflicts", s.focused_mode_conflicts);
      jnum("stable_mode_conflicts", s.stable_mode_conflicts);
      jnum("focused_mode_propagations", s.focused_mode_propagations);
      jnum("stable_mode_propagations", s.stable_mode_propagations);
      jnum("sc_decisions", s.sc_decisions);
      jnum("mc_decisions", s.mc_decisions);
      jnum("clean_decisions", s.clean_decisions);
      jnum("sc_learned", s.sc_learned);
      jnum("mc_learned", s.mc_learned);
      jnum("sc_learned_lbd_sum", s.sc_learned_lbd_sum);
      jnum("mc_learned_lbd_sum", s.mc_learned_lbd_sum);
      // SD0 block (round2-04 s2): present iff the census ran on this
      // stats lifetime (sd0_census_enabled), never zero-filled.
      if (s.sd0_census_enabled > 0) {
        jnum("sd0_learned_n_struct", s.sd0_learned_n_struct);
        jnum("sd0_learned_n_sim", s.sd0_learned_n_sim);
        jnum("sd0_learned_n_other", s.sd0_learned_n_other);
        jnum("sd0_lbd_sum_struct", s.sd0_lbd_sum_struct);
        jnum("sd0_lbd_sum_sim", s.sd0_lbd_sum_sim);
        jnum("sd0_lbd_sum_other", s.sd0_lbd_sum_other);
        jnum("sd0_lbd_le6_n_struct", s.sd0_lbd_le6_n_struct);
        jnum("sd0_lbd_le6_n_sim", s.sd0_lbd_le6_n_sim);
        jnum("sd0_lbd_le6_n_other", s.sd0_lbd_le6_n_other);
        jnum("sd0_size_sum_struct", s.sd0_size_sum_struct);
        jnum("sd0_size_sum_sim", s.sd0_size_sum_sim);
        jnum("sd0_size_sum_other", s.sd0_size_sum_other);
        jnum("sd0_trail_n_struct", s.sd0_trail_n_struct);
        jnum("sd0_trail_n_sim", s.sd0_trail_n_sim);
        jnum("sd0_trail_n_other", s.sd0_trail_n_other);
        jnum("sd0_conf_n_struct", s.sd0_conf_n_struct);
        jnum("sd0_conf_n_sim", s.sd0_conf_n_sim);
        jnum("sd0_conf_n_other", s.sd0_conf_n_other);
        jnum("sd0_btlevel_sum_struct", s.sd0_btlevel_sum_struct);
        jnum("sd0_btlevel_sum_sim", s.sd0_btlevel_sum_sim);
        jnum("sd0_btlevel_sum_other", s.sd0_btlevel_sum_other);
        jnum("sd0_margin_n", s.sd0_margin_n);
        jnum("sd0_margin_hist0", s.sd0_margin_hist0);
        jnum("sd0_margin_hist1", s.sd0_margin_hist1);
        jnum("sd0_margin_hist2", s.sd0_margin_hist2);
        jnum("sd0_margin_hist3", s.sd0_margin_hist3);
        jnum("sd0_margin_hist4", s.sd0_margin_hist4);
        jnum("sd0_anomaly_learned_mismatch", s.sd0_anomaly_learned_mismatch);
        jnum("sd0_anomaly_margin_zero", s.sd0_anomaly_margin_zero);
        jnum("sd0_census_enabled", s.sd0_census_enabled);
      }
      // GE block (round2-05 s2): present iff a GF(2) detector ran and
      // recorded work on this route (any counter nonzero).
      if (s.ge_det_visits_prim || s.ge_det_visits_win || s.ge_rows_touched ||
          s.ge_wordops || s.ge_abstain_matrix_cap || s.ge_abstain_cap_visits_prim ||
          s.ge_abstain_cap_visits_win || s.ge_row_entries_scanned) {
        jnum("ge_rows_touched", s.ge_rows_touched);
        jnum("ge_row_entries_scanned", s.ge_row_entries_scanned);
        jnum("ge_wordops", s.ge_wordops);
        jnum("ge_det_visits_prim", s.ge_det_visits_prim);
        jnum("ge_det_visits_win", s.ge_det_visits_win);
        jnum("ge_abstain_cap_visits_prim", s.ge_abstain_cap_visits_prim);
        jnum("ge_abstain_cap_visits_win", s.ge_abstain_cap_visits_win);
        jnum("ge_abstain_matrix_cap", s.ge_abstain_matrix_cap);
      }
      // Phase-timer block: present iff phase timing was enabled on this
      // stats lifetime (phase_timing_enabled latch), so off-state output
      // is byte-identical to before. garbage_collect_ns is a subset of
      // reduce_database_ns; never sum the two.
      if (s.phase_timing_enabled > 0) {
        jnum("propagate_ns", s.propagate_ns);
        jnum("minimize_ns", s.minimize_ns);
        jnum("reduce_database_ns", s.reduce_database_ns);
        jnum("garbage_collect_ns", s.garbage_collect_ns);
        jnum("phase_timing_enabled", s.phase_timing_enabled);
      }
      json << ",\"trust_tier\":\"" << json_escape(trust_tier) << '"';
      // Verdict formula binding (additive keys): SHA-256 ids of the
      // original input formula and of the formula the winning path
      // actually solved, plus whether they differ. Always present on
      // every --stats-json verdict (empty only if a formula could not
      // be re-read at verdict assembly; see Verdict in this file).
      json << ",\"formula_id_original\":\""
           << json_escape(verdict.formula_id_original) << '"';
      json << ",\"formula_id_solved\":\""
           << json_escape(verdict.formula_id_solved) << '"';
      json << ",\"transform_applied\":"
           << (verdict.transform_applied ? "true" : "false");
      json << ",\"certified\":" << (certified ? "true" : "false");
      json << ",\"require_proof\":" << (require_proof ? "true" : "false");
      json << ",\"proof_recorded\":" << (proof_recorded ? "true" : "false");
      json << ",\"proof_emitted\":" << (proof_emitted ? "true" : "false");
      json << ",\"model_emitted\":" << (model_emitted ? "true" : "false");
      json << ",\"model_truncated\":" << (model_truncated ? "true" : "false");
      if (require_proof_demoted) json << ",\"require_proof_demoted\":true";
      if (used_candidate)
        json << ",\"search_method\":\"" << json_escape(std::string_view(candidate.method))
             << '"';
      // Only for kissat-proof-lane wins: whether its UNSAT proof was
      // actually checked (tier then proof-backed with
      // proof_recorded=false; absent for every other method, keeping
      // Wave 86 JSON byte-identical when the lane is killed/absent).
      if (used_candidate &&
          std::string_view(candidate.method) == "kissat-proof-lane")
        json << ",\"proof_verified\":" << (candidate.proof_verified ? "true" : "false");
      // Only for GF(2) Tier-C-backed verdicts (sequential --xor-gauss or
      // competitive xor-gauss specialist, checker PASS bound to
      // formula_id_original): absent otherwise, keeping --stats-json
      // byte-identical on every pre-Tier-C path.
      if (gf2_bound_verified) {
        json << ",\"gf2_verified\":true";
        json << ",\"gf2_system\":\"" << json_escape(gf2_bound_system) << '"';
        jnum("gf2_dependency", gf2_bound_dependency);
        jnum("gf2_work", gf2_bound_work);
      }
      // Only for kissat-seed-lane wins: the --seed the winning lane
      // ran with (absent for every other method, keeping JSON
      // byte-identical whenever the seed lane is killed/absent).
      if (used_candidate &&
          std::string_view(candidate.method) == "kissat-seed-lane")
        jnum("kissat_seed", candidate.kissat_seed);
      // Only when the proof preference actually fired (a wait, an
      // adopt-finished conversion, or a fallback after waiting):
      // absent otherwise, keeping --stats-json byte-identical to the
      // pre-preference race whenever the preference is killed/absent.
      if (used_candidate &&
          (candidate.kissat_proof_preference_waited ||
           candidate.kissat_proof_preference_converted ||
           candidate.kissat_proof_preference_fell_back)) {
        json << ",\"kissat_proof_preference_waited\":"
             << (candidate.kissat_proof_preference_waited ? "true" : "false");
        json << ",\"kissat_proof_preference_converted\":"
             << (candidate.kissat_proof_preference_converted ? "true" : "false");
        json << ",\"kissat_proof_preference_fell_back\":"
             << (candidate.kissat_proof_preference_fell_back ? "true" : "false");
        jnum("kissat_proof_preference_wait_seconds",
             candidate.kissat_proof_preference_wait_seconds);
        jnum("kissat_proof_preference_estimated_seconds",
             candidate.kissat_proof_preference_estimated_seconds);
      }
      if (used_candidate && !candidate.router_strategy.empty()) {
        json << ",\"router_strategy\":\"" << json_escape(candidate.router_strategy) << '"';
        json << ",\"router_tier\":\"" << json_escape(candidate.router_tier) << '"';
        json << ",\"router_reason\":\"" << json_escape(candidate.router_reason) << '"';
        jnum("fp_vars", candidate.fp_vars);
        jnum("fp_clauses", candidate.fp_clauses);
        jnum("fp_lits", candidate.fp_lits);
        jnum("fp_avglen", candidate.fp_avglen);
        jnum("fp_fracbin", candidate.fp_fracbin);
        jnum("fp_xor3", candidate.fp_xor3);
        jnum("fp_xor2", candidate.fp_xor2);
        jnum("fp_occmax", candidate.fp_occmax);
        jnum("fp_occmed", candidate.fp_occmed);
        jnum("fp_pairmax", candidate.fp_pairmax);
        jnum("fp_paircapped", candidate.fp_paircapped ? 1 : 0);
        jnum("fp_small", candidate.fp_small ? 1 : 0);
        jnum("fp_prim_inconsistent", candidate.fp_prim_inconsistent ? 1 : 0);
        jnum("fp_seconds", candidate.fp_seconds);
      }
      // Farkas per-code abstain histogram (round2-02 s3): one detector
      // run per competitive search, so the firing code reads 1 and the
      // other known codes 0; the reason string is emitted verbatim.
      if (used_candidate && candidate.farkas_abstain_n > 0) {
        const std::string& fr = candidate.farkas_abstain_reason;
        jnum("farkas_abstain_n", candidate.farkas_abstain_n);
        json << ",\"farkas_abstain_reason\":\"" << json_escape(fr) << '"';
        jnum("farkas_abstain_cap_literals", fr == "cap_literals" ? 1 : 0);
        jnum("farkas_abstain_no_expected_id", fr == "no_expected_id" ? 1 : 0);
        jnum("farkas_abstain_empty_cnf", fr == "empty_cnf" ? 1 : 0);
        jnum("farkas_abstain_no_primary_family", fr == "no_primary_family" ? 1 : 0);
        jnum("farkas_abstain_cap_primary_literals", fr == "cap_primary_literals" ? 1 : 0);
        jnum("farkas_abstain_alo_not_literal_partition", fr == "alo_not_literal_partition" ? 1 : 0);
        jnum("farkas_abstain_alo_repeated_variable", fr == "alo_repeated_variable" ? 1 : 0);
        jnum("farkas_abstain_cap_bk", fr == "cap_bk" ? 1 : 0);
        jnum("farkas_abstain_cap_bk_work", fr == "cap_bk_work" ? 1 : 0);
        jnum("farkas_abstain_cap_bk_cliques", fr == "cap_bk_cliques" ? 1 : 0);
        jnum("farkas_abstain_rhs_nonpositive", fr == "rhs_nonpositive" ? 1 : 0);
        jnum("farkas_abstain_no_partition", fr == "no_partition" ? 1 : 0);
      }
      if (use_cubes) {
        const auto& c = cube_result.cube;
        jnum("cubes_workers", cubes.workers);
        jnum("cubes_nodes", c.cubes);
        jnum("cubes_splits", c.splits);
        jnum("cubes_refuted", c.refuted);
        jnum("cubes_core_pruned", c.core_pruned);
        jnum("cubes_cancelled", c.cancelled);
        jnum("cubes_imported", c.imported);
        jnum("cubes_max_depth", c.max_depth);
        jnum("cubes_solved_by_root", c.solved_by_root ? 1 : 0);
      }
      if (!candidate.lanes.empty()) {
        jnum("competitive_lanes", candidate.lanes.size());
        json << ",\"lanes\":[";
        bool lanes_first = true;
        for (const auto& lane : candidate.lanes) {
          if (!lanes_first) json << ',';
          lanes_first = false;
          json << "{\"method\":\"" << json_escape(lane.method)
               << "\",\"conflicts\":" << lane.conflicts
               << ",\"wall_s\":" << lane.wall_s << ",\"outcome\":\""
               << json_escape(lane.outcome.empty() ? "unknown" : lane.outcome)
               << "\"";
          if (lane.satsuma_vars_before > 0)
            json << ",\"satsuma_vars_before\":" << lane.satsuma_vars_before
                 << ",\"satsuma_vars_after\":" << lane.satsuma_vars_after
                 << ",\"satsuma_clauses_before\":" << lane.satsuma_clauses_before
                 << ",\"satsuma_clauses_after\":" << lane.satsuma_clauses_after;
          json << "}";
        }
        json << ']';
      }
      // Encoding summary of the original input (additive, all modes):
      // recomputed O(L) here, at stats emission only -- never in the
      // prologue -- by streaming input_path once (the plain path streams
      // clauses into the solver and keeps no materialized CNF in scope
      // here; the materialized branches' cnfs are branch-local). Stdin
      // input (empty input_path) cannot be re-read, so the keys are
      // omitted there. enc_vars is the declared header variable count
      // (the fp_vars convention); a length-0 clause counts toward
      // enc_clauses/enc_lits but no length bucket.
      if (!input_path.empty()) {
        synsat::CnfInputStream enc_stream;
        std::string enc_error;
        if (synsat::open_cnf(input_path.c_str(), enc_stream, enc_error)) {
          std::uint64_t enc_clauses = 0, enc_lits = 0, enc_len1 = 0,
                        enc_len2 = 0, enc_len3 = 0, enc_len4_7 = 0,
                        enc_len8plus = 0, enc_maxlen = 0;
          int enc_declared = 0;
          const bool enc_ok = read_dimacs(
              enc_stream, enc_declared, [](int) {},
              [&](const auto& clause) {
                const std::size_t len = clause.size();
                ++enc_clauses;
                enc_lits += len;
                if (len == 1) ++enc_len1;
                else if (len == 2) ++enc_len2;
                else if (len == 3) ++enc_len3;
                else if (len >= 4 && len <= 7) ++enc_len4_7;
                else if (len >= 8) ++enc_len8plus;
                if (len > enc_maxlen) enc_maxlen = len;
              });
          if (enc_ok) {
            jnum("enc_vars", enc_declared);
            jnum("enc_clauses", enc_clauses);
            jnum("enc_lits", enc_lits);
            jnum("enc_len1", enc_len1);
            jnum("enc_len2", enc_len2);
            jnum("enc_len3", enc_len3);
            jnum("enc_len4_7", enc_len4_7);
            jnum("enc_len8plus", enc_len8plus);
            jnum("enc_maxlen", enc_maxlen);
            jnum("enc_frac_binary",
                 enc_clauses > 0 ? static_cast<double>(enc_len2) /
                                       static_cast<double>(enc_clauses)
                                 : 0.0);
          }
        }
      }
      // Satsuma symmetry telemetry: candidate (lane) sizes when a
      // competitive winner came from the satsuma lane; the sequential
      // --symmetry path has no pre-parsed CNF at its satsuma site
      // (main.cpp ~2093, input unread there), so its before/after sizes
      // are counted here by streaming the original and solved files
      // (emission-time only, like enc_* above).
      {
        std::uint64_t satsuma_vars_before = 0, satsuma_vars_after = 0,
                      satsuma_clauses_before = 0, satsuma_clauses_after = 0;
        if (used_candidate) {
          satsuma_vars_before = candidate.satsuma_vars_before;
          satsuma_vars_after = candidate.satsuma_vars_after;
          satsuma_clauses_before = candidate.satsuma_clauses_before;
          satsuma_clauses_after = candidate.satsuma_clauses_after;
        } else if (symmetry_applied && !input_path.empty()) {
          const auto count_cnf = [](const std::string& path,
                                    std::uint64_t& vars_out,
                                    std::uint64_t& clauses_out) {
            synsat::CnfInputStream stream;
            std::string error;
            if (!synsat::open_cnf(path.c_str(), stream, error)) return;
            int declared = 0;
            std::uint64_t clauses = 0;
            if (read_dimacs(stream, declared, [](int) {},
                            [&](const auto&) { ++clauses; })) {
              vars_out = static_cast<std::uint64_t>(declared);
              clauses_out = clauses;
            }
          };
          count_cnf(input_path, satsuma_vars_before, satsuma_clauses_before);
          count_cnf(solve_path, satsuma_vars_after, satsuma_clauses_after);
        }
        if (satsuma_vars_before > 0) {
          jnum("satsuma_vars_before", satsuma_vars_before);
          jnum("satsuma_vars_after", satsuma_vars_after);
          jnum("satsuma_clauses_before", satsuma_clauses_before);
          jnum("satsuma_clauses_after", satsuma_clauses_after);
        }
      }
      // Additive kissat-wrapper fields, present only in wrapper mode
      // (wrapper-off JSON stays byte-identical).
      if (kissat_wrapper) {
        const auto jstr = [&](const char* key, const std::string& value) {
          json << ",\"" << key << "\":\"" << json_escape(value) << '"';
        };
        json << ",\"wrapper_mode\":\"kissat-wrapper\"";
        jstr("kwrap_winning_slice", kwrap_winning_slice);
        jstr("kwrap_gf2_outcome", kwrap_gf2_outcome);
        jnum("kwrap_gf2_seconds", kwrap_gf2_seconds);
        jnum("kwrap_gf2_budget_s", kwrap_gf2_budget);
        jstr("kwrap_satsuma_outcome", kwrap_satsuma_outcome);
        jnum("kwrap_satsuma_seconds", kwrap_satsuma_seconds);
        jnum("kwrap_satsuma_budget_s", kwrap_satsuma_budget);
        jstr("kwrap_feature_outcome", kwrap_feature_outcome);
        jnum("kwrap_feature_seconds", kwrap_feature_seconds);
        jnum("kwrap_feature_budget_s", kwrap_feature_budget);
        jstr("kwrap_kissat_outcome", kwrap_kissat_outcome);
        jnum("kwrap_kissat_seconds", kwrap_kissat_seconds);
        jstr("kwrap_plain_outcome", kwrap_plain_outcome);
        jnum("kwrap_plain_seconds", kwrap_plain_seconds);
      }
      json << '}';
      std::cerr << json.str() << '\n';
    }
  }
  return result == synsat::Result::Sat ? 10 : result == synsat::Result::Unsat ? 20 : 0;
} catch (const std::exception& error) {
  std::cerr << "synsat: " << error.what() << '\n';
  return 2;
}
