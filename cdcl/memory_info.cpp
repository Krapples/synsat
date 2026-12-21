#include "memory_info.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// Version 2 maps GetProcessMemoryInfo to K32GetProcessMemoryInfo in
// kernel32, so no psapi.lib is needed.
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <fstream>
#include <string>
#endif

namespace synsat {

#if defined(_WIN32)

std::uint64_t process_memory_bytes() {
  PROCESS_MEMORY_COUNTERS_EX counters{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(),
                            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                            sizeof(counters)))
    return 0;
  return static_cast<std::uint64_t>(counters.PrivateUsage);
}

std::uint64_t available_memory_bytes() {
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof(status);
  if (!GlobalMemoryStatusEx(&status)) return 0;
  return static_cast<std::uint64_t>(status.ullAvailPhys);
}

#else

namespace {
// The value in kB of a "Name:   value kB" line of a /proc file.
std::uint64_t proc_kilobytes(const char* path, const std::string& name) {
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line)) {
    if (line.compare(0, name.size(), name) != 0) continue;
    try {
      return std::stoull(line.substr(name.size())) * 1024;
    } catch (...) {
      return 0;
    }
  }
  return 0;
}
}  // namespace

std::uint64_t process_memory_bytes() { return proc_kilobytes("/proc/self/status", "VmRSS:"); }

std::uint64_t available_memory_bytes() { return proc_kilobytes("/proc/meminfo", "MemAvailable:"); }

#endif

}  // namespace synsat
