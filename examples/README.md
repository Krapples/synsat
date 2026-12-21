# Examples

Tiny runnable CNFs for smoke-testing an installed solver:
`tiny_sat.cnf` (SAT, exit 10) and `tiny_unsat.cnf` (UNSAT, exit 20);
these are the instances used in the README quickstart. The end-to-end
synthesis replay bundle (PARITY4: bounds, witness, proofs, tamper
controls) lives in [`synthesis_bundle/`](synthesis_bundle/).

Configure with `-DSYNSAT_BUILD_EXAMPLES=ON` (default OFF), then build Release.
`cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSYNSAT_BUILD_EXAMPLES=ON`
`cmake --build build`
Run `./build/synsat_example_basic`, `./build/synsat_example_incremental`, and `./build/synsat_example_cpp_solver` (native C++ `synsat::Solver`; append `.exe` on Windows). With testing enabled the three examples also run as ctest tests (`*_run`). Against an installed package use `<synsat/synsat.hpp>` / `<synsat/synsat_c_api.h>` with `synsat::synsat_core`; see `docs/LIBRARY_API.md` and `tests/consumer/`.
