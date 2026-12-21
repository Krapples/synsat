/*
 * Native command-line wrapper for the Isabelle-verified lrat_isa checker.
 * The LLVM export is kept byte-for-byte from the upstream Isabelle export.
 */

#include <cstdint>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <streambuf>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

extern "C" {
#include "lrat_isa_export.h"
}

#include "cube_certificate.hpp"
#include "lrup_binary.hpp"

namespace {

std::FILE* proof_file = nullptr;

class FileStreamBuffer final : public std::streambuf {
 public:
  explicit FileStreamBuffer(std::FILE* file) : file_(file) {}

 protected:
  std::streamsize xsputn(const char* data, std::streamsize count) override {
    if (count <= 0) return 0;
    return static_cast<std::streamsize>(
        std::fwrite(data, 1, static_cast<std::size_t>(count), file_));
  }

  int_type overflow(int_type character) override {
    if (traits_type::eq_int_type(character, traits_type::eof()))
      return traits_type::not_eof(character);
    const auto byte = traits_type::to_char_type(character);
    return std::fputc(static_cast<unsigned char>(byte), file_) == EOF
        ? traits_type::eof()
        : character;
  }

  int sync() override { return std::fflush(file_) == 0 ? 0 : -1; }

 private:
  std::FILE* file_;
};

class MappedFile {
 public:
  explicit MappedFile(const std::filesystem::path& path) {
#ifdef _WIN32
    file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                        nullptr);
    if (file_ == INVALID_HANDLE_VALUE) {
      file_ = INVALID_HANDLE_VALUE;
      throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                              "cannot open CNF file");
    }
#else
    file_ = ::open(path.c_str(), O_RDONLY);
    if (file_ < 0)
      throw std::system_error(errno, std::generic_category(), "cannot open CNF file");
#endif

    try {
      map();
    } catch (...) {
      close();
      throw;
    }
  }

  ~MappedFile() { close(); }

  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;

  const std::uint8_t* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }

 private:
#ifdef _WIN32
  HANDLE file_ = INVALID_HANDLE_VALUE;
  HANDLE mapping_ = nullptr;
  void* view_ = nullptr;
#else
  int file_ = -1;
  void* view_ = MAP_FAILED;
#endif
  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;

  void map() {
#ifdef _WIN32
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file_, &length))
      throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                              "cannot read CNF file size");
    if (length.QuadPart <= 0)
      throw std::runtime_error("CNF file is empty");
    const auto unsigned_length = static_cast<unsigned long long>(length.QuadPart);
    if (unsigned_length > std::numeric_limits<std::size_t>::max() ||
        unsigned_length > static_cast<unsigned long long>(std::numeric_limits<std::int64_t>::max()))
      throw std::runtime_error("CNF file is too large for the checker interface");
    size_ = static_cast<std::size_t>(unsigned_length);

    mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping_ == nullptr)
      throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                              "cannot create CNF file mapping");
    view_ = MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0);
    if (view_ == nullptr)
      throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                              "cannot map CNF file");
#else
    struct stat info {};
    if (::fstat(file_, &info) != 0)
      throw std::system_error(errno, std::generic_category(), "cannot read CNF file size");
    if (info.st_size <= 0)
      throw std::runtime_error("CNF file is empty");
    const auto unsigned_length = static_cast<unsigned long long>(info.st_size);
    if (unsigned_length > std::numeric_limits<std::size_t>::max() ||
        unsigned_length > static_cast<unsigned long long>(std::numeric_limits<std::int64_t>::max()))
      throw std::runtime_error("CNF file is too large for the checker interface");
    size_ = static_cast<std::size_t>(unsigned_length);

    view_ = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, file_, 0);
    if (view_ == MAP_FAILED)
      throw std::system_error(errno, std::generic_category(), "cannot map CNF file");
#endif
    data_ = static_cast<const std::uint8_t*>(view_);
    if (data_ == nullptr)
      throw std::runtime_error("CNF file mapping returned a null address");
  }

  void close() noexcept {
#ifdef _WIN32
    if (view_ != nullptr) {
      UnmapViewOfFile(view_);
      view_ = nullptr;
    }
    data_ = nullptr;
    if (mapping_ != nullptr) {
      CloseHandle(mapping_);
      mapping_ = nullptr;
    }
    if (file_ != INVALID_HANDLE_VALUE) {
      CloseHandle(file_);
      file_ = INVALID_HANDLE_VALUE;
    }
#else
    if (view_ != MAP_FAILED) {
      ::munmap(view_, size_);
      view_ = MAP_FAILED;
    }
    data_ = nullptr;
    if (file_ >= 0) {
      ::close(file_);
      file_ = -1;
    }
#endif
    size_ = 0;
  }
};

std::FILE* open_proof_file(const std::filesystem::path& path) {
#ifdef _WIN32
  std::FILE* file = nullptr;
  if (_wfopen_s(&file, path.c_str(), L"rb") != 0) return nullptr;
  return file;
#else
  return std::fopen(path.c_str(), "rb");
#endif
}

bool is_cube_mode(const char* argument) {
  return std::string_view(argument) == "--cube-lrup";
}

bool is_cube_mode(const wchar_t* argument) {
  return std::wstring_view(argument) == L"--cube-lrup";
}

int run_cube_checker(const std::filesystem::path& package_path) {
  std::ifstream package(package_path, std::ios::binary);
  if (!package)
    throw std::system_error(errno, std::generic_category(),
                            "cannot open SynSat cube-LRUP package");
  // lrat_isa checks every flattened worker step, so the adapter skips SynSat's
  // own per-worker pre-check (it would only give earlier error messages).
  auto flattened = synsat::flatten_cube_lrup(synsat::parse_cube_lrup(package),
                                             /*check_worker_logs=*/false);

  std::ostringstream cnf_text;
  cnf_text << "p cnf " << flattened.variables << ' ' << flattened.cnf.size() << '\n';
  for (const auto& clause : flattened.cnf) {
    for (const int literal : clause) cnf_text << literal << ' ';
    cnf_text << "0\n";
  }
  const std::string cnf = cnf_text.str();
  if (cnf.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
    throw std::runtime_error("flattened cube CNF is too large for lrat_isa");

  std::FILE* temporary_proof = nullptr;
#ifdef _WIN32
  const auto temporary_status = tmpfile_s(&temporary_proof);
  if (temporary_status != 0)
    throw std::system_error(static_cast<int>(temporary_status), std::generic_category(),
                            "cannot create temporary binary LRUP proof");
#else
  temporary_proof = std::tmpfile();
  if (!temporary_proof) throw std::system_error(errno, std::generic_category(),
                                               "cannot create temporary binary LRUP proof");
#endif
  std::unique_ptr<std::FILE, decltype(&std::fclose)> proof(temporary_proof, &std::fclose);
  FileStreamBuffer buffer(proof.get());
  std::ostream binary_proof(&buffer);
  synsat::write_lrup_binary_steps(binary_proof, flattened.cnf.size(), flattened.proof);
  binary_proof.flush();
  if (!binary_proof) throw std::runtime_error("failed writing flattened binary LRUP proof");
#ifdef _WIN32
  if (_fseeki64(proof.get(), 0, SEEK_SET) != 0)
#else
  if (std::fseek(proof.get(), 0, SEEK_SET) != 0)
#endif
    throw std::system_error(errno, std::generic_category(),
                            "cannot rewind temporary binary LRUP proof");

  proof_file = proof.get();
  const auto verified = lrat_checker(
      reinterpret_cast<std::uint8_t*>(const_cast<char*>(cnf.data())),
      static_cast<std::int64_t>(cnf.size()));
  proof_file = nullptr;
  if (verified == 0) {
    std::cout << "c ERROR\n";
    return 1;
  }
  std::cout << "c verified SynSat cube-LRUP package covering "
            << flattened.covered_cubes << " cubes\n"
            << "s VERIFIED UNSAT\n";
  return 0;
}

template <class Character>
int run_checker(int argc, Character** argv) {
  if (argc == 3 && is_cube_mode(argv[1])) {
    try {
      return run_cube_checker(std::filesystem::path(argv[2]));
    } catch (const std::exception& error) {
      proof_file = nullptr;
      std::cerr << "synsat_lrat_isa: " << error.what() << '\n';
      return 1;
    }
  }
  if (argc != 2 && argc != 3) {
    std::cerr << "usage: synsat_lrat_isa <cnf-file> [<binary-lrup-proof>]\n"
              << "       synsat_lrat_isa --cube-lrup <cube-package>\n"
              << "  if no proof file is specified, binary LRUP is read from stdin\n";
    return 2;
  }

  const std::filesystem::path cnf_path(argv[1]);
  const std::filesystem::path proof_path = argc == 3
      ? std::filesystem::path(argv[2])
      : std::filesystem::path();

  try {
    MappedFile cnf(cnf_path);
    std::unique_ptr<std::FILE, decltype(&std::fclose)> owned_proof(nullptr, &std::fclose);
    if (argc == 3) {
      owned_proof.reset(open_proof_file(proof_path));
      if (!owned_proof)
        throw std::system_error(errno, std::generic_category(), "cannot open binary LRUP proof");
      proof_file = owned_proof.get();
    } else {
#ifdef _WIN32
      _setmode(_fileno(stdin), _O_BINARY);
#endif
      proof_file = stdin;
    }

    const auto verified = lrat_checker(
        const_cast<std::uint8_t*>(cnf.data()), static_cast<std::int64_t>(cnf.size()));
    proof_file = nullptr;
    if (verified != 0) {
      std::cout << "s VERIFIED UNSAT\n";
      return 0;
    }
    std::cout << "c ERROR\n";
    return 1;
  } catch (const std::exception& error) {
    proof_file = nullptr;
    std::cerr << "synsat_lrat_isa: " << error.what() << '\n';
    return 1;
  }
}

}  // namespace

extern "C" std::size_t fread_from_proof(void* buffer, std::size_t size) {
  if (proof_file == nullptr) return 0;
  return std::fread(buffer, 1, size, proof_file);
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run_checker(argc, argv); }
#else
int main(int argc, char** argv) { return run_checker(argc, argv); }
#endif
