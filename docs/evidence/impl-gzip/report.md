# gzip hardening — implementation report

Scratch: `%LOCALAPPDATA%\Temp\opencode\impl-gzip\src` (clone of
`C:\Users\Carson\Downloads\synsat`, HEAD `5461470`), **uncommitted**.
Real repo untouched (verified clean, still at `5461470` after the work).
Patch: `%LOCALAPPDATA%\Temp\opencode\impl-gzip\gzip.patch`
(`git diff` after `git add -N tests/test_decompress.cpp`, 33,690 bytes);
`git apply --check` against a pristine HEAD clone: **exit 0**. Bonus check:
the patch was also applied to that pristine clone, built, and
`test_decompress` passed there standalone.

Files changed: `cdcl/decompress.hpp`, `cdcl/decompress.cpp`,
`CMakeLists.txt` (registers the new test), new `tests/test_decompress.cpp`.

## 1. Cumulative decompressed-size cap

- **Value:** `synsat::kDefaultMaxDecompressedBytes = 1 << 31` (2 GiB
  = 2,147,483,648 bytes), a named `inline constexpr` in `decompress.hpp`
  with rationale comment. Rationale (per security seat F, citing seat A's
  verification): the largest frozen30 instance decompresses to ~130 MB,
  so 2 GiB is ~16× headroom for legitimate inputs while bounding
  temp-file disk fill and inflater CPU from a crafted stream. F's
  condition — an override, lest a too-small fixed cap become a
  correctness bug for larger research CNFs — is implemented as the
  environment variable `SYNSAT_MAX_DECOMPRESSED_BYTES`
  (`synsat::kMaxDecompressedBytesEnvVar`):
  - read fresh on **every** decompression (`resolve_decompressed_limit`
    in `decompress_gzip`), never cached;
  - unset/empty ⇒ 2 GiB default;
  - set ⇒ must be a positive decimal integer, digits only (signs,
    spaces, trailing junk, zero, and overflow all reject). Invalid
    values **fail closed** with a diagnostic naming the variable;
  - it is trusted operator input, never file-controlled; a user who
    sets it huge has opted out of the bound deliberately, per F.
  - the same per-open read is what makes the cap testable at small
    sizes without producing/burning 2 GiB in CI.
- **Cumulative logic (the bypass F flagged):** `MemberWriter` now holds
  `cumulative_total_` next to the per-member `total_`. `reset_member()`
  resets CRC/window/per-member total but **deliberately not**
  `cumulative_total_`. The check lives in `push_byte` — the single
  choke point every output byte passes through (literals,
  back-reference copies via `copy_from_distance`, and stored-block
  bytes) — and fires **before** the byte is recorded or flushed:
  `cumulative_total_ >= limit` ⇒ clean error
  (`gzip decompressed size exceeds limit of N bytes (cumulative across
  all gzip members; …)`), existing `bool + error` API, and the existing
  failure cleanup in `decompress_to_temporary` deletes the partial
  temp. Exactly `limit` bytes is allowed; `limit + 1` rejects. The
  counter cannot wrap: the check precedes the increment, so it stalls
  at `limit` (even for `limit == UINT64_MAX`). Per-member trailer
  CRC32/ISIZE checks are unchanged and still run for members that
  complete under the cap.
- **Semantics change:** none beyond failing. Plain input, `.xz`
  rejection, corrupt/truncated handling, and successful gzip output
  are byte-identical to before.

## 2. Exclusive-create temp files (TOCTOU fix)

`create_temporary_output` no longer does `exists()` → `fopen("wb")`.
New helper `fopen_binary_exclusive_create` is the atomic test-and-create
and returns a tri-state (`Created` / `AlreadyExists` / `Failed`); the
existing bounded 100-attempt random-name loop retries on
`AlreadyExists` (and on `Failed`, preserving prior loop behaviour), so
a pre-planted file or symlink at a guessed name is never truncated or
followed — it just costs one attempt.

Platform halves (matching the file's existing `_WIN32` idiom in
`fopen_binary`, which was already wide-path aware):

- **Windows:** `CreateFileW(path, GENERIC_WRITE, share=0, CREATE_NEW,
  FILE_ATTRIBUTE_NORMAL)` — `CREATE_NEW` fails if anything exists at
  the path. The handle is handed to the CRT with `_open_osfhandle`
  (which transfers ownership on success; Microsoft docs:
  "The `_open_osfhandle` call transfers ownership of the Win32 file
  handle to the file descriptor… Don't call `CloseHandle`") followed
  by `_fdopen(fd, "wb")`, closing the fd/handle on the failure paths.
  `_wfopen_s` modes cannot express exclusive-create, per F.
- **POSIX:** `open(path, O_WRONLY|O_CREAT|O_EXCL
  (|O_CLOEXEC when available), 0600)` + `fdopen(fd, "wb")`. The 0600
  also fixes the incidental world-readable (umask-masked 0666) temp
  permissions F noted on POSIX.

Windows note: the per-user temp directory ACL is the platform's
protection there (default security descriptor from the directory);
`share=0` additionally denies other opens while the writer is live.
The temp is still reopened read-only after writing, as before.

## 3. First decompress tests — `tests/test_decompress.cpp`

Registered as `test_decompress` in the existing `foreach(test …)`
CTest block in `CMakeLists.txt` (links `synsat_core` like its
neighbours). Fixtures use **two independent encoders** so a format
misunderstanding shared with the implementation cannot pass silently:

- embedded byte arrays produced by CPython `gzip.compress`
  (compresslevel=6, mtime=0) for the small single/multi-member cases;
- an in-test stored-block (BTYPE=00) gzip builder with its own CRC32
  for exact-size cases (including a 70,000-byte payload spanning
  non-final + final stored blocks).

Coverage:

| Case | Asserts |
|---|---|
| Python single member via `open_cnf_file` | roundtrip bytes, `is_temporary_file`, temp exists while open, removed on reset |
| Python **multi-member** (A+B) via `open_cnf` | output is concatenation of members |
| Stored-block >64 KiB member | roundtrip across stored blocks |
| Plain CNF | passed through, not temporary |
| **Cumulative cap**: 700 B + 700 B members, cap 1024 (each member under, sum over) | rejected, error names limit, handle empty, no temp survives |
| Single member 1025 B at cap 1024 | rejected |
| Exactly 1024 B across two members | accepted, exact content |
| Invalid env overrides (`0`, `-1`, `12x`, ` 12`, `12 `, `+12`, overflow) | fail closed, error names the variable |
| Truncated mid-data; truncated trailer | rejected with "truncated" |
| Bad trailer CRC32 | rejected |
| `.xz` magic | rejected with ".xz … not supported" |
| Exclusive-create smoke | two simultaneous opens ⇒ distinct temp paths, neither clobbers the other, prefix/suffix shape, reset removes only its own temp |

The exclusive-create *race* cannot be injected deterministically
through the random names from a black-box test; the smoke proves the
observable create-new properties (distinct, non-clobbering files) and
atomicity itself rests on `CREATE_NEW`/`O_EXCL` in the code path.

## 4. Test evidence (this scratch, VS2026 Community, Ninja Release)

Build: VS-bundled CMake/Ninja under `vcvars64.bat` via `cmd /c`
(recipe kept at `impl-gzip\run-cmd.bat`; the VS Installer directory
must be prepended to `PATH` **before** calling vcvars64, or vcvars
fails on `vswhere.exe` — hit and fixed during this task).

- Full build: clean, no warnings in the touched TUs.
- **Full CTest: 20/20 passed** (19 pre-existing + `test_decompress`),
  13.7 s. `test_decompress` itself: ~0.04 s.
- Patch-standalone: pristine HEAD clone + `git apply gzip.patch`
  (apply `--check` exit 0) + build `test_decompress` ⇒ ok.

End-to-end smokes through the built `synsat.exe` (fixtures in
`impl-gzip\smoke\`, generated with Python `gzip`/`lzma`):

```
tiny.cnf.gz   (python gzip, single member)  → s SATISFIABLE, exit 10
multi.cnf.gz  (python gzip, 2 members)      → s SATISFIABLE, exit 10
trunc.cnf.gz                                → "truncated gzip input: …", exit 2
tiny.cnf.xz   (python lzma)                 → "error: .xz input not supported …", exit 2
SYNSAT_MAX_DECOMPRESSED_BYTES=4 multi.cnf.gz
  → "gzip decompressed size exceeds limit of 4 bytes (cumulative across
    all gzip members; see SYNSAT_MAX_DECOMPRESSED_BYTES)", exit 2
  (and SAT again with the variable unset)
```

## 5. Residual risks / notes for the reviewer

- **POSIX branch compiled only by inspection here** (this host is
  Windows/MSVC). It is the idiomatic `open(O_CREAT|O_EXCL, 0600)` +
  `fdopen`; upstream Linux CI should be the first compile. Same for
  the test's `setenv`/`unsetenv` branch.
- **Env-read idiom:** production reads via `_dupenv_s`/`getenv`,
  matching `cdcl/main.cpp`/`synsat.cpp`. Consequence: a host program
  that mutates the override mid-process must use the CRT setters
  (`_putenv_s`/`setenv`) — Win32-only `SetEnvironmentVariable` after
  CRT startup is invisible to `_dupenv_s` (found the hard way: the
  first test version used it and the cap test failed). This only ever
  errs toward the restrictive default.
- **Cap is a disk/CPU bound, not a tight one:** a stream may still
  legitimately fill up to 2 GiB of temp (and the byte-at-a-time
  inflater will spend proportional CPU) before rejection; that is
  the accepted 2 GiB trade-off, and raising the cap via env widens it
  by operator choice.
- Temp-file *reading* phase still reopens the temp with plain
  `fopen("rb")` (unchanged); exclusive-create governs creation, which
  is the TOCTOU F priced. Same-user attackers are out of scope per
  F's threat model; the random 64-bit name + exclusive create removes
  the cross-user plant-and-truncate path.
- `_open_osfhandle` failure path closes the handle explicitly
  (ownership transfers only on success, per the Microsoft doc); the
  `_fdopen`-failure path closes via `_close(fd)`. Both are
  near-unreachable (fd/handle exhaustion) but leak-free either way.
- No `.xz` decoding added (different path, still cleanly rejected);
  no API signature changes; no existing test touched.
