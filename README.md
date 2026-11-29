# Forge

Forge is a high-performance TCP server framework written in C, built from the ground up to explore systems programming, networking, event-driven I/O, and scalable server architecture.

The project is being developed incrementally, with a focus on clean separation between networking, connections, event handling, and application-level protocols.

## Current Status

Forge runs a non-blocking Linux TCP server with an `epoll` event loop,
buffered I/O, and a length-prefixed binary protocol. The server defaults to
TCP port 8080 and supports up to 1,024 active game connections.

The management API and dashboard listen on
[127.0.0.1:8081](http://127.0.0.1:8081/). The API exposes status, metrics,
connections, logs, an SSE feed, and server controls. Set
`FORGE_MANAGEMENT_TOKEN` before startup to require a bearer token on the API.
Use the dashboard token input or send the `Authorization: Bearer` header from
a local client. Tokens may contain up to 127 printable ASCII characters
without spaces.

See the [milestone audit](docs/audit-14ede57.md) for coverage, open roadmap
items, and reproducible load benchmarks.

## Architecture

```text
                    Forge Server
                         |
                         v
                  +--------------+
                  |   Event Loop |
                  |    epoll     |
                  +------+-------+
                         |
              +----------+----------+
              |                     |
              v                     v
         EPOLLIN                EPOLLOUT
              |                     |
              v                     v
      +---------------+     +---------------+
      | Client Handler|     | Client Handler|
      +-------+-------+     +-------+-------+
              |                     |
              v                     v
      +---------------+     +---------------+
      |   Connection  |     | Output Buffer |
      |  Input Buffer |     +---------------+
      +-------+-------+
              |
              v
      +---------------+
      | Message Frame |
      |    Parser     |
      +---------------+
```
