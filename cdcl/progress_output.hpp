#pragma once

#include <cstdio>
#include <mutex>
#include <sstream>
#include <string_view>
#include <utility>

namespace synsat {

// One lock for progress and other asynchronous solver diagnostics. Building a
// complete line before writing keeps concurrent lane messages from splitting
// a progress update in the middle.
inline std::mutex& synchronized_stderr_mutex() {
  static std::mutex mutex;
  return mutex;
}

inline void write_stderr_synchronized(std::string_view text) {
  std::lock_guard<std::mutex> lock(synchronized_stderr_mutex());
  if (!text.empty()) std::fwrite(text.data(), 1, text.size(), stderr);
  std::fflush(stderr);
}

class SynchronizedStderrLine {
 public:
  SynchronizedStderrLine() = default;
  SynchronizedStderrLine(const SynchronizedStderrLine&) = delete;
  SynchronizedStderrLine& operator=(const SynchronizedStderrLine&) = delete;

  template <class T>
  SynchronizedStderrLine& operator<<(T&& value) {
    stream_ << std::forward<T>(value);
    return *this;
  }

  ~SynchronizedStderrLine() noexcept {
    try {
      write_stderr_synchronized(stream_.str());
    } catch (...) {
      // Diagnostics must not change a solver result during stack unwinding.
    }
  }

 private:
  std::ostringstream stream_;
};

}  // namespace synsat
