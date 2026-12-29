# Distributed workload test harness

Runs a baseline and a candidate build of a distributed worker under the same load, injects failures,
and rejects the candidate if it loses, duplicates or corrupts work, or gets measurably slower.

C++20 · gRPC · Docker · Linux · macOS

```mermaid
flowchart LR
  C[suite.yaml] --> L[Load generator]
  subgraph Harness
    L --> P[Fault proxy]
    F[Fault timeline] --> P
    G[Ledger] --> V[Validator]
    O[Oracle] --> V
    V --> R[Gates and report]
  end
  P --> W[Workers 0..N]
  F -- kill, freeze, throttle --> W
  W -- idempotent commits --> G
```

Unit tests check individual parts. This checks what they miss: tail latency, crashes between storing a
result and reporting it, duplicate writes, lost results, memory leaks and retry storms.

Sample result for a build where 2% of requests stall for 40 ms. The median looks fine; p99 does not:

| Metric | Baseline | Candidate | Change | 90% interval | Limit | Result |
|---|---:|---:|---:|---:|---:|---|
| p50_ms | 2.14 | 2.15 | +5.8% | +1.4% to +10.4% | +15% | PASS |
| p95_ms | 4.12 | 4.98 | +18.4% | +10.8% to +26.5% | +20% | INCONCLUSIVE |
| p99_ms | 5.29 | 42.55 | +675.4% | +630.6% to +723.1% | +35% | FAIL |
| cpu_ms_per_request | 1.34 | 1.34 | +3.3% | +0.1% to +6.6% | +10% | PASS |
| rss_growth_bytes_per_request | 1192 | 1705 | +630 | +128 to +1131 | +4096 | PASS |

Baseline and candidate are medians over the rounds. Change is averaged over paired rounds, so it can
differ slightly from the ratio of the two medians.

[docs/DESIGN.md](docs/DESIGN.md) explains the decisions behind it.

## Run it

Ubuntu 24.04:

```bash
sudo apt-get install g++ cmake ninja-build pkg-config libgrpc++-dev libprotobuf-dev \
  protobuf-compiler protobuf-compiler-grpc libyaml-cpp-dev nlohmann-json3-dev libgtest-dev
cmake -S . -B build -G Ninja && ninja -C build
ctest --test-dir build

./build/dwh run --config configs/gate.yaml              # full suite, about 3 minutes
./build/dwh run --config configs/gate.yaml --only steady \
  --candidate "./build/worker_mutant --mutant tail_latency"   # a build that must fail
```

macOS, natively:

```bash
brew install cmake ninja pkgconf grpc protobuf yaml-cpp nlohmann-json googletest
cmake -S . -B build -G Ninja && ninja -C build
ctest --test-dir build
./build/dwh run --config configs/gate.yaml
```

Linux is the reference for performance results; see [macOS](#macos) for what differs.

Windows, or Linux results on any machine: build and run inside the dev image.

```bash
docker build --target dev -t dwh-dev .
docker run --rm -v "$PWD/results:/src/results" dwh-dev ./build/dwh run --config configs/gate.yaml
```

The `-v` part keeps the report in `results/` on your machine after the container exits. Do not use
`configs/docker.yaml` this way: it starts containers of its own and needs a Linux host.

Exit codes: `0` pass, `1` fail, `2` inconclusive, `3` invalid measurement, `4` harness error, `64` bad
config. Each run writes `report.md`, `report.json`, worker logs and one `requests.csv` per run.

## Suites

| File | Purpose |
|---|---|
| `configs/gate.yaml` | Pull-request suite: latency, throughput and eight failure scenarios |
| `configs/worker_failure.yaml` | 8 workers, 100,000 tasks, one worker lost at 60 s (5 minutes) |
| `configs/coordinated_omission.yaml` | The same freeze measured by closed and open loops |
| `configs/docker.yaml` | Containers with cgroup limits (Linux host) |

## What it checks

**Always, in every run:** nothing acknowledged is missing, nothing takes effect twice, every output
matches the oracle, no worker exits on its own.

**Statistically, against the baseline:** p50, p95, p99, CPU per request, memory growth per request,
saturation throughput.

**As limits in failure scenarios:** error rate, recovery time, retries per request, writes per request.

**About itself:** a run is `INVALID`, not a pass, if the load generator fell behind, a fault had no
visible effect, or the baseline is broken.

## Testing the harness

`scripts/seeded_bugs.sh` runs workers with one planted bug each. The harness must reject each for the
right reason and must not reject the correct worker.

| Planted bug | Caught by |
|---|---|
| 2% of requests stall 40 ms | p99 gate (p50 stays within its limit) |
| Occasional crash | unexpected exit |
| Wrong output, about 1 in 500 | oracle comparison |
| 24 KB leaked per request | memory slope gate |
| New idempotency key per write | duplicate effects in four fault scenarios |
| Acknowledges after a failed write | lost outputs during a storage outage |
| Retries without backoff | writes per request during a storage outage |

## Faults

`kill`, `kill_after_commit`, `stall_commit`, `pause`, `cpu_throttle`, `memory_limit`, `latency`,
`partition`, `connection_reset`, `storage_error`, `storage_latency`, `duplicate_delivery`. All act from
outside the worker, so any binary that implements `proto/dwh.proto` and accepts `--listen`, `--id`,
`--threads` and `--ledger` can be tested unmodified.

## macOS

Every fault and every correctness check works natively. These do not:

| Not supported | What happens |
|---|---|
| `workers.cpus` | Config error. macOS cannot pin a process to CPUs |
| `launcher: docker` | Error when the run starts. It needs a Linux host |

Compare builds for performance on Linux. A Mac moves work between fast and efficient cores and changes
speed with heat and power source, so use native timing results as a first look only.

Memory is the physical footprint instead of the resident size, so absolute values differ from Linux.
Workers are started with `MallocLargeCache=0` so that memory they free is returned to the system, as it is
on Linux. Set the variable yourself to override it. [docs/DESIGN.md](docs/DESIGN.md#platforms) has the reasons.

To run the unit tests with sanitizers, turn off one check that gives false reports because the Homebrew
libraries are not built with AddressSanitizer:

```bash
export ASAN_OPTIONS=detect_container_overflow=0
cmake -S . -B build-asan -G Ninja -DDWH_SANITIZE=address,undefined && ninja -C build-asan
ctest --test-dir build-asan
```

## CI

Every push builds and runs the unit tests on Linux and macOS, and the fault scenarios on macOS.
Performance is never gated on the macOS runners. A macOS scenario that could not be measured
(`INVALID`) is attempted up to three times; a failure is never retried. Pull requests also build the base commit on the same runner
and compare the two there (`.github/workflows/ci.yml`). Inconclusive results warn instead of blocking. Shared runners are noisy: run
`dwh run --aa` (baseline against itself) a few times there and widen any gate that does not pass.

## Limits

- One host. Workers are processes or containers, not separate machines.
- The harness shares CPUs with the workers. Use `workers.cpus` to pin workers on larger machines.
- p99 from 1,500 requests rests on 15 of them. Raise `requests` before tightening that gate.
