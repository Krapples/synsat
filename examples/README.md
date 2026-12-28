# Examples

Tiny runnable CNFs for smoke-testing an installed solver:
`tiny_sat.cnf` (SAT, exit 10) and `tiny_unsat.cnf` (UNSAT, exit 20);
these are the instances used in the README quickstart. The end-to-end
synthesis replay bundle (PARITY4: bounds, witness, proofs, tamper
controls) lives in [`synthesis_bundle/`](synthesis_bundle/).

Opt-in C-API example programs (default OFF; configure with
`-DSYNSAT_BUILD_EXAMPLES=ON`): `basic_solve.c` (PHP(4,3) loaded from
DIMACS text, solved, model-checked) and `incremental.c` (assumptions
plus clause addition between solves on one handle). Both are pure
`<synsat/synsat_c_api.h>` consumers linked against `synsat_c_api`
(targets `synsat_example_basic` / `synsat_example_incremental`; with
`BUILD_TESTING` they run as `synsat_example_basic_run` /
`synsat_example_incremental_run`). The former native C++ example
(`cpp_solver.cpp`) was deleted with the C++ tree; its replacement
shape is `basic_solve.c` here plus `cf_solver.c` in the consumer
test. The always-on tested runnable consumer shape is
[`tests/consumer/`](../tests/consumer/) (`cf_solver` against
`synsat::cfull_lib` and `c_api` against `synsat::synsat_c_api`);
against an installed package use `<synsat/cf_solver.h>` /
`<synsat/synsat_c_api.h>` as documented in
[`docs/LIBRARY_API.md`](../docs/LIBRARY_API.md).
