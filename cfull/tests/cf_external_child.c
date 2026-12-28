/* cf_external_child.c - portable test child for test_cf_external.c.
 * Modes (argv[1]): echo, printargs <args...>, exitcode <n>, sleep <s>,
 * big <n>, touch <path>, grandchild <pidfile> <s>, selfterm.
 * Output is binary mode on Windows so expectations are byte-identical
 * on both platforms (no CRLF translation in the capture pipe). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#include <time.h>
#endif

/* fopen_s on Windows (C4996 under /WX), plain fopen elsewhere. */
static FILE* cf_open_file(const char* path, const char* mode) {
#if defined(_WIN32)
  FILE* file = NULL;
  return fopen_s(&file, path, mode) == 0 ? file : NULL;
#else
  return fopen(path, mode);
#endif
}

static void sleep_seconds_long(long seconds) {
  long remaining_ms;
  if (seconds <= 0) return;
  remaining_ms = seconds * 1000L;
#if defined(_WIN32)
  while (remaining_ms > 0) {
    DWORD chunk = remaining_ms > 60000L ? 60000UL : (DWORD)remaining_ms;
    Sleep(chunk);
    remaining_ms -= (long)chunk;
  }
#else
  while (remaining_ms > 0) {
    long chunk_ms = remaining_ms > 60000L ? 60000L : remaining_ms;
    struct timespec ts;
    ts.tv_sec = chunk_ms / 1000;
    ts.tv_nsec = (chunk_ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
      /* keep sleeping the remainder */
    }
    remaining_ms -= chunk_ms;
  }
#endif
}

/* Spawn `<argv0> sleep <seconds>` as a child process (grandchild of
 * the test driver). Returns the grandchild pid, 0 on failure. The
 * grandchild inherits our stdout (the capture pipe) on purpose: that
 * is the long-lived pipe-holder the tree-kill must deal with. */
static unsigned long spawn_sleep_child(const char* argv0, const char* seconds_text) {
#if defined(_WIN32)
  char command[4096];
  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  int written = snprintf(command, sizeof(command), "\"%s\" sleep %s", argv0, seconds_text);
  if (written < 0 || (size_t)written >= sizeof(command)) return 0;
  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  memset(&pi, 0, sizeof(pi));
  if (CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi) == FALSE) {
    return 0;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return (unsigned long)pi.dwProcessId;
#else
  pid_t pid = fork();
  if (pid < 0) return 0;
  if (pid == 0) {
    execl(argv0, argv0, "sleep", seconds_text, (char*)NULL);
    _exit(127);
  }
  return (unsigned long)pid;
#endif
}

int main(int argc, char** argv) {
  const char* mode;
#if defined(_WIN32)
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif
  if (argc < 2) return 3;
  mode = argv[1];

  if (strcmp(mode, "echo") == 0) {
    fputs("hello stdout\n", stdout);
    fputs("hello stderr\n", stderr);
    fflush(stdout);
    fflush(stderr);
    return 0;
  }
  if (strcmp(mode, "printargs") == 0) {
    int i;
    for (i = 2; i < argc; i++) printf("%s\n", argv[i]);
    fflush(stdout);
    return 0;
  }
  if (strcmp(mode, "exitcode") == 0) {
    if (argc < 3) return 3;
    fputs("exiting\n", stdout);
    fflush(stdout);
    return atoi(argv[2]);
  }
  if (strcmp(mode, "sleep") == 0) {
    if (argc < 3) return 3;
    fputs("sleeping\n", stdout);
    fflush(stdout);
    sleep_seconds_long(strtol(argv[2], NULL, 10));
    return 0;
  }
  if (strcmp(mode, "big") == 0) {
    long total;
    long written = 0;
    char chunk[4096];
    if (argc < 3) return 3;
    total = strtol(argv[2], NULL, 10);
    while (written < total) {
      long want = total - written;
      long i;
      if (want > (long)sizeof(chunk)) want = (long)sizeof(chunk);
      for (i = 0; i < want; i++) {
        chunk[i] = (char)('0' + (int)((written + i) % 10));
      }
      if (fwrite(chunk, 1, (size_t)want, stdout) != (size_t)want) return 4;
      written += want;
    }
    fflush(stdout);
    return 0;
  }
  if (strcmp(mode, "flood") == 0) {
    /* Endless paced output: never finishes on its own at any speed,
     * so a timeout here discriminates drain-starved wait loops. */
    char chunk[65536];
    size_t i;
    for (i = 0; i < sizeof(chunk); i++) chunk[i] = (char)('0' + (int)(i % 10));
    for (;;) {
      if (fwrite(chunk, 1, sizeof(chunk), stdout) != sizeof(chunk)) return 4;
      fflush(stdout);
#if defined(_WIN32)
      Sleep(1);
#else
      {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 1000000L;
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
      }
#endif
    }
  }
  if (strcmp(mode, "touch") == 0) {
    FILE* file;
    if (argc < 3) return 3;
    file = cf_open_file(argv[2], "w");
    if (file == NULL) return 4;
    fputs("touched\n", file);
    fclose(file);
    fputs("touched\n", stdout);
    fflush(stdout);
    return 0;
  }
  if (strcmp(mode, "grandchild") == 0) {
    unsigned long grandchild_pid;
    FILE* file;
    if (argc < 4) return 3;
    grandchild_pid = spawn_sleep_child(argv[0], argv[3]);
    if (grandchild_pid == 0) return 4;
    file = cf_open_file(argv[2], "w");
    if (file == NULL) return 4;
    fprintf(file, "%lu\n", grandchild_pid);
    fclose(file);
    fputs("grandchild spawned\n", stdout);
    fflush(stdout);
    sleep_seconds_long(strtol(argv[3], NULL, 10));
    return 0;
  }
  if (strcmp(mode, "selfterm") == 0) {
#if defined(_WIN32)
    return 42; /* the signal-death assertion is POSIX-only in the test */
#else
    raise(SIGTERM);
    return 42;
#endif
  }
  return 3;
}
