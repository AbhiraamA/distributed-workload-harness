#!/usr/bin/env bash
# Tests the harness itself. Each worker_mutant has one planted bug, and the
# harness must reject every one of them for the right reason. It must also not
# reject the unmodified worker.
#
#   scripts/seeded_bugs.sh [BUILD_DIR] [OUT_DIR]
set -u
build=${1:-build}
out=${2:-results/seeded_bugs}
cd "$(dirname "$0")/.."
mkdir -p "$out"
bad=0

# expect NAME EXIT_CODES SCENARIOS REASON CANDIDATE...
expect() {
  local name=$1 want=$2 only=$3 reason=$4
  shift 4
  "$build/dwh" run --config configs/gate.yaml --only "$only" --baseline "$build/worker" \
    --candidate "$*" --out "$out/$name" >"$out/$name.txt" 2>"$out/$name.log"
  local got=$?
  if [[ $got =~ ^($want)$ ]] && grep -Eq "$reason" "$out/$name.txt"; then
    printf 'ok    %-18s exit %d  %s\n' "$name" "$got" \
      "$(grep -E "$reason" "$out/$name.txt" | head -1 | sed 's/^ *//')"
  else
    printf 'WRONG %-18s exit %d (wanted %s, matching "%s")\n' "$name" "$got" "$want" "$reason"
    sed 's/^/        /' "$out/$name.txt"
    bad=1
  fi
}

m="$build/worker_mutant --mutant"
expect tail_latency     1 steady             'p99_ms regressed'                  $m tail_latency
expect crash            1 steady             'worker exited on its own'          $m crash
expect wrong_output     1 steady             'wrong output returned'             $m wrong_output
expect memory_leak      1 steady             'rss_growth.* regressed'            $m memory_leak
expect duplicate_effect 1 crash_after_commit,zombie_worker,storage_ambiguous,duplicate_delivery 'took effect more than once' $m duplicate_effect
expect lost_output      1 storage_outage     'acknowledged but never stored'     $m lost_output
expect retry_storm      1 storage_outage     'commits_per_request = .* exceeds'  $m retry_storm
expect unmodified       0 crash_after_commit,zombie_worker,storage_outage,storage_ambiguous '^PASS' $m none
# On a noisy machine "inconclusive" (2) is an honest answer here. "Fail" is not.
expect unmodified_perf '0|2' steady          '^(PASS|INCONCLUSIVE)'              $m none

exit $bad
