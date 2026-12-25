# What scripts/linux-build.sh builds in. "latest" is Ubuntu's current LTS, which
# is updated regularly; the script pulls it each time.
FROM ubuntu:latest
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
       ca-certificates clang cmake g++ git libclang-rt-dev \
       libcurl4-openssl-dev libpcre2-dev make memcached redis-server \
    && rm -rf /var/lib/apt/lists/*
