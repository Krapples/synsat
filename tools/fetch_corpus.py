#!/usr/bin/env python3
"""Verify / fetch the frozen30 SAT corpus from a local corpus directory.

No network access is used: the corpus is local by design. For every instance
in the manifest this script verifies that the .cnf.xz file present in the
frozen directory decompresses to content whose SHA-256 matches
``sha256_decompressed`` in the manifest. Files that are missing are searched
for by exact filename under a local corpus directory (default F:\\SATSolver,
the original corpus location), copied byte-for-byte, and then verified the
same way. Files that are present but corrupt are reported, never overwritten.

Direct-use note: synsat reads .cnf.gz natively but rejects .cnf.xz (its
error names that remedy). An operator who wants to run synsat directly on
an instance can therefore produce a .gz twin outside the frozen directory
-- decompress the .xz and gzip the result -- and pass the .gz twin to
synsat. This script neither writes nor verifies such twins: the manifest
keys remain the .cnf.xz files and their decompressed SHA-256.

Exit status: 0 if every instance verifies, 1 if any file is missing,
unfindable, or hash-mismatched, 2 on usage / manifest errors.

Examples:
    python tools/fetch_corpus.py                 # verify tools/frozen30/
    python tools/fetch_corpus.py --corpus F:\\SATSolver
    python tools/fetch_corpus.py --manifest path\\to\\manifest.json --dir path\\to\\frozen30
"""
import argparse
import hashlib
import json
import lzma
import os
import shutil
import sys


def decompressed_sha256(path):
    h = hashlib.sha256()
    with lzma.open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_in_corpus(corpus_dir, filename):
    """Return the first exact-filename match under corpus_dir (recursive)."""
    if not os.path.isdir(corpus_dir):
        return None
    for root, _dirs, files in os.walk(corpus_dir):
        if filename in files:
            return os.path.join(root, filename)
    return None


def main(argv=None):
    script_dir = os.path.dirname(os.path.abspath(__file__))
    default_manifest = os.path.join(script_dir, "frozen30", "manifest.json")
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--manifest", default=default_manifest,
                    help="manifest.json path (default: %(default)s)")
    ap.add_argument("--dir", default=None,
                    help="frozen corpus directory (default: manifest's directory)")
    ap.add_argument("--corpus", default=r"F:\SATSolver",
                    help="local corpus dir searched by exact filename for missing "
                         "files (default: %(default)s); no network is used")
    args = ap.parse_args(argv)

    try:
        with open(args.manifest, encoding="utf-8") as f:
            manifest = json.load(f)
    except (OSError, ValueError) as e:
        print(f"error: cannot read manifest {args.manifest}: {e}", file=sys.stderr)
        return 2

    instances = manifest["instances"] if isinstance(manifest, dict) else manifest
    if not isinstance(instances, list) or not instances:
        print(f"error: manifest {args.manifest} has no instances list", file=sys.stderr)
        return 2

    frozen_dir = args.dir or os.path.dirname(os.path.abspath(args.manifest))
    failures = 0
    for inst in instances:
        filename = os.path.basename(inst["file"])
        expected = inst["sha256_decompressed"].lower()
        target = os.path.join(frozen_dir, filename)
        action = "verified"
        if not os.path.isfile(target):
            source = find_in_corpus(args.corpus, filename)
            if source is None:
                print(f"MISSING {filename} (not in {frozen_dir}, not found under {args.corpus})")
                failures += 1
                continue
            os.makedirs(frozen_dir, exist_ok=True)
            shutil.copyfile(source, target)
            action = f"copied from {source}"
        try:
            actual = decompressed_sha256(target)
        except (OSError, lzma.LZMAError) as e:
            print(f"FAIL {filename}: cannot decompress ({action}): {e}")
            failures += 1
            continue
        if actual == expected:
            print(f"OK {filename} ({action})")
        else:
            print(f"MISMATCH {filename} ({action}): sha256_decompressed "
                  f"expected {expected} got {actual}")
            failures += 1

    total = len(instances)
    if failures:
        print(f"FAILED: {failures}/{total} instance(s) did not verify")
        return 1
    print(f"PASSED: all {total} instance(s) verify against {args.manifest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
