#!/usr/bin/env bash
# Runs every fault scenario on its own, for shared CI runners that sometimes
# freeze. A run the harness marks INVALID (exit code 3) could not be measured, so
# it is repeated. Any other failure is final: a correctness violation is reported
# as FAIL even when the timing was also unusable, so a retry cannot hide one.
#
#   scripts/fault_scenarios.sh [BUILD_DIR] [OUT_DIR] [ATTEMPTS]
set -u
build=${1:-build}
out=${2:-results/faults}
attempts=${3:-3}
cd "$(dirname "$0")/.."
bad=0

for scenario in crash_after_commit zombie_worker network_partition storage_outage \
                storage_ambiguous duplicate_delivery degraded_worker memory_pressure; do
  for ((i = 1; i <= attempts; ++i)); do
    "$build/dwh" run --config configs/gate.yaml --only "$scenario" --out "$out/$scenario-attempt-$i"
    code=$?
    [[ $code -eq 3 ]] || break
    echo "::warning::$scenario attempt $i of $attempts was INVALID and could not be measured"
  done
  if [[ $code -ne 0 ]]; then
    echo "::error::$scenario ended with exit code $code after $((i > attempts ? attempts : i)) attempt(s)"
    bad=1
  fi
done
exit $bad
