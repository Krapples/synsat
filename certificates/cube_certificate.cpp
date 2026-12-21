#include "cube_certificate.hpp"

#include "lrup_check.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <functional>
#include <istream>
#include <limits>
#include <map>
#include <ostream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace synsat {
namespace {

constexpr char kHeader[] = "SYNSAT-CUBE-LRUP-1";
constexpr char kDepthHeader[] = "SYNSAT-CUBE-LRUP-2";  // cubes listed as "depth index"
constexpr char kImportHeader[] = "SYNSAT-CUBE-LRUP-3";  // format 2 plus part imports

void require(bool condition, const char* message) {
  if (!condition) throw std::invalid_argument(message);
}

std::size_t product(const std::vector<std::vector<int>>& selectors) {
  require(!selectors.empty(), "cube certificate has no selector groups");
  std::size_t count = 1;
  for (const auto& group : selectors) {
    require(!group.empty() && group.size() <= kMaxCertificateProduct / count,
            "invalid cube product");
    count *= group.size();
  }
  return count;
}

bool has_cube_depths(const CubeLrupCertificate& certificate) {
  return std::any_of(certificate.parts.begin(), certificate.parts.end(),
                     [](const CubeLrupPart& part) { return !part.cube_depths.empty(); });
}

bool has_imports(const CubeLrupCertificate& certificate) {
  return std::any_of(certificate.parts.begin(), certificate.parts.end(),
                     [](const CubeLrupPart& part) { return !part.imports.empty(); });
}

// Import tables name other, existing parts, in increasing addition order.
// Returns which parts some import reads from.
std::vector<char> check_import_tables(const CubeLrupCertificate& certificate) {
  std::vector<char> exporters(certificate.parts.size(), 0);
  for (std::size_t at = 0; at < certificate.parts.size(); ++at) {
    std::uint64_t previous = 0;
    for (const auto& import : certificate.parts[at].imports) {
      require(import.addition > previous, "cube part imports must follow addition order");
      require(import.source_part < certificate.parts.size() && import.source_part != at,
              "cube part import names an invalid source part");
      require(import.source_addition > 0, "cube part import names an invalid source addition");
      previous = import.addition;
      exporters[import.source_part] = 1;
    }
  }
  return exporters;
}

std::size_t cube_depth(const CubeLrupPart& part, std::size_t at, std::size_t groups) {
  return part.cube_depths.empty() ? groups : part.cube_depths[at];
}

// The listed cubes by depth, numbered in part order. radix[d] is the number of
// depth-d cubes, so a depth-d prefix's children are index + c * radix[d].
struct CubeTree {
  std::vector<std::size_t> radix;
  std::vector<std::unordered_map<std::size_t, std::size_t>> leaves;  // [depth]: index -> cube
  std::size_t listed = 0;
};

CubeTree build_cube_tree(const CubeLrupCertificate& certificate) {
  const auto& selectors = certificate.selectors;
  (void)product(selectors);
  CubeTree tree;
  tree.radix.push_back(1);
  for (const auto& group : selectors) tree.radix.push_back(tree.radix.back() * group.size());
  tree.leaves.resize(selectors.size() + 1);
  require(!certificate.parts.empty(), "cube certificate has no worker parts");
  const auto exporters = check_import_tables(certificate);
  for (std::size_t part_index = 0; part_index < certificate.parts.size(); ++part_index) {
    const auto& part = certificate.parts[part_index];
    require(!part.cubes.empty() || exporters[part_index],
            "worker supplies no cube exclusions");
    require(part.cube_depths.empty() || part.cube_depths.size() == part.cubes.size(),
            "cube depth list does not match the cube list");
    for (std::size_t at = 0; at < part.cubes.size(); ++at) {
      const std::size_t depth = cube_depth(part, at, selectors.size());
      require(depth >= 1 && depth <= selectors.size(), "invalid cube depth");
      require(part.cubes[at] < tree.radix[depth], "cube index out of range");
      require(tree.listed < kMaxCertificateCubes, "too many cubes in certificate");
      require(tree.leaves[depth].emplace(part.cubes[at], tree.listed).second,
              "duplicate cube in certificate");
      ++tree.listed;
    }
  }
  return tree;
}

// Post-order walk from the root over the prefixes no listed cube covers:
// on_leaf(cube) is a listed cube's value, on_node(depth, index, children)
// combines a prefix's children in group order. Throws if some full selector
// combination lies under no listed cube. An uncovered prefix is followed
// straight down its first child, so a failing walk stays short. Iterative
// (explicit stack): the depth is the selector-group count, which parser caps
// allow to far exceed a safe call-stack depth.
template <typename Value, typename OnLeaf, typename OnNode>
Value walk_cube_tree(const CubeTree& tree, std::size_t depth, std::size_t index,
                     const OnLeaf& on_leaf, const OnNode& on_node) {
  if (depth > 0) {
    const auto leaf = tree.leaves[depth].find(index);
    if (leaf != tree.leaves[depth].end()) return on_leaf(leaf->second);
  }
  require(depth + 1 < tree.radix.size(),
          "cube certificate does not cover the selector product");
  struct Frame {
    std::size_t depth;
    std::size_t index;
    std::size_t choices;
    std::size_t next_choice = 0;
    std::vector<Value> children;
  };
  std::vector<Frame> stack;
  stack.push_back({depth, index, tree.radix[depth + 1] / tree.radix[depth]});
  while (!stack.empty()) {
    Frame& frame = stack.back();
    if (frame.next_choice < frame.choices) {
      const std::size_t choice = frame.next_choice++;
      const std::size_t child_depth = frame.depth + 1;
      const std::size_t child_index = frame.index + choice * tree.radix[frame.depth];
      const auto leaf = tree.leaves[child_depth].find(child_index);
      if (leaf != tree.leaves[child_depth].end()) {
        frame.children.push_back(on_leaf(leaf->second));
        continue;
      }
      require(child_depth + 1 < tree.radix.size(),
              "cube certificate does not cover the selector product");
      const std::size_t child_choices =
          tree.radix[child_depth + 1] / tree.radix[child_depth];
      stack.push_back({child_depth, child_index, child_choices});
      continue;
    }
    auto result = on_node(frame.depth, frame.index, std::move(frame.children));
    stack.pop_back();
    if (stack.empty()) return result;
    stack.back().children.push_back(std::move(result));
  }
  throw std::invalid_argument("cube certificate does not cover the selector product");
}

// Formats with to_chars into one buffer and writes once, instead of a
// locale-aware operator<< per literal.
void write_clause(std::ostream& output, const std::vector<int>& clause) {
  std::string line;
  line.reserve(clause.size() * 8 + 2);
  char digits[16];
  for (int literal : clause) {
    const auto end = std::to_chars(digits, digits + sizeof(digits), literal).ptr;
    line.append(digits, end);
    line.push_back(' ');
  }
  line += "0\n";
  output.write(line.data(), static_cast<std::streamsize>(line.size()));
}

std::vector<int> read_clause(std::istream& input) {
  std::vector<int> clause;
  int literal = 0;
  while (input >> literal) {
    if (literal == 0) return clause;
    require(literal != std::numeric_limits<int>::min(), "invalid cube certificate literal");
    clause.push_back(literal);
  }
  throw std::invalid_argument("truncated cube certificate clause");
}

std::vector<int> normalized_clause(std::vector<int> clause) {
  std::sort(clause.begin(), clause.end());
  clause.erase(std::unique(clause.begin(), clause.end()), clause.end());
  return clause;
}

int variable_of(int literal) {
  require(literal != 0 && literal != std::numeric_limits<int>::min(),
          "invalid literal while flattening cube LRUP");
  return literal < 0 ? -literal : literal;
}

int remap_literal(int literal, int base_variables, std::size_t private_offset) {
  const auto variable = static_cast<std::uint64_t>(variable_of(literal));
  if (variable <= static_cast<std::uint64_t>(base_variables)) return literal;
  const auto mapped = static_cast<std::uint64_t>(base_variables) + private_offset +
                      (variable - static_cast<std::uint64_t>(base_variables));
  if (mapped > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("flattened cube LRUP variable range overflows int");
  const auto result = static_cast<int>(mapped);
  return literal < 0 ? -result : result;
}

struct ClauseHash {
  std::size_t operator()(const std::vector<int>& clause) const noexcept {
    std::size_t hash = clause.size();
    for (int literal : clause)
      hash ^= std::hash<int>{}(literal) +
              static_cast<std::size_t>(0x9e3779b97f4a7c15ULL) + (hash << 6) + (hash >> 2);
    return hash;
  }
};

// Sorted copy (duplicates kept) so map equality is exactly the permutation
// match the previous per-group base scans required.
std::vector<int> sorted_clause(std::vector<int> clause) {
  std::sort(clause.begin(), clause.end());
  return clause;
}

using BaseClauseIndex = std::unordered_map<std::vector<int>, std::size_t, ClauseHash>;

// First 1-based id of each base clause. Built once so coverage/flatten
// selector lookups are O(1) instead of a full base scan per group.
BaseClauseIndex build_base_clause_index(const std::vector<std::vector<int>>& base) {
  BaseClauseIndex index;
  index.reserve(base.size() * 2);
  for (std::size_t at = 0; at < base.size(); ++at)
    index.emplace(sorted_clause(base[at]), at + 1);
  return index;
}

// Binary package: this line, then LEB128 varints. Counts are unsigned;
// literals and LRUP references use binary LRAT's sign encoding (2v, 2|v|+1),
// so 0 can end a clause or hint list. References stay relative (LrupStep), so
// reading needs no clause-ID translation table.
constexpr char kBinaryHeader[] = "SYNSAT-CUBE-LRUP-B1";
constexpr char kBinaryDepthHeader[] = "SYNSAT-CUBE-LRUP-B2";  // each cube: depth, index
constexpr char kBinaryImportHeader[] = "SYNSAT-CUBE-LRUP-B3";  // B2 plus part imports

void put_unsigned(std::vector<char>& buffer, std::uint64_t value) {
  while (value >= 128) {
    buffer.push_back(static_cast<char>(128 | (value & 127)));
    value >>= 7;
  }
  buffer.push_back(static_cast<char>(value));
}

void put_signed(std::vector<char>& buffer, std::int64_t value) {
  require(value != std::numeric_limits<std::int64_t>::min(),
          "cube certificate integer is too large for binary encoding");
  put_unsigned(buffer, value >= 0 ? static_cast<std::uint64_t>(value) * 2
                                  : static_cast<std::uint64_t>(-value) * 2 + 1);
}

void put_clause(std::vector<char>& buffer, const std::vector<int>& clause) {
  for (int literal : clause) put_signed(buffer, literal);
  buffer.push_back(0);
}

class BinaryReader {
 public:
  explicit BinaryReader(std::string data) : data_(std::move(data)) {}
  std::size_t remaining() const { return data_.size() - position_; }
  bool at_end() const { return position_ == data_.size(); }
  char byte() {
    require(position_ < data_.size(), "truncated binary cube LRUP package");
    return data_[position_++];
  }
  std::uint64_t unsigned_value() {
    std::uint64_t value = 0;
    for (int shift = 0;; shift += 7) {
      const auto next = static_cast<unsigned char>(byte());
      require(shift < 63 || (shift == 63 && next <= 1), "binary cube LRUP varint overflows");
      value |= static_cast<std::uint64_t>(next & 127) << shift;
      if (next < 128) {
        // Canonical LEB128 only: a multi-byte varint's final group is
        // nonzero (put_unsigned never pads with zero groups).
        require(shift == 0 || (next & 127) != 0,
                "binary cube LRUP varint is not canonical");
        return value;
      }
    }
  }
  std::int64_t signed_value() {
    const std::uint64_t encoded = unsigned_value();
    const auto magnitude = static_cast<std::int64_t>(encoded >> 1);
    return (encoded & 1) ? -magnitude : magnitude;
  }
  // A count of items that each take at least one byte.
  std::size_t count() {
    const std::uint64_t value = unsigned_value();
    require(value <= remaining(), "binary cube LRUP count exceeds the package");
    return static_cast<std::size_t>(value);
  }
  std::vector<int> clause() {
    std::vector<int> literals;
    while (true) {
      const std::int64_t literal = signed_value();
      if (literal == 0) return literals;
      require(literal >= -std::numeric_limits<int>::max() &&
                  literal <= std::numeric_limits<int>::max(),
              "binary cube LRUP literal out of range");
      literals.push_back(static_cast<int>(literal));
    }
  }

 private:
  std::string data_;
  std::size_t position_ = 0;
};

CubeLrupCertificate parse_cube_lrup_binary(std::istream& input, bool with_depths,
                                           bool with_imports) {
  std::string data;
  char chunk[1 << 16];
  while (true) {
    const auto read = input.rdbuf()->sgetn(chunk, sizeof(chunk));
    if (read <= 0) break;
    data.append(chunk, static_cast<std::size_t>(read));
  }
  BinaryReader reader(std::move(data));
  CubeLrupCertificate certificate;
  const std::uint64_t variables = reader.unsigned_value();
  require(variables <= static_cast<std::uint64_t>(std::numeric_limits<int>::max()),
          "invalid cube LRUP header");
  certificate.base_variables = static_cast<int>(variables);
  const std::size_t base_clauses = reader.count();
  const std::size_t groups = reader.count();
  const std::size_t parts = reader.count();
  require(groups > 0 && groups <= kMaxCertificateCubes && parts > 0 &&
              parts <= kMaxCertificateCubes,
          "invalid cube LRUP header");
  for (std::size_t i = 0; i < groups; ++i) certificate.selectors.push_back(reader.clause());
  const auto count = product(certificate.selectors);
  certificate.base.reserve(base_clauses);
  for (std::size_t i = 0; i < base_clauses; ++i) certificate.base.push_back(reader.clause());
  for (std::size_t i = 0; i < parts; ++i) {
    auto& part = certificate.parts.emplace_back();
    const std::size_t cubes = reader.count();
    const std::size_t extension = reader.count();
    const std::size_t steps = reader.count();
    require((cubes > 0 || with_imports) && cubes <= kMaxCertificateCubes,
            "invalid cube LRUP worker header");
    for (std::size_t j = 0; j < cubes; ++j) {
      if (with_depths) {
        const std::uint64_t depth = reader.unsigned_value();
        require(depth >= 1 && depth <= groups, "invalid cube depth");
        part.cube_depths.push_back(static_cast<std::size_t>(depth));
      }
      const std::uint64_t cube = reader.unsigned_value();
      require(cube < count, "cube index out of range");
      part.cubes.push_back(static_cast<std::size_t>(cube));
    }
    if (with_imports) {
      const std::size_t imports = reader.count();
      part.imports.reserve(imports);
      for (std::size_t j = 0; j < imports; ++j) {
        CubeLrupImport import;
        import.addition = reader.unsigned_value();
        const std::uint64_t source = reader.unsigned_value();
        require(source < parts, "cube part import names an invalid source part");
        import.source_part = static_cast<std::size_t>(source);
        import.source_addition = reader.unsigned_value();
        part.imports.push_back(import);
      }
    }
    part.extension.reserve(extension);
    for (std::size_t j = 0; j < extension; ++j) part.extension.push_back(reader.clause());
    LrupStep step;
    for (std::size_t j = 0; j < steps; ++j) {
      step.literals.clear();
      step.hints.clear();
      step.deletion = 0;
      const char tag = reader.byte();
      if (tag == 'd') {
        step.deletion = reader.signed_value();
        require(step.deletion != 0, "invalid zero LRUP deletion reference");
      } else {
        require(tag == 'a', "invalid binary cube LRUP step tag");
        step.literals = reader.clause();
        while (true) {
          const std::int64_t hint = reader.signed_value();
          if (hint == 0) break;
          step.hints.push_back(hint);
        }
      }
      part.proof.push_back(step);
    }
  }
  require(reader.at_end(), "unexpected data after cube LRUP certificate");
  return certificate;
}

}  // namespace

std::vector<std::vector<int>> cube_exclusions(const std::vector<std::vector<int>>& selectors,
                                              const std::vector<std::size_t>& cubes,
                                              const std::vector<std::size_t>& depths) {
  (void)product(selectors);
  require(depths.empty() || depths.size() == cubes.size(),
          "cube depth list does not match the cube list");
  std::vector<std::vector<int>> exclusions;
  exclusions.reserve(cubes.size());
  for (std::size_t at = 0; at < cubes.size(); ++at) {
    const std::size_t depth = depths.empty() ? selectors.size() : depths[at];
    require(depth >= 1 && depth <= selectors.size(), "invalid cube depth");
    std::size_t cube = cubes[at];
    auto& clause = exclusions.emplace_back();
    for (std::size_t group = 0; group < depth; ++group) {
      const auto& choices = selectors[group];
      const int selector = choices[cube % choices.size()];
      require(selector > 0, "invalid cube selector");
      clause.push_back(-selector);
      cube /= choices.size();
    }
    require(cube == 0, "cube index out of range");
  }
  return exclusions;
}

CubeLrupPart make_cube_lrup_part(const std::vector<std::vector<int>>& base,
                                 std::vector<std::vector<int>> cnf,
                                 LrupLog proof,
                                 std::vector<std::size_t> cubes,
                                 std::vector<std::size_t> cube_depths) {
  require(cnf.size() >= base.size() && std::equal(base.begin(), base.end(), cnf.begin()),
          "worker CNF has a different common base");
  require(cube_depths.empty() || cube_depths.size() == cubes.size(),
          "cube depth list does not match the cube list");
  cnf.erase(cnf.begin(), cnf.begin() + static_cast<std::ptrdiff_t>(base.size()));
  return {std::move(cnf), std::move(proof), std::move(cubes), std::move(cube_depths)};
}

LrupCheckResult check_cube_lrup_part(const CubeLrupCertificate& certificate,
                                     const CubeLrupPart& part) {
  std::vector<std::uint64_t> assumed;
  assumed.reserve(part.imports.size());
  for (const auto& import : part.imports) assumed.push_back(import.addition);
  return check_lrup_steps(certificate.base, part.extension, part.proof,
                          cube_exclusions(certificate.selectors, part.cubes, part.cube_depths),
                          assumed);
}

namespace {

// Checks the common base and selector groups, then that the listed cubes
// cover every selector combination.
CubeTree check_coverage_tree(const CubeLrupCertificate& certificate) {
  require(!certificate.parts.empty() && !certificate.base.empty() &&
              certificate.base_variables > 0,
          "cube certificate has no common base");
  const auto& base = certificate.base;
  const auto base_end = base.end();
  int max_base_variable = 0;
  for (auto at = base.begin(); at != base_end; ++at)
    for (const auto literal : *at) {
      require(literal != 0 && literal <= certificate.base_variables &&
                  literal >= -certificate.base_variables,
              "base clause uses a variable outside the shared range");
      max_base_variable = std::max(max_base_variable, literal < 0 ? -literal : literal);
    }
  // base_variables is the top of the shared range, and every producer
  // places its highest shared variable in the common base (the CNF cube
  // search's top selector clause, the synthesis base encoding), so the
  // header value is exactly derivable from the embedded base here. The
  // --cnf binding checks the same equality against the original CNF.
  require(max_base_variable == certificate.base_variables,
          "base_variables does not match the highest variable in the common base");
  const BaseClauseIndex base_index = build_base_clause_index(base);
  std::unordered_set<int> selectors_seen;
  for (auto group : certificate.selectors) {
    for (int selector : group)
      require(selector > 0 && selector <= certificate.base_variables &&
                  selectors_seen.insert(selector).second,
              "selector groups must use distinct positive shared variables");
    std::sort(group.begin(), group.end());
    require(base_index.count(group) != 0,
            "the common CNF does not require a selector from a group");
  }
  CubeTree tree = build_cube_tree(certificate);
  walk_cube_tree<char>(
      tree, 0, 0, [](std::size_t) { return char{0}; },
      [](std::size_t, std::size_t, std::vector<char>) { return char{0}; });
  return tree;
}

}  // namespace

std::size_t check_cube_coverage(const CubeLrupCertificate& certificate) {
  return check_coverage_tree(certificate).listed;
}

void write_cube_lrup(std::ostream& output, const CubeLrupCertificate& certificate) {
  require(!certificate.parts.empty() && !certificate.base.empty(),
          "cube certificate has no common base");
  const auto& base = certificate.base;
  const bool imports = has_imports(certificate);
  const bool depths = imports || has_cube_depths(certificate);
  output << (imports ? kImportHeader : depths ? kDepthHeader : kHeader) << '\n'
         << certificate.base_variables << ' '
         << base.size() << ' ' << certificate.selectors.size() << ' '
         << certificate.parts.size() << '\n';
  for (const auto& group : certificate.selectors) write_clause(output, group);
  for (const auto& clause : base) write_clause(output, clause);
  for (const auto& part : certificate.parts) {
    output << part.cubes.size() << ' ' << part.extension.size()
           << ' ' << part.proof.size() << '\n';
    for (std::size_t at = 0; at < part.cubes.size(); ++at) {
      if (depths) output << cube_depth(part, at, certificate.selectors.size()) << ' ';
      output << part.cubes[at] << ' ';
    }
    output << '\n';
    if (imports) {
      output << part.imports.size();
      for (const auto& import : part.imports)
        output << ' ' << import.addition << ' ' << import.source_part << ' '
               << import.source_addition;
      output << '\n';
    }
    for (const auto& clause : part.extension) write_clause(output, clause);
    write_lrup_steps(output, base.size() + part.extension.size(), part.proof);
  }
}

void write_cube_lrup_binary(std::ostream& output, const CubeLrupCertificate& certificate) {
  require(!certificate.parts.empty() && !certificate.base.empty(),
          "cube certificate has no common base");
  constexpr std::size_t kFlushBytes = std::size_t{1} << 16;
  std::vector<char> buffer;
  buffer.reserve(kFlushBytes + 64);
  const auto flush = [&] {
    output.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (!output) throw std::runtime_error("failed writing binary cube LRUP package");
    buffer.clear();
  };
  const bool imports = has_imports(certificate);
  const bool depths = imports || has_cube_depths(certificate);
  output << (imports ? kBinaryImportHeader : depths ? kBinaryDepthHeader : kBinaryHeader)
         << '\n';
  require(certificate.base_variables >= 0, "invalid cube certificate variable count");
  put_unsigned(buffer, static_cast<std::uint64_t>(certificate.base_variables));
  put_unsigned(buffer, certificate.base.size());
  put_unsigned(buffer, certificate.selectors.size());
  put_unsigned(buffer, certificate.parts.size());
  for (const auto& group : certificate.selectors) put_clause(buffer, group);
  for (const auto& clause : certificate.base) {
    put_clause(buffer, clause);
    if (buffer.size() >= kFlushBytes) flush();
  }
  for (const auto& part : certificate.parts) {
    put_unsigned(buffer, part.cubes.size());
    put_unsigned(buffer, part.extension.size());
    put_unsigned(buffer, part.proof.size());
    for (std::size_t at = 0; at < part.cubes.size(); ++at) {
      if (depths) put_unsigned(buffer, cube_depth(part, at, certificate.selectors.size()));
      put_unsigned(buffer, part.cubes[at]);
    }
    if (imports) {
      put_unsigned(buffer, part.imports.size());
      for (const auto& import : part.imports) {
        put_unsigned(buffer, import.addition);
        put_unsigned(buffer, import.source_part);
        put_unsigned(buffer, import.source_addition);
      }
    }
    for (const auto& clause : part.extension) {
      put_clause(buffer, clause);
      if (buffer.size() >= kFlushBytes) flush();
    }
    // The log already holds the steps in this encoding.
    flush();
    for (std::size_t chunk = 0; chunk < part.proof.chunk_count(); ++chunk) {
      output.write(part.proof.chunk_data(chunk),
                   static_cast<std::streamsize>(part.proof.chunk_size(chunk)));
      if (!output) throw std::runtime_error("failed writing binary cube LRUP package");
    }
  }
  flush();
}

CubeLrupCertificate parse_cube_lrup(std::istream& input) {
  CubeLrupCertificate certificate;
  std::string magic;
  require(static_cast<bool>(input >> magic), "invalid cube LRUP header");
  if (magic == kBinaryHeader || magic == kBinaryDepthHeader || magic == kBinaryImportHeader) {
    require(input.get() == '\n', "invalid binary cube LRUP header");
    const bool imports = magic == kBinaryImportHeader;
    return parse_cube_lrup_binary(input, imports || magic == kBinaryDepthHeader, imports);
  }
  const bool imports = magic == kImportHeader;
  const bool depths = imports || magic == kDepthHeader;
  std::size_t base_clauses = 0, groups = 0, parts = 0;
  require(static_cast<bool>(input >> certificate.base_variables >>
                           base_clauses >> groups >> parts) &&
              certificate.base_variables >= 0 &&
              (magic == kHeader || depths) && groups > 0 && groups <= kMaxCertificateCubes &&
              parts > 0 && parts <= kMaxCertificateCubes,
          "invalid cube LRUP header");
  for (std::size_t i = 0; i < groups; ++i) certificate.selectors.push_back(read_clause(input));
  (void)product(certificate.selectors);
  auto& base = certificate.base;
  for (std::size_t i = 0; i < base_clauses; ++i) base.push_back(read_clause(input));
  for (std::size_t i = 0; i < parts; ++i) {
    auto& part = certificate.parts.emplace_back();
    std::size_t cubes = 0, extension = 0, lines = 0;
    require(static_cast<bool>(input >> cubes >> extension >> lines) &&
                (cubes > 0 || imports) && cubes <= kMaxCertificateCubes,
            "invalid cube LRUP worker header");
    for (std::size_t j = 0; j < cubes; ++j) {
      std::size_t cube = 0;
      if (depths) {
        std::size_t depth = 0;
        require(static_cast<bool>(input >> depth), "truncated cube index list");
        part.cube_depths.push_back(depth);
      }
      require(static_cast<bool>(input >> cube), "truncated cube index list");
      part.cubes.push_back(cube);
    }
    if (imports) {
      std::size_t count = 0;
      require(static_cast<bool>(input >> count) && count <= std::numeric_limits<int>::max(),
              "invalid cube part import list");
      for (std::size_t j = 0; j < count; ++j) {
        CubeLrupImport import;
        require(static_cast<bool>(input >> import.addition >> import.source_part >>
                                  import.source_addition) &&
                    import.source_part < parts,
                "invalid cube part import");
        part.imports.push_back(import);
      }
    }
    for (std::size_t j = 0; j < extension; ++j) part.extension.push_back(read_clause(input));
    std::string line;
    require(static_cast<bool>(std::getline(input, line)) &&
                line.find_first_not_of(" \t\r") == std::string::npos,
            "unexpected text before worker LRUP log");
    part.proof = LrupLog::from_steps(
        read_lrup_steps(input, base.size() + part.extension.size(), lines));
  }
  input >> std::ws;
  require(input.eof() && !input.bad(), "unexpected data after cube LRUP certificate");
  return certificate;
}

namespace {

std::size_t replay_cube_lrup(CubeLrupCertificate certificate) {
  if (has_imports(certificate)) {
    // Imported clauses are assumed by their part's check; only the flattened
    // proof checks them against their sources and the import order.
    const auto flattened = flatten_cube_lrup(std::move(certificate));
    const auto check = check_lrup_steps(flattened.cnf, flattened.proof, {});
    if (!check.ok || !check.refuted)
      throw std::invalid_argument("flattened cube LRUP check failed: " + check.message);
    return flattened.covered_cubes;
  }
  for (const auto& part : certificate.parts) {
    const auto check = check_cube_lrup_part(certificate, part);
    if (!check.ok) throw std::invalid_argument("worker LRUP check failed: " + check.message);
  }
  return check_cube_coverage(certificate);
}

}  // namespace

std::size_t check_cube_lrup(std::istream& input) {
  return replay_cube_lrup(parse_cube_lrup(input));
}

std::size_t check_cnf_cube_lrup(std::istream& input,
                               const std::vector<std::vector<int>>& original,
                               int original_variables) {
  auto certificate = parse_cube_lrup(input);
  const auto groups = certificate.selectors.size();
  require(groups > 0 && groups <= 40 && original_variables >= 0 &&
              original_variables <= std::numeric_limits<int>::max() - 2 * static_cast<int>(groups),
          "invalid CNF cube selector range");
  require(certificate.base_variables == original_variables + 2 * static_cast<int>(groups),
          "cube selectors are not fresh variables after the original CNF");
  for (const auto& clause : original)
    for (int lit : clause)
      require(lit != 0 && lit >= -original_variables && lit <= original_variables,
              "invalid literal in the original CNF");
  require(certificate.base.size() == original.size() + 2 * groups &&
              std::equal(original.begin(), original.end(), certificate.base.begin()),
          "cube proof base does not match the supplied CNF");
  const auto selector = [original_variables](std::size_t depth, int arm) {
    return original_variables + 1 + 2 * static_cast<int>(depth) + arm;
  };
  for (std::size_t depth = 0; depth < groups; ++depth) {
    const int a = selector(depth, 0), b = selector(depth, 1);
    require(certificate.selectors[depth] == std::vector<int>{a, b} &&
                certificate.base[original.size() + 2 * depth] == std::vector<int>{a, b} &&
                certificate.base[original.size() + 2 * depth + 1] == std::vector<int>{-a, -b},
            "invalid CNF cube selector definition");
  }

  // Every input model extends to these clauses. Exactly one choice per group
  // matches the active path, and at that node the pivot selects which arm is
  // allowed. Other nodes at the same depth have a false path condition.
  struct Split { int pivot; unsigned arms = 0; };
  std::map<std::pair<std::size_t, std::uint64_t>, Split> splits;
  for (const auto& part : certificate.parts) {
    for (const auto& clause : part.extension) {
      require(clause.size() >= 2 && clause.size() - 2 < groups, "invalid CNF cube split clause");
      const std::size_t depth = clause.size() - 2;
      std::uint64_t path = 0;
      for (std::size_t g = 0; g < depth; ++g) {
        const int arm = clause[g] == -selector(g, 1) ? 1 : 0;
        require(clause[g] == -selector(g, arm), "invalid CNF cube split path");
        path |= std::uint64_t{static_cast<unsigned>(arm)} << g;
      }
      const int arm = clause[depth] == -selector(depth, 1) ? 1 : 0;
      require(clause[depth] == -selector(depth, arm), "invalid CNF cube split selector");
      const int lit = clause.back();
      require(lit != 0 && lit >= -original_variables && lit <= original_variables,
              "CNF cube split pivot is outside the input variables");
      const int pivot = arm ? -lit : lit;
      auto [at, inserted] = splits.try_emplace({depth, path}, Split{pivot});
      require(inserted || at->second.pivot == pivot, "conflicting CNF cube split definitions");
      at->second.arms |= 1u << arm;
    }
  }
  for (const auto& [path, split] : splits) {
    (void)path;
    require(split.arms == 3, "incomplete CNF cube split definition");
  }
  return replay_cube_lrup(std::move(certificate));
}

FlattenedCubeLrup flatten_cube_lrup(CubeLrupCertificate certificate, bool check_worker_logs) {
  FlattenedCubeLrup flattened;
  const CubeTree tree = check_coverage_tree(certificate);
  flattened.covered_cubes = tree.listed;
  const std::size_t base_size = certificate.base.size();
  const auto& shared_base = certificate.base;
  flattened.cnf = shared_base;

  const BaseClauseIndex base_index = build_base_clause_index(shared_base);
  std::vector<std::size_t> selector_clause_ids(certificate.selectors.size());
  for (std::size_t group = 0; group < certificate.selectors.size(); ++group) {
    const auto found = base_index.find(sorted_clause(certificate.selectors[group]));
    require(found != base_index.end(), "common CNF is missing a selector group clause");
    selector_clause_ids[group] = found->second;
  }

  struct PartLayout {
    std::size_t input_clause_count = 0;
    std::size_t extension_offset = 0;
    std::size_t private_variable_offset = 0;
  };
  std::vector<PartLayout> layouts;
  layouts.reserve(certificate.parts.size());
  std::size_t extension_offset = 0;
  std::size_t private_variable_offset = 0;

  for (auto& part : certificate.parts) {
    if (check_worker_logs) {
      const auto local_check = check_cube_lrup_part(certificate, part);
      if (!local_check.ok)
        throw std::invalid_argument("worker LRUP check failed: " + local_check.message);
    }

    int max_variable = certificate.base_variables;
    for (const auto& clause : part.extension)
      for (const int literal : clause)
        max_variable = std::max(max_variable, variable_of(literal));
    for (const auto& step : part.proof)
      for (const int literal : step.literals)
        max_variable = std::max(max_variable, variable_of(literal));

    const std::size_t private_width = max_variable > certificate.base_variables
        ? static_cast<std::size_t>(max_variable - certificate.base_variables)
        : 0;
    const auto private_variable_limit = static_cast<std::uint64_t>(
        std::numeric_limits<int>::max() - certificate.base_variables);
    if (private_variable_offset > private_variable_limit ||
        private_width > private_variable_limit - private_variable_offset)
      throw std::invalid_argument("flattened cube LRUP variable range overflows int");
    const std::size_t extension_count = part.extension.size();
    layouts.push_back({base_size + extension_count, extension_offset, private_variable_offset});

    if (extension_count > std::numeric_limits<std::size_t>::max() - extension_offset)
      throw std::invalid_argument("too many cube extension clauses");
    const auto clause_limit = static_cast<std::uint64_t>(
        std::numeric_limits<std::int64_t>::max());
    if (flattened.cnf.size() > clause_limit ||
        extension_count > clause_limit - flattened.cnf.size())
      throw std::invalid_argument("flattened cube LRUP has too many input clauses");

    for (auto& clause_ref : part.extension) {
      auto clause = std::move(clause_ref);
      for (int& literal : clause)
        literal = remap_literal(literal, certificate.base_variables,
                                private_variable_offset);
      flattened.cnf.push_back(std::move(clause));
    }

    extension_offset += extension_count;
    private_variable_offset += private_width;
    std::vector<std::vector<int>>().swap(part.extension);
  }
  flattened.variables = certificate.base_variables +
                        static_cast<int>(private_variable_offset);

  // Indexed by listed cube, numbered in part order as in the cube tree.
  std::vector<LrupReference> exclusion_references(flattened.covered_cubes, 0);
  constexpr auto kIdLimit = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  std::uint64_t global_additions = 0;

  // Additions that other parts import: their literals are kept for the
  // import's comparison, and deletions of them are dropped.
  std::vector<std::unordered_map<std::uint64_t, std::vector<int>>> exported(
      certificate.parts.size());
  for (const auto& part : certificate.parts)
    for (const auto& import : part.imports)
      exported[import.source_part].emplace(import.source_addition, std::vector<int>{});

  struct Cursor {
    LrupLog::const_iterator next, end;
    std::uint64_t local_additions = 0;
    // (first local addition, its global addition); the following local
    // additions of a run are consecutive global additions. Imports are
    // looked up in `imported` first.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> runs;
    std::unordered_map<std::uint64_t, std::uint64_t> imported;  // local -> global
    std::size_t next_import = 0;
    std::unordered_set<std::uint64_t> coverage_additions;
    std::map<std::vector<int>, std::size_t> required_by_clause;
    bool started = false, active = false, done = false;
  };
  std::vector<Cursor> cursors(certificate.parts.size());
  std::size_t first_listed_cube = 0;
  for (std::size_t part_index = 0; part_index < certificate.parts.size(); ++part_index) {
    const auto& part = certificate.parts[part_index];
    const auto exclusions = cube_exclusions(certificate.selectors, part.cubes, part.cube_depths);
    auto& required_by_clause = cursors[part_index].required_by_clause;
    for (std::size_t index = 0; index < part.cubes.size(); ++index) {
      const auto [at, inserted] = required_by_clause.emplace(
          normalized_clause(exclusions[index]), first_listed_cube + index);
      (void)at;
      if (!inserted)
        throw std::invalid_argument("duplicate cube exclusion clause in worker");
    }
    first_listed_cube += part.cubes.size();
  }

  const auto global_of = [](const Cursor& cursor, std::uint64_t local) -> std::uint64_t {
    if (!cursor.imported.empty()) {
      const auto found = cursor.imported.find(local);
      if (found != cursor.imported.end()) return found->second;
    }
    auto run = std::upper_bound(
        cursor.runs.begin(), cursor.runs.end(), local,
        [](std::uint64_t value, const std::pair<std::uint64_t, std::uint64_t>& entry) {
          return value < entry.first;
        });
    if (run == cursor.runs.begin())
      throw std::invalid_argument("worker LRUP reference has no flattened addition");
    --run;
    return run->second + (local - run->first);
  };

  bool refuted = false;
  // Emits each part's steps until it has target additions (or ends). An
  // import first emits its source part up to the imported addition; a part
  // already on the explicit stack cannot be resumed, so cyclic imports
  // throw. The stack keeps import-chain depth on the heap, not the call
  // stack (parts are capped far above a safe recursion depth).
  struct AdvanceFrame {
    std::size_t part_index = 0;
    std::uint64_t target = 0;
    bool resume_import = false;
    CubeLrupImport import;
    std::uint64_t import_local = 0;
    std::vector<int> import_normalized;
  };
  std::vector<AdvanceFrame> advance_stack;
  const auto push_frame = [&](std::size_t part_index, std::uint64_t target) -> bool {
    auto& cursor = cursors[part_index];
    if (cursor.done || cursor.local_additions >= target) return false;
    if (cursor.active) throw std::invalid_argument("cube part imports are cyclic");
    auto& part = certificate.parts[part_index];
    if (!cursor.started) {
      cursor.next = part.proof.begin();
      cursor.end = part.proof.end();
      cursor.started = true;
    }
    cursor.active = true;
    advance_stack.push_back({part_index, target});
    return true;
  };
  for (std::size_t part_index = 0; part_index < certificate.parts.size() && !refuted;
       ++part_index) {
    if (!push_frame(part_index, std::numeric_limits<std::uint64_t>::max())) continue;
    while (!advance_stack.empty()) {
      auto& frame = advance_stack.back();
      if (frame.resume_import) {
        frame.resume_import = false;
        const auto import = frame.import;
        const std::uint64_t local = frame.import_local;
        auto normalized = std::move(frame.import_normalized);
        if (refuted) {
          while (!advance_stack.empty()) {
            cursors[advance_stack.back().part_index].active = false;
            advance_stack.pop_back();
          }
          break;
        }
        auto& cursor = cursors[frame.part_index];
        auto& exports = exported[frame.part_index];
        const auto& source = cursors[import.source_part];
        if (source.local_additions < import.source_addition)
          throw std::invalid_argument("cube part import names a missing source addition");
        // A part on the stack stopped at its own unresolved import.
        if (source.active && source.local_additions == import.source_addition)
          throw std::invalid_argument("cube part imports are cyclic");
        if (exported[import.source_part].at(import.source_addition) != normalized)
          throw std::invalid_argument("imported cube LRUP clause differs from its source");
        const std::uint64_t global = global_of(source, import.source_addition);
        cursor.imported.emplace(local, global);
        if (exports.count(local) != 0) exports[local] = normalized;
        const auto required = cursor.required_by_clause.find(normalized);
        if (required != cursor.required_by_clause.end() &&
            exclusion_references[required->second] == 0) {
          exclusion_references[required->second] = -static_cast<LrupReference>(global);
          cursor.coverage_additions.insert(local);
        }
        continue;
      }
      const std::size_t current_part = frame.part_index;
      const std::uint64_t target = frame.target;
      auto& cursor = cursors[current_part];
      auto& part = certificate.parts[current_part];
      const auto& layout = layouts[current_part];
      auto& exports = exported[current_part];
      bool suspended = false;
      LrupStep step;
      while (!refuted && cursor.local_additions < target && cursor.next != cursor.end) {
        {
          // A reused copy: the flattened step differs only in renumbered IDs.
          const auto& logged = *cursor.next;
          step.literals.assign(logged.literals.begin(), logged.literals.end());
          step.hints.assign(logged.hints.begin(), logged.hints.end());
          step.deletion = logged.deletion;
        }
        ++cursor.next;
        if (step.deletion != 0) {
          if (step.deletion > 0) {
            const auto local_clause = static_cast<std::uint64_t>(step.deletion);
            // Shared base clauses stay live for other workers and the coverage fold.
            if (local_clause <= base_size) continue;
            if (local_clause > layout.input_clause_count)
              throw std::invalid_argument("worker deletion refers past its input CNF");
            if (layout.extension_offset > kIdLimit - local_clause)
              throw std::invalid_argument("flattened LRUP deletion ID overflows int64");
            step.deletion = static_cast<LrupReference>(local_clause + layout.extension_offset);
          } else {
            if (step.deletion == std::numeric_limits<LrupReference>::min())
              throw std::invalid_argument("invalid negative LRUP deletion reference");
            const auto local_addition = static_cast<std::uint64_t>(-step.deletion);
            if (local_addition == 0 || local_addition > cursor.local_additions)
              throw std::invalid_argument("worker deletion refers to a future LRUP addition");
            // The selected exclusion clauses are inputs to the later coverage
            // proof; shared clauses stay live for the parts that use them.
            if (cursor.coverage_additions.count(local_addition) != 0 ||
                exports.count(local_addition) != 0 ||
                cursor.imported.count(local_addition) != 0)
              continue;
            step.deletion = -static_cast<LrupReference>(global_of(cursor, local_addition));
          }
          flattened.proof.push_back(step);
          continue;
        }
        if (cursor.local_additions == kIdLimit || global_additions == kIdLimit)
          throw std::invalid_argument("too many LRUP additions while flattening cube proofs");
        const std::uint64_t local = ++cursor.local_additions;

        if (cursor.next_import < part.imports.size() &&
            part.imports[cursor.next_import].addition == local) {
          const auto import = part.imports[cursor.next_import++];
          if (!step.hints.empty())
            throw std::invalid_argument("an imported cube LRUP clause carries hints");
          if (step.literals.empty())
            throw std::invalid_argument("an imported cube LRUP clause is empty");
          for (int literal : step.literals)
            if (variable_of(literal) > certificate.base_variables)
              throw std::invalid_argument(
                  "an imported cube LRUP clause uses private variables");
          frame.import = import;
          frame.import_local = local;
          frame.import_normalized = normalized_clause(step.literals);
          frame.resume_import = true;
          suspended = true;
          push_frame(import.source_part, import.source_addition);
          break;
        }

        for (int& literal : step.literals)
          literal = remap_literal(literal, certificate.base_variables,
                                  layout.private_variable_offset);
        for (LrupReference& hint : step.hints) {
          if (hint == 0)
            throw std::invalid_argument("zero LRUP hint while flattening cube proofs");
          if (hint > 0) {
            const auto local_clause = static_cast<std::uint64_t>(hint);
            if (local_clause > layout.input_clause_count)
              throw std::invalid_argument("worker hint refers past its input CNF");
            std::uint64_t global_clause = local_clause;
            if (local_clause > base_size) {
              if (layout.extension_offset > kIdLimit - global_clause)
                throw std::invalid_argument("flattened LRUP input clause ID overflows int64");
              global_clause += layout.extension_offset;
            }
            hint = static_cast<LrupReference>(global_clause);
          } else {
            if (hint == std::numeric_limits<LrupReference>::min())
              throw std::invalid_argument("invalid negative LRUP hint");
            const auto local_addition = static_cast<std::uint64_t>(-hint);
            if (local_addition >= local)
              throw std::invalid_argument("worker hint refers to a future LRUP addition");
            hint = -static_cast<LrupReference>(global_of(cursor, local_addition));
          }
        }

        auto normalized = normalized_clause(step.literals);
        flattened.proof.push_back(step);
        const std::uint64_t global = ++global_additions;
        if (cursor.runs.empty() ||
            cursor.runs.back().second + (local - cursor.runs.back().first) != global)
          cursor.runs.emplace_back(local, global);
        const auto required = cursor.required_by_clause.find(normalized);
        if (required != cursor.required_by_clause.end() &&
            exclusion_references[required->second] == 0) {
          exclusion_references[required->second] = -static_cast<LrupReference>(global);
          cursor.coverage_additions.insert(local);
        }
        if (!exports.empty()) {
          const auto exported_here = exports.find(local);
          if (exported_here != exports.end()) exported_here->second = std::move(normalized);
        }
        if (step.literals.empty()) {
          // Package coverage was checked above, and the caller verifies this
          // flattened chain with its selected LRUP checker.
          refuted = true;
        }
      }
      if (suspended) continue;
      cursor.active = false;
      if (!refuted && cursor.next == cursor.end) {
        if (cursor.next_import != part.imports.size())
          throw std::invalid_argument("cube part import names a missing addition");
        cursor.done = true;
        part.proof.clear();
        std::map<std::vector<int>, std::size_t>().swap(cursor.required_by_clause);
      }
      advance_stack.pop_back();
      if (refuted) {
        while (!advance_stack.empty()) {
          cursors[advance_stack.back().part_index].active = false;
          advance_stack.pop_back();
        }
        break;
      }
    }
  }
  if (refuted) return flattened;

  if (std::any_of(exclusion_references.begin(), exclusion_references.end(),
                  [](LrupReference reference) { return reference == 0; }))
    throw std::invalid_argument("cube package is missing a derived exclusion clause");

  const auto append_coverage_clause = [&](std::vector<int> literals,
                                          std::vector<LrupReference> hints) {
    if (global_additions >= static_cast<std::uint64_t>(
                                std::numeric_limits<std::int64_t>::max()))
      throw std::invalid_argument("too many LRUP additions in flattened cube proof");
    flattened.proof.push_back({std::move(literals), std::move(hints), 0});
    ++global_additions;
    return -static_cast<LrupReference>(global_additions);
  };

  // A prefix's exclusion (-s_0 v ... v -s_{d-1}): assuming its selectors, each
  // child's exclusion propagates -s for one choice of group d, and that group's
  // at-least-one clause conflicts. The root's is the empty clause.
  walk_cube_tree<LrupReference>(
      tree, 0, 0, [&](std::size_t cube) { return exclusion_references[cube]; },
      [&](std::size_t depth, std::size_t index, std::vector<LrupReference> hints) {
        std::vector<int> clause;
        clause.reserve(depth);
        for (std::size_t group = 0; group < depth; ++group) {
          const auto& choices = certificate.selectors[group];
          clause.push_back(-choices[index % choices.size()]);
          index /= choices.size();
        }
        hints.push_back(static_cast<LrupReference>(selector_clause_ids[depth]));
        return append_coverage_clause(std::move(clause), std::move(hints));
      });

  return flattened;
}

}  // namespace synsat
