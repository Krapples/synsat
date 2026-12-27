/* cf_memory_info.c - transliteration of cdcl/memory_info.cpp. */
#include "cf_memory_info.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
/* Version 2 maps GetProcessMemoryInfo to K32GetProcessMemoryInfo in
 * kernel32, so no psapi.lib is needed. */
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#if defined(_WIN32)

uint64_t cf_process_memory_bytes(void) {
  PROCESS_MEMORY_COUNTERS_EX counters;
  memset(&counters, 0, sizeof(counters));
  if (!GetProcessMemoryInfo(GetCurrentProcess(),
                            (PROCESS_MEMORY_COUNTERS*)&counters, sizeof(counters)))
    return 0;
  return (uint64_t)counters.PrivateUsage;
}

uint64_t cf_available_memory_bytes(void) {
  MEMORYSTATUSEX status;
  memset(&status, 0, sizeof(status));
  status.dwLength = sizeof(status);
  if (!GlobalMemoryStatusEx(&status)) return 0;
  return (uint64_t)status.ullAvailPhys;
}

#else

/* The value in kB of a "Name:   value kB" line of a /proc file. */
static uint64_t cf_proc_kilobytes(const char* path, const char* name) {
  FILE* file = fopen(path, "r");
  char line[256];
  size_t name_len;
  uint64_t result = 0;
  if (file == NULL) return 0;
  name_len = strlen(name);
  while (fgets(line, sizeof(line), file) != NULL) {
    char* end = NULL;
    unsigned long long value;
    if (strncmp(line, name, name_len) != 0) continue;
    value = strtoull(line + name_len, &end, 10);
    if (end == line + name_len) {
      result = 0;
    } else {
      result = (uint64_t)value * UINT64_C(1024);
    }
    break;
  }
  fclose(file);
  return result;
}

uint64_t cf_process_memory_bytes(void) { return cf_proc_kilobytes("/proc/self/status", "VmRSS:"); }

uint64_t cf_available_memory_bytes(void) { return cf_proc_kilobytes("/proc/meminfo", "MemAvailable:"); }

#endif
