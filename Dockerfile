# syntax=docker/dockerfile:1
FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates cmake gcc libc6-dev make \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY include/ include/
COPY src/ src/
COPY tests/ tests/
COPY tools/ tools/
RUN cmake -S . -B /tmp/forge-build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build /tmp/forge-build --target forge --parallel 2

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates curl socat \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system --gid 10001 forge \
    && useradd --system --uid 10001 --gid forge --home-dir /nonexistent --shell /usr/sbin/nologin forge
COPY --from=build --chown=forge:forge /tmp/forge-build/forge /usr/local/bin/forge
COPY --chmod=0755 scripts/forge_with_management_bridge.sh /usr/local/bin/forge-with-management-bridge
USER forge:forge
EXPOSE 8080
STOPSIGNAL SIGTERM
HEALTHCHECK --interval=15s --timeout=3s --start-period=10s --retries=3 \
    CMD curl --fail --silent --show-error --max-time 2 http://127.0.0.1:8081/api/status > /dev/null || exit 1
ENTRYPOINT ["/usr/local/bin/forge"]
