#include "cube_certificate.hpp"
#include "lrup_binary.hpp"
#include "lrup_check.hpp"

#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

bool same_steps(const std::vector<synsat::LrupStep>& a, const std::vector<synsat::LrupStep>& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (a[i].literals != b[i].literals || a[i].hints != b[i].hints ||
        a[i].deletion != b[i].deletion)
      return false;
  return true;
}

bool same_steps(const synsat::LrupLog& a, const synsat::LrupLog& b) {
  return same_steps(a.to_steps(), b.to_steps());
}

bool same_certificate(const synsat::CubeLrupCertificate& a,
                      const synsat::CubeLrupCertificate& b) {
  if (a.base_variables != b.base_variables || a.base != b.base ||
      a.selectors != b.selectors || a.parts.size() != b.parts.size())
    return false;
  for (std::size_t i = 0; i < a.parts.size(); ++i)
    if (a.parts[i].cubes != b.parts[i].cubes ||
        a.parts[i].cube_depths != b.parts[i].cube_depths ||
        a.parts[i].extension != b.parts[i].extension ||
        a.parts[i].imports != b.parts[i].imports ||
        !same_steps(a.parts[i].proof, b.parts[i].proof))
      return false;
  return true;
}

void check_binary_package(const synsat::CubeLrupCertificate& certificate,
                          const std::string& ascii) {
  std::ostringstream output;
  synsat::write_cube_lrup_binary(output, certificate);
  const std::string binary = output.str();
  require(binary.size() < ascii.size(), "the binary package is not smaller than ASCII");
  std::istringstream binary_input(binary);
  std::istringstream ascii_input(ascii);
  const auto from_binary = synsat::parse_cube_lrup(binary_input);
  require(same_certificate(from_binary, synsat::parse_cube_lrup(ascii_input)),
          "the binary and ASCII packages parse differently");
  require(same_certificate(from_binary, certificate),
          "the binary package did not round-trip");
  std::istringstream check_input(binary);
  require(synsat::check_cube_lrup(check_input) == 4, "the binary package did not verify");
  for (std::size_t cut = 0; cut < binary.size(); ++cut) {
    std::istringstream truncated(binary.substr(0, cut));
    bool rejected = false;
    try {
      (void)synsat::parse_cube_lrup(truncated);
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected, "a truncated binary package was accepted");
  }
  std::istringstream trailing(binary + std::string(1, 'x'));
  bool trailing_rejected = false;
  try {
    (void)synsat::parse_cube_lrup(trailing);
  } catch (const std::invalid_argument&) {
    trailing_rejected = true;
  }
  require(trailing_rejected, "a binary package with trailing data was accepted");

  // Skipping the per-worker pre-check changes no flattened clause or step.
  const auto checked = synsat::flatten_cube_lrup(certificate);
  const auto unchecked = synsat::flatten_cube_lrup(certificate, false);
  require(checked.variables == unchecked.variables && checked.cnf == unchecked.cnf &&
              checked.covered_cubes == unchecked.covered_cubes &&
              same_steps(checked.proof, unchecked.proof),
          "skipping worker pre-checks changed the flattened proof");
}

synsat::CubeLrupCertificate make_certificate() {
  synsat::CubeLrupCertificate certificate;
  certificate.base_variables = 4;
  certificate.base = {{1, 2}, {3, 4}};
  certificate.selectors = {{1, 2}, {3, 4}};
  for (std::size_t cube = 0; cube < 4; ++cube) {
    const int first = certificate.selectors[0][cube % 2];
    const int second = certificate.selectors[1][cube / 2];
    synsat::CubeLrupPart part;
    part.cubes = {cube};
    part.extension = {{-first, 5}, {-second, -5}};
    part.proof.push_back({{-first, 5}, {3}, 0});
    part.proof.push_back({{-first, -second}, {-1, 4}, 0});
    part.proof.push_back({{}, {}, -1});
    part.proof.push_back({{}, {}, 3});
    // This selected exclusion must remain alive for the coverage fold.
    part.proof.push_back({{}, {}, -2});
    certificate.parts.push_back(std::move(part));
  }
  return certificate;
}

void require_flatten_rejected(synsat::CubeLrupCertificate certificate,
                              const char* message) {
  try {
    (void)synsat::flatten_cube_lrup(std::move(certificate));
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error(message);
}

synsat::CubeLrupCertificate make_early_refutation_certificate(bool corrupt_later_worker) {
  synsat::CubeLrupCertificate certificate;
  certificate.base_variables = 2;
  certificate.base = {{1, 2}};
  certificate.selectors = {{1, 2}};

  synsat::CubeLrupPart first;
  first.cubes = {0};
  first.extension = {{-1}, {-2}};
  first.proof.push_back({{}, {2, 3, 1}, 0});
  certificate.parts.push_back(std::move(first));

  synsat::CubeLrupPart second;
  second.cubes = {1};
  second.extension = {{-2, 4}, {-4}};
  second.proof.push_back({{-2}, {2, corrupt_later_worker ? 999 : 3}, 0});
  certificate.parts.push_back(std::move(second));
  return certificate;
}

void check_singleton_selector_group() {
  synsat::CubeLrupCertificate certificate;
  certificate.base_variables = 3;
  certificate.base = {{1}, {2, 3}};
  certificate.selectors = {{1}, {2, 3}};
  for (std::size_t cube = 0; cube < 2; ++cube) {
    const int second = certificate.selectors[1][cube];
    synsat::CubeLrupPart part;
    part.cubes = {cube};
    part.extension = {{-1, 4}, {-second, -4}};
    part.proof.push_back({{-1, -second}, {3, 4}, 0});
    certificate.parts.push_back(std::move(part));
  }
  auto flattened = synsat::flatten_cube_lrup(std::move(certificate));
  const auto checked = synsat::check_lrup_steps(flattened.cnf, flattened.proof, {});
  require(checked.ok && checked.refuted,
          "coverage did not handle a singleton selector group");
}

// Selectors {1,2} x {3,4}. Cube (depth 1, 0) = {1} stops above the second
// group; {2,3} and {2,4} are full cubes. {1,4} lies under {1}: covered twice,
// which the package allows.
synsat::CubeLrupCertificate make_mixed_depth_certificate() {
  synsat::CubeLrupCertificate certificate;
  certificate.base_variables = 4;
  certificate.base = {{1, 2}, {3, 4}};
  certificate.selectors = {{1, 2}, {3, 4}};
  const auto add = [&](std::size_t depth, std::size_t cube, std::vector<int> exclusion) {
    synsat::CubeLrupPart part;
    part.cubes = {cube};
    part.cube_depths = {depth};
    part.extension = {exclusion};
    part.proof.push_back({std::move(exclusion), {3}, 0});
    certificate.parts.push_back(std::move(part));
  };
  add(1, 0, {-1});
  add(2, 1, {-2, -3});
  add(2, 3, {-2, -4});
  add(2, 2, {-1, -4});
  return certificate;
}

void check_mixed_depth_package() {
  const auto certificate = make_mixed_depth_certificate();
  std::ostringstream text;
  synsat::write_cube_lrup(text, certificate);
  const std::string ascii = text.str();
  require(ascii.rfind("SYNSAT-CUBE-LRUP-2\n", 0) == 0,
          "a package with cube depths must use format 2");
  std::istringstream input(ascii);
  require(synsat::check_cube_lrup(input) == 4, "the mixed-depth package did not verify");
  check_binary_package(certificate, ascii);
  std::ostringstream binary;
  synsat::write_cube_lrup_binary(binary, certificate);
  require(binary.str().rfind("SYNSAT-CUBE-LRUP-B2\n", 0) == 0,
          "a binary package with cube depths must use format B2");

  auto flattened = synsat::flatten_cube_lrup(certificate);
  const auto checked = synsat::check_lrup_steps(flattened.cnf, flattened.proof, {});
  require(checked.ok && checked.refuted, "the mixed-depth coverage fold did not refute");
  // Four exclusions, then the folds of prefix {2} and of the root.
  require(flattened.proof.size() == 6, "the mixed-depth fold has the wrong number of steps");

  auto uncovered = make_mixed_depth_certificate();
  uncovered.parts.erase(uncovered.parts.begin() + 2);
  require_flatten_rejected(std::move(uncovered), "flattening accepted an uncovered sub-cube");
  auto repeated = make_mixed_depth_certificate();
  repeated.parts.back().cubes = {0};
  repeated.parts.back().cube_depths = {1};
  repeated.parts.back().extension = {{-1}};
  repeated.parts.back().proof = {{{-1}, {3}, 0}};
  require_flatten_rejected(std::move(repeated), "flattening accepted a repeated cube");
  auto too_deep = make_mixed_depth_certificate();
  too_deep.parts.front().cube_depths = {3};
  require_flatten_rejected(std::move(too_deep), "flattening accepted a cube deeper than the groups");
  auto mismatched = make_mixed_depth_certificate();
  mismatched.parts.front().cube_depths = {1, 1};
  require_flatten_rejected(std::move(mismatched), "flattening accepted a depth list of the wrong size");
}

// Clause sharing. Selectors {1, 2}; (4) follows from (4 3) and (4 -3), and
// each cube's exclusion from (4) and its (-s -4) clause. The exporter derives
// (4) as its addition 1; the importer imports it as its addition 1. With
// exporter_last the flattener must emit the exporter's derivation first.
synsat::CubeLrupCertificate make_shared_certificate(bool exporter_last) {
  synsat::CubeLrupCertificate certificate;
  certificate.base_variables = 4;
  certificate.base = {{1, 2}, {4, 3}, {4, -3}, {-1, -4}, {-2, -4}};
  certificate.selectors = {{1, 2}};
  synsat::CubeLrupPart exporter;
  exporter.cubes = {0};
  exporter.proof = {{{4}, {2, 3}, 0}, {{-1}, {-1, 4}, 0}};
  synsat::CubeLrupPart importer;
  importer.cubes = {1};
  importer.proof = {{{4}, {}, 0}, {{-2}, {-1, 5}, 0}, {{}, {}, -1}};
  importer.imports = {{1, exporter_last ? 1u : 0u, 1}};
  if (exporter_last) {
    certificate.parts.push_back(std::move(importer));
    certificate.parts.push_back(std::move(exporter));
  } else {
    certificate.parts.push_back(std::move(exporter));
    certificate.parts.push_back(std::move(importer));
  }
  return certificate;
}

bool flatten_rejected(synsat::CubeLrupCertificate certificate, bool check_worker_logs) {
  try {
    (void)synsat::flatten_cube_lrup(std::move(certificate), check_worker_logs);
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

void check_shared_package() {
  for (const bool exporter_last : {false, true}) {
    const auto certificate = make_shared_certificate(exporter_last);
    for (const auto& part : certificate.parts) {
      const auto local = synsat::check_cube_lrup_part(certificate, part);
      require(local.ok, "a part check rejected an imported clause");
    }
    std::ostringstream text;
    synsat::write_cube_lrup(text, certificate);
    require(text.str().rfind("SYNSAT-CUBE-LRUP-3\n", 0) == 0,
            "a package with imports must use format 3");
    std::istringstream text_input(text.str());
    const auto from_text = synsat::parse_cube_lrup(text_input);
    std::ostringstream binary;
    synsat::write_cube_lrup_binary(binary, certificate);
    require(binary.str().rfind("SYNSAT-CUBE-LRUP-B3\n", 0) == 0,
            "a binary package with imports must use format B3");
    std::istringstream binary_input(binary.str());
    const auto from_binary = synsat::parse_cube_lrup(binary_input);
    require(same_certificate(from_text, from_binary) &&
                from_binary.parts[0].imports == certificate.parts[0].imports &&
                from_binary.parts[1].imports == certificate.parts[1].imports,
            "the import tables did not round-trip");
    std::istringstream check_input(binary.str());
    require(synsat::check_cube_lrup(check_input) == 2, "the shared package did not verify");

    const auto flattened = synsat::flatten_cube_lrup(certificate);
    const auto checked = synsat::check_lrup_steps(flattened.cnf, flattened.proof, {});
    require(checked.ok && checked.refuted, "the shared package's flattened proof failed");
    // (4), (-1), (-2) and the root fold: the import and its deletion vanish.
    require(flattened.proof.size() == 4 && flattened.proof.additions() == 4,
            "the import was not replaced by its source");
  }

  // A part with no cubes may export; one that nobody imports from may not.
  auto zero = make_shared_certificate(false);
  synsat::CubeLrupPart source;
  source.proof = {{{4}, {2, 3}, 0}};
  zero.parts.push_back(std::move(source));
  zero.parts[0].proof = {{{4}, {}, 0}, {{-1}, {-1, 4}, 0}};
  zero.parts[0].imports = {{1, 2, 1}};
  zero.parts[1].imports = {{1, 2, 1}};
  {
    const auto flattened = synsat::flatten_cube_lrup(zero);
    const auto checked = synsat::check_lrup_steps(flattened.cnf, flattened.proof, {});
    require(checked.ok && checked.refuted, "a package with an exporting part without cubes failed");
  }
  auto unreferenced = make_shared_certificate(false);
  unreferenced.parts.push_back(synsat::CubeLrupPart{{}, {{{4}, {2, 3}, 0}}, {}, {}, {}});
  require(flatten_rejected(std::move(unreferenced), true),
          "flattening accepted a part with neither cubes nor importers");

  auto cyclic = make_shared_certificate(false);
  cyclic.parts[0].proof = {{{4}, {}, 0}, {{-1}, {-1, 4}, 0}};
  cyclic.parts[0].imports = {{1, 1, 1}};
  require(flatten_rejected(std::move(cyclic), true), "flattening accepted cyclic imports");

  auto differing = make_shared_certificate(false);
  differing.parts[1].proof = {{{3}, {}, 0}, {{-2}, {-1, 5}, 0}};
  require(flatten_rejected(std::move(differing), false),
          "flattening accepted an import that differs from its source");

  auto missing = make_shared_certificate(false);
  missing.parts[1].imports = {{1, 0, 7}};
  require(flatten_rejected(std::move(missing), true),
          "flattening accepted an import of a missing addition");

  auto self = make_shared_certificate(false);
  self.parts[1].imports = {{1, 1, 1}};
  require(flatten_rejected(std::move(self), true), "flattening accepted a self-import");

  auto private_import = make_shared_certificate(false);
  private_import.parts[0].extension = {{5, 4}, {-5, 4}};
  private_import.parts[0].proof = {{{4}, {6, 7}, 0}, {{-1}, {-1, 4}, 0}};
  private_import.parts[1].proof = {{{4, 5}, {}, 0}, {{-2}, {-1, 5}, 0}};
  require(flatten_rejected(std::move(private_import), false),
          "flattening accepted an import over private variables");
}

}  // namespace

int main() {
  {
    const auto rejected = [](const synsat::CubeLrupCertificate& certificate) {
      std::ostringstream output;
      try {
        synsat::write_cube_lrup(output, certificate);
      } catch (const std::invalid_argument&) {
        return output.str().empty();
      }
      return false;
    };
    require(rejected({}), "serializer accepted a certificate without a common base");
    // A worker CNF must start with exactly the common base to become a part.
    const auto base = make_certificate().base;
    const auto split = synsat::make_cube_lrup_part(base, {{1, 2}, {3, 4}, {-1, 5}}, {}, {0});
    require(split.extension == std::vector<std::vector<int>>({{-1, 5}}),
            "splitting a worker CNF kept the common base");
    bool differing_rejected = false;
    try {
      (void)synsat::make_cube_lrup_part(base, {{1}, {3, 4}, {-1, 5}}, {}, {0});
    } catch (const std::invalid_argument&) {
      differing_rejected = true;
    }
    require(differing_rejected, "a worker with a different common base was accepted");
    bool short_rejected = false;
    try {
      (void)synsat::make_cube_lrup_part(base, {{1, 2}}, {}, {0});
    } catch (const std::invalid_argument&) {
      short_rejected = true;
    }
    require(short_rejected, "a worker CNF shorter than the common base was accepted");
  }
  auto certificate = make_certificate();
  std::ostringstream package_text;
  synsat::write_cube_lrup(package_text, certificate);
  const std::string serialized = package_text.str();
  std::istringstream verification_input(serialized);
  require(synsat::check_cube_lrup(verification_input) == 4,
          "the source cube package did not verify");
  check_binary_package(certificate, serialized);
  std::istringstream package_input(serialized);
  auto parsed = synsat::parse_cube_lrup(package_input);

  auto flattened = synsat::flatten_cube_lrup(std::move(parsed));
  const auto flat_steps = flattened.proof.to_steps();
  require(flattened.covered_cubes == 4, "flattened package lost cube coverage");
  require(flattened.variables == 8, "worker private variables were not disjointly renamed");
  require(flattened.cnf.size() == 10, "flattened package has the wrong clause count");
  for (std::size_t part = 0; part < 4; ++part) {
    const int first = certificate.selectors[0][part % 2];
    const int second = certificate.selectors[1][part / 2];
    const int private_variable = static_cast<int>(5 + part);
    require(flattened.cnf[2 + 2 * part] == std::vector<int>({-first, private_variable}),
            "first worker extension was mapped incorrectly");
    require(flattened.cnf[3 + 2 * part] == std::vector<int>({-second, -private_variable}),
            "second worker extension was mapped incorrectly");
    const std::size_t proof_offset = 4 * part;
    require(flat_steps[proof_offset].literals ==
                std::vector<int>({-first, private_variable}),
            "worker intermediate lemma was lost or remapped incorrectly");
    require(flat_steps[proof_offset + 1].literals ==
                std::vector<int>({-first, -second}),
            "worker exclusion was lost or reordered");
    require(flat_steps[proof_offset + 1].hints ==
                std::vector<synsat::LrupReference>({
                    -static_cast<synsat::LrupReference>(2 * part + 1),
                    static_cast<synsat::LrupReference>(4 + 2 * part)}),
            "worker learned-clause hint was remapped incorrectly");
    require(flat_steps[proof_offset + 2].deletion ==
                -static_cast<synsat::LrupReference>(2 * part + 1),
            "worker-local learned-clause deletion was not preserved");
    require(flat_steps[proof_offset + 3].deletion ==
                static_cast<synsat::LrupReference>(3 + 2 * part),
            "worker-private input-clause deletion was not preserved");
  }
  require(flattened.proof.size() == 19,
          "flattening did not retain safe worker deletions and coverage additions");

  const auto checked = synsat::check_lrup_steps(flattened.cnf, flattened.proof, {});
  require(checked.ok && checked.refuted, "flattened LRUP proof did not refute its CNF");
  std::ostringstream binary(std::ios::binary);
  synsat::write_lrup_binary_steps(binary, flattened.cnf.size(), flattened.proof);
  std::istringstream binary_input(binary.str(), std::ios::binary);
  const auto binary_checked = synsat::check_lrup_binary(flattened.cnf, binary_input);
  require(binary_checked.ok && binary_checked.refuted,
          "binary serialization of the flattened proof did not verify");

  auto corrupted = make_certificate();
  auto corrupted_steps = corrupted.parts.front().proof.to_steps();
  corrupted_steps.front().hints.back() = 999;
  corrupted.parts.front().proof = synsat::LrupLog::from_steps(corrupted_steps);
  require_flatten_rejected(std::move(corrupted),
                           "flattening accepted a corrupted worker hint");

  auto deleted_hint = make_certificate();
  auto& deleted_trace = deleted_hint.parts.front().proof;
  const auto exclusion = deleted_trace.begin()->literals;
  deleted_trace.push_back({exclusion, {-1}, 0});
  require_flatten_rejected(std::move(deleted_hint),
                           "flattening accepted a hint to a locally deleted clause");

  auto missing_cube = make_certificate();
  missing_cube.parts.back().cubes.clear();
  require_flatten_rejected(std::move(missing_cube),
                           "flattening accepted missing cube coverage");
  auto duplicate_cube = make_certificate();
  duplicate_cube.parts.back().cubes.front() = 2;
  require_flatten_rejected(std::move(duplicate_cube),
                           "flattening accepted a duplicate cube index");

  auto early_refutation = synsat::flatten_cube_lrup(make_early_refutation_certificate(false));
  const auto early_checked = synsat::check_lrup_steps(
      early_refutation.cnf, early_refutation.proof, {});
  require(early_checked.ok && early_checked.refuted,
          "a checked worker refutation did not survive flattening");
  require_flatten_rejected(make_early_refutation_certificate(true),
                           "flattening skipped a malformed worker after an earlier refutation");

  auto post_empty = make_certificate();
  post_empty.base_variables = 1;
  post_empty.base = {{1}};
  post_empty.selectors = {{1}};
  post_empty.parts.resize(1);
  post_empty.parts.front().cubes = {0};
  post_empty.parts.front().extension = {{-1}};
  post_empty.parts.front().proof = {{{}, {1, 2}, 0}, {{}, {}, 2}};
  std::ostringstream post_empty_text;
  synsat::write_cube_lrup(post_empty_text, post_empty);
  std::istringstream post_empty_input(post_empty_text.str());
  require_flatten_rejected(synsat::parse_cube_lrup(post_empty_input),
                           "parser/flattening accepted a deletion after the empty clause");

  check_singleton_selector_group();
  check_mixed_depth_package();
  check_shared_package();
  return 0;
}
