#!/usr/bin/env python3
"""Flag parity guard: every flag in the single-source option registry
(cfull/cf_registry.h cf_registry_table) must appear in all shell
completions (bash, zsh, PowerShell) and the man page, and the
completions must not list
stale flags.

Usage: check_flag_parity.py <repo-root>
Exit 0 = parity holds; 1 = mismatches listed on stderr.
"""
import re
import sys
from pathlib import Path


def parse_registry(path: Path):
    src = path.read_text()
    # Scope to the cf_registry_table initializer only (the sections
    # table and header comments carry other string literals). Entry
    # shape: { "--name", CF_ARG_..., ... } -- the flag name is the
    # first string literal per entry. The regex stops at the arg-kind
    # comma on purpose: some entries (e.g. --strategy) split the
    # following arg_display literal across concatenated strings, so
    # requiring a single literal + comma after the kind would drop
    # them.
    start = src.find("cf_registry_table")
    end = src.find("};", start) if start >= 0 else -1
    seg = src[start:end] if start >= 0 and end > start else ""
    pat = re.compile(
        r'\{\s*"(--[a-z0-9-]+)"\s*,\s*CF_ARG_\w+\s*,')
    names = []
    for m in pat.finditer(seg):
        if m.group(1) not in names:
            names.append(m.group(1))
    return names


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: check_flag_parity.py <repo-root>", file=sys.stderr)
        return 2
    root = Path(sys.argv[1])
    flags = parse_registry(root / "cfull" / "cf_registry.h")
    if not flags:
        print("parity: no registry entries parsed", file=sys.stderr)
        return 1
    problems = []

    bash = (root / "completions" / "synsat.bash").read_text()
    zsh = (root / "completions" / "synsat.zsh").read_text()
    ps1 = (root / "completions" / "synsat.ps1").read_text()
    man = (root / "docs" / "man" / "synsat.1").read_text()

    for name in flags:
        if name not in bash:
            problems.append(f"bash completion missing {name}")
        if name not in zsh:
            problems.append(f"zsh completion missing {name}")
        if name not in ps1:
            problems.append(f"powershell completion missing {name}")
        # Require a dedicated OPTIONS entry head (.B/.BI \-\-name), not
        # merely a prose mention of the flag.
        entry_rx = r"\.BI?\s+\\-\\-" + re.escape(name[2:]) + r"(?![a-z0-9-])"
        if not re.search(entry_rx, man):
            problems.append(f"man page missing entry for {name}")

    # No stale flags in the bash flag list (allow the documented alias).
    m = re.search(r'local flags="([^"]*)"', bash)
    if m:
        allowed = set(flags) | {"--stats=json"}
        for tok in m.group(1).split():
            if tok not in allowed:
                problems.append(f"bash completion lists stale flag {tok}")
    # No stale flags in the zsh opts block.
    zm = re.search(r"opts=\((.*?)\)", zsh, re.S)
    if zm:
        allowed = set(flags)
        for tok in re.findall(r"'(--[a-z0-9-]+)", zm.group(1)):
            if tok not in allowed:
                problems.append(f"zsh completion lists stale flag {tok}")
    # No stale flags in the PowerShell completion. The token regex stops
    # at '=' so the --stats=json alias reads as --stats (a real flag);
    # its presence is required explicitly instead.
    if "--stats=json" not in ps1:
        problems.append("powershell completion missing --stats=json alias")
    for tok in set(re.findall(r"'(--[a-z0-9-]+)", ps1)):
        if tok not in set(flags):
            problems.append(f"powershell completion lists stale flag {tok}")

    if problems:
        print("flag parity FAILED:", file=sys.stderr)
        for p in problems:
            print(f"  {p}", file=sys.stderr)
        return 1
    print(f"flag parity OK: {len(flags)} registry flags present in "
          "bash/zsh/PowerShell completions and man page")
    return 0


if __name__ == "__main__":
    sys.exit(main())
