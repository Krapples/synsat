#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

namespace synsat {

// Outcome of run_external / run_external_capture.
struct ExternalRun {
  bool started = false;    // the program was found and launched
  bool timed_out = false;  // killed at the time limit
  bool cancelled = false;  // killed because *cancel was raised (capture runs)
  int exit_code = -1;      // valid when started and not timed out/cancelled
  double seconds = 0;      // wall-clock time
  // run_external_capture only: captured stdout (capped), and whether more
  // output arrived after the cap was reached (excess is drained/discarded
  // so the child never blocks on a full pipe).
  std::string stdout_text;
  bool stdout_truncated = false;
};

// Runs argv[0] with the given arguments, its standard output and error
// discarded. Kills it (and, where supported, its process tree) after
// time_limit_seconds when that is positive. Callers should pass a resolved
// path: a bare name is searched on PATH, except that Windows also searches
// the current directory. Used by the CLI's unverified symmetry-breaking
// mode to run satsuma as a separate process.
ExternalRun run_external(const std::vector<std::string>& argv, double time_limit_seconds);

// Like run_external, but the child's stdout is piped back into
// ExternalRun::stdout_text instead of being discarded (stderr still goes
// to the null device). Capture is capped at max_capture_bytes. When
// `cancel` is non-null it is polled while the child runs and the child
// (tree) is killed as soon as it is raised -- external-process lanes use
// this so a race won by another lane does not leave the lane thread
// blocked until the child's own timeout. Kill-on-timeout semantics are
// otherwise identical to run_external.
ExternalRun run_external_capture(const std::vector<std::string>& argv,
                                 double time_limit_seconds,
                                 std::size_t max_capture_bytes,
                                 const std::atomic<bool>* cancel = nullptr);

}  // namespace synsat
