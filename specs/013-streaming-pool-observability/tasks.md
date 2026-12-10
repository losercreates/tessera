# Tasks: Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability

**Input**: Design documents from `/specs/013-streaming-pool-observability/`  
**Prerequisites**: [plan.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/plan.md) (required), [spec.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/spec.md) (required), [research.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/research.md), [data-model.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/data-model.md), [streaming_pool_observability_contract.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/contracts/streaming_pool_observability_contract.md), [quickstart.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/quickstart.md)

**Tests**: Explicitly requested per specification (`FR-010`) and Constitution Principle IV (unit tests, loopback TLS keep-alive & streaming tests, live Redis Stack CI verification, and ASan/UBSan cleanliness).

**Organization**: Tasks are grouped by user story (`US1` -> `US2` -> `US3`) so each increment is independently buildable and testable.

## Format: `[ID] [P?] [Story] Description`

- **[P]**: Can execute in parallel (different files, no dependencies on incomplete tasks)
- **[Story]**: User story label (`US1`, `US2`, `US3`)

---

## Phase 1: Setup (Test Target & Request Context Fields)

- [ ] T001 Register `tests/integration/test_streaming_pool_observability.cpp` in `integration_tests` in `CMakeLists.txt`
- [ ] T002 [P] Add `std::string traceparent` field to `ChatCompletionRequest` in `include/tessera/common/types.hpp` and `UpstreamRequest` in `include/tessera/routing/circuit_types.hpp`

---

## Phase 2: User Story 1 - Incremental Streaming & Upstream Connection Reuse (Priority: P1) 🎯 MVP

**Goal**: Add per-provider HTTP/TLS keep-alive connection pooling (`UpstreamConnectionPool`) with stale-socket retry and true incremental SSE/chunked upstream streaming (`ExecuteStream` / `CompleteStream`) through `GatewayServer` and `HttpServer`.

**Independent Test**: Run `test_streaming_pool_observability.cpp` against a loopback server verifying >= 90% connection reuse, transparent retry on remote idle close, and first SSE chunk arrival within 25 ms of delayed upstream emission.

- [ ] T003 [P] [US1] Add `UpstreamStreamCallback` and virtual `ExecuteStream` (defaulting to `Execute` + chunk synthesis) on `IUpstreamClient` / `HttpUpstreamClient` in `include/tessera/backend/upstream_client.hpp` and `StreamChunkCallback` + virtual `CompleteStream` on `ICompletionBackend` in `include/tessera/backend/completion_backend.hpp`
- [ ] T004 [US1] Implement thread-safe `UpstreamConnectionPool` (idle TTL, max idle per provider, `Connection: keep-alive`, `Content-Length`/`Transfer-Encoding: chunked` framing, stale-socket single retry) and `HttpUpstreamClient::ExecuteStream` in `src/backend/upstream_client.cpp` (depends on T002, T003)
- [ ] T005 [US1] Propagate `CompleteStream` across `FailoverRouter` (`include/tessera/routing/failover_router.hpp`, `src/routing/failover_router.cpp`), `ModelRouter` (`include/tessera/routing/model_router.hpp`, `src/routing/model_router.cpp`), `RateLimitedBackend` (`include/tessera/ratelimit/rate_limited_backend.hpp`, `src/ratelimit/rate_limited_backend.cpp`), and `CachedCompletionBackend` (`include/tessera/cache/cached_backend.hpp`, `src/cache/cached_backend.cpp`) (depends on T003)
- [ ] T006 [US1] Wire incremental SSE chunk flushing in `HttpServer` (`include/tessera/server/http_server.hpp`, `src/server/http_server.cpp`) and streaming backend dispatch in `GatewayServer` (`include/tessera/server/gateway_server.hpp`, `src/server/gateway_server.cpp`) (depends on T004, T005)
- [ ] T007 [P] [US1] Add unit tests covering `UpstreamConnectionPool` reuse, idle expiration, and chunked framing edge cases in `tests/unit/test_mock_backend.cpp` (depends on T004)
- [ ] T008 [US1] Add loopback keep-alive reuse, remote-close stale-socket retry, and delayed-chunk incremental `stream=true` timing integration tests in `tests/integration/test_streaming_pool_observability.cpp` (depends on T001, T006)

**Checkpoint**: User Story 1 (MVP) complete. Incremental streaming and upstream keep-alive connection pooling work end-to-end.

---

## Phase 3: User Story 2 - Model-Scoped RediSearch KNN Lookups & Live Redis Stack CI Verification (Priority: P1)

**Goal**: Restrict semantic KNN searches by `@model:{<escaped_model>}`, explicitly include `"score"` in `FT.SEARCH ... RETURN`, and verify against live `redis-stack-server` in CI.

**Independent Test**: Store identical prompts under two model tags, verify zero cross-model false hits, and run the env-gated live Redis Stack test in CI.

- [ ] T009 [US2] Add `EscapeRediSearchTag(std::string_view)` and `model_filter` parameter to `ISemanticCacheStore::Search`, `MockVectorIndex::Search`, and `RediSearchVectorStore::Search` (`(@model:{<escaped_model>})=>[KNN 1 @vector $vec AS score]` + `RETURN 4 prompt response model score`) in `include/tessera/cache/vector_store.hpp` and `src/cache/vector_store.cpp`, and pass `request.model` from `src/cache/semantic_cache.cpp`
- [ ] T010 [P] [US2] Add unit tests verifying `EscapeRediSearchTag` (with `/`, `.`, `-`, `:`) and `MockVectorIndex` cross-model isolation in `tests/unit/test_vector_store.cpp` (depends on T009)
- [ ] T011 [US2] Add loopback and `TESSERA_LIVE_REDIS_HOST`-gated live Redis Stack integration tests verifying model-filtered `FT.SEARCH`, `"score"` return field, `HSET`+`EXPIRE`, `EVALSHA`/`NOSCRIPT`, and `SCAN`+`DEL` in `tests/integration/test_streaming_pool_observability.cpp` (depends on T001, T009)
- [ ] T012 [P] [US2] Add live `redis-stack-server` integration verification step (`TESSERA_LIVE_REDIS_HOST=127.0.0.1 TESSERA_LIVE_REDIS_PORT=6379`) to `.github/workflows/ci.yml` (depends on T011)

**Checkpoint**: User Story 2 complete. Semantic cache hits are strictly model-scoped and verified against live Redis Stack in CI.

---

## Phase 4: User Story 3 - W3C `traceparent` Propagation & Per-Model/Per-Tenant Telemetry (Priority: P2)

**Goal**: Parse/generate W3C `traceparent` headers, propagate them to upstream requests, and expose per-model and bounded per-tenant Prometheus metrics.

**Independent Test**: Send requests with/without `traceparent` using distinct API keys/models and assert forwarded upstream headers and labeled `/metrics` output.

- [ ] T013 [P] [US3] Implement `TraceContext` W3C `traceparent` parser, validator, and generator in `include/tessera/common/correlation.hpp` and `src/common/correlation.cpp`, parse incoming `traceparent` in `src/server/http_server.cpp` / `src/server/gateway_server.cpp`, and forward `traceparent` header in `src/backend/upstream_client.cpp` (depends on T002)
- [ ] T014 [P] [US3] Extend `TelemetryRegistry` with per-model and bounded per-tenant (`key_<hex>` / `"anonymous"`) request/cache-hit/latency metrics while preserving all existing Prometheus metric names in `include/tessera/telemetry/telemetry_registry.hpp`, `src/telemetry/telemetry_registry.cpp`, and `src/server/gateway_server.cpp`
- [ ] T015 [P] [US3] Add unit tests for W3C `traceparent` parsing, CRLF rejection, and generation in `tests/unit/test_json.cpp` (depends on T013)
- [ ] T016 [US3] Add integration tests verifying `traceparent` upstream forwarding and per-model/per-tenant `/metrics` exposition in `tests/integration/test_streaming_pool_observability.cpp` (depends on T013, T014)

**Checkpoint**: User Story 3 complete. End-to-end trace propagation and multi-tenant Prometheus metrics are verified.

---

## Phase 5: Polish & Full Verification

- [ ] T017 [P] Update [quickstart.md](file:///home/mayukh/projects/tessera/specs/013-streaming-pool-observability/quickstart.md) status and verified results after running validation scenarios
- [ ] T018 Compile all targets under Debug + ASan/UBSan (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) with 0 warnings, run `ctest --test-dir build --output-on-failure --parallel $(nproc)`, `bash scripts/verify_metrics_format.sh`, and `./build/evaluation_harness --queries=1000 --threads=4` + `python3 scripts/verify_ci_gates.py`

---

## Dependencies & Execution Order

- **Phase 1 (`T001`–`T002`)**: Unblocks `US1` and `US3`.
- **Phase 2 (`US1`: `T003`–`T008`)**: MVP — incremental streaming and keep-alive connection pooling.
- **Phase 3 (`US2`: `T009`–`T012`)**: Independent of `US1`; can run in parallel after `T001`.
- **Phase 4 (`US3`: `T013`–`T016`)**: Depends on `T002`; `T014` is independent.
- **Phase 5 (`T017`–`T018`)**: Final full-suite verification under ASan/UBSan.
