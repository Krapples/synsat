# Examples

Tiny runnable CNFs for smoke-testing an installed solver:
`tiny_sat.cnf` (SAT, exit 10) and `tiny_unsat.cnf` (UNSAT, exit 20);
these are the instances used in the README quickstart. The end-to-end
synthesis replay bundle (PARITY4: bounds, witness, proofs, tamper
controls) lives in [`synthesis_bundle/`](synthesis_bundle/).

There are no built example programs in the C-only tree: the former
C++ example sources were deleted with the C++ tree (the
`-DSYNSAT_BUILD_EXAMPLES=ON` option no longer exists and is ignored
if passed). The tested runnable consumer shape is
[`tests/consumer/`](../tests/consumer/) (`cf_solver` against
`synsat::cfull_lib` and `c_api` against `synsat::synsat_c_api`);
against an installed package use `<synsat/cf_solver.h>` /
`<synsat/synsat_c_api.h>` as documented in
[`docs/LIBRARY_API.md`](../docs/LIBRARY_API.md).
