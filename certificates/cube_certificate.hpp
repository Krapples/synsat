#pragma once

#include "lrup_check.hpp"
#include "lrup_proof.hpp"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <vector>

namespace synsat {

// Caps the listed cubes of a package (and the uniform depth the synthesis
// driver picks). 2^18 admits depth-3 splits of 4-input budgets through k = 9
// (163350 cubes); the per-cube cost in a package is one exclusion step plus
// at most one coverage-fold clause.
constexpr std::size_t kMaxCertificateCubes = std::size_t{1} << 18;
// Caps the full selector product (the cube index space). Cubes may stop above
// the last group, so the product itself is never enumerated.
constexpr std::size_t kMaxCertificateProduct = std::size_t{1} << 40;

// A worker's input CNF is the certificate's common base followed by its own
// extension (CEGAR rows); proof clause IDs count through both. The base is
// stored once in the certificate, not once per worker.
//
// A cube of depth d fixes the first d selector groups: its index is the mixed
// radix number of those digits, group 0 fastest, and its exclusion clause is
// the negation of those d selectors. cube_depths is empty when every cube
// fixes all groups; otherwise it has one entry per cube. The listed cubes
// must cover every full selector combination; a cube may lie under a
// shallower listed cube (that proof is then unused), but not repeat one.
//
// Clause sharing: an import says that this part's LRUP addition `addition`
// (1-based, counting additions only) is the clause another part derived as
// its addition `source_addition`. The imported step has no hints; the part's
// own check assumes it, and flattening replaces it by the source's derivation,
// scheduled before the import. Imported clauses use only base variables.
// Imports are listed in increasing `addition` order. A part may list no cubes
// when other parts import from it.
struct CubeLrupImport {
  std::uint64_t addition = 0;
  std::size_t source_part = 0;
  std::uint64_t source_addition = 0;
  bool operator==(const CubeLrupImport&) const = default;
};

struct CubeLrupPart {
  std::vector<std::vector<int>> extension;
  LrupLog proof;
  std::vector<std::size_t> cubes;
  std::vector<std::size_t> cube_depths;
  std::vector<CubeLrupImport> imports;
};

struct CubeLrupCertificate {
  int base_variables = 0;
  std::vector<std::vector<int>> base;
  std::vector<std::vector<int>> selectors;
  std::vector<CubeLrupPart> parts;
};

struct FlattenedCubeLrup {
  int variables = 0;
  std::size_t covered_cubes = 0;
  std::vector<std::vector<int>> cnf;
  LrupLog proof;
};

// Empty depths means every cube fixes all groups.
std::vector<std::vector<int>> cube_exclusions(const std::vector<std::vector<int>>& selectors,
                                              const std::vector<std::size_t>& cubes,
                                              const std::vector<std::size_t>& depths = {});

// Splits a worker's full input CNF into the part's extension. Throws
// std::invalid_argument unless the CNF starts with exactly the common base.
CubeLrupPart make_cube_lrup_part(const std::vector<std::vector<int>>& base,
                                 std::vector<std::vector<int>> cnf,
                                 LrupLog proof,
                                 std::vector<std::size_t> cubes,
                                 std::vector<std::size_t> cube_depths = {});

// Checks one part's LRUP log against base + extension and its cube exclusions,
// assuming its imported clauses (see check_cube_lrup for the whole package).
LrupCheckResult check_cube_lrup_part(const CubeLrupCertificate& certificate,
                                     const CubeLrupPart& part);

// The caller must have checked each part's LRUP log against its CNF and
// cube_exclusions. This checks the common base and exhaustive coverage, and
// returns the number of listed cubes.
std::size_t check_cube_coverage(const CubeLrupCertificate& certificate);

// Packages whose cubes all fix every group use format 1 (SYNSAT-CUBE-LRUP-1);
// packages with shallower cubes use format 2, which lists each cube as
// "depth index". Packages with imports use format 3: format 2 (every cube
// with its depth) plus, after each part's cube list, the import count and
// one "addition source_part source_addition" triple per import.
void write_cube_lrup(std::ostream& output, const CubeLrupCertificate& certificate);

// The same package in binary (SYNSAT-CUBE-LRUP-B1, -B2 with cube depths, or
// -B3 with depths and imports):
// about a quarter of the ASCII size, and parsed without text conversion or
// clause-ID translation. Open the stream in binary mode.
void write_cube_lrup_binary(std::ostream& output, const CubeLrupCertificate& certificate);

// Parses the custom package (ASCII or binary, detected from the header) and
// its worker LRUP traces. Open the stream in binary mode. Call check_cube_lrup
// or flatten_cube_lrup to verify worker proofs and coverage.
CubeLrupCertificate parse_cube_lrup(std::istream& input);

// Merges the common base and disjoint worker extensions, renumbers their LRUP
// additions, and derives the coverage refutation: walking the cube tree from
// the root, each unlisted prefix's exclusion is RUP from its children's and
// the next group's at-least-one clause, and the root's is the empty clause.
// Parts are interleaved so that each imported clause's derivation comes
// first; its uses refer to that derivation, and deletions of shared clauses
// are dropped. Throws if the imports are cyclic. The caller
// must check the returned flattened CNF/proof with an LRUP checker. With
// check_worker_logs, each worker log is also checked here first (SynSat's own
// checker), which only gives earlier, more specific errors: the caller's check
// covers every step of every worker.
FlattenedCubeLrup flatten_cube_lrup(CubeLrupCertificate certificate,
                                    bool check_worker_logs = true);

// Verifies the complete portable package, including each worker's LRUP log.
// A package with imports is flattened and the flattened proof checked, which
// also checks every imported clause's derivation. The represented CNF is the common base and all extensions, with variables
// above base_variables renamed into disjoint ranges for the different parts.
std::size_t check_cube_lrup(std::istream& input);

// Verifies a DIMACS cube-and-conquer package against its original CNF.
// Checks that the added clauses are exactly fresh binary selector groups
// and consistent path-conditioned split definitions before replaying LRUP.
std::size_t check_cnf_cube_lrup(std::istream& input,
                               const std::vector<std::vector<int>>& original,
                               int original_variables);

}  // namespace synsat
