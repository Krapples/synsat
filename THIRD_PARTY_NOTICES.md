# Third-party notices

synsat is MIT-licensed (see `LICENSE`). When built/packaged with the optional
beside-exe helpers below, those helpers are MIT-licensed too; their license
texts are reproduced here as required. Helper binaries are NOT part of the
synsat source tree and are never committed to this repository (`*.exe` is
gitignored). Verbatim license texts are also vendored under
`third_party/licenses/` (see `third_party/README.md` for provenance); this
file is copied beside the C solver executable (`synsat`) at build
time whenever a helper is packaged (helper packaging lives in
`cfull/CMakeLists.txt`, beside `synsat`), so a packaged bundle
carries these notices with it.

## Vendored Kissat (in-tree)

When built with `SYNSAT_KISSAT_VENDORED=ON`, Kissat `rel-4.0.4` is
built from the vendored sources under `third_party/kissat/` (MIT;
see `third_party/kissat/LICENSE`, byte-exact with
`third_party/licenses/kissat/LICENSE`). This is a separate path from
the external-helper binary packaged beside `synsat` and described
below; the vendored build is opt-in only.

## lrat_isa (verified LRUP checker)

The opt-in `SYNSAT_BUILD_LRAT_ISA=ON` build compiles the checked-in
LLVM export under `cfcert/lrat_isa/`; its license text is in
`cfcert/lrat_isa/LICENSE`.

## satsuma 1.4 (with dejavu 2.1 and tsl robin headers)

Project: https://github.com/markusa4/satsuma (tag `v1.4`, commit
`d47721e53252c63a96a7db10383c4d55e296a03d`)
Embedded dependency: dejavu 2.1, https://github.com/markusa4/dejavu
(tag `v2.1`, commit `89365be6a1c080f5795a4d8e7bfd5b8133cdaaef`)
Embedded headers: tsl `robin_map`/`robin_set` (and
`robin_hash`/`robin_growth_policy`), vendored in satsuma `src/tsl/`
satsuma `proof.h`: Markus Anders and Wietze Koops, under the satsuma
MIT License below.

The shipped satsuma binary self-reports
`satsuma_version=1.4, dejavu_version=2.1`; it embeds no upstream commit
hash, so exact tag correspondence is consistent but not provable from the
binary alone (see `third_party/README.md`).

### satsuma license

```text
MIT License

Copyright (c) 2026 Markus Anders

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### dejavu license (embedded in satsuma)

```text
MIT License

Copyright (c) 2025 Markus Anders

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### tsl robin headers license (embedded in satsuma)

```text
MIT License

Copyright (c) 2017 Thibaut Goetghebuer-Planchon <tessil@gmx.com>

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Kissat 4.0.4 (local MinGW cross-build)

Project: https://github.com/arminbiere/kissat (tag `rel-4.0.4`, commit
`8af8e56f174b778aef3aa45af9f739b2a5f492c2`)
Locally cross-built with `x86_64-w64-mingw32-gcc` (`-O3 -DNDEBUG`) from
`rel-4.0.4` with a small `__MINGW32__` patch set (see
`third_party/kissat-4.0.4-mingw.patchset/cross6.sh` and
`third_party/README.md`). It is a locally patched build, not pristine
upstream. License: MIT. The upstream `LICENSE` file has no separate
"MIT License" title line; it is reproduced as vendored:

```text
Copyright (c) 2021-2025 Armin Biere, University of Freiburg, Germany
Copyright (c) 2025-2025 Mathias Fleury, University of Freiburg, Germany
Copyright (c) 2025-2025 Florian Pollitt, University of Freiburg, Germany
Copyright (c) 2019-2021 Armin Biere, Johannes Kepler University Linz, Austria

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
