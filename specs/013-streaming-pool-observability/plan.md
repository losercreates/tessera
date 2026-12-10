# Implementation Plan: Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability

**Branch**: `013-streaming-pool-observability` | **Date**: 2026-12-10 | **Spec**: [spec.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/spec.md)  
**Input**: Feature specification from `/specs/013-streaming-pool-observability/spec.md`

## Summary

Upgrade Tessera's upstream data plane, semantic cache filtering, and observability:
1. Add per-provider HTTP/TLS keep-alive connection pooling (`UpstreamConnectionPool`) with idle expiration and single-retry stale-socket recovery to `HttpUpstreamClient`.
2. Add true incremental SSE/chunked upstream streaming (`ExecuteStream` / `CompleteStream`) wired through `FailoverRouter`, `ModelRouter`, `CachedCompletionBackend`, `GatewayServer`, and `HttpServer` so `stream=true` forwards token deltas incrementally without full-body buffering.
3. Harden `RediSearchVectorStore::Search` and `MockVectorIndex::Search` with `@model:{<escaped_model>}` KNN pre-filtering and explicit `"score"` in `FT.SEARCH ... RETURN 4 prompt response model score`.
4. Add W3C `traceparent` parsing/propagation and bounded per-model / per-tenant Prometheus metrics to `TelemetryRegistry`, plus live `redis-stack-server` integration verification in `.github/workflows/ci.yml`.

## Technical Context

**Language/Version**: C++20 (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`)  
**Primary Dependencies**: OpenSSL (TLS + SHA-256), POSIX sockets (`poll`/`getaddrinfo`), optional gRPC/Protobuf, optional ONNX Runtime  
**Storage**: Redis Stack (`RediSearch` HNSW cosine index + Redis Lua rate-limiter)  
**Testing**: `gtest_compat` via CTest (`unit_tests`, `integration_tests`, `concurrency_test`, `ratelimit_concurrency_test`) under Debug + ASan/UBSan and GCC Release  
**Target Platform**: Linux (`x86_64` Ubuntu 24.04, GitHub Actions CI + Docker)  
**Performance Goals**: First streamed delta delivered within 25 ms of upstream emission; >= 90% keep-alive socket reuse on sequential warm requests; `evaluation_harness` >= 80% p95 latency reduction, >= 25% token savings, < 500 MB RSS  
**Constraints**: Zero compiler warnings; strict C++20 RAII (no raw owning pointers); no raw secret keys in Prometheus labels; ASan/UBSan clean

## Constitution Check

*GATE: Must pass before Phase 0 research. Re-check after Phase 1 design.*

- **I. Modern C++20 Architecture & Async Concurrency**: PASS — RAII `ScopedFd` / `SSL*` wrappers in `UpstreamConnectionPool`, non-buffered incremental `ExecuteStream` callback delivery.
- **II. Determinism, Reliability & Fault-Tolerant Routing**: PASS — Stale keep-alive socket retry-once + circuit-breaker integration preserved on stream abort.
- **III. Embedded Local Semantic Inference & Two-Tier Caching**: PASS — `@model:{...}` tag filtering prevents cross-model false hits while keeping < 20 ms semantic lookup.
- **IV. Strict Quality Gate & Testing Mandate**: PASS — Unit, loopback TLS/keep-alive/streaming, model-filter, traceparent, and live Redis Stack CI integration tests under ASan/UBSan.
- **V. CI/CD Reproducibility, Tooling & Observability**: PASS — W3C `traceparent` + Prometheus metrics preserving `scripts/verify_metrics_format.sh` and adding live Redis Stack CI verification.

## Project Structure

### Documentation (this feature)

```text
specs/013-streaming-pool-observability/
├── plan.md
├── research.md
├── data-model.md
├── quickstart.md
├── contracts/
│   └── streaming_pool_observability_contract.md
└── tasks.md             # Created by /speckit-tasks
```

### Source Code (repository root)

```text
include/tessera/
├── backend/
│   ├── completion_backend.hpp     # CompleteStream default method
│   └── upstream_client.hpp        # UpstreamStreamCallback, ExecuteStream, pool stats
├── cache/
│   └── vector_store.hpp           # Search(..., model_filter), EscapeRediSearchTag
├── common/
│   ├── correlation.hpp            # TraceContext / W3C traceparent parser & generator
│   └── types.hpp                  # ChatCompletionRequest::traceparent
├── routing/
│   └── circuit_types.hpp          # UpstreamRequest::traceparent
├── server/
│   └── http_server.hpp            # StreamWriter / incremental SSE helper
└── telemetry/
    └── telemetry_registry.hpp     # Per-model / bounded per-tenant metrics

src/
├── backend/upstream_client.cpp    # UpstreamConnectionPool, chunked/keep-alive, ExecuteStream
├── cache/
│   ├── semantic_cache.cpp         # Pass request model into vector_store->Search
│   └── vector_store.cpp           # @model:{...} KNN filter + RETURN 4 ... score
├── common/correlation.cpp         # Parse/Generate W3C traceparent
├── routing/
│   ├── failover_router.cpp        # CompleteStream passthrough
│   └── model_router.cpp           # CompleteStream passthrough
├── cache/cached_backend.cpp       # CompleteStream passthrough + cache-hit SSE synthesis
├── server/
│   ├── gateway_server.cpp         # ProcessRequestStream + traceparent + tenant metrics
│   └── http_server.cpp            # Parse traceparent + incremental SSE chunk forwarding
└── telemetry/telemetry_registry.cpp

tests/
├── unit/
│   ├── test_vector_store.cpp      # EscapeRediSearchTag + MockVectorIndex model filter
│   └── test_json.cpp              # W3C traceparent parser/generator unit tests
└── integration/
    ├── test_security_hardening.cpp
    └── test_streaming_pool_observability.cpp  # Keep-alive reuse, stale retry, live SSE stream, traceparent, live Redis Stack

.github/workflows/ci.yml           # Run live Redis Stack integration check
```

## Post-Design Constitution Check

All 5 Constitution principles remain satisfied with zero unjustified deviations. Ready for `/speckit-tasks`.
