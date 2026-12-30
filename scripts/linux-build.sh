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
    # For the tests of the stores.
    redis-server --port 6379 --save "" --daemonize yes >/dev/null
    memcached -u nobody -l 127.0.0.1 -p 11211 -d
    export TEST_REDIS=127.0.0.1:6379 TEST_MEMCACHE=127.0.0.1:11211
    ctest --test-dir /build -j "$jobs" --output-on-failure'
