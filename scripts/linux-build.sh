#!/usr/bin/env bash
# Builds the SDK and runs its tests on Linux, in Docker. CI runs this too.
#
#   scripts/linux-build.sh                     with GCC
#   scripts/linux-build.sh address,undefined   with Clang and these sanitizers
#   scripts/linux-build.sh thread
set -euo pipefail

sanitize="${1:-}"
compiler=g++
# GCC cannot compile Abseil with the undefined sanitizer.
if [ -n "$sanitize" ]; then compiler=clang++; fi

root="$(cd "$(dirname "$0")/.." && pwd)"
image=featurehub-cpp-linux-build
docker build --pull -t "$image" - < "$root/scripts/linux.Dockerfile"

# The source is read-only, and the build stays in the container. The sanitizers
# need to turn off address randomisation and to trace their own process.
docker run --rm --init \
  --security-opt seccomp=unconfined --cap-add SYS_PTRACE \
  -v "$root:/src:ro" -e JOBS -e CXX="$compiler" -e SANITIZE="$sanitize" \
  "$image" bash -euc '
    . /etc/os-release && echo "$PRETTY_NAME, $($CXX --version | head -1)"
    jobs="${JOBS:-$(nproc)}"
    cmake -S /src -B /build -DFEATUREHUB_SANITIZE="$SANITIZE"
    cmake --build /build -j "$jobs"
    ctest --test-dir /build -j "$jobs" --output-on-failure'
