#!/usr/bin/env bash
# Builds the worker at BASE and at the working tree, then compares them on this
# machine in this job. A stored baseline from another machine or another day
# measures the machine, not the change.
#
#   scripts/ci_gate.sh BASE_REF [OUT_DIR]
set -euo pipefail
base_ref=${1:?usage: ci_gate.sh BASE_REF [OUT_DIR]}
out=${2:-results/ci}
cd "$(dirname "$0")/.."
root=$PWD

base_src=$(mktemp -d)
cleanup() { git worktree remove --force "$base_src" 2>/dev/null || true; rm -rf "$base_src"; }
trap cleanup EXIT
git worktree add --detach --force "$base_src" "$base_ref" >/dev/null

cmake -S . -B build -G Ninja >/dev/null
ninja -C build
cmake -S "$base_src" -B build-base -G Ninja -DDWH_BUILD_TESTS=OFF >/dev/null
ninja -C build-base worker

# The harness and suite always come from the change under test.
set +e
./build/dwh run --config configs/gate.yaml --out "$out" \
  --baseline "$root/build-base/worker" --candidate "$root/build/worker"
code=$?
set -e
[[ -n ${GITHUB_STEP_SUMMARY:-} && -f $out/report.md ]] && cat "$out/report.md" >>"$GITHUB_STEP_SUMMARY"
if [[ $code -eq 2 ]]; then
  # "Cannot tell" is not a regression. Say so and let a person decide.
  echo "::warning::Performance result inconclusive on this runner. See the report."
  exit 0
fi
exit $code
