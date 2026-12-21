#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1  // pipe2(O_CLOEXEC) below; must precede all headers
#endif
#include "external_process.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef JOB_OBJECT_LIMIT_KILL_ON_CLOSE
#define JOB_OBJECT_LIMIT_KILL_ON_CLOSE 0x00002000
#endif
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace synsat {
namespace {

#ifdef _WIN32
// Quotes one argument the way CommandLineToArgvW and the MSVC runtime parse it.
void append_quoted(std::string& line, const std::string& argument) {
  if (!line.empty()) line.push_back(' ');
  if (!argument.empty() && argument.find_first_of(" \t\n\v\"") == std::string::npos) {
    line += argument;
    return;
  }
  line.push_back('"');
  for (std::size_t i = 0;; ++i) {
    std::size_t backslashes = 0;
    while (i < argument.size() && argument[i] == '\\') { ++i; ++backslashes; }
    if (i == argument.size()) {
      line.append(backslashes * 2, '\\');
      break;
    }
    if (argument[i] == '"') {
      line.append(backslashes * 2 + 1, '\\');
      line.push_back('"');
    } else {
      line.append(backslashes, '\\');
      line.push_back(argument[i]);
    }
  }
  line.push_back('"');
}
#endif

// Shared implementation behind run_external (stdout discarded to the null
// device) and run_external_capture (stdout piped back, capped, drained
// past the cap so the child cannot block on a full pipe; optional cancel
// flag polled while waiting so the caller can kill the child promptly
// instead of at the time limit).
ExternalRun run_external_impl(const std::vector<std::string>& argv,
                              double time_limit_seconds, bool capture,
                              std::size_t max_capture_bytes,
                              const std::atomic<bool>* cancel) {
  ExternalRun run;
  if (argv.empty()) return run;
  const auto start = std::chrono::steady_clock::now();
  const auto elapsed = [&] {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  };
#ifdef _WIN32
  std::string line;
  for (const std::string& argument : argv) append_quoted(line, argument);
  SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE null_device = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (capture) {
    if (CreatePipe(&read_pipe, &write_pipe, &inherit, 0) != TRUE) {
      if (null_device != INVALID_HANDLE_VALUE) CloseHandle(null_device);
      return run;
    }
    // The read end stays parent-only; the child inherits just the write
    // end as its stdout (closed there on exit, giving the reader EOF).
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
  }
  // Inherit ONLY this child's standard handles. Passing TRUE with no
  // handle list inherits every inheritable handle in the process, so
  // when two lanes spawn concurrently (competitive kissat factored +
  // proof lanes both go through here) the later child can inherit the
  // earlier lane's still-open pipe write end, and that lane's reader
  // thread then blocks in ReadFile (no EOF) until the sibling child
  // exits -- inflating its logged seconds/slot release without
  // affecting the child's own termination on schedule.
  // PROC_THREAD_ATTRIBUTE_HANDLE_LIST (via STARTUPINFOEX) restricts
  // inheritance to the listed handles regardless of what sibling
  // threads have open; the read end above stays non-inheritable
  // (HANDLE_FLAG_INHERIT cleared), and our own pipe-write/NUL handles
  // are already inheritable, as list members must be. Caveat (MS
  // docs): an inheritable handle can still be picked up by a legacy
  // bInheritHandles=TRUE spawn without a list elsewhere in the
  // process; this translation unit holds the only CreateProcess/fork
  // site in cdcl/, so list discipline is universal here.
  STARTUPINFOEXA startup_ex{};
  startup_ex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  // The borrowed stdin is not necessarily inheritable; duplicate it
  // into an inheritable copy so it can join the handle list (and be
  // closed again right after CreateProcess). Duplication failure
  // falls back to the raw handle, matching previous behaviour.
  HANDLE stdin_copy = nullptr;
  HANDLE stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
  if (stdin_handle != nullptr && stdin_handle != INVALID_HANDLE_VALUE) {
    HANDLE copy = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), stdin_handle, GetCurrentProcess(), &copy, 0, TRUE,
                        DUPLICATE_SAME_ACCESS) == TRUE) {
      stdin_copy = copy;
      stdin_handle = copy;
    }
  }
  startup_ex.StartupInfo.hStdInput = stdin_handle;
  startup_ex.StartupInfo.hStdOutput = capture ? write_pipe : null_device;
  startup_ex.StartupInfo.hStdError = null_device;
  std::vector<HANDLE> inherit_handles;
  const HANDLE std_handles[] = {startup_ex.StartupInfo.hStdInput,
                                startup_ex.StartupInfo.hStdOutput,
                                startup_ex.StartupInfo.hStdError};
  for (const HANDLE handle : std_handles) {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE &&
        std::find(inherit_handles.begin(), inherit_handles.end(), handle) ==
            inherit_handles.end())
      inherit_handles.push_back(handle);
  }
  std::vector<BYTE> attribute_list_storage;
  bool attribute_list_ready = false;
  if (!inherit_handles.empty()) {
    SIZE_T attribute_list_size = 0;
    // Sizing call: expected to fail while reporting the required size.
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_list_size);
    if (attribute_list_size > 0) {
      attribute_list_storage.assign(attribute_list_size, BYTE{0});
      auto* attribute_list =
          reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_list_storage.data());
      if (InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_list_size) ==
          TRUE) {
        if (UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      inherit_handles.data(),
                                      inherit_handles.size() * sizeof(HANDLE), nullptr,
                                      nullptr) == TRUE) {
          startup_ex.lpAttributeList = attribute_list;
          attribute_list_ready = true;
        } else {
          DeleteProcThreadAttributeList(attribute_list);
        }
      }
    }
  }
  PROCESS_INFORMATION process{};
  std::vector<char> command(line.begin(), line.end());
  command.push_back('\0');
  // A bare name would make CreateProcess search the current directory before
  // PATH; only pass an application name when argv[0] carries a directory.
  const char* application = nullptr;
  if (argv[0].find_first_of("/\\") != std::string::npos) application = argv[0].c_str();
  DWORD creation_flags = CREATE_NO_WINDOW;
  if (attribute_list_ready) creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
  // If the attribute list could not be built (attribute API unavailable
  // or an exotic std handle), fall back to the historical plain
  // STARTUPINFO + blanket inheritance rather than failing the spawn:
  // degraded (the race above can recur) but functional.
  startup_ex.StartupInfo.cb =
      attribute_list_ready ? sizeof(STARTUPINFOEXA) : sizeof(STARTUPINFOA);
  const BOOL created = CreateProcessA(application, command.data(), nullptr, nullptr, TRUE,
                                      creation_flags, nullptr, nullptr,
                                      reinterpret_cast<LPSTARTUPINFOA>(&startup_ex), &process);
  if (attribute_list_ready) DeleteProcThreadAttributeList(startup_ex.lpAttributeList);
  if (stdin_copy != nullptr) CloseHandle(stdin_copy);
  if (capture && write_pipe != nullptr) CloseHandle(write_pipe);
  if (null_device != INVALID_HANDLE_VALUE) CloseHandle(null_device);
  if (!created) {
    if (read_pipe != nullptr) CloseHandle(read_pipe);
    return run;
  }
  run.started = true;
  // A kill-on-close job takes the child's own children with it on timeout;
  // assignment is best-effort (the direct child is terminated regardless).
  HANDLE job = CreateJobObjectA(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                sizeof(limits)) == TRUE &&
        AssignProcessToJobObject(job, process.hProcess) == TRUE) {
      // kept open until the process handles below are closed
    } else {
      CloseHandle(job);
      job = nullptr;
    }
  }
  std::string captured;
  bool truncated = false;
  std::thread reader;
  if (capture) {
    reader = std::thread([&] {
      char buffer[8192];
      DWORD count = 0;
      while (ReadFile(read_pipe, buffer, sizeof(buffer), &count, nullptr) == TRUE && count > 0) {
        if (captured.size() < max_capture_bytes) {
          const std::size_t take =
              std::min(max_capture_bytes - captured.size(), static_cast<std::size_t>(count));
          captured.append(buffer, take);
          if (take < count) truncated = true;
        } else {
          truncated = true;  // drain and discard past the cap
        }
      }
    });
  }
  while (true) {
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
      TerminateProcess(process.hProcess, 1);
      WaitForSingleObject(process.hProcess, INFINITE);
      run.cancelled = true;
      break;
    }
    const double elapsed_now = elapsed();
    if (time_limit_seconds > 0 && elapsed_now >= time_limit_seconds) {
      TerminateProcess(process.hProcess, 1);
      WaitForSingleObject(process.hProcess, INFINITE);
      run.timed_out = true;
      break;
    }
    DWORD slice_ms = INFINITE;
    if (cancel != nullptr) {
      slice_ms = 25;  // poll the cancel flag promptly
    } else if (time_limit_seconds > 0) {
      slice_ms = static_cast<DWORD>(std::min((time_limit_seconds - elapsed_now) * 1000.0, 4.0e9));
      if (slice_ms == 0) slice_ms = 1;
    }
    const DWORD waited = WaitForSingleObject(process.hProcess, slice_ms);
    if (waited == WAIT_OBJECT_0 || waited == WAIT_FAILED) {
      if (waited == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(process.hProcess, &code)) run.exit_code = static_cast<int>(code);
      }
      break;
    }
    // Slice expired (or a spurious wake): loop re-checks cancel/timeout.
  }
  // The reader ends at pipe EOF once the child (and any inheriting
  // grandchildren) exit; join it before touching its captures/handle.
  if (reader.joinable()) reader.join();
  if (read_pipe != nullptr) CloseHandle(read_pipe);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  if (job != nullptr) CloseHandle(job);
  if (capture) {
    run.stdout_text = std::move(captured);
    run.stdout_truncated = truncated;
  }
#else
  std::vector<char*> arguments;
  for (const std::string& argument : argv) arguments.push_back(const_cast<char*>(argument.c_str()));
  arguments.push_back(nullptr);
  int pipe_read = -1;
  int pipe_write = -1;
  if (capture) {
    int fds[2] = {-1, -1};
#if defined(__linux__)
    // pipe2(O_CLOEXEC) sets close-on-exec atomically: with pipe()+fcntl()
    // a sibling lane's fork() in the window between the two could copy
    // pipe_write into its child without CLOEXEC (the parent's later
    // fcntl does not retroactively fix that copy), re-creating the
    // Windows EOF-blocking race on POSIX. Non-Linux keeps pipe()+fcntl
    // below (tiny window remains there -- no pipe2; documented gap).
    if (pipe2(fds, O_CLOEXEC) != 0) return run;
#else
    if (pipe(fds) != 0) return run;
#endif
    pipe_read = fds[0];
    pipe_write = fds[1];
#ifndef __linux__
    fcntl(pipe_read, F_SETFD, FD_CLOEXEC);
    fcntl(pipe_write, F_SETFD, FD_CLOEXEC);
#endif
  }
  // Exec-error pipe: the child writes errno here when execvp fails; the
  // write end is CLOEXEC, so a successful exec closes it and the parent's
  // read sees EOF. Without this, a failed exec (child _exit(127)) is
  // indistinguishable from a legitimate exit 127, and callers report
  // "parse-failed" for a program that never started. Creation failure
  // falls back to the old behavior (exec_failed stays false).
  int err_read = -1;
  int err_write = -1;
  {
    int fds[2] = {-1, -1};
    bool pipe_ok = false;
#if defined(__linux__)
    pipe_ok = pipe2(fds, O_CLOEXEC) == 0;
#else
    pipe_ok = pipe(fds) == 0;
#endif
    if (!pipe_ok) {
      if (pipe_read >= 0) close(pipe_read);
      if (pipe_write >= 0) close(pipe_write);
      return run;
    }
    err_read = fds[0];
    err_write = fds[1];
#ifndef __linux__
    fcntl(err_read, F_SETFD, FD_CLOEXEC);
    fcntl(err_write, F_SETFD, FD_CLOEXEC);
#endif
  }
  const pid_t child = fork();
  if (child < 0) {
    if (pipe_read >= 0) close(pipe_read);
    if (pipe_write >= 0) close(pipe_write);
    if (err_read >= 0) close(err_read);
    if (err_write >= 0) close(err_write);
    return run;
  }
  if (child == 0) {
    setpgid(0, 0);  // own process group so a timeout kills the whole tree
    // Move err_write out of the 0/1/2 range so the dup2 calls below can
    // never clobber it (closed-stdout parent exotic case).
    if (err_write >= 0) {
      const int safe = fcntl(err_write, F_DUPFD_CLOEXEC, 3);
      if (safe >= 0) {
        close(err_write);
        err_write = safe;
      }
    }
    if (capture) {
      dup2(pipe_write, 1);
    } else {
      // O_CLOEXEC + close after dup2: without it the /dev/null fd itself
      // leaked across exec into the child (harmless for pipe EOF, but an
      // unintended inherited fd). The ==target branch covers the exotic
      // case where fd 1 was closed pre-fork and open() returned it:
      // dup2 is then a no-op, so clear CLOEXEC to keep stdout alive.
      const int null_device = open("/dev/null", O_WRONLY | O_CLOEXEC);
      if (null_device >= 0) {
        dup2(null_device, 1);
        if (null_device != 1) {
          close(null_device);
        } else {
          const int flags = fcntl(1, F_GETFD);
          if (flags >= 0) fcntl(1, F_SETFD, flags & ~FD_CLOEXEC);
        }
      }
    }
    const int null_error = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null_error >= 0) {
      dup2(null_error, 2);
      if (null_error != 2) {
        close(null_error);
      } else {
        const int flags = fcntl(2, F_GETFD);
        if (flags >= 0) fcntl(2, F_SETFD, flags & ~FD_CLOEXEC);
      }
    }
    if (pipe_read >= 0) close(pipe_read);
    if (pipe_write >= 0) close(pipe_write);
    execvp(arguments[0], arguments.data());
    if (err_write >= 0) {
      const int saved_errno = errno;
      const ssize_t ignored = write(err_write, &saved_errno, sizeof(saved_errno));
      (void)ignored;
    }
    _exit(127);
  }
  setpgid(child, child);  // best-effort; the child also does this itself
  if (pipe_write >= 0) close(pipe_write);
  // Read the exec-error pipe: full errno record = execvp failed in the
  // child (program never started); EOF = exec succeeded (CLOEXEC).
  bool exec_failed = false;
  if (err_read >= 0) {
    close(err_write);
    int child_errno = 0;
    char* dst = reinterpret_cast<char*>(&child_errno);
    std::size_t got = 0;
    while (got < sizeof(child_errno)) {
      const ssize_t n = read(err_read, dst + got, sizeof(child_errno) - got);
      if (n == 0) break;
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      got += static_cast<std::size_t>(n);
    }
    exec_failed = got == sizeof(child_errno);
    close(err_read);
  }
  std::string captured;
  bool truncated = false;
  std::thread reader;
  if (capture) {
    reader = std::thread([&, fd = pipe_read] {
      char buffer[8192];
      ssize_t count = 0;
      while ((count = read(fd, buffer, sizeof(buffer))) > 0) {
        if (captured.size() < max_capture_bytes) {
          const std::size_t take =
              std::min(max_capture_bytes - captured.size(), static_cast<std::size_t>(count));
          captured.append(buffer, take);
          if (take < static_cast<std::size_t>(count)) truncated = true;
        } else {
          truncated = true;  // drain and discard past the cap
        }
      }
    });
  }
  int status = 0;
  bool reaped = false;
  while (true) {
    const pid_t done = waitpid(child, &status, WNOHANG);
    if (done == child) {
      reaped = true;
      break;
    }
    if (done < 0) {
      if (errno == EINTR) continue;
      kill(child, SIGKILL);
      reaped = waitpid(child, &status, 0) == child;
      break;
    }
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
      if (kill(-child, SIGKILL) != 0) kill(child, SIGKILL);
      reaped = waitpid(child, &status, 0) == child;
      run.cancelled = true;
      break;
    }
    if (time_limit_seconds > 0 && elapsed() >= time_limit_seconds) {
      if (kill(-child, SIGKILL) != 0) kill(child, SIGKILL);
      reaped = waitpid(child, &status, 0) == child;
      run.timed_out = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  run.started = !exec_failed;
  // A legitimate exit code of 127 is still possible (program ran and
  // exited 127); exec failure is reported via the error pipe above.
  if (reaped && !run.timed_out && !run.cancelled)
    run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  if (reader.joinable()) reader.join();
  if (pipe_read >= 0) close(pipe_read);
  if (capture) {
    run.stdout_text = std::move(captured);
    run.stdout_truncated = truncated;
  }
#endif
  run.seconds = elapsed();
  return run;
}

}  // namespace

ExternalRun run_external(const std::vector<std::string>& argv, double time_limit_seconds) {
  return run_external_impl(argv, time_limit_seconds, false, 0, nullptr);
}

ExternalRun run_external_capture(const std::vector<std::string>& argv,
                                 double time_limit_seconds,
                                 std::size_t max_capture_bytes,
                                 const std::atomic<bool>* cancel) {
  return run_external_impl(argv, time_limit_seconds, true, max_capture_bytes, cancel);
}

}  // namespace synsat
