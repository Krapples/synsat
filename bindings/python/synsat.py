"""Parity-first ctypes bindings for the SynSAT C API.

This module mirrors ``bindings/synsat_c_api.h`` 1:1: every C function has a
wrapper of the same name (``synsat_create`` -> :class:`Solver`, plus raw
module-level helpers), and :class:`SynsatStats` mirrors the C struct
field-for-field in declaration order.

Library loading, in priority order:

1. Explicit ``lib_path`` argument to :func:`load_library` / :class:`Solver`.
2. ``SYNSAT_LIB`` environment variable.
3. Well-known shared-library names next to this module or in ``build/`` /
   ``build/Release/`` / ``build/Debug/`` under the repo root
   (the layout produced by ``-DSYNSAT_BUILD_SHARED_C_API=ON``).

The current working directory is deliberately NOT searched: a planted
``synsat_c_api_shared.dll`` in the CWD must never be loaded implicitly.
Pass ``lib_path`` or set ``SYNSAT_LIB`` to load a library from elsewhere.

The shared library is built with::

    cmake -S . -B build -DSYNSAT_BUILD_SHARED_C_API=ON
    cmake --build build --target synsat_c_api_shared synsat

Threading follows the C contract: use a handle from one thread at a time,
except that ``synsat_interrupt`` / ``synsat_clear_interrupt`` may run
concurrently with ``synsat_solve``. ``synsat_destroy`` must not race with
any other call on the same handle (:meth:`Solver.close` is not thread-safe
against concurrent use).

Proofs and cores: after an UNSAT solve under assumptions,
:meth:`Solver.copy_core` returns the failed-assumption core (the subset
of the last assumptions responsible for the verdict, empty otherwise).
``synsat_copy_proof`` returns DRUP text (non-empty only when DRUP
recording was enabled via ``set_proof_enabled`` / CLI ``--proof``);
``synsat_copy_lrup_proof`` returns text LRUP (non-empty only when
:meth:`Solver.enable_lrup` was called before adding clauses and the
last solve was UNSAT with a complete refutation; choose DRUP or LRUP,
never both).

Sized stats: the legacy 114-field :class:`SynsatStats` /
:meth:`Solver.get_stats` path is frozen. Libraries with the sized API
also expose :meth:`Solver.get_core_stats` / :meth:`Solver.get_diag_stats`
(and :meth:`Solver.stats_dicts`); the two sized symbols are optional at
load time, so an older library still loads and only explicit sized
requests raise.

WARNING -- empty clauses differ by entry point (here and in the C API):
``add_clause([])`` is a clean no-op returning 0 (handle stays usable),
while an empty clause in DIMACS input via ``load_dimacs`` /
``load_dimacs_string`` makes the solver UNSAT.
"""

from __future__ import annotations

import ctypes
import os
import sys
from collections.abc import Iterable
from pathlib import Path

__all__ = [
    "SYNSAT_UNKNOWN",
    "SYNSAT_SAT",
    "SYNSAT_UNSAT",
    "SYNSAT_STATS_FIELD_COUNT",
    "SYNSAT_STATS_KIND_CORE",
    "SYNSAT_STATS_KIND_DIAG",
    "SYNSAT_CORE_STATS_SCHEMA_VERSION",
    "SYNSAT_DIAG_STATS_SCHEMA_VERSION",
    "SYNSAT_CORE_STATS_FIELD_COUNT",
    "SYNSAT_DIAG_STATS_FIELD_COUNT",
    "SYNSAT_REDUCE_LBD",
    "SYNSAT_REDUCE_SIZE",
    "SYNSAT_REDUCE_SCOPE",
    "SYNSAT_REDUCE_TIERED_LBD",
    "SYNSAT_REDUCE_CADICAL",
    "SYNSAT_REDUCE_KISSAT",
    "SynsatStats",
    "SynsatCoreStats",
    "SynsatDiagStats",
    "STATS_FIELDS",
    "CORE_STATS_FIELDS",
    "DIAG_STATS_FIELDS",
    "STATS_HEADER_FIELDS",
    "load_library",
    "synsat_version",
    "synsat_stats_size",
    "synsat_stats_schema_version",
    "Solver",
    "solve_cnf_bytes",
    "solve_file",
    "solve_clauses",
    "IpasirSolver",
    "ipasir_init",
    "ipasir_release",
    "ipasir_add",
    "ipasir_assume",
    "ipasir_solve",
    "ipasir_val",
    "ipasir_status",
    "ipasir_failed",
    "ipasir_set_learn",
    "ipasir_set_terminate",
]

# --- Constants mirrored from synsat_c_api.h ---------------------------------

SYNSAT_UNKNOWN = 0
SYNSAT_SAT = 10
SYNSAT_UNSAT = 20

SYNSAT_REDUCE_LBD = 0
SYNSAT_REDUCE_SIZE = 1
SYNSAT_REDUCE_SCOPE = 2
SYNSAT_REDUCE_TIERED_LBD = 3
SYNSAT_REDUCE_CADICAL = 4
SYNSAT_REDUCE_KISSAT = 5

SYNSAT_STATS_FIELD_COUNT = 114

# Sized stats schemas (synsat_get_stats_sized). The legacy 114-field
# SynsatStats above is frozen; sized symbols are OPTIONAL at load time
# (see _configure) so this module still works against an older library.
SYNSAT_STATS_KIND_CORE = 1
SYNSAT_STATS_KIND_DIAG = 2
SYNSAT_CORE_STATS_SCHEMA_VERSION = 1
SYNSAT_DIAG_STATS_SCHEMA_VERSION = 1
SYNSAT_CORE_STATS_FIELD_COUNT = 18
SYNSAT_DIAG_STATS_FIELD_COUNT = 101

# SynsatStats field names, in C declaration order (synsat_c_api.h). This
# tuple is the single source for the ctypes struct below; the header's
# SYNSAT_STATS_FIELD_COUNT and the C++ static_asserts pin the C side to 114.
STATS_FIELDS = (
    "conflicts",
    "decisions",
    "propagations",
    "restarts",
    "reused_levels",
    "learned",
    "deleted",
    "reason_uses",
    "watcher_blocker_hits",
    "watcher_visits",
    "watcher_clause_fetches",
    "watcher_stale_entries",
    "watcher_relocations",
    "binary_visits",
    "binary_propagations",
    "binary_conflicts",
    "learned_literals_before_minimization",
    "learned_literals_removed",
    "dwarf_scans",
    "learned_literals_shrunk",
    "garbage_collections",
    "clauses_relocated",
    "watcher_clause_remaps",
    "binary_clause_remaps",
    "native_cardinality_propagations",
    "native_cardinality_conflicts",
    "long_clause_literal_scans",
    "learned_lbd_updates",
    "subsumed_clauses",
    "exported_clauses",
    "imported_clauses",
    "binary_clauses_simplified",
    "inprocess_rounds",
    "inprocess_propagations",
    "root_simplified_clauses",
    "probes",
    "failed_literals",
    "vivify_checks",
    "vivified_clauses",
    "vivified_literals",
    "inprocess_subsumed",
    "strengthened_clauses",
    "eliminated_variables",
    "resolvents",
    "gates",
    "substituted_variables",
    "subsume_steps",
    "eliminate_steps",
    "gate_detection_steps",
    "root_simplify_calls",
    "root_simplify_scans",
    "root_simplify_literals",
    "slice_scan_steps",
    "search_ns",
    "proof_record_ns",
    "mode_switches",
    "stable_conflicts",
    "rephases",
    "cold_restarts",
    "stall_triggers",
    "focused_vmtf_conflicts",
    "walk_flips",
    "walk_improved",
    "focused_mode_ns",
    "stable_mode_ns",
    "focused_mode_conflicts",
    "stable_mode_conflicts",
    "focused_mode_propagations",
    "stable_mode_propagations",
    "sc_decisions",
    "mc_decisions",
    "clean_decisions",
    "sc_learned",
    "mc_learned",
    "sc_learned_lbd_sum",
    "mc_learned_lbd_sum",
    # SD0/GE segment (appended last; 3 names per line to keep the mirror compact).
    "sd0_learned_n_struct", "sd0_learned_n_sim", "sd0_learned_n_other",
    "sd0_lbd_sum_struct", "sd0_lbd_sum_sim", "sd0_lbd_sum_other",
    "sd0_lbd_le6_n_struct", "sd0_lbd_le6_n_sim", "sd0_lbd_le6_n_other",
    "sd0_size_sum_struct", "sd0_size_sum_sim", "sd0_size_sum_other",
    "sd0_trail_n_struct", "sd0_trail_n_sim", "sd0_trail_n_other",
    "sd0_conf_n_struct", "sd0_conf_n_sim", "sd0_conf_n_other",
    "sd0_btlevel_sum_struct", "sd0_btlevel_sum_sim", "sd0_btlevel_sum_other",
    "sd0_margin_n", "sd0_margin_hist0", "sd0_margin_hist1",
    "sd0_margin_hist2", "sd0_margin_hist3", "sd0_margin_hist4",
    "sd0_anomaly_learned_mismatch", "sd0_anomaly_margin_zero", "sd0_census_enabled",
    "ge_rows_touched", "ge_row_entries_scanned", "ge_wordops",
    "ge_det_visits_prim", "ge_det_visits_win", "ge_abstain_cap_visits_prim",
    "ge_abstain_cap_visits_win", "ge_abstain_matrix_cap",
)

assert len(STATS_FIELDS) == SYNSAT_STATS_FIELD_COUNT

# Sized-schema header words (every sized struct starts with these four).
STATS_HEADER_FIELDS = ("schema_version", "struct_size", "field_count", "reserved0")

# CORE schema fields (18, frozen at 1.x), in legacy order.
CORE_STATS_FIELDS = (
    "conflicts",
    "decisions",
    "propagations",
    "restarts",
    "reused_levels",
    "learned",
    "deleted",
    "reason_uses",
    "binary_propagations",
    "binary_conflicts",
    "garbage_collections",
    "search_ns",
    "proof_record_ns",
    "mode_switches",
    "stable_conflicts",
    "rephases",
    "focused_mode_ns",
    "stable_mode_ns",
)

# DIAG schema fields (58 DIAG + 38 SCRATCH + 5 diag-only phase timers),
# in legacy order, timers appended last.
DIAG_STATS_FIELDS = (
    "watcher_blocker_hits",
    "watcher_visits",
    "watcher_clause_fetches",
    "watcher_stale_entries",
    "watcher_relocations",
    "binary_visits",
    "learned_literals_before_minimization",
    "learned_literals_removed",
    "dwarf_scans",
    "learned_literals_shrunk",
    "clauses_relocated",
    "watcher_clause_remaps",
    "binary_clause_remaps",
    "native_cardinality_propagations",
    "native_cardinality_conflicts",
    "long_clause_literal_scans",
    "learned_lbd_updates",
    "subsumed_clauses",
    "exported_clauses",
    "imported_clauses",
    "binary_clauses_simplified",
    "inprocess_rounds",
    "inprocess_propagations",
    "root_simplified_clauses",
    "probes",
    "failed_literals",
    "vivify_checks",
    "vivified_clauses",
    "vivified_literals",
    "inprocess_subsumed",
    "strengthened_clauses",
    "eliminated_variables",
    "resolvents",
    "gates",
    "substituted_variables",
    "subsume_steps",
    "eliminate_steps",
    "gate_detection_steps",
    "root_simplify_calls",
    "root_simplify_scans",
    "root_simplify_literals",
    "slice_scan_steps",
    "cold_restarts",
    "stall_triggers",
    "focused_vmtf_conflicts",
    "walk_flips",
    "walk_improved",
    "focused_mode_conflicts",
    "stable_mode_conflicts",
    "focused_mode_propagations",
    "stable_mode_propagations",
    "sc_decisions",
    "mc_decisions",
    "clean_decisions",
    "sc_learned",
    "mc_learned",
    "sc_learned_lbd_sum",
    "mc_learned_lbd_sum",
    "sd0_learned_n_struct",
    "sd0_learned_n_sim",
    "sd0_learned_n_other",
    "sd0_lbd_sum_struct",
    "sd0_lbd_sum_sim",
    "sd0_lbd_sum_other",
    "sd0_lbd_le6_n_struct",
    "sd0_lbd_le6_n_sim",
    "sd0_lbd_le6_n_other",
    "sd0_size_sum_struct",
    "sd0_size_sum_sim",
    "sd0_size_sum_other",
    "sd0_trail_n_struct",
    "sd0_trail_n_sim",
    "sd0_trail_n_other",
    "sd0_conf_n_struct",
    "sd0_conf_n_sim",
    "sd0_conf_n_other",
    "sd0_btlevel_sum_struct",
    "sd0_btlevel_sum_sim",
    "sd0_btlevel_sum_other",
    "sd0_margin_n",
    "sd0_margin_hist0",
    "sd0_margin_hist1",
    "sd0_margin_hist2",
    "sd0_margin_hist3",
    "sd0_margin_hist4",
    "sd0_anomaly_learned_mismatch",
    "sd0_anomaly_margin_zero",
    "sd0_census_enabled",
    "ge_rows_touched",
    "ge_row_entries_scanned",
    "ge_wordops",
    "ge_det_visits_prim",
    "ge_det_visits_win",
    "ge_abstain_cap_visits_prim",
    "ge_abstain_cap_visits_win",
    "ge_abstain_matrix_cap",
    "propagate_ns",
    "minimize_ns",
    "reduce_database_ns",
    "garbage_collect_ns",
    "phase_timing_enabled",
)

assert len(CORE_STATS_FIELDS) == SYNSAT_CORE_STATS_FIELD_COUNT
assert len(DIAG_STATS_FIELDS) == SYNSAT_DIAG_STATS_FIELD_COUNT
assert not (set(CORE_STATS_FIELDS) & set(DIAG_STATS_FIELDS))
# Legacy STATS_FIELDS is frozen at 114; diag-only phase timers extend it.
_PHASE_TIMER_FIELDS = (
    "propagate_ns", "minimize_ns", "reduce_database_ns",
    "garbage_collect_ns", "phase_timing_enabled",
)
assert set(CORE_STATS_FIELDS) | set(DIAG_STATS_FIELDS) == \
    set(STATS_FIELDS) | set(_PHASE_TIMER_FIELDS)


class SynsatStats(ctypes.Structure):
    """Mirror of C ``SynsatStats``: 114 ``uint64_t`` fields, size 912."""

    _fields_ = [(name, ctypes.c_uint64) for name in STATS_FIELDS]

    def as_dict(self) -> dict[str, int]:
        return {name: getattr(self, name) for name in STATS_FIELDS}


# The C header guarantees sizeof(SynsatStats) == 114 * sizeof(uint64_t);
# the layout is not stable across major versions. There is no C accessor
# for the size, so pin it here (and in test_parity.py via a 0xFF sentinel).
assert ctypes.sizeof(SynsatStats) == SYNSAT_STATS_FIELD_COUNT * 8
assert ctypes.alignment(SynsatStats) == 8


class SynsatCoreStats(ctypes.Structure):
    """Mirror of C ``SynsatCoreStats``: 4-word header + 18 CORE fields.

    ``as_dict()`` includes the header words (``schema_version`` etc.) so
    callers can check the schema actually used before reading fields.
    """

    _fields_ = [(name, ctypes.c_uint64) for name in
                STATS_HEADER_FIELDS + CORE_STATS_FIELDS]

    def as_dict(self) -> dict[str, int]:
        return {name: getattr(self, name) for name in
                STATS_HEADER_FIELDS + CORE_STATS_FIELDS}


class SynsatDiagStats(ctypes.Structure):
    """Mirror of C ``SynsatDiagStats``: 4-word header + 101 DIAG/SCRATCH/phase-timer fields."""

    _fields_ = [(name, ctypes.c_uint64) for name in
                STATS_HEADER_FIELDS + DIAG_STATS_FIELDS]

    def as_dict(self) -> dict[str, int]:
        return {name: getattr(self, name) for name in
                STATS_HEADER_FIELDS + DIAG_STATS_FIELDS}


assert ctypes.sizeof(SynsatCoreStats) == (4 + SYNSAT_CORE_STATS_FIELD_COUNT) * 8
assert ctypes.sizeof(SynsatDiagStats) == (4 + SYNSAT_DIAG_STATS_FIELD_COUNT) * 8
assert ctypes.alignment(SynsatCoreStats) == 8
assert ctypes.alignment(SynsatDiagStats) == 8


# --- Library loading ---------------------------------------------------------

_LIB_CACHE: dict[str, ctypes.CDLL] = {}


def _candidate_names() -> tuple[str, ...]:
    if sys.platform == "win32":
        return ("synsat_c_api_shared.dll", "synsat_c_api.dll")
    if sys.platform == "darwin":
        return (
            "libsynsat_c_api_shared.dylib",
            "synsat_c_api_shared.dylib",
            "libsynsat_c_api.dylib",
        )
    return (
        "libsynsat_c_api_shared.so",
        "synsat_c_api_shared.so",
        "libsynsat_c_api.so",
    )


def _candidate_dirs() -> list[Path]:
    # NOTE: Path.cwd() is deliberately absent (F15): never implicitly load
    # a shared library planted in the caller's working directory. The
    # explicit-path and $SYNSAT_LIB routes in load_library remain.
    here = Path(__file__).resolve().parent
    repo_root = here.parents[1]  # bindings/python -> repo root
    return [
        here,
        repo_root / "build",
        repo_root / "build" / "Release",
        repo_root / "build" / "Debug",
    ]


def load_library(path: str | os.PathLike[str] | None = None) -> ctypes.CDLL:
    """Load the shared C API library and configure all 28 signatures.

    Resolution: explicit ``path``, else ``$SYNSAT_LIB``, else the
    well-known names in the module dir / ``build[/Release|Debug]``.
    The current working directory is never searched.
    """
    resolved: Path | None = None
    if path is not None:
        resolved = Path(path).expanduser()
    elif os.environ.get("SYNSAT_LIB"):
        resolved = Path(os.environ["SYNSAT_LIB"]).expanduser()
    else:
        for directory in _candidate_dirs():
            for name in _candidate_names():
                candidate = directory / name
                if candidate.is_file():
                    resolved = candidate
                    break
            if resolved is not None:
                break
    if resolved is None:
        names = ", ".join(_candidate_names())
        raise FileNotFoundError(
            "SynSAT shared library not found. Pass lib_path=..., set "
            f"SYNSAT_LIB, or build it (one of: {names}) via "
            "cmake --build build --target synsat_c_api_shared "
            "with -DSYNSAT_BUILD_SHARED_C_API=ON."
        )
    key = str(resolved.resolve()) if resolved.exists() else str(resolved)
    lib = _LIB_CACHE.get(key)
    if lib is None:
        lib = ctypes.CDLL(key)
        _configure(lib)
        _LIB_CACHE[key] = lib
    return lib


def synsat_version(
    lib_path: str | os.PathLike[str] | None = None,
    lib: ctypes.CDLL | None = None,
) -> str:
    """Library version string from ``synsat_version()`` (e.g. ``"0.10.0"``)."""
    loaded = lib if lib is not None else load_library(lib_path)
    value = loaded.synsat_version()
    return value.decode("utf-8") if isinstance(value, bytes) else str(value)


def synsat_stats_size(
    lib_path: str | os.PathLike[str] | None = None,
    lib: ctypes.CDLL | None = None,
) -> int:
    """``sizeof(SynsatStats)`` in the loaded library (see the C ABI policy)."""
    loaded = lib if lib is not None else load_library(lib_path)
    return int(loaded.synsat_stats_size())


def synsat_stats_schema_version(
    kind: int,
    lib_path: str | os.PathLike[str] | None = None,
    lib: ctypes.CDLL | None = None,
) -> int:
    """Sized-stats schema version of ``kind`` in the loaded library.

    Returns 0 for an unknown kind or when the loaded library predates
    the sized API (feature detection, never version-string parsing).
    """
    loaded = lib if lib is not None else load_library(lib_path)
    if not getattr(loaded, "_synsat_has_sized_stats", False):
        return 0
    return int(loaded.synsat_stats_schema_version(int(kind)))


def _configure(lib: ctypes.CDLL) -> None:
    """Set argtypes/restype for every function in synsat_c_api.h (28)."""
    u64 = ctypes.c_uint64
    size_t = ctypes.c_size_t
    handle = ctypes.c_void_p
    int_p = ctypes.POINTER(ctypes.c_int)
    missing = []

    def sig(name, argtypes, restype):
        fn = getattr(lib, name, None)
        if fn is None:
            missing.append(name)
            return
        fn.argtypes = argtypes
        fn.restype = restype

    sig("synsat_version", [], ctypes.c_char_p)
    sig("synsat_stats_size", [], ctypes.c_uint32)
    sig("synsat_create", [ctypes.c_int], handle)
    sig("synsat_destroy", [handle], None)
    sig("synsat_add_clause", [handle, int_p, size_t], ctypes.c_int)
    sig("synsat_load_dimacs", [handle, ctypes.c_char_p], ctypes.c_int)
    sig("synsat_load_dimacs_string", [handle, ctypes.c_char_p], ctypes.c_int)
    sig(
        "synsat_set_variable_scope",
        [handle, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int],
        None,
    )
    sig("synsat_set_reduce_interval", [handle, u64], None)
    sig("synsat_set_restart_policy", [handle, ctypes.c_int], None)
    for setter in (
        "synsat_set_synthesis_branching",
        "synsat_set_clause_subsumption",
        "synsat_set_binary_implication_simplification",
        "synsat_set_blocking_literals",
        "synsat_set_clause_minimization",
        "synsat_set_proof_enabled",
    ):
        sig(setter, [handle, ctypes.c_int], None)
    sig("synsat_enable_lrup", [handle], None)
    sig("synsat_set_limits", [handle, u64, u64], None)
    sig("synsat_solve", [handle, int_p, size_t], ctypes.c_int)
    sig("synsat_copy_model", [handle, int_p, size_t], size_t)
    sig("synsat_copy_core", [handle, int_p, size_t], size_t)
    # Mutable char buffer for the proof text.
    sig(
        "synsat_copy_proof",
        [handle, ctypes.POINTER(ctypes.c_char), size_t],
        size_t,
    )
    sig(
        "synsat_copy_lrup_proof",
        [handle, ctypes.POINTER(ctypes.c_char), size_t],
        size_t,
    )
    sig("synsat_get_stats", [handle, ctypes.POINTER(SynsatStats)], ctypes.c_int)
    # Optional sized-stats symbols (R5): a library predating them must
    # still load; only explicit sized requests then fail clearly.
    optional_missing = []
    for _name, _args, _restype in (
        (
            "synsat_stats_schema_version",
            [ctypes.c_uint32],
            ctypes.c_uint32,
        ),
        (
            "synsat_get_stats_sized",
            [handle, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p, size_t],
            size_t,
        ),
    ):
        _fn = getattr(lib, _name, None)
        if _fn is None:
            optional_missing.append(_name)
        else:
            _fn.argtypes = _args
            _fn.restype = _restype
    lib._synsat_has_sized_stats = not optional_missing
    sig("synsat_variable_count", [handle], ctypes.c_int)
    sig("synsat_clause_count", [handle], ctypes.c_int)
    sig("synsat_interrupt", [handle], None)
    sig("synsat_clear_interrupt", [handle], None)
    if missing:
        raise RuntimeError(
            "shared library is missing C API symbol(s): " + ", ".join(missing)
        )


def _int_array(values: Iterable[int] | None) -> tuple[ctypes.Array | None, int]:
    if values is None:
        return None, 0
    items = list(values)
    if not items:
        return None, 0
    return (ctypes.c_int * len(items))(*items), len(items)


# --- Solver handle -----------------------------------------------------------


class Solver:
    """One ``SynsatHandle*``; the Python counterpart of ``synsat_create``.

    Use as a context manager (``with Solver() as s: ...``) or call
    :meth:`close` explicitly. Out-of-range enum arguments to the C API
    fall back to defaults C-side; a failed internal operation poisons the
    handle C-side (later calls return 0 / ``SYNSAT_UNKNOWN``).
    """

    def __init__(
        self,
        reduce_policy: int = SYNSAT_REDUCE_LBD,
        lib_path: str | os.PathLike[str] | None = None,
        lib: ctypes.CDLL | None = None,
    ) -> None:
        self._lib = lib if lib is not None else load_library(lib_path)
        self._handle = self._lib.synsat_create(int(reduce_policy))
        if not self._handle:
            raise RuntimeError("synsat_create returned null")
        self._closed = False

    # -- lifecycle --
    def close(self) -> None:
        if not self._closed and self._handle:
            self._lib.synsat_destroy(self._handle)
            self._handle = None
            self._closed = True

    def __enter__(self) -> "Solver":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    def __del__(self) -> None:  # best effort; explicit close() preferred
        try:
            self.close()
        except Exception:
            pass

    @property
    def handle(self) -> int | None:
        return self._handle

    def _require_open(self) -> int:
        if self._closed or not self._handle:
            raise RuntimeError("Solver is closed")
        return self._handle

    # -- formula construction --
    def add_clause(self, literals: Iterable[int]) -> int:
        """``synsat_add_clause``: 1 if installed, 0 otherwise.

        Contract (C header): an empty or all-zero clause is a clean no-op
        returning 0 (it does NOT make the solver UNSAT at this layer); a
        zero embedded in a non-empty clause is ignored solver-side.
        WARNING: this differs from DIMACS input -- an empty clause parsed
        by :meth:`load_dimacs` / :meth:`load_dimacs_string` DOES make
        the solver UNSAT. The asymmetry is intentional and documented
        in ``synsat_c_api.h``.
        """
        arr, count = _int_array(literals)
        return int(
            self._lib.synsat_add_clause(self._require_open(), arr, count)
        )

    def load_dimacs(self, path: str | os.PathLike[str]) -> int:
        """``synsat_load_dimacs``: 1 on success, 0 on parse/IO error.

        On error the solver is untouched and not poisoned. The
        ``p cnf`` header is required and counts must match exactly.
        """
        data = os.fsencode(path)
        return int(self._lib.synsat_load_dimacs(self._require_open(), data))

    def load_dimacs_string(self, text: str | bytes) -> int:
        """``synsat_load_dimacs_string``: same contract as load_dimacs."""
        data = text.encode("utf-8") if isinstance(text, str) else bytes(text)
        return int(
            self._lib.synsat_load_dimacs_string(self._require_open(), data)
        )

    # -- setters (void in C; mirror 1:1) --
    def set_variable_scope(self, variable: int, role: int, gate: int, row: int) -> None:
        self._lib.synsat_set_variable_scope(
            self._require_open(), int(variable), int(role), int(gate), int(row)
        )

    def set_reduce_interval(self, learned_clause_interval: int) -> None:
        self._lib.synsat_set_reduce_interval(
            self._require_open(), int(learned_clause_interval)
        )

    def set_restart_policy(self, restart_policy: int) -> None:
        self._lib.synsat_set_restart_policy(
            self._require_open(), int(restart_policy)
        )

    def set_synthesis_branching(self, enabled: bool) -> None:
        self._lib.synsat_set_synthesis_branching(
            self._require_open(), 1 if enabled else 0
        )

    def set_clause_subsumption(self, enabled: bool) -> None:
        self._lib.synsat_set_clause_subsumption(
            self._require_open(), 1 if enabled else 0
        )

    def set_binary_implication_simplification(self, enabled: bool) -> None:
        self._lib.synsat_set_binary_implication_simplification(
            self._require_open(), 1 if enabled else 0
        )

    def set_blocking_literals(self, enabled: bool) -> None:
        self._lib.synsat_set_blocking_literals(
            self._require_open(), 1 if enabled else 0
        )

    def set_clause_minimization(self, enabled: bool) -> None:
        self._lib.synsat_set_clause_minimization(
            self._require_open(), 1 if enabled else 0
        )

    def set_proof_enabled(self, enabled: bool) -> None:
        self._lib.synsat_set_proof_enabled(
            self._require_open(), 1 if enabled else 0
        )

    def enable_lrup(self) -> None:
        """``synsat_enable_lrup``: select LRUP proof recording (instead of DRUP).

        Must be called before adding any clause; enabling it afterwards,
        or with DRUP on, fails C-side and poisons the handle (later calls
        return 0 / ``SYNSAT_UNKNOWN``). There is no disable counterpart.
        """
        self._lib.synsat_enable_lrup(self._require_open())

    def set_limits(
        self, conflict_limit: int = 0, propagation_limit: int = 0
    ) -> None:
        self._lib.synsat_set_limits(
            self._require_open(), int(conflict_limit), int(propagation_limit)
        )

    # -- solving --
    def solve(self, assumptions: Iterable[int] | None = None) -> int:
        """``synsat_solve``: returns SYNSAT_SAT (10), SYNSAT_UNSAT (20)
        or SYNSAT_UNKNOWN (0). Incremental: the same handle may be solved
        repeatedly with different assumptions and clauses added between
        calls."""
        arr, count = _int_array(assumptions)
        return int(self._lib.synsat_solve(self._require_open(), arr, count))

    def copy_model(self) -> list[int]:
        """Signed literals from ``synsat_copy_model`` (+v true, -v false)."""
        handle = self._require_open()
        size = int(self._lib.synsat_copy_model(handle, None, 0))
        if size == 0:
            return []
        buf = (ctypes.c_int * size)()
        got = int(self._lib.synsat_copy_model(handle, buf, size))
        return [buf[i] for i in range(min(got, size))]

    def copy_core(self) -> list[int]:
        """Failed-assumption core from ``synsat_copy_core``.

        The subset of the last solve's assumptions (as given, signed)
        responsible for an UNSAT verdict; empty after SAT/UNKNOWN, after
        a solve without assumptions, or before any solve.
        """
        handle = self._require_open()
        size = int(self._lib.synsat_copy_core(handle, None, 0))
        if size == 0:
            return []
        buf = (ctypes.c_int * size)()
        got = int(self._lib.synsat_copy_core(handle, buf, size))
        return [buf[i] for i in range(min(got, size))]

    def copy_proof(self) -> bytes:
        """DRUP proof text (without trailing NUL) from ``synsat_copy_proof``.

        Empty unless proof recording was enabled before solving.
        """
        handle = self._require_open()
        required = int(self._lib.synsat_copy_proof(handle, None, 0))
        if required <= 1:
            return b""
        buf = ctypes.create_string_buffer(required)
        got = int(self._lib.synsat_copy_proof(handle, buf, required))
        if got <= 1:
            return b""
        return buf.raw[: min(got - 1, required - 1)]

    def copy_lrup_proof(self) -> bytes:
        """Text LRUP refutation (without trailing NUL) from
        ``synsat_copy_lrup_proof``.

        Non-empty only when :meth:`enable_lrup` was called before adding
        clauses and the last solve was UNSAT with a complete refutation.
        Copying is non-consuming: the solver stays usable and the copy
        is repeatable until the next solve.
        """
        handle = self._require_open()
        required = int(self._lib.synsat_copy_lrup_proof(handle, None, 0))
        if required <= 1:
            return b""
        buf = ctypes.create_string_buffer(required)
        got = int(self._lib.synsat_copy_lrup_proof(handle, buf, required))
        if got <= 1:
            return b""
        return buf.raw[: min(got - 1, required - 1)]

    def get_stats(self) -> SynsatStats:
        stats = SynsatStats()
        if self._lib.synsat_get_stats(self._require_open(), ctypes.byref(stats)) == 0:
            raise RuntimeError("synsat_get_stats failed (null/poisoned handle?)")
        return stats

    def stats_dict(self) -> dict[str, int]:
        return self.get_stats().as_dict()

    def _get_sized_stats(self, kind, cls, want_schema):
        if not getattr(self._lib, "_synsat_has_sized_stats", False):
            raise RuntimeError(
                "loaded library lacks the sized stats API "
                "(synsat_get_stats_sized); use get_stats()/stats_dict() "
                "with an older library"
            )
        handle = self._require_open()
        required = int(
            self._lib.synsat_get_stats_sized(handle, int(kind),
                                             int(want_schema), None, 0)
        )
        if required == 0:
            raise RuntimeError("synsat_get_stats_sized size query failed")
        # Allocate max(header-predicted, library-required) bytes.
        capacity = max(ctypes.sizeof(cls), required)
        raw = ctypes.create_string_buffer(capacity)
        ctypes.memset(raw, 0xFF, capacity)
        got = int(
            self._lib.synsat_get_stats_sized(handle, int(kind),
                                             int(want_schema), raw, capacity)
        )
        if got == 0:
            raise RuntimeError("synsat_get_stats_sized failed")
        result = cls()
        copied = min(ctypes.sizeof(cls), got, capacity)
        ctypes.memmove(ctypes.byref(result), raw, copied)
        if result.schema_version == 2**64 - 1:
            raise RuntimeError("synsat_get_stats_sized wrote no header")
        return result

    def get_core_stats(self, want_schema: int = 0) -> SynsatCoreStats:
        """Sized CORE stats (header + 18 fields). Raises RuntimeError
        against a library without the sized API."""
        return self._get_sized_stats(
            SYNSAT_STATS_KIND_CORE, SynsatCoreStats, want_schema)

    def get_diag_stats(self, want_schema: int = 0) -> SynsatDiagStats:
        """Sized DIAG stats (header + 101 fields). Raises RuntimeError
        against a library without the sized API."""
        return self._get_sized_stats(
            SYNSAT_STATS_KIND_DIAG, SynsatDiagStats, want_schema)

    def stats_dicts(self) -> tuple[dict[str, int], dict[str, int]]:
        """``(core_dict, diag_dict)`` from the sized API, headers included."""
        return self.get_core_stats().as_dict(), self.get_diag_stats().as_dict()

    def variable_count(self) -> int:
        return int(self._lib.synsat_variable_count(self._require_open()))

    def clause_count(self) -> int:
        return int(self._lib.synsat_clause_count(self._require_open()))

    def interrupt(self) -> None:
        """May run concurrently with solve() on another thread."""
        if self._handle:
            self._lib.synsat_interrupt(self._handle)

    def clear_interrupt(self) -> None:
        if self._handle:
            self._lib.synsat_clear_interrupt(self._handle)


# --- Convenience helpers -----------------------------------------------------


def _finish(solver: Solver, verdict: int) -> tuple[int, list[int] | None]:
    model = solver.copy_model() if verdict == SYNSAT_SAT else None
    return verdict, model


def solve_cnf_bytes(
    data: str | bytes,
    assumptions: Iterable[int] | None = None,
    reduce_policy: int = SYNSAT_REDUCE_LBD,
    lib_path: str | os.PathLike[str] | None = None,
) -> tuple[int, list[int] | None]:
    """Solve DIMACS ``data``; return ``(verdict, model)``.

    ``model`` is the signed-literal list on SAT, else ``None``. Raises
    ``ValueError`` if the input does not parse under the C API's DIMACS
    acceptance rules (header required, exact counts).
    """
    with Solver(reduce_policy, lib_path=lib_path) as solver:
        if solver.load_dimacs_string(data) == 0:
            raise ValueError("DIMACS input rejected by synsat_load_dimacs_string")
        return _finish(solver, solver.solve(assumptions))


def solve_file(
    path: str | os.PathLike[str],
    assumptions: Iterable[int] | None = None,
    reduce_policy: int = SYNSAT_REDUCE_LBD,
    lib_path: str | os.PathLike[str] | None = None,
) -> tuple[int, list[int] | None]:
    """File counterpart of :func:`solve_cnf_bytes` (same return contract)."""
    with Solver(reduce_policy, lib_path=lib_path) as solver:
        if solver.load_dimacs(path) == 0:
            raise ValueError(f"DIMACS file rejected or unreadable: {path}")
        return _finish(solver, solver.solve(assumptions))


def solve_clauses(
    clauses: Iterable[Iterable[int]],
    assumptions: Iterable[int] | None = None,
    reduce_policy: int = SYNSAT_REDUCE_LBD,
    lib_path: str | os.PathLike[str] | None = None,
) -> tuple[int, list[int] | None]:
    """Solve an in-memory clause list (via ``synsat_add_clause``)."""
    clause_list = [list(c) for c in clauses]
    with Solver(reduce_policy, lib_path=lib_path) as solver:
        for clause in clause_list:
            solver.add_clause(clause)
        return _finish(solver, solver.solve(assumptions))


# --- IPASIR shim -------------------------------------------------------------
#
# The C API has the incremental pieces IPASIR needs (add_clause, solve with
# per-call assumptions, copy_model), so a Python-side subset shim is
# possible. IPASIR reference signatures:
#   void *ipasir_init(void);  void ipasir_release(void *);
#   void ipasir_add(void *, int lit_or_zero);      // 0 terminates a clause
#   void ipasir_assume(void *, int lit);
#   int  ipasir_solve(void *);                     // 10/20/0, as here
#   int  ipasir_val(void *, int lit);
#   int  ipasir_status(void *, int lit);
#   void ipasir_set_terminate(void *, void *, int (*)(void *));
#   void ipasir_set_learn(void *, void *, int, void (*)(void *, int *));
#
# ``ipasir_status`` is backed by ``synsat_copy_core`` (snapshot taken in
# solve()): it returns 1 iff the exact signed literal was in the failed
# -assumption core of the last UNSAT solve, else 0. Canonical IPASIR
# spells this query ``ipasir_failed``; both names are provided here.
#
# Remaining gaps (no C API equivalent):
# * ipasir_set_learn: no learned-clause callback registration.
# * ipasir_set_terminate: no terminate callback (synsat_interrupt exists
#   but nobody can register a polling callback behind a blocking solve).
# * Empty clause: IPASIR add(0) with no buffered literals would install an
#   empty clause; synsat_add_clause([]) is a documented no-op at the C API
#   layer, so the shim raises ValueError instead of silently diverging.


class IpasirSolver:
    """Stateful IPASIR-style wrapper over :class:`Solver`.

    Literals are buffered until ``add(0)`` flushes the clause; ``assume``
    accumulates literals consumed by the next ``solve`` (the assumption
    list is cleared after each solve, matching common IPASIR usage);
    ``solve`` raises ``RuntimeError`` if a clause was left unterminated.
    """

    def __init__(
        self,
        reduce_policy: int = SYNSAT_REDUCE_LBD,
        lib_path: str | os.PathLike[str] | None = None,
        lib: ctypes.CDLL | None = None,
    ) -> None:
        self._solver = Solver(reduce_policy, lib_path=lib_path, lib=lib)
        self._pending: list[int] = []
        self._assumptions: list[int] = []
        self._last_model: dict[int, bool] = {}
        self._last_verdict: int | None = None
        self._last_core: set[int] = set()

    def close(self) -> None:
        self._solver.close()

    def __enter__(self) -> "IpasirSolver":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    @property
    def solver(self) -> Solver:
        return self._solver

    def add(self, lit_or_zero: int) -> None:
        if lit_or_zero == 0:
            if not self._pending:
                raise ValueError(
                    "empty clause has no synsat_add_clause equivalent "
                    "(C API empty clause is a no-op)"
                )
            self._solver.add_clause(self._pending)
            self._pending = []
        else:
            self._pending.append(int(lit_or_zero))

    def assume(self, lit: int) -> None:
        if lit != 0:
            self._assumptions.append(int(lit))

    def solve(self) -> int:
        if self._pending:
            raise RuntimeError(
                "unterminated clause at ipasir_solve (pending literals: "
                f"{self._pending}); terminate clauses with add(0)"
            )
        verdict = self._solver.solve(self._assumptions)
        self._assumptions = []
        self._last_verdict = verdict
        self._last_model = {}
        self._last_core = set()
        if verdict == SYNSAT_SAT:
            for lit in self._solver.copy_model():
                self._last_model[abs(lit)] = lit > 0
        elif verdict == SYNSAT_UNSAT:
            self._last_core = set(self._solver.copy_core())
        return verdict

    def val(self, lit: int) -> int:
        """Signed literal: ``lit`` if true in the last SAT model, ``-lit``
        if false, 0 if not solved SAT / variable absent from the model."""
        var = abs(int(lit))
        if self._last_verdict != SYNSAT_SAT or var not in self._last_model:
            return 0
        truth = self._last_model[var]
        return var if truth == (lit > 0) else -var

    def status(self, lit: int) -> int:
        """1 iff the exact signed ``lit`` was in the failed-assumption
        core of the last UNSAT solve, else 0 (including after SAT /
        UNKNOWN / no solve yet, and for ``lit == 0`` or literals that
        were not assumptions). Only the literal as assumed counts:
        ``status(-1)`` and ``status(1)`` are independent queries.
        """
        if self._last_verdict != SYNSAT_UNSAT:
            return 0
        return 1 if int(lit) in self._last_core else 0

    def failed(self, lit: int) -> int:
        """Canonical IPASIR spelling of :meth:`status` (``ipasir_failed``)."""
        return self.status(lit)

    def set_learn(self, *args: object, **kwargs: object) -> None:
        raise NotImplementedError(
            "ipasir_set_learn has no synsat C API equivalent: no "
            "learned-clause callback registration"
        )

    def set_terminate(self, *args: object, **kwargs: object) -> None:
        raise NotImplementedError(
            "ipasir_set_terminate has no synsat C API equivalent: no "
            "terminate callback (synsat_interrupt is not a callback)"
        )


def _ipasir(solver: IpasirSolver) -> IpasirSolver:
    if not isinstance(solver, IpasirSolver):
        raise TypeError(
            "IPASIR entry points need an IpasirSolver from ipasir_init(); "
            "a plain Solver has no clause/assumption buffering state"
        )
    return solver


def ipasir_init(
    lib_path: str | os.PathLike[str] | None = None,
    lib: ctypes.CDLL | None = None,
) -> IpasirSolver:
    return IpasirSolver(lib_path=lib_path, lib=lib)


def ipasir_release(solver: IpasirSolver) -> None:
    _ipasir(solver).close()


def ipasir_add(solver: IpasirSolver, lit_or_zero: int) -> None:
    _ipasir(solver).add(lit_or_zero)


def ipasir_assume(solver: IpasirSolver, lit: int) -> None:
    _ipasir(solver).assume(lit)


def ipasir_solve(solver: IpasirSolver) -> int:
    return _ipasir(solver).solve()


def ipasir_val(solver: IpasirSolver, lit: int) -> int:
    return _ipasir(solver).val(lit)


def ipasir_status(solver: IpasirSolver, lit: int) -> int:
    return _ipasir(solver).status(lit)


def ipasir_failed(solver: IpasirSolver, lit: int) -> int:
    return _ipasir(solver).status(lit)


def ipasir_set_learn(solver: IpasirSolver, *args: object, **kwargs: object) -> None:
    _ipasir(solver).set_learn(*args, **kwargs)


def ipasir_set_terminate(solver: IpasirSolver, *args: object, **kwargs: object) -> None:
    _ipasir(solver).set_terminate(*args, **kwargs)
