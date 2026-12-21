#include "temp_file.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace synsat {
namespace {

// Bounded retry count for fresh-name exclusive creation (the Wave-66
// decompressor bound, preserved).
constexpr int kMaxExclusiveCreateAttempts = 100;

std::uint64_t exclusive_temp_unique(std::random_device& random,
                                    std::uint64_t stamp) {
  static std::atomic<std::uint64_t> counter{0};
  return (static_cast<std::uint64_t>(random()) << 32) ^
         static_cast<std::uint64_t>(random()) ^ stamp ^
         counter.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t exclusive_temp_stamp() {
  return static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
}

void remove_quietly(const std::filesystem::path& path) noexcept {
  if (!path.empty()) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
}

}  // namespace

ExclusiveCreateStatus fopen_binary_exclusive_create(
    const std::filesystem::path& path, std::FILE*& file) {
  file = nullptr;
#if defined(_WIN32)
  HANDLE handle = ::CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0,
                                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD last_error = ::GetLastError();
    return (last_error == ERROR_FILE_EXISTS ||
            last_error == ERROR_ALREADY_EXISTS)
               ? ExclusiveCreateStatus::AlreadyExists
               : ExclusiveCreateStatus::Failed;
  }
  const int fd = _open_osfhandle(reinterpret_cast<std::intptr_t>(handle),
                                 _O_BINARY);
  if (fd < 0) {
    ::CloseHandle(handle);
    return ExclusiveCreateStatus::Failed;
  }
  std::FILE* created = _fdopen(fd, "wb");
  if (created == nullptr) {
    _close(fd);  // closing the fd closes the underlying handle
    return ExclusiveCreateStatus::Failed;
  }
  file = created;
  return ExclusiveCreateStatus::Created;
#else
  int flags = O_WRONLY | O_CREAT | O_EXCL;
#if defined(O_CLOEXEC)
  flags |= O_CLOEXEC;
#endif
  const int fd = ::open(path.string().c_str(), flags, 0600);
  if (fd < 0) {
    return errno == EEXIST ? ExclusiveCreateStatus::AlreadyExists
                           : ExclusiveCreateStatus::Failed;
  }
  std::FILE* created = ::fdopen(fd, "wb");
  if (created == nullptr) {
    ::close(fd);
    return ExclusiveCreateStatus::Failed;
  }
  file = created;
  return ExclusiveCreateStatus::Created;
#endif
}

ExclusiveCreateStatus create_exclusive_empty_file(
    const std::filesystem::path& path) {
  std::FILE* file = nullptr;
  const ExclusiveCreateStatus status =
      fopen_binary_exclusive_create(path, file);
  if (status != ExclusiveCreateStatus::Created) return status;
  if (std::fclose(file) != 0) {
    remove_quietly(path);
    return ExclusiveCreateStatus::Failed;
  }
  return ExclusiveCreateStatus::Created;
}

bool create_exclusive_temp_file(const std::string& prefix,
                                const std::string& suffix,
                                std::filesystem::path& path,
                                std::FILE*& file) {
  file = nullptr;
  path.clear();
  std::error_code ec;
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path(ec);
  if (ec || directory.empty()) return false;
  const std::uint64_t stamp = exclusive_temp_stamp();
  std::random_device random;
  for (int attempt = 0; attempt < kMaxExclusiveCreateAttempts; ++attempt) {
    const std::filesystem::path candidate =
        directory / (prefix +
                     std::to_string(exclusive_temp_unique(random, stamp)) +
                     suffix);
    path = candidate;  // last tried name survives a failed loop (see header)
    if (fopen_binary_exclusive_create(candidate, file) !=
        ExclusiveCreateStatus::Created)
      continue;
    std::setvbuf(file, nullptr, _IOFBF, 1 << 16);
    return true;
  }
  file = nullptr;
  return false;
}

bool create_exclusive_temp_file(const std::string& prefix,
                                const std::string& suffix,
                                std::filesystem::path& path) {
  path.clear();
  std::error_code ec;
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path(ec);
  if (ec || directory.empty()) return false;
  const std::uint64_t stamp = exclusive_temp_stamp();
  std::random_device random;
  for (int attempt = 0; attempt < kMaxExclusiveCreateAttempts; ++attempt) {
    const std::filesystem::path candidate =
        directory / (prefix +
                     std::to_string(exclusive_temp_unique(random, stamp)) +
                     suffix);
    path = candidate;  // last tried name survives a failed loop (see header)
    if (create_exclusive_empty_file(candidate) ==
        ExclusiveCreateStatus::Created)
      return true;
  }
  return false;
}

bool write_dimacs_to_file(std::FILE* file, int variables,
                          const std::vector<std::vector<int>>& clauses) {
  if (file == nullptr) return false;
  if (std::fprintf(file, "p cnf %d %zu\n", variables, clauses.size()) < 0)
    return false;
  for (const auto& clause : clauses) {
    for (const int lit : clause)
      if (std::fprintf(file, "%d ", lit) < 0) return false;
    if (std::fputs("0\n", file) == EOF) return false;
  }
  return std::fflush(file) == 0 && std::ferror(file) == 0;
}

}  // namespace synsat
