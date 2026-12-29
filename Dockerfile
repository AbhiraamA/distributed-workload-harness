# Targets:
#   worker  runtime image of the reference worker (default)
#   mutant  the same with seeded bugs, for testing the harness
#   dev     toolchain plus source: build and run everything inside it
FROM ubuntu:24.04 AS toolchain
RUN apt-get update && apt-get install -y --no-install-recommends \
      g++ cmake ninja-build pkg-config git ca-certificates \
      libgrpc++-dev libprotobuf-dev protobuf-compiler protobuf-compiler-grpc \
      libyaml-cpp-dev nlohmann-json3-dev libgtest-dev \
    && rm -rf /var/lib/apt/lists/*

FROM toolchain AS dev
WORKDIR /src
COPY . .
RUN cmake -S . -B build -G Ninja && ninja -C build

FROM ubuntu:24.04 AS runtime
RUN apt-get update && apt-get install -y --no-install-recommends \
      libgrpc++1.51t64 libprotobuf32t64 \
    && rm -rf /var/lib/apt/lists/*
USER nobody
EXPOSE 50051

FROM runtime AS mutant
COPY --from=dev /src/build/worker_mutant /usr/local/bin/worker_mutant
ENTRYPOINT ["worker_mutant"]

FROM runtime AS worker
COPY --from=dev /src/build/worker /usr/local/bin/worker
ENTRYPOINT ["worker"]
