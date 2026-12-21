#pragma once

#include <cstdint>

namespace synsat {

// Memory this process holds: private committed bytes on Windows, resident
// bytes on Linux. 0 if unknown.
std::uint64_t process_memory_bytes();

// Physical memory the system can still hand out without paging (Windows
// available physical memory, Linux MemAvailable). 0 if unknown.
std::uint64_t available_memory_bytes();

}  // namespace synsat
