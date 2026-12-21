#include "drup_check.hpp"
#include "farkas.hpp"
#include "formula_id.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

std::string json_escape(const std::string& text) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(text.size() + 8);
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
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

std::string formula_id_for(int declared, const std::vector<std::vector<int>>& cnf) {
  int vars = declared;
  if (vars < 0) {
    vars = 0;
    for (const auto& clause : cnf)
      for (int lit : clause) vars = std::max(vars, std::abs(lit));
  }
  return synsat::formula_id_hex(vars, cnf);
}

// Certificate-format dispatch for --verify: writers emit the magic as
// the first line ("c farkas-cert v1" / "c farkas-cert v2-staged", see
// farkas.hpp) and both parsers accept leading blank/comment lines, so
// sniffing the first farkas-cert version token (tokenised exactly like
// the parsers) selects the checker the same way synsat --check-proof
// dispatches on the header in cdcl/main.cpp. Sniffing is safe: it only
// selects a parser, and the selected checker still re-validates the
// full header, the formula_id binding, the declared bounds, and every
// row against the CNF, failing closed. An explicit --staged/--weighted
// flag bypasses the sniff and wins. Unknown/missing versions return ""
// and fall through to the v1 path, which rejects them (pre-existing
// behaviour). The stream is rewound so the checker re-reads from 0.
std::string sniff_farkas_cert_version(std::istream& input) {
  std::string result;
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream tokens(line);
    std::string first;
    if (!(tokens >> first)) continue;
    if (first != "c") break;  // parsers reject a directive before magic
    std::string second;
    if (!(tokens >> second)) continue;
    if (second != "farkas-cert") continue;
    std::string third;
    if (!(tokens >> third)) continue;
    result = third;
    break;
  }
  input.clear();
  input.seekg(0);
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  bool verify = false;
  bool staged = false;    // explicit v2-staged selector (wins over sniffing)
  bool weighted = false;  // explicit weighted selector (v1 checker; wins)
  std::string cert_out;
  std::vector<std::string> positional;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--verify") {
      verify = true;
    } else if (arg == "--staged") {
      staged = true;
    } else if (arg == "--weighted") {
      weighted = true;
    } else if (arg == "--cert-out" && i + 1 < argc) {
      cert_out = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      std::cerr << "usage: farkas_check [--staged|--weighted] [--cert-out FILE] CNF | "
                   "farkas_check [--staged|--weighted] --verify CNF CERT\n";
      return 2;
    } else {
      positional.push_back(arg);
    }
  }
  if (!verify && positional.size() != 1 ||
      verify && positional.size() != 2 || (verify && !cert_out.empty()) ||
      (staged && weighted)) {
    std::cerr << "usage: farkas_check [--staged|--weighted] [--cert-out FILE] CNF | "
                 "farkas_check [--staged|--weighted] --verify CNF CERT\n";
    return 2;
  }
  try {
    const auto begin = std::chrono::steady_clock::now();
    std::ifstream cnf_input(positional[0], std::ios::binary);
    if (!cnf_input) throw std::runtime_error("cannot open CNF: " + positional[0]);
    int declared = -1;
    const auto cnf = synsat::read_dimacs(cnf_input, declared);
    const std::string formula_id = formula_id_for(declared, cnf);

    if (verify) {
      std::ifstream cert_input(positional[1], std::ios::binary);
      if (!cert_input) throw std::runtime_error("cannot open CERT: " + positional[1]);
      // Explicit --staged/--weighted win; with neither flag the cert
      // header selects staged vs v1 automatically (see sniff above).
      const bool use_staged =
          staged ||
          (!weighted && sniff_farkas_cert_version(cert_input) == "v2-staged");
      if (use_staged) {
        const auto check = synsat::check_farkas_staged(cnf, cert_input, formula_id);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        std::cout << "{\"mode\":\"verify\",\"staged\":true,\"ok\":"
                  << (check.ok ? "true" : "false")
                  << ",\"refuted\":" << (check.refuted ? "true" : "false")
                  << ",\"rows\":" << check.rows << ",\"D\":" << check.cited
                  << ",\"Z\":" << check.nnz << ",\"Zeff\":" << check.eff_nnz
                  << ",\"B\":" << check.bits
                  << ",\"W\":" << check.work << ",\"margin\":" << check.margin
                  << ",\"formula_id_original\":\"" << json_escape(formula_id)
                  << "\",\"seconds\":" << seconds << ",\"message\":\""
                  << json_escape(check.message) << "\"}\n";
        return check.ok && check.refuted ? 0 : 1;
      }

      if (weighted) {
        // Weighted certificates are ordinary v1 certificates: the existing
        // v1 checker path verifies them (no format extension).
        const auto check = synsat::check_farkas(cnf, cert_input, formula_id);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        std::cout << "{\"mode\":\"verify\",\"weighted\":true,\"ok\":"
                  << (check.ok ? "true" : "false")
                  << ",\"refuted\":" << (check.refuted ? "true" : "false")
                  << ",\"rows\":" << check.rows << ",\"D\":" << check.cited
                  << ",\"Z\":" << check.nnz << ",\"B\":" << check.bits
                  << ",\"W\":" << check.work << ",\"margin\":" << check.margin
                  << ",\"formula_id_original\":\"" << json_escape(formula_id)
                  << "\",\"seconds\":" << seconds << ",\"message\":\""
                  << json_escape(check.message) << "\"}\n";
        return check.ok && check.refuted ? 0 : 1;
      }

      const auto check = synsat::check_farkas(cnf, cert_input, formula_id);
      const double seconds =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
      std::cout << "{\"mode\":\"verify\",\"ok\":" << (check.ok ? "true" : "false")
                << ",\"refuted\":" << (check.refuted ? "true" : "false")
                << ",\"rows\":" << check.rows << ",\"D\":" << check.cited
                << ",\"Z\":" << check.nnz << ",\"B\":" << check.bits
                << ",\"W\":" << check.work << ",\"margin\":" << check.margin
                << ",\"formula_id_original\":\"" << json_escape(formula_id)
                << "\",\"seconds\":" << seconds << ",\"message\":\""
                << json_escape(check.message) << "\"}\n";
      return check.ok && check.refuted ? 0 : 1;
    }

    if (staged) {
      const auto sdet = synsat::detect_staged_farkas(cnf);
      bool sverified = false;
      std::uint64_t srows = sdet.rows, scited = sdet.cited, snnz = sdet.nnz,
                    seff = sdet.eff_nnz, sbits = sdet.bits, swork = sdet.work;
      std::int64_t smargin = sdet.margin;
      std::string smessage = sdet.reason;
      if (sdet.kind == synsat::FarkasStagedDetectionKind::kRefuted) {
        auto scert = sdet.certificate;
        scert.has_formula_id = true;
        scert.formula_id_original = formula_id;
        const auto scheck = synsat::check_farkas_staged(cnf, scert, formula_id);
        sverified = scheck.ok && scheck.refuted;
        srows = scheck.rows;
        scited = scheck.cited;
        snnz = scheck.nnz;
        seff = scheck.eff_nnz;
        sbits = scheck.bits;
        swork = scheck.work;
        smargin = scheck.margin;
        smessage = scheck.message;
        if (!cert_out.empty()) {
          std::ofstream out(cert_out, std::ios::binary);
          if (!out) throw std::runtime_error("cannot open cert-out: " + cert_out);
          out << synsat::write_farkas_staged_certificate(scert);
          if (!out) throw std::runtime_error("cannot write cert-out: " + cert_out);
        }
      }
      const double sseconds =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
      std::cout << "{\"mode\":\"detect\",\"staged\":true,\"verdict\":\""
                << (sdet.kind == synsat::FarkasStagedDetectionKind::kRefuted ? "REFUTE"
                                                                             : "ABSTAIN")
                << "\",\"farkas_verified\":" << (sverified ? "true" : "false")
                << ",\"rows\":" << srows << ",\"D\":" << scited << ",\"Z\":" << snnz
                << ",\"Zeff\":" << seff
                << ",\"B\":" << sbits << ",\"W\":" << swork << ",\"margin\":" << smargin
                << ",\"pigeons\":" << sdet.pigeons << ",\"holes\":" << sdet.holes
                << ",\"slots\":" << sdet.slots
                << ",\"formula_id_original\":\"" << json_escape(formula_id)
                << "\",\"seconds\":" << sseconds << ",\"message\":\""
                << json_escape(smessage) << "\"}\n";
      return sverified ? 0 : 1;
    }

    if (weighted) {
      const auto wdet = synsat::detect_weighted_farkas(cnf);
      bool wverified = false;
      std::uint64_t wcited = wdet.cited, wnnz = wdet.nnz, wrows = wdet.rows,
                    wbits = wdet.bits, wwork = 0;
      std::int64_t wmargin = 0;
      std::string wmessage = wdet.reason;
      if (wdet.kind == synsat::FarkasDetectionKind::kRefuted) {
        auto wcert = wdet.certificate;
        wcert.has_formula_id = true;
        wcert.formula_id_original = formula_id;
        const auto wcheck = synsat::check_farkas(cnf, wcert, formula_id);
        wverified = wcheck.ok && wcheck.refuted;
        wcited = wcheck.cited;
        wnnz = wcheck.nnz;
        wrows = wcheck.rows;
        wbits = wcheck.bits;
        wwork = wcheck.work;
        wmargin = wcheck.margin;
        wmessage = wcheck.message;
        if (!cert_out.empty()) {
          std::ofstream out(cert_out, std::ios::binary);
          if (!out) throw std::runtime_error("cannot open cert-out: " + cert_out);
          out << synsat::write_farkas_certificate(wcert);
          if (!out) throw std::runtime_error("cannot write cert-out: " + cert_out);
        }
      }
      const double wseconds =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
      std::cout << "{\"mode\":\"detect\",\"weighted\":true,\"verdict\":\""
                << (wdet.kind == synsat::FarkasDetectionKind::kRefuted ? "REFUTE"
                                                                        : "ABSTAIN")
                << "\",\"farkas_verified\":" << (wverified ? "true" : "false")
                << ",\"rows\":" << wrows << ",\"D\":" << wcited << ",\"Z\":" << wnnz
                << ",\"B\":" << wbits << ",\"W\":" << wwork << ",\"margin\":" << wmargin
                << ",\"rhs_diff\":" << wdet.rhs_diff
                << ",\"weighted_coordinates\":" << wdet.weighted_coordinates
                << ",\"weighted_work\":" << wdet.weighted_work
                << ",\"primary_groups\":" << wdet.primary_groups
                << ",\"primary_literals\":" << wdet.primary_literals
                << ",\"formula_id_original\":\"" << json_escape(formula_id)
                << "\",\"seconds\":" << wseconds << ",\"reason\":\""
                << json_escape(wdet.reason) << "\",\"message\":\""
                << json_escape(wmessage) << "\"}\n";
      return wverified ? 0 : 1;
    }

    const auto detection = synsat::detect_partition_farkas(cnf);
    bool verified = false;
    std::uint64_t cited = detection.cited, nnz = detection.nnz, rows = detection.rows,
                  bits = detection.bits, work = 0;
    std::int64_t margin = 0;
    std::string message = detection.reason;
    if (detection.kind == synsat::FarkasDetectionKind::kRefuted) {
      auto cert = detection.certificate;
      cert.has_formula_id = true;
      cert.formula_id_original = formula_id;
      const auto check = synsat::check_farkas(cnf, cert, formula_id);
      verified = check.ok && check.refuted;
      cited = check.cited;
      nnz = check.nnz;
      rows = check.rows;
      bits = check.bits;
      work = check.work;
      margin = check.margin;
      message = check.message;
      if (!cert_out.empty()) {
        std::ofstream out(cert_out, std::ios::binary);
        if (!out) throw std::runtime_error("cannot open cert-out: " + cert_out);
        out << synsat::write_farkas_certificate(cert);
        if (!out) throw std::runtime_error("cannot write cert-out: " + cert_out);
      }
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::cout << "{\"mode\":\"detect\",\"verdict\":\""
              << (detection.kind == synsat::FarkasDetectionKind::kRefuted ? "REFUTE"
                                                                           : "ABSTAIN")
              << "\",\"farkas_verified\":" << (verified ? "true" : "false")
              << ",\"rows\":" << rows << ",\"D\":" << cited << ",\"Z\":" << nnz
              << ",\"B\":" << bits << ",\"W\":" << work << ",\"margin\":" << margin
              << ",\"rhs_diff\":" << detection.rhs_diff
              << ",\"bk_truncated\":" << (detection.bk_truncated ? "true" : "false")
              << ",\"primary_groups\":" << detection.primary_groups
              << ",\"formula_id_original\":\"" << json_escape(formula_id)
              << "\",\"seconds\":" << seconds << ",\"message\":\"" << json_escape(message)
              << "\"}\n";
    return verified ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 2;
  }
}
