# The todo-server example, which the end-to-end tests run against.
FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ cmake make ca-certificates libcurl4-openssl-dev libpcre2-dev
COPY . /src
RUN cmake -S /src -B /build -DCMAKE_BUILD_TYPE=Release \
      -DFEATUREHUB_BUILD_TESTS=OFF -DFEATUREHUB_LOCAL_YAML=OFF \
 && cmake --build /build --target todo_server -j 8

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates libcurl4t64 libpcre2-16-0 && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/examples/todo-server/todo_server /usr/local/bin/
USER nobody
EXPOSE 8099
CMD ["todo_server"]
