# Build container with the package set CI used, so `make build` on a stock
# host needs only make + Docker, no sudo.
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build pkg-config python3 python3-yaml git ca-certificates \
      protobuf-compiler protobuf-compiler-grpc libprotobuf-dev libgrpc++-dev \
      libyaml-cpp-dev libgtest-dev libgmock-dev libssl-dev duktape-dev libcurl4-openssl-dev \
 && rm -rf /var/lib/apt/lists/*
