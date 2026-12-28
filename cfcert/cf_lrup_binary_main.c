/* cf_lrup_binary_main.c - lrup_binary_cf driver; mirrors
 * certificates/lrup_binary_main.cpp (usage, same-path refusal by file
 * identity, exit codes 0 ok / 2 usage-or-same-path / 1 conversion or
 * open error). */
#include "cf_lrup_binary.h"
#include "cf_util.h"

#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <sys/stat.h>
#endif

/* File-identity comparison (the C++ std::filesystem::equivalent check):
 * true only when output_path exists and names the same file as the open
 * input. Windows uses volume serial + file index from the handles,
 * because UCRT stat reports st_ino == 0 for these files (observed: two
 * distinct files compare equal), which would refuse every overwrite. */
static bool cf_same_file(const char* output_path, FILE* input, const char* input_path) {
#if defined(_WIN32)
  (void)input_path;
  HANDLE in_handle = (HANDLE)_get_osfhandle(_fileno(input));
  if (in_handle == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION in_info;
  if (!GetFileInformationByHandle(in_handle, &in_info)) return false;
  HANDLE out_handle = CreateFileA(output_path, GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (out_handle == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION out_info;
  bool ok = GetFileInformationByHandle(out_handle, &out_info) &&
            out_info.dwVolumeSerialNumber == in_info.dwVolumeSerialNumber &&
            out_info.nFileIndexHigh == in_info.nFileIndexHigh &&
            out_info.nFileIndexLow == in_info.nFileIndexLow;
  CloseHandle(out_handle);
  return ok;
#else
  (void)input;
  struct stat in_stat;
  struct stat out_stat;
  return stat(output_path, &out_stat) == 0 && stat(input_path, &in_stat) == 0 &&
         in_stat.st_ino != 0 && in_stat.st_ino == out_stat.st_ino &&
         in_stat.st_dev == out_stat.st_dev;
#endif
}

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: synsat_lrup_binary INPUT_ASCII_LRUP OUTPUT_BINARY_LRUP\n");
    return 2;
  }
  if (strcmp(argv[1], argv[2]) == 0) {
    fprintf(stderr, "input and output paths must differ\n");
    return 2;
  }
  FILE* input = cfcert_fopen(argv[1], "rb");
  if (input == NULL) {
    fprintf(stderr, "error: cannot open ASCII LRUP input\n");
    return 1;
  }
  /* Compare file identities, not strings: a symlink, hardlink or case
   * variant of the input must not be truncated before it is read. */
  if (cf_same_file(argv[2], input, argv[1])) {
    fprintf(stderr, "input and output paths must differ\n");
    fclose(input);
    return 2;
  }
  FILE* output = cfcert_fopen(argv[2], "wb");
  if (output == NULL) {
    fprintf(stderr, "error: cannot open binary LRUP output\n");
    fclose(input);
    return 1;
  }
  char err[512];
  err[0] = '\0';
  bool ok = cf_convert_lrup_to_binary(input, output, err, sizeof(err));
  int close_rc = fclose(output);
  fclose(input);
  if (!ok) {
    fprintf(stderr, "error: %s\n", err[0] != '\0' ? err : "failed converting LRUP input");
    return 1;
  }
  if (close_rc != 0) {
    fprintf(stderr, "error: failed closing binary LRUP output\n");
    return 1;
  }
  return 0;
}
