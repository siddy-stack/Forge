# Forge milestone audit

Audited [`14ede57ec8d974534a7fb7c67cdf155179dc2356`](https://github.com/siddy-stack/Forge/commit/14ede57ec8d974534a7fb7c67cdf155179dc2356) against the project planning roadmap and [Forge Audit run 46237753926](https://github.com/siddy-stack/Forge/actions/runs/46237753926). The run checked out the pinned SHA in both jobs. Its static-analysis job built Forge and ran six unit executables. Its sanitizer job built the targets but ran only `forge_protocol_test`. The static-analysis log contains eight emitted clang-tidy diagnostics across six source lines. Both jobs passed. See the [static-analysis job](https://github.com/siddy-stack/Forge/actions/runs/46237753926/job/141267439569) and the [sanitizer job](https://github.com/siddy-stack/Forge/actions/runs/46237753926/job/141267439741).

| Milestone | Evidence on the feature branch | Outstanding gaps |
| --- | --- | --- |
| M1 · Server lifecycle | The management integration suite verifies SIGINT, management stop, and live client cleanup. Release and sanitized protocol smoke runs verified SIGTERM and clean exit. | Queued application writes are closed during shutdown. There is no configured drain interval or CI test for SIGTERM with pending writes. |
| M2 · Connection lifecycle and robustness | Connection, manager, and handler units cover states, teardown, the 1,024-connection cap, idle-time calculation, fragmentation, output flush, and epoll interest changes. The live protocol client passed fragmented and coalesced frame tests. Both overload tiers exercised the cap. | Full 60-second idle eviction and prolonged output backpressure still need live integration coverage. |
| M3 · Observability and metrics | Metrics and management units cover counters and API serialization. The benchmark checks protocol counters, admissions and rejections, and that connections drain after clients close. | Roadmap counters are implemented. The audit did not exercise every counter transition under load. |
| M4 · Management HTTP API | The management unit suite covers status, metrics, connection list and detail, logs, and error serialization. The live suite exercises authorized and unauthorized requests, request validation, and controls. | The interface is loopback-only. HTTP/1.x management requests carry no body and ordinary responses close the connection. |
| M5 · Real-time GUI updates | The live SSE test receives `metrics`, `connection_opened`, and `message_received`. Existing publisher paths also include `connection_closed`, `protocol_error`, and `server_warning`. A stream-capacity test verifies room for an ordinary HTTP request. | A pending SSE write can cause later events to be skipped. The token-configured dashboard uses polling and the HTTP integration suite does not automate browser rendering. |
| M6 · Structured logging | Management unit tests cover retrieval and JSON escaping. Entries contain uptime, level, component, and message in a 64-entry ring. | Runtime call sites mostly use the default INFO/server recorder. Logs are in memory and there is no durable sink or dedicated ring-wrap test. |
| M7 · Admin controls | Live tests verify pause/resume, authorized disconnect, and stop with a connected client. Pause removes the game listener from epoll, and a pending disconnect checks the original connection ID before acting. | Config reload remains unimplemented. |
| M8 · Management security | The listener is loopback-only. Tests verify bearer protection, origin and host validation, invalid token rejection, malformed framing, idle request expiry, and reserved HTTP capacity. | Bearer auth remains opt-in for local use. TLS, per-principal rate limiting, and scoped credentials are absent. Remote exposure remains outside the milestone evidence. |
| M9 · Load testing | The benchmark drives 100, 1,000, 5,000, and 10,000 connection attempts and runs validated PING/PONG workloads on 100 and 1,000 sockets. | Forge admits at most 1,024 live clients. Overload tiers exercise rejection. The PING/PONG client has one exchange in flight across all sockets, so concurrent message capacity, WAN performance, and long-running stability remain unmeasured. |

## Changes and validation

- Fixed four arithmetic precedence diagnostics in the two clock helpers, the swappable log arguments, and three management diagnostics covering routing complexity, descriptor conversion, and swappable command outputs. The internal executable's unused `forge_log_write` function now takes the component before the level.
- Management requests are bounded and validate request lines, header boundaries, local host and origin, and the complete disconnect path. No-body routes reject request bodies and ambiguous framing. The dashboard shell is public on loopback so it can present the token prompt, while data, streams, and controls require a token when one is configured.
- CTest runs all six unit executables. GCC 14.2 Debug and Release passed, and Clang 19.1.7 ASan/UBSan passed. The live management suite and fragmented/coalesced binary protocol smoke tests passed against Release and sanitizer builds.
- The local audit completed with clang-tidy 21.1.6, clang-format 19.1.7, and cppcheck 2.17.1. Clang-tidy emitted zero project warnings.
- Local LeakSanitizer exited with a runtime restriction. Local ASan runs set `detect_leaks=0`. The CI job keeps `detect_leaks=1` and makes UBSan failures fatal.

## Reproduce

```bash
bash scripts/audit.sh
python3 tests/test_management_http.py build/forge -v

cmake -S . -B build-sanitizer -DCMAKE_BUILD_TYPE=Debug -DFORGE_ENABLE_SANITIZERS=ON
cmake --build build-sanitizer --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build-sanitizer --output-on-failure

cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel
ctest --test-dir build-release --output-on-failure
python3 tools/benchmark.py build-release --repeats 3
```

The benchmark uses Linux, Python 3, free loopback ports 8080 and 8081, and a soft file-descriptor limit of at least 10,032. It starts a fresh Forge process per sample and sends its ordinary stdout to `/dev/null`. The admission test keeps completed TCP connections open until after reading management metrics. TCP connects, client-side connect errors, and server-side rejections are counted separately. Message throughput measures the timed request/response phase. CPU covers the full workload measured through Linux process accounting, including connection setup for PING/PONG. Very short trials can fall below the CPU clock tick. Peak RSS is the server process high-water mark and excludes kernel socket memory.

## Load results

Three GCC 14.2 Release runs per workload on Linux 6.18.57 x86-64, AMD EPYC 9V74, with nine CPUs visible and an open-file limit of 16,384. The admission driver used batches of 32 and a 250 ms completion window per batch. Counts show the range across repetitions and rates, CPU, RSS, and latency show medians. The [raw benchmark data](benchmarks-14ede57.jsonl) includes every sample.

| TCP attempts | TCP completed | Client connect errors | Forge admitted | Forge rejected | TCP connects/s | Admissions/s | Server CPU (% of one core) | Peak RSS (KiB) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 100 | 0 | 100 | 0 | 82,340 | 66,145 | 0.00 | 3,036 |
| 1,000 | 845–919 | 81–155 | 845–919 | 0 | 328 | 328 | 0.63 | 12,828 |
| 5,000 | 4,554–4,784 | 216–446 | 1,024 | 3,530–3,760 | 663 | 149 | 0.77 | 14,212 |
| 10,000 | 9,494–9,701 | 299–506 | 1,024 | 8,470–8,677 | 936 | 100 | 1.27 | 14,216 |

Every admitted client stayed connected until the harness closed it, and Forge then returned to zero active connections. A batch can exceed the listener backlog of 16. The completion window and backlog can affect TCP connect counts and rates, so the rates describe this arrival pattern and environment.

| Connected sockets | Exchanges per run | Exchanges/s | p50 / p95 / p99 (µs) | Server CPU (% of one core) | Peak RSS (KiB) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 10,000 | 46,501 | 19 / 27 / 55 | 59.72 | 2,816 |
| 1,000 | 100,000 | 46,747 | 20 / 25 / 57 | 13.55 | 13,568 |

All 330,000 PING/PONG exchanges completed with their matching response ID. The six message trials recorded zero client message errors, server protocol errors, or server rejections.
