#!/usr/bin/env bash
# kissat_run.sh <mnt-cnf-path> <limit-seconds>
# Exit code is propagated from timeout/kissat: 10 SAT, 20 UNSAT, 124 timeout.
# Internal elapsed (excluding wsl.exe startup) is reported on stderr as KISSAT_ELAPSED_MS=...
CNF="$1"
LIMIT="${2:-30}"
START=$(date +%s%N)
timeout -k 5 "$LIMIT" /root/kissat/build/kissat -q "$CNF"
RC=$?
END=$(date +%s%N)
ELAPSED_MS=$(( (END - START) / 1000000 ))
printf 'KISSAT_ELAPSED_MS=%s\n' "$ELAPSED_MS" >&2
exit "$RC"
