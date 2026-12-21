#!/bin/bash
# ---------------------------------------------------------------------------
# Provenance (added when vendoring into synsat, 2026-12-12):
#   Copied from the local kissat-lane scratch tree
#   %LOCALAPPDATA%\Temp\opencode\kissatlane\cross6.sh
#   (original: 4375 bytes, sha256 0c7fd02016982f08224bf62cefea9458b99d6278cac4bdd3180b8b80ccc0232b).
#   That lane's report.md (section 1b) identifies cross6.sh as the final,
#   reproducible MinGW cross-build recipe for Kissat rel-4.0.4
#   (commit 8af8e56f174b778aef3aa45af9f739b2a5f492c2, WSL clone /root/kissat):
#   CC=x86_64-w64-mingw32-gcc ./configure --static, make -j3 kissat, with
#   x86_64-w64-mingw32-ar shimmed as `ar` on PATH. The embedded python3 block
#   below is the small __MINGW32__ patch set (src/handle.c, src/application.c,
#   src/resources.c, src/watch.h, src/clause.h, src/file.c); it is preserved
#   verbatim -- only this provenance header was added.
#   Hardcoded lane paths in the script (/root/kissat as the source clone,
#   /tmp/kx<SUFFIX> scratch copies, and the /mnt/c/.../kissatlane output
#   copy at the end) are originals: adjust them for a fresh reuse.
#   See third_party/README.md ("Kissat build recipe").
# ---------------------------------------------------------------------------
# $1 = suffix, rest = configure opts
SUF=$1; shift
mkdir -p /tmp/mgwshim
ln -sf /usr/bin/x86_64-w64-mingw32-ar /tmp/mgwshim/ar
export PATH=/tmp/mgwshim:$PATH
SRC=/tmp/kx$SUF
rm -rf $SRC; mkdir -p $SRC
cp -r /root/kissat/src /root/kissat/scripts $SRC/
cp /root/kissat/configure /root/kissat/makefile.in /root/kissat/VERSION /root/kissat/LICENSE $SRC/
chmod +x $SRC/configure
python3 - "$SRC" <<'PY'
import pathlib,sys
base=pathlib.Path(sys.argv[1])
def patch(path, pairs):
    p = base/path; s = p.read_text()
    for old,new in pairs:
        assert old in s, (path, old[:60])
        s = s.replace(old,new,1)
    p.write_text(s)
patch("src/watch.h", [
 ("  bool binary : 1;\n", "  unsigned binary : 1;\n"),
])
# watch.h has two bool binary fields (binary_tagged_literal + binary_tagged_reference): replace both
p = base/"src/watch.h"; s = p.read_text(); s = s.replace("  bool binary : 1;\n", "  unsigned binary : 1;\n"); p.write_text(s)
f = base/"src/file.c"; s = f.read_text()
s = s.replace('fopen (path, "r")', 'fopen (path, "rb")')
s = s.replace('fopen (path, "w")', 'fopen (path, "wb")')
s = s.replace('open_pipe (fmt, path, "r")', 'open_pipe (fmt, path, "rb")')
s = s.replace('open_pipe (fmt, path, "w")', 'open_pipe (fmt, path, "wb")')
f.write_text(s)
patch("src/clause.h", [
 ("  bool garbage : 1;\n", "  unsigned garbage : 1;\n"),
 ("  bool quotient : 1;\n", "  unsigned quotient : 1;\n"),
 ("  bool reason : 1;\n", "  unsigned reason : 1;\n"),
 ("  bool redundant : 1;\n", "  unsigned redundant : 1;\n"),
 ("  bool shrunken : 1;\n", "  unsigned shrunken : 1;\n"),
 ("  bool subsume : 1;\n", "  unsigned subsume : 1;\n"),
 ("  bool swept : 1;\n", "  unsigned swept : 1;\n"),
 ("  bool vivify : 1;\n", "  unsigned vivify : 1;\n"),
])
patch("src/handle.c", [
 ("  assert (sig == SIGALRM);\n", "#ifndef __MINGW32__\n  assert (sig == SIGALRM);\n#endif\n"),
 ("  SIGALRM_handler = signal (SIGALRM, catch_alarm);\n", "#ifndef __MINGW32__\n  SIGALRM_handler = signal (SIGALRM, catch_alarm);\n#endif\n"),
 ("  (void) signal (SIGALRM, SIGALRM_handler);\n", "#ifndef __MINGW32__\n  (void) signal (SIGALRM, SIGALRM_handler);\n#endif\n"),
])
a = base/"src/application.c"; t = a.read_text()
anchor = "#include <unistd.h>\n"; assert anchor in t
t = t.replace(anchor, anchor + "#ifdef __MINGW32__\nstatic unsigned int alarm (unsigned int seconds) { (void) seconds; return 0; }\n#endif\n", 1)
a.write_text(t)

p = base/"src/resources.c"; lines = p.read_text().splitlines(True)
# 1) guard sys/resource.h include
out=[]
for line in lines:
    if line.strip() == "#include <sys/resource.h>":
        out.append("#ifndef __MINGW32__\n"); out.append(line); out.append("#endif\n"); continue
    out.append(line)
    if line.startswith("double kissat_process_time (void) {"):
        out.append("#ifdef __MINGW32__\n  return 0;\n#else\n")
    elif line.startswith("uint64_t kissat_maximum_resident_set_size (void) {"):
        out.append("#ifdef __MINGW32__\n  return 0;\n#else\n")
    elif line.strip() == "return res;" or "return ((uint64_t) u.ru_maxrss) << 10;" in line:
        out.append("#endif\n")
lines = out
# 2) rebuild the __APPLE__/__else current_resident block with a mingw stub branch
start = next(i for i,l in enumerate(lines) if l.startswith("#ifdef __APPLE__"))
endf = next(i for i,l in enumerate(lines) if l.startswith("void kissat_print_resources"))
close = endf-1
while lines[close].strip() == "":
    close -= 1
assert lines[close].strip() == "#endif", lines[close]
else_i = next(i for i in range(start,close) if lines[i].strip() == "#else")
apple_body = lines[start+1:else_i]
proc_body = lines[else_i+1:close]
new_block = (["#ifdef __MINGW32__\n",
              "uint64_t kissat_current_resident_set_size (void) { return 0; }\n",
              "#elif defined(__APPLE__)\n"] + apple_body +
             ["#else\n"] + proc_body + ["#endif\n"])
lines = lines[:start] + new_block + lines[close+1:]
p.write_text("".join(lines))
print("patched", base)
PY
cd $SRC
CC=x86_64-w64-mingw32-gcc ./configure --static "$@" 2>&1 | grep -E 'compiler|linker|error' | head
cd build
nice -n 8 make -j3 kissat > $SRC-make.log 2>&1
echo "MAKE_EXIT=$? ($SUF opts: $@)"
grep -E 'error:' $SRC-make.log | head -n 10
ls -l kissat.exe 2>&1 | tail -1
cp kissat.exe /mnt/c/Users/Carson/AppData/Local/Temp/opencode/kissatlane/kissat$SUF.exe 2>/dev/null && echo "copied kissat$SUF.exe"
