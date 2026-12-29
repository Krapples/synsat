/* cf_external.c - transliteration of cdcl/external_process.cpp
 * (run_external / run_external_capture behind one implementation),
 * plus cf_resolve_helper_path moved verbatim from cf_main.c.
 *
 * Deviations from upstream, all in the kill/drain ordering (see the
 * header for the cancel-before-start one):
 * - Windows uses PeekNamedPipe polling in the wait loop instead of a
 *   reader thread, and on timeout/cancel kills the process tree
 *   BEFORE draining the pipe to EOF. Upstream joins its reader thread
 *   first, so a grandchild holding the inherited pipe write end would
 *   block the join -- and the KILL_ON_CLOSE job close that would kill
 *   it -- until the grandchild exits on its own. Killing first
 *   preserves upstream's observable result (timed_out/cancelled,
 *   exit_code -1) without the hang. The child is created suspended
 *   and resumed only after job assignment, so a fast child cannot
 *   spawn a grandchild outside the job before the assignment lands;
 *   the kill path additionally walks descendants by parent pid
 *   (covering job-assignment failure), which upstream does not.
 * - The post-kill drain is bounded (5 s grace): a grandchild that
 *   escaped the job/group while keeping the pipe open cannot wedge
 *   the caller forever. The normal-exit drain still waits for EOF,
 *   exactly like upstream's reader-thread join.
 * - POSIX spawn failure reports exit_code -1; upstream leaves the
 *   child's _exit(127) in exit_code even though started is false.
 *   Every upstream caller checks started first, so the unified -1
 *   is unobservable to them and unambiguous for C callers. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1 /* pipe2(O_CLOEXEC); must precede all headers */
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* clock_gettime/poll/kill under -std=c17 */
#endif
#include "cf_external.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#endif

#if defined(_WIN32)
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
#include <io.h>
#include <tlhelp32.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* monotonic clock (std::chrono::steady_clock)                         */

static uint64_t cfext_now_ns(void) {
#if defined(_WIN32)
  LARGE_INTEGER frequency;
  LARGE_INTEGER ticks;
  if (QueryPerformanceFrequency(&frequency) != FALSE && frequency.QuadPart > 0 &&
      QueryPerformanceCounter(&ticks) != FALSE) {
    return (uint64_t)((long double)ticks.QuadPart * 1000000000.0L /
                      (long double)frequency.QuadPart);
  }
  return (uint64_t)clock() * UINT64_C(1000000000) / (uint64_t)CLOCKS_PER_SEC;
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

static double cfext_elapsed_seconds(uint64_t start_ns) {
  const uint64_t now_ns = cfext_now_ns();
  if (now_ns <= start_ns) return 0.0;
  return (double)(now_ns - start_ns) / 1e9;
}

/* ------------------------------------------------------------------ */
/* cancel token (cfcert CfCancelFlag pattern, distinct symbols)        */

void cf_external_cancel_init(CfExternalCancelFlag* flag) {
  if (flag == NULL) return;
#if defined(_WIN32)
  flag->flag = 0;
#else
  atomic_store_explicit(flag, false, memory_order_relaxed);
#endif
}

void cf_external_cancel_set(CfExternalCancelFlag* flag) {
  if (flag == NULL) return;
#if defined(_WIN32)
  InterlockedExchange(&flag->flag, 1);
#else
  atomic_store_explicit(flag, true, memory_order_relaxed);
#endif
}

bool cf_external_cancel_is_set(const CfExternalCancelFlag* flag) {
  if (flag == NULL) return false;
#if defined(_WIN32)
  return InterlockedCompareExchange((volatile LONG*)&flag->flag, 0, 0) != 0;
#else
  return atomic_load_explicit(flag, memory_order_relaxed);
#endif
}

/* ------------------------------------------------------------------ */
/* growable byte buffer for the command line and the stdout capture    */

typedef struct {
  char* data;
  size_t len;
  size_t cap;
} CfextBuffer;

static bool cfext_buffer_reserve(CfextBuffer* buffer, size_t need) {
  size_t grown;
  char* next;
  if (buffer->cap >= need) return true;
  grown = buffer->cap != 0 ? buffer->cap : 64;
  while (grown < need) {
    if (grown > (size_t)-1 / 2) {
      grown = need;
      break;
    }
    grown *= 2;
  }
  next = (char*)realloc(buffer->data, grown);
  if (next == NULL) return false;
  buffer->data = next;
  buffer->cap = grown;
  return true;
}

static bool cfext_buffer_append(CfextBuffer* buffer, const char* src, size_t count) {
  if (count == 0) return true;
  if (count > (size_t)-1 - buffer->len) return false;
  if (!cfext_buffer_reserve(buffer, buffer->len + count)) return false;
  memcpy(buffer->data + buffer->len, src, count);
  buffer->len += count;
  return true;
}

#if defined(_WIN32)
/* Only the Windows command-line quoting uses these two helpers. */
static bool cfext_buffer_push(CfextBuffer* buffer, char ch) {
  return cfext_buffer_append(buffer, &ch, 1);
}

static bool cfext_buffer_append_repeated(CfextBuffer* buffer, char ch, size_t count) {
  size_t i;
  if (count == 0) return true;
  if (count > (size_t)-1 - buffer->len) return false;
  if (!cfext_buffer_reserve(buffer, buffer->len + count)) return false;
  for (i = 0; i < count; i++) buffer->data[buffer->len + i] = ch;
  buffer->len += count;
  return true;
}
#endif

/* Upstream capture rule, transliterated: keep at most max_capture
 * bytes; once the cap is reached (or a chunk straddles it) mark
 * truncated and discard the excess (the caller keeps draining).
 * Allocation failure degrades the same way (discard, truncated); the
 * retained prefix stays valid. */
static void cfext_buffer_append_capture(CfextBuffer* buffer, const char* src, size_t count,
                                        size_t max_capture, bool* truncated) {
  if (count == 0) return;
  if (buffer->len < max_capture) {
    size_t room = max_capture - buffer->len;
    size_t take = count < room ? count : room;
    if (take > (size_t)-1 - buffer->len - 1 ||
        !cfext_buffer_reserve(buffer, buffer->len + take + 1)) {
      *truncated = true; /* allocation failure loses this chunk */
      return;
    }
    (void)cfext_buffer_append(buffer, src, take); /* cannot fail: reserved */
    if (take < count) *truncated = true;
  } else {
    *truncated = true; /* drain and discard past the cap */
  }
}

static void cfext_buffer_free(CfextBuffer* buffer) {
  free(buffer->data);
  buffer->data = NULL;
  buffer->len = 0;
  buffer->cap = 0;
}

/* ------------------------------------------------------------------ */
/* run result init/free                                                */

void cf_external_run_init(CfExternalRun* run) {
  if (run == NULL) return;
  memset(run, 0, sizeof(*run));
  run->exit_code = -1;
}

void cf_external_run_free(CfExternalRun* run) {
  if (run == NULL) return;
  free(run->stdout_text);
  cf_external_run_init(run);
}

/* ------------------------------------------------------------------ */
/* helper-path resolution (verbatim move from cf_main.c)               */

static char* cfext_env_dup(const char* name) {
#if defined(_WIN32)
  char* value = NULL;
  size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || value == NULL) return NULL;
  (void)size;
  return value;
#else
  const char* value = getenv(name);
  char* copy;
  size_t len;
  if (value == NULL) return NULL;
  len = strlen(value) + 1;
  copy = (char*)malloc(len);
  if (copy != NULL) memcpy(copy, value, len);
  return copy;
#endif
}

static bool cfext_file_exists(const char* path) {
  if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
  return _access(path, 0) == 0;
#else
  return access(path, F_OK) == 0;
#endif
}

/* resolve_helper_path (main.cpp:341-356): explicit, beside-exe (when it
 * exists), env var, then PATH (skipping empty and "." entries).
 * The two NULL guards (helper_name / env_name) are defensive only;
 * every existing call site passes literals. */
void cf_resolve_helper_path(const char* explicit_path, const char* env_name,
                            const char* helper_name, const char* argv0, char* out,
                            size_t cap) {
  char beside[1024];
  char* path_env;
  const char* p;
  (void)argv0; /* Windows beside-exe uses the module path, not argv0 */
  if (cap == 0 || out == NULL) return;
  out[0] = '\0';
  if (helper_name == NULL) return;
  if (explicit_path != NULL && explicit_path[0] != '\0') {
    snprintf(out, cap, "%s", explicit_path);
    return;
  }
  beside[0] = '\0';
#if defined(_WIN32)
  {
    char module_path[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, module_path, (DWORD)sizeof(module_path));
    if (length > 0 && length < (DWORD)sizeof(module_path)) {
      char* sep = strrchr(module_path, '\\');
      if (sep != NULL) {
        *sep = '\0';
        snprintf(beside, sizeof(beside), "%s\\%s", module_path, helper_name);
      }
    }
  }
#else
  if (argv0 != NULL) {
    const char* sep = strrchr(argv0, '/');
    if (sep != NULL && sep != argv0) {
      size_t dir_len = (size_t)(sep - argv0);
      if (dir_len + 1 + strlen(helper_name) < sizeof(beside)) {
        size_t name_len = strlen(helper_name);
        memcpy(beside, argv0, dir_len);
        beside[dir_len] = '/';
        memcpy(beside + dir_len + 1, helper_name, name_len + 1);
      }
    }
  }
#endif
  if (beside[0] != '\0' && cfext_file_exists(beside)) {
    snprintf(out, cap, "%s", beside);
    return;
  }
  if (env_name != NULL) {
    char* env_value = cfext_env_dup(env_name);
    if (env_value != NULL && env_value[0] != '\0') {
      snprintf(out, cap, "%s", env_value);
      free(env_value);
      return;
    }
    free(env_value);
  }
  path_env = cfext_env_dup("PATH");
  if (path_env == NULL) return;
  p = path_env;
  for (;;) {
#if defined(_WIN32)
    const char* sep = strchr(p, ';');
#else
    const char* sep = strchr(p, ':');
#endif
    size_t dir_len = sep != NULL ? (size_t)(sep - p) : strlen(p);
    if (dir_len > 0 && !(dir_len == 1 && p[0] == '.')) {
      char candidate[1024];
      size_t need = dir_len + 1 + strlen(helper_name) + 1;
      if (need < sizeof(candidate)) {
        size_t name_len = strlen(helper_name);
        memcpy(candidate, p, dir_len);
#if defined(_WIN32)
        candidate[dir_len] = '\\';
#else
        candidate[dir_len] = '/';
#endif
        memcpy(candidate + dir_len + 1, helper_name, name_len + 1);
        if (cfext_file_exists(candidate)) {
          snprintf(out, cap, "%s", candidate);
          free(path_env);
          return;
        }
      }
    }
    if (sep == NULL) break;
    p = sep + 1;
  }
  free(path_env);
}

/* ------------------------------------------------------------------ */
/* shared implementation                                               */

/* Grace for draining a killed child's pipe to EOF (see file header). */
#define CFEXT_KILL_DRAIN_GRACE_NS UINT64_C(5000000000)

static void cfext_finalize_capture(CfExternalRun* run, CfextBuffer* captured) {
  if (captured->data == NULL) {
    captured->data = (char*)malloc(1);
    if (captured->data != NULL) captured->data[0] = '\0';
    run->stdout_len = 0;
  } else {
    /* append_capture reserves len+1 before writing, so the
     * terminator slot always exists when data is non-NULL. */
    captured->data[captured->len] = '\0';
    run->stdout_len = captured->len;
  }
  run->stdout_text = captured->data;
  if (run->stdout_text == NULL) run->stdout_len = 0;
  captured->data = NULL;
  captured->len = 0;
  captured->cap = 0;
}

#if defined(_WIN32)
/* Quotes one argument the way CommandLineToArgvW and the MSVC runtime
 * parse it (upstream append_quoted, transliterated). */
static bool cfext_append_quoted(CfextBuffer* line, const char* argument) {
  size_t i;
  size_t len = strlen(argument);
  bool needs_quote = len == 0;
  if (!needs_quote) {
    for (i = 0; i < len; i++) {
      char c = argument[i];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '"') {
        needs_quote = true;
        break;
      }
    }
  }
  if (line->len > 0 && !cfext_buffer_push(line, ' ')) return false;
  if (!needs_quote) return cfext_buffer_append(line, argument, len);
  if (!cfext_buffer_push(line, '"')) return false;
  for (i = 0;;) {
    size_t backslashes = 0;
    while (i < len && argument[i] == '\\') {
      i++;
      backslashes++;
    }
    if (i == len) {
      if (!cfext_buffer_append_repeated(line, '\\', backslashes * 2)) return false;
      break;
    }
    if (argument[i] == '"') {
      if (!cfext_buffer_append_repeated(line, '\\', backslashes * 2 + 1)) return false;
      if (!cfext_buffer_push(line, '"')) return false;
    } else {
      if (!cfext_buffer_append_repeated(line, '\\', backslashes)) return false;
      if (!cfext_buffer_push(line, argument[i])) return false;
    }
    i++;
  }
  return cfext_buffer_push(line, '"');
}

static bool cfext_pid_in_set(const DWORD* pids, size_t count, DWORD pid) {
  size_t i;
  for (i = 0; i < count; i++) {
    if (pids[i] == pid) return true;
  }
  return false;
}

/* Tree kill by parent-pid walking: snapshot the process table,
 * collect every descendant of root_pid, and terminate them. Runs on
 * every timeout/cancel kill (before the direct child is terminated
 * through its handle, while parent links are intact), covering both
 * the case where the child could not be put in a KILL_ON_CLOSE job
 * and any descendant that escaped job membership. Best-effort by
 * nature (a descendant can die between the snapshot and the
 * terminates); the direct child is always terminated by the caller. */
static void cfext_terminate_tree_fallback(DWORD root_pid) {
  typedef struct {
    DWORD pid;
    DWORD ppid;
  } CfextProcEntry;
  CfextProcEntry* entries = NULL;
  size_t entry_count = 0;
  size_t entry_cap = 0;
  DWORD* kill_set = NULL;
  size_t kill_count = 0;
  size_t kill_cap = 0;
  HANDLE snapshot;
  PROCESSENTRY32W entry; /* modern SDKs expose only the W snapshot API */
  size_t i;
  bool changed;

  snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return;
  memset(&entry, 0, sizeof(entry));
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry) != FALSE) {
    for (;;) {
      if (entry_count == entry_cap) {
        size_t grown = entry_cap != 0 ? entry_cap * 2 : 256;
        CfextProcEntry* next =
            (CfextProcEntry*)realloc(entries, grown * sizeof(*entries));
        if (next == NULL) break;
        entries = next;
        entry_cap = grown;
      }
      entries[entry_count].pid = entry.th32ProcessID;
      entries[entry_count].ppid = entry.th32ParentProcessID;
      entry_count++;
      if (Process32NextW(snapshot, &entry) == FALSE) break;
    }
  }
  CloseHandle(snapshot);

  kill_cap = 16;
  kill_set = (DWORD*)malloc(kill_cap * sizeof(*kill_set));
  if (kill_set == NULL) {
    free(entries);
    return;
  }
  kill_set[kill_count++] = root_pid;
  changed = true;
  while (changed) {
    changed = false;
    for (i = 0; i < entry_count; i++) {
      if (!cfext_pid_in_set(kill_set, kill_count, entries[i].pid) &&
          cfext_pid_in_set(kill_set, kill_count, entries[i].ppid)) {
        if (kill_count == kill_cap) {
          DWORD* next = (DWORD*)realloc(kill_set, kill_cap * 2 * sizeof(*kill_set));
          if (next == NULL) break;
          kill_set = next;
          kill_cap *= 2;
        }
        kill_set[kill_count++] = entries[i].pid;
        changed = true;
      }
    }
  }
  free(entries);
  for (i = 0; i < kill_count; i++) {
    HANDLE process;
    if (kill_set[i] == root_pid) continue; /* already terminated by handle */
    process = OpenProcess(PROCESS_TERMINATE, FALSE, kill_set[i]);
    if (process != NULL) {
      TerminateProcess(process, 1);
      CloseHandle(process);
    }
  }
  free(kill_set);
}

/* Drain whatever is already in the pipe without blocking. Sets *eof
 * when the read side reports a broken pipe (all write ends closed
 * and the buffer empty). Bounded to 64 chunks per call so a flooding
 * child cannot starve the wait loop's timeout/cancel checks (the
 * final-drain loops call this repeatedly until EOF). */
static void cfext_win_drain_available(HANDLE read_pipe, CfextBuffer* captured,
                                      size_t max_capture, bool* truncated, bool* eof) {
  int chunks;
  for (chunks = 0; chunks < 64; chunks++) {
    DWORD available = 0;
    DWORD want;
    DWORD got = 0;
    BOOL ok;
    char chunk[8192];
    if (PeekNamedPipe(read_pipe, NULL, 0, NULL, &available, NULL) == FALSE) {
      *eof = true;
      return;
    }
    if (available == 0) return;
    want = available < (DWORD)sizeof(chunk) ? available : (DWORD)sizeof(chunk);
    ok = ReadFile(read_pipe, chunk, want, &got, NULL);
    if (got > 0) {
      cfext_buffer_append_capture(captured, chunk, (size_t)got, max_capture, truncated);
    }
    if (ok == FALSE) {
      *eof = true;
      return;
    }
    if (got == 0) return;
  }
}

static void cfext_win_drain_final(HANDLE read_pipe, CfextBuffer* captured,
                                  size_t max_capture, bool* truncated, bool bounded,
                                  uint64_t deadline_ns) {
  bool eof = false;
  for (;;) {
    cfext_win_drain_available(read_pipe, captured, max_capture, truncated, &eof);
    if (eof) return;
    if (bounded && cfext_now_ns() >= deadline_ns) return;
    Sleep(5);
  }
}

static void cfext_run_impl_win(CfExternalRun* run, const char* const* argv,
                               double time_limit_seconds, bool capture,
                               const char* stdout_path, size_t max_capture_bytes,
                               const CfExternalCancelFlag* cancel, uint64_t start_ns,
                               CfextBuffer* captured) {
  CfextBuffer command;
  size_t argc_count = 0;
  size_t i;
  SECURITY_ATTRIBUTES inherit;
  HANDLE null_device;
  HANDLE stdout_file = INVALID_HANDLE_VALUE;
  HANDLE read_pipe = NULL;
  HANDLE write_pipe = NULL;
  STARTUPINFOEXA startup_ex;
  HANDLE stdin_copy = NULL;
  HANDLE stdin_handle;
  HANDLE inherit_handles[3];
  size_t inherit_count = 0;
  LPVOID attribute_list = NULL;
  SIZE_T attribute_list_size = 0;
  BYTE* attribute_list_storage = NULL;
  bool attribute_list_ready = false;
  PROCESS_INFORMATION process;
  const char* application = NULL;
  /* CREATE_SUSPENDED: the child is resumed only after the job
   * assignment below, so it cannot spawn a grandchild outside the
   * job in the window between CreateProcess and AssignProcessToJobObject. */
  DWORD creation_flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  BOOL created;
  HANDLE job = NULL;
  bool killed = false;

  memset(&command, 0, sizeof(command));
  while (argv[argc_count] != NULL) argc_count++;
  for (i = 0; i < argc_count; i++) {
    if (!cfext_append_quoted(&command, argv[i])) {
      cfext_buffer_free(&command);
      return;
    }
  }
  if (!cfext_buffer_push(&command, '\0')) {
    cfext_buffer_free(&command);
    return;
  }

  memset(&inherit, 0, sizeof(inherit));
  inherit.nLength = sizeof(SECURITY_ATTRIBUTES);
  inherit.bInheritHandle = TRUE;
  null_device = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (capture) {
    if (CreatePipe(&read_pipe, &write_pipe, &inherit, 0) != TRUE) {
      if (null_device != INVALID_HANDLE_VALUE) CloseHandle(null_device);
      cfext_buffer_free(&command);
      return;
    }
    /* The read end stays parent-only; the child inherits just the
     * write end as its stdout (closed there on exit, giving the
     * reader EOF). */
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
  } else if (stdout_path != NULL) {
    stdout_file = CreateFileA(stdout_path, GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (stdout_file == INVALID_HANDLE_VALUE) {
      if (null_device != INVALID_HANDLE_VALUE) CloseHandle(null_device);
      cfext_buffer_free(&command);
      return;
    }
  }
  /* Inherit ONLY this child's standard handles via the attribute list
   * (upstream PROC_THREAD_ATTRIBUTE_HANDLE_LIST transliteration): a
   * blanket bInheritHandles=TRUE spawn by a sibling lane could
   * otherwise inherit this lane's still-open pipe write end and block
   * its drain past the child's own exit. */
  memset(&startup_ex, 0, sizeof(startup_ex));
  startup_ex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
  if (stdin_handle != NULL && stdin_handle != INVALID_HANDLE_VALUE) {
    HANDLE copy = NULL;
    if (DuplicateHandle(GetCurrentProcess(), stdin_handle, GetCurrentProcess(), &copy, 0,
                        TRUE, DUPLICATE_SAME_ACCESS) == TRUE) {
      stdin_copy = copy;
      stdin_handle = copy;
    }
  }
  startup_ex.StartupInfo.hStdInput = stdin_handle;
  startup_ex.StartupInfo.hStdOutput =
      capture ? write_pipe
              : (stdout_file != INVALID_HANDLE_VALUE ? stdout_file : null_device);
  startup_ex.StartupInfo.hStdError = null_device;
  {
    const HANDLE std_handles[] = {startup_ex.StartupInfo.hStdInput,
                                  startup_ex.StartupInfo.hStdOutput,
                                  startup_ex.StartupInfo.hStdError};
    size_t h;
    for (h = 0; h < sizeof(std_handles) / sizeof(std_handles[0]); h++) {
      HANDLE handle = std_handles[h];
      if (handle != NULL && handle != INVALID_HANDLE_VALUE &&
          inherit_count < sizeof(inherit_handles) / sizeof(inherit_handles[0])) {
        bool seen = false;
        size_t k;
        for (k = 0; k < inherit_count; k++) {
          if (inherit_handles[k] == handle) seen = true;
        }
        if (!seen) inherit_handles[inherit_count++] = handle;
      }
    }
  }
  if (inherit_count > 0) {
    /* Sizing call: expected to fail while reporting the required size. */
    InitializeProcThreadAttributeList(NULL, 1, 0, &attribute_list_size);
    if (attribute_list_size > 0) {
      attribute_list_storage = (BYTE*)calloc(1, attribute_list_size);
      if (attribute_list_storage != NULL) {
        attribute_list = (LPVOID)attribute_list_storage;
        if (InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_list_size) ==
            TRUE) {
          if (UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                        inherit_handles,
                                        inherit_count * sizeof(HANDLE), NULL, NULL) == TRUE) {
            startup_ex.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attribute_list;
            attribute_list_ready = true;
          } else {
            DeleteProcThreadAttributeList((LPPROC_THREAD_ATTRIBUTE_LIST)attribute_list);
            attribute_list = NULL;
          }
        }
      }
    }
  }
  memset(&process, 0, sizeof(process));
  /* A bare name would make CreateProcess search the current directory
   * before PATH; only pass an application name when argv[0] carries a
   * directory. */
  if (strpbrk(argv[0], "/\\") != NULL) application = argv[0];
  if (attribute_list_ready) creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
  /* If the attribute list could not be built, fall back to the
   * historical plain STARTUPINFO + blanket inheritance rather than
   * failing the spawn (upstream behaviour). */
  startup_ex.StartupInfo.cb =
      attribute_list_ready ? sizeof(STARTUPINFOEXA) : sizeof(STARTUPINFOA);
  created = CreateProcessA(application, command.data, NULL, NULL, TRUE, creation_flags,
                           NULL, NULL, (LPSTARTUPINFOA)&startup_ex, &process);
  if (attribute_list_ready) {
    DeleteProcThreadAttributeList(startup_ex.lpAttributeList);
  }
  free(attribute_list_storage);
  if (stdin_copy != NULL) CloseHandle(stdin_copy);
  if (capture && write_pipe != NULL) CloseHandle(write_pipe);
  if (stdout_file != INVALID_HANDLE_VALUE) CloseHandle(stdout_file);
  if (null_device != INVALID_HANDLE_VALUE) CloseHandle(null_device);
  cfext_buffer_free(&command);
  if (!created) {
    if (read_pipe != NULL) CloseHandle(read_pipe);
    return;
  }
  run->started = true;
  /* A kill-on-close job takes the child's own children with it;
   * assignment is best-effort (the direct child is terminated
   * regardless, and timed-out trees fall back to a parent-pid walk
   * when no job could be assigned). */
  job = CreateJobObjectA(NULL, NULL);
  if (job != NULL) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                sizeof(limits)) == TRUE &&
        AssignProcessToJobObject(job, process.hProcess) == TRUE) {
      /* kept open until the process handles below are closed */
    } else {
      CloseHandle(job);
      job = NULL;
    }
  }
  ResumeThread(process.hThread);

  for (;;) {
    bool eof = false;
    if (capture && read_pipe != NULL) {
      cfext_win_drain_available(read_pipe, captured, max_capture_bytes,
                                &run->stdout_truncated, &eof);
      (void)eof; /* final drain below re-checks to EOF */
    }
    if (cf_external_cancel_is_set(cancel)) {
      /* Descendants first (parent links intact), then the child and
       * its job; see cfext_terminate_tree_fallback. */
      cfext_terminate_tree_fallback(process.dwProcessId);
      TerminateProcess(process.hProcess, 1);
      if (job != NULL) TerminateJobObject(job, 1);
      WaitForSingleObject(process.hProcess, INFINITE);
      run->cancelled = true;
      killed = true;
      break;
    }
    {
      const double elapsed_now = cfext_elapsed_seconds(start_ns);
      DWORD waited;
      if (time_limit_seconds > 0 && elapsed_now >= time_limit_seconds) {
        cfext_terminate_tree_fallback(process.dwProcessId);
        TerminateProcess(process.hProcess, 1);
        if (job != NULL) TerminateJobObject(job, 1);
        WaitForSingleObject(process.hProcess, INFINITE);
        run->timed_out = true;
        killed = true;
        break;
      }
      /* 10 ms poll slice (upstream: 25 ms cancel poll, remaining
       * budget, or INFINITE; a fixed slice keeps the pipe drained
       * and differs only in wakeup granularity). */
      waited = WaitForSingleObject(process.hProcess, 10);
      if (waited == WAIT_OBJECT_0 || waited == WAIT_FAILED) {
        if (waited == WAIT_OBJECT_0) {
          DWORD code = 0;
          if (GetExitCodeProcess(process.hProcess, &code) != FALSE) {
            run->exit_code = (int)code;
          }
        }
        break;
      }
    }
  }
  if (capture && read_pipe != NULL) {
    /* After a kill the tree is already terminating (job/tree-walk
     * above), so EOF follows promptly; bound the grace so an escaped
     * grandchild cannot wedge us. After a normal exit, drain to EOF
     * like upstream's reader-thread join. */
    cfext_win_drain_final(read_pipe, captured, max_capture_bytes,
                          &run->stdout_truncated, killed,
                          cfext_now_ns() + CFEXT_KILL_DRAIN_GRACE_NS);
    CloseHandle(read_pipe);
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  if (job != NULL) CloseHandle(job);
}

#else /* POSIX */

static void cfext_kill_group(pid_t child) {
  if (kill(-child, SIGKILL) != 0) kill(child, SIGKILL);
}

static bool cfext_reap_blocking(pid_t child, int* status) {
  for (;;) {
    pid_t done = waitpid(child, status, 0);
    if (done == child) return true;
    if (done < 0 && errno == EINTR) continue;
    return false;
  }
}

static void cfext_posix_drain_available(int fd, CfextBuffer* captured,
                                        size_t max_capture, bool* truncated, bool* eof) {
  int chunks;
  /* Bounded like the Windows twin: a flooding child must not starve
   * the wait loop's timeout/cancel checks. */
  for (chunks = 0; chunks < 64; chunks++) {
    char chunk[8192];
    ssize_t count = read(fd, chunk, sizeof(chunk));
    if (count > 0) {
      cfext_buffer_append_capture(captured, chunk, (size_t)count, max_capture,
                                  truncated);
      continue;
    }
    if (count == 0) {
      *eof = true;
      return;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return;
    *eof = true;
    return;
  }
}

static void cfext_posix_drain_final(int fd, CfextBuffer* captured, size_t max_capture,
                                    bool* truncated, bool bounded,
                                    uint64_t deadline_ns) {
  bool eof = false;
  while (!eof) {
    struct pollfd pfd;
    int ready;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    ready = poll(&pfd, 1, 10);
    if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      cfext_posix_drain_available(fd, captured, max_capture, truncated, &eof);
      continue;
    }
    if (ready < 0 && errno != EINTR) return;
    if (bounded && cfext_now_ns() >= deadline_ns) return;
  }
}

static void cfext_run_impl_posix(CfExternalRun* run, const char* const* argv,
                                 double time_limit_seconds, bool capture,
                                 const char* stdout_path, size_t max_capture_bytes,
                                 const CfExternalCancelFlag* cancel, uint64_t start_ns,
                                 CfextBuffer* captured) {
  int pipe_read = -1;
  int pipe_write = -1;
  int stdout_file = -1;
  int err_read = -1;
  int err_write = -1;
  pid_t child;
  bool exec_failed = false;
  bool reaped = false;
  bool killed = false;
  bool pipe_eof = false;
  int status = 0;

  if (capture) {
    int fds[2] = {-1, -1};
#if defined(__linux__)
    /* pipe2(O_CLOEXEC) sets close-on-exec atomically: with pipe()+fcntl()
     * a sibling lane's fork() in the window between the two could copy
     * pipe_write into its child without CLOEXEC (the parent's later
     * fcntl does not retroactively fix that copy), re-creating the
     * Windows EOF-blocking race on POSIX. Non-Linux keeps pipe()+fcntl
     * below (tiny window remains there -- no pipe2; documented gap). */
    if (pipe2(fds, O_CLOEXEC) != 0) return;
#else
    if (pipe(fds) != 0) return;
#endif
    pipe_read = fds[0];
    pipe_write = fds[1];
#ifndef __linux__
    fcntl(pipe_read, F_SETFD, FD_CLOEXEC);
    fcntl(pipe_write, F_SETFD, FD_CLOEXEC);
#endif
  }
  /* Exec-error pipe: the child writes errno here when execvp fails; the
   * write end is CLOEXEC, so a successful exec closes it and the parent's
   * read sees EOF. Without this, a failed exec (child _exit(127)) is
   * indistinguishable from a legitimate exit 127, and callers report
   * "parse-failed" for a program that never started. Creation failure
   * falls back to the old behavior (exec_failed stays false). */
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
      return;
    }
    err_read = fds[0];
    err_write = fds[1];
#ifndef __linux__
    fcntl(err_read, F_SETFD, FD_CLOEXEC);
    fcntl(err_write, F_SETFD, FD_CLOEXEC);
#endif
  }
  if (!capture && stdout_path != NULL) {
    stdout_file = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (stdout_file < 0) {
      if (err_read >= 0) close(err_read);
      if (err_write >= 0) close(err_write);
      return;
    }
  }
  child = fork();
  if (child < 0) {
    if (pipe_read >= 0) close(pipe_read);
    if (pipe_write >= 0) close(pipe_write);
    if (stdout_file >= 0) close(stdout_file);
    if (err_read >= 0) close(err_read);
    if (err_write >= 0) close(err_write);
    return;
  }
  if (child == 0) {
    setpgid(0, 0); /* own process group so a timeout kills the whole tree */
    /* Move err_write out of the 0/1/2 range so the dup2 calls below can
     * never clobber it (closed-stdout parent exotic case). */
    if (err_write >= 0) {
      const int safe = fcntl(err_write, F_DUPFD_CLOEXEC, 3);
      if (safe >= 0) {
        close(err_write);
        err_write = safe;
      }
    }
    if (capture) {
      dup2(pipe_write, 1);
    } else if (stdout_file >= 0) {
      dup2(stdout_file, 1);
      if (stdout_file != 1) {
        close(stdout_file);
      } else {
        const int flags = fcntl(1, F_GETFD);
        if (flags >= 0) fcntl(1, F_SETFD, flags & ~FD_CLOEXEC);
      }
    } else {
      /* O_CLOEXEC + close after dup2: without it the /dev/null fd itself
       * leaked across exec into the child (harmless for pipe EOF, but an
       * unintended inherited fd). The ==target branch covers the exotic
       * case where fd 1 was closed pre-fork and open() returned it:
       * dup2 is then a no-op, so clear CLOEXEC to keep stdout alive. */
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
    {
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
    }
    if (pipe_read >= 0) close(pipe_read);
    if (pipe_write >= 0) close(pipe_write);
    execvp(argv[0], (char* const*)argv);
    if (err_write >= 0) {
      const int saved_errno = errno;
      const ssize_t ignored = write(err_write, &saved_errno, sizeof(saved_errno));
      (void)ignored;
    }
    _exit(127);
  }
  setpgid(child, child); /* best-effort; the child also does this itself */
  if (pipe_write >= 0) close(pipe_write);
  if (stdout_file >= 0) close(stdout_file);
  /* Read the exec-error pipe: full errno record = execvp failed in the
   * child (program never started); EOF = exec succeeded (CLOEXEC). */
  if (err_read >= 0) {
    close(err_write);
    err_write = -1;
    {
      int child_errno = 0;
      char* dst = (char*)&child_errno;
      size_t got = 0;
      while (got < sizeof(child_errno)) {
        const ssize_t n = read(err_read, dst + got, sizeof(child_errno) - got);
        if (n == 0) break;
        if (n < 0) {
          if (errno == EINTR) continue;
          break;
        }
        got += (size_t)n;
      }
      exec_failed = got == sizeof(child_errno);
    }
    close(err_read);
    err_read = -1;
  }
  if (capture && pipe_read >= 0) {
    const int flags = fcntl(pipe_read, F_GETFL);
    if (flags >= 0) fcntl(pipe_read, F_SETFL, flags | O_NONBLOCK);
  }
  for (;;) {
    pid_t done;
    if (capture && !pipe_eof) {
      struct pollfd pfd;
      int ready;
      pfd.fd = pipe_read;
      pfd.events = POLLIN;
      pfd.revents = 0;
      ready = poll(&pfd, 1, 10);
      if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        cfext_posix_drain_available(pipe_read, captured, max_capture_bytes,
                                    &run->stdout_truncated, &pipe_eof);
      }
    } else {
      poll(NULL, 0, 10);
    }
    done = waitpid(child, &status, WNOHANG);
    if (done == child) {
      reaped = true;
      break;
    }
    if (done < 0) {
      if (errno == EINTR) continue;
      kill(child, SIGKILL);
      reaped = cfext_reap_blocking(child, &status);
      break;
    }
    if (cf_external_cancel_is_set(cancel)) {
      cfext_kill_group(child);
      reaped = cfext_reap_blocking(child, &status);
      run->cancelled = true;
      killed = true;
      break;
    }
    if (time_limit_seconds > 0 && cfext_elapsed_seconds(start_ns) >= time_limit_seconds) {
      cfext_kill_group(child);
      reaped = cfext_reap_blocking(child, &status);
      run->timed_out = true;
      killed = true;
      break;
    }
  }
  run->started = !exec_failed;
  /* A legitimate exit code of 127 is still possible (program ran and
   * exited 127); exec failure is reported via the error pipe above.
   * When exec failed, exit_code stays at the -1 init (see header). */
  if (reaped && run->started && !run->timed_out && !run->cancelled) {
    run->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  }
  if (capture && pipe_read >= 0 && !pipe_eof) {
    cfext_posix_drain_final(pipe_read, captured, max_capture_bytes,
                            &run->stdout_truncated, killed,
                            cfext_now_ns() + CFEXT_KILL_DRAIN_GRACE_NS);
  }
  if (pipe_read >= 0) close(pipe_read);
}

#endif

static CfExternalRun cfext_run_common(const char* const* argv, double time_limit_seconds,
                                      bool capture, const char* stdout_path,
                                      size_t max_capture_bytes,
                                      const CfExternalCancelFlag* cancel) {
  CfExternalRun run;
  CfextBuffer captured;
  const uint64_t start_ns = cfext_now_ns();
  cf_external_run_init(&run);
  memset(&captured, 0, sizeof(captured));
  if (argv == NULL || argv[0] == NULL) {
    run.seconds = 0;
    if (capture) cfext_finalize_capture(&run, &captured);
    return run;
  }
  if (cf_external_cancel_is_set(cancel)) {
    /* Pre-raised token: the child never starts (divergence from
     * upstream documented in the header). */
    run.cancelled = true;
    run.seconds = cfext_elapsed_seconds(start_ns);
    if (capture) cfext_finalize_capture(&run, &captured);
    return run;
  }
#if defined(_WIN32)
  cfext_run_impl_win(&run, argv, time_limit_seconds, capture, stdout_path,
                     max_capture_bytes, cancel, start_ns, &captured);
#else
  cfext_run_impl_posix(&run, argv, time_limit_seconds, capture, stdout_path,
                       max_capture_bytes, cancel, start_ns, &captured);
#endif
  run.seconds = cfext_elapsed_seconds(start_ns);
  if (capture) {
    cfext_finalize_capture(&run, &captured);
  } else {
    cfext_buffer_free(&captured);
  }
  return run;
}

CfExternalRun cf_external_run(const char* const* argv, double time_limit_seconds) {
  return cfext_run_common(argv, time_limit_seconds, false, NULL, 0, NULL);
}

CfExternalRun cf_external_run_capture(const char* const* argv, double time_limit_seconds,
                                      size_t max_capture_bytes,
                                      const CfExternalCancelFlag* cancel) {
  return cfext_run_common(argv, time_limit_seconds, true, NULL, max_capture_bytes, cancel);
}

CfExternalRun cf_external_run_to_file(const char* const* argv, double time_limit_seconds,
                                      const char* stdout_path) {
  return cfext_run_common(argv, time_limit_seconds, false, stdout_path, 0, NULL);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
