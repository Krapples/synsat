# Python bindings (ctypes, parity-first)

`synsat.py` mirrors `bindings/synsat_c_api.h` 1:1 via ctypes (all 28
required C functions including `synsat_version` / `synsat_stats_size`,
plus the 2 optional sized-stats symbols, and the `uint64_t`
`SynsatStats` / `SynsatCoreStats` / `SynsatDiagStats` structs). There is no
nanobind/C-extension build: load the shared library built from the same
`synsat_c_api.cpp` source.

## Build the shared library

```sh
cmake -S . -B build -DSYNSAT_BUILD_SHARED_C_API=ON
cmake --build build --target synsat_c_api_shared
```

There is no `synsat` target in a default build: the default
`synsat.exe` is the C solver, and the C++ solver target exists only
with `-DSYNSAT_CPP_SOLVER=ON` (output `synsat_cpp`).

On Windows this produces `synsat_c_api_shared.dll`; on Linux
`libsynsat_c_api_shared.so`; on macOS `libsynsat_c_api_shared.dylib`.
`SYNSAT_BUILD_SHARED_C_API` defaults OFF, so default builds are unchanged.

## Use

```python
import synsat

verdict, model = synsat.solve_file("formula.cnf")   # (10, [+1, -2, ...]) on SAT
verdict, model = synsat.solve_cnf_bytes("p cnf 1 1\n1 0\n")
with synsat.Solver() as s:          # library via $SYNSAT_LIB, lib_path=, or auto-discovery
    s.load_dimacs_string("p cnf 2 1\n1 2 0\n")
    print(s.solve([-1]))            # SYNSAT_SAT (10); assumptions are per-call
    print(s.solve([-1, -2]), s.copy_core())  # UNSAT (20); core [-1, -2]
    print(s.copy_model(), s.clause_count(), s.get_stats().conflicts)
with synsat.Solver() as s:          # LRUP proof (choose DRUP or LRUP, before clauses)
    s.enable_lrup()
    s.add_clause([1]); s.add_clause([-1])
    print(s.solve(), s.copy_lrup_proof()[:40])  # UNSAT + text LRUP refutation
```

Library resolution: explicit `lib_path=` > `$SYNSAT_LIB` > well-known
names beside `synsat.py` or under repo `build[/Release]`. The CWD is
never searched, so a planted library there is not loaded implicitly.

Sized stats (optional symbols; older libraries still load):
`s.get_core_stats()` / `s.get_diag_stats()` / `s.stats_dicts()` return
header+field structs/dicts; `s.get_stats()` / `s.stats_dict()` remain
the frozen legacy 114-field path and the fallback on old libraries.

WARNING -- empty clauses differ by entry point: `add_clause([])` is a
clean no-op returning 0 (handle stays usable), while an empty clause in
DIMACS input loaded via `load_dimacs*` makes the solver UNSAT.

## IPASIR shim

`IpasirSolver` + module-level `ipasir_init/add/assume/solve/val/status`
wrap the C API's incremental `add_clause` / per-call assumptions /
`copy_model` / `copy_core`. `ipasir_status(solver, lit)` (canonical
IPASIR spelling: `ipasir_failed`) returns 1 iff the exact signed literal
was in the failed-assumption core of the last UNSAT solve, else 0.
Gaps with no C API equivalent (they raise `NotImplementedError`):
`ipasir_set_learn` and `ipasir_set_terminate` (no callbacks). An empty
IPASIR clause raises `ValueError`, because `synsat_add_clause([])` is a
documented no-op (unlike a DIMACS empty clause, which is UNSAT).

## Parity test

```sh
python bindings/python/test_parity.py --lib <shared-lib> --cli <synsat_cpp-exe>
# or, with SYNSAT_BUILD_SHARED_C_API=ON, SYNSAT_CPP_SOLVER=ON and Python
# found at configure time (the ctest registration is gated on the C++
# solver and passes its executable as --cli):
ctest --test-dir build -R test_python_parity --output-on-failure
```

For the library-vs-CLI parity run, point `--cli` at the C++ solver
(`synsat_cpp.exe` from a `-DSYNSAT_CPP_SOLVER=ON` build), not at the
default C `synsat.exe`.
