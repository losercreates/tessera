# Feature Specification: Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability

**Feature Branch**: `013-streaming-pool-observability`  
**Created**: 2026-12-10  
**Status**: Draft  
**Input**: User description: "Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability: Extend HttpUpstreamClient with per-provider TLS/TCP keep-alive connection pooling (idle timeout, thread-safe checkout/return, and automatic stale-socket retry) and true chunked/SSE streaming callbacks (ExecuteStream) so GatewayServer and HttpServer forward upstream token deltas incrementally on stream=true requests without buffering full responses. Harden RediSearchVectorStore::Search to explicitly include "score" in FT.SEARCH RETURN fields and filter KNN lookups by @model:{...} tag so semantic cache hits match the requested model. Add W3C traceparent correlation propagation and per-model/per-tenant latency & cache-hit Prometheus labels to TelemetryRegistry, wire live redis-stack-server integration verification into CI, and validate all additions under unit, loopback streaming/TLS, concurrency, and ASan/UBSan tests."

## User Scenarios & Testing *(mandatory)*

### User Story 1 - Incremental Streaming & Upstream Connection Reuse (Priority: P1)

As an AI application client sending streaming chat completion requests (`stream=true`), I receive token deltas incrementally as the upstream provider generates them rather than waiting for the full response to buffer, while non-streaming and streaming calls reuse warm upstream connections to avoid repeated handshake latency.

**Why this priority**: End-to-end incremental streaming eliminates perceived time-to-first-token (TTFT) stalls on long generations, and connection reuse removes per-request handshake overhead on every cache miss.

**Independent Test**: Send a `stream=true` request through the gateway backed by a loopback provider emitting delayed token chunks, verify the first chunk arrives at the client before the final chunk is sent by the provider, and verify multiple sequential requests reuse a single persistent upstream connection.

**Acceptance Scenarios**:

1. **Given** a streaming completion request (`stream=true`) that misses the cache, **When** the upstream provider emits token chunks separated by 50 ms delays, **Then** the gateway forwards each delta incrementally to the client as it arrives without buffering the entire response.
2. **Given** an upstream provider with an idle warm connection in the pool, **When** a subsequent completion request is routed to that provider within the idle timeout window, **Then** the request reuses the existing connection without opening a new TCP/TLS session.
3. **Given** a pooled upstream connection that was closed remotely by the provider while idle, **When** a new request checks out that connection and fails on initial write/read, **Then** the client transparently discards the stale connection and retries once on a fresh connection.
4. **Given** a streaming request that hits the exact or semantic cache, **When** the gateway serves the cached response, **Then** it emits the cached response as valid incremental SSE chunks followed by `[DONE]` without contacting the upstream provider.

---

### User Story 2 - Model-Scoped RediSearch KNN Lookups & Live Redis Stack CI Verification (Priority: P1)

As a gateway operator running multi-model semantic caching against Redis Stack, I want semantic vector lookups to return the similarity score reliably and restrict matches to the exact requested model so cross-model prompt collisions never serve the wrong model's answer, verified against a live Redis Stack instance in CI.

**Why this priority**: Serving a cached `llama-3.3-70b` response for a `gpt-4o` or `qwen2.5-7b` request with the same prompt corrupts model routing guarantees, and explicit score field selection guarantees compatibility across Redis Stack releases.

**Independent Test**: Store semantically identical prompts under two different model names in `RediSearchVectorStore`, query with model A and verify only model A's cached response is returned, and execute the live Redis Stack verification suite against a running Redis Stack instance.

**Acceptance Scenarios**:

1. **Given** cached semantic entries for `"Explain Raft consensus"` under model `llama-3.3-70b` and no entry under `qwen2.5-7b`, **When** a request arrives for model `qwen2.5-7b` with `"Explain Raft consensus"`, **Then** the semantic lookup returns a cache miss instead of serving `llama-3.3-70b`'s response.
2. **Given** a Redis Stack server executing `FT.SEARCH`, **When** `RediSearchVectorStore::Search` executes a KNN query, **Then** the query explicitly requests the distance score field alongside `prompt`, `response`, and `model` and filters on `@model:{...}`.
3. **Given** an automated CI pipeline with a running Redis Stack service container, **When** the live data-plane verification step runs, **Then** schema creation, vector storage with TTL, model-filtered KNN hit/miss, and prefix cleanup pass end-to-end.

---

### User Story 3 - Distributed Trace Propagation & Per-Model/Per-Tenant Telemetry (Priority: P2)

As an SRE monitoring production traffic, I want incoming `traceparent` headers propagated through gateway logs and upstream requests, and Prometheus metrics labeled by model and tenant identity so I can diagnose per-model latency and per-tenant cache efficiency.

**Why this priority**: Multi-tenant production deployments require isolating latency regressions and cache hit rates by model and client identity, and linking gateway logs to downstream traces.

**Independent Test**: Send requests with and without a `traceparent` header using distinct API keys and models, and inspect the Prometheus metrics endpoint and upstream request headers to verify trace propagation and labeled counters/histograms.

**Acceptance Scenarios**:

1. **Given** an HTTP request with a valid W3C `traceparent` header, **When** the gateway forwards a cache-miss request to an upstream provider, **Then** the upstream request preserves the trace context (`traceparent` / correlation ID) and structured logs include the trace ID.
2. **Given** requests authenticated with distinct API keys targeting different models, **When** `/metrics` is scraped, **Then** Prometheus metrics expose per-model and per-tenant request, cache-hit, and latency series using bounded safe tenant identifiers (never raw secret keys).

---

### Edge Cases

- What happens when an upstream streaming response terminates prematurely mid-stream before `[DONE]`? The gateway closes or emits an error event cleanly, marks the upstream connection un-reusable (does not return it to the keep-alive pool), and records a failure for circuit-breaker accounting.
- What happens when a pooled connection exceeds its idle timeout or the pool reaches its per-provider max idle capacity? Expired connections are closed and evicted on checkout/return, and excess connections beyond max idle capacity are closed cleanly rather than leaked.
- What happens when a model name contains special RediSearch tag characters (e.g., `/`, `.`, `-`, `:`) such as `google/gemma-2-9b-it`? Tag values in the `@model:{...}` filter are properly escaped according to RediSearch query syntax.
- What happens when an incoming `traceparent` header is malformed or absent? The gateway generates a fresh valid trace/correlation identifier and never forwards malformed header injection characters (`\r`, `\n`).
- What happens when streaming completes successfully (`stream=true`)? By default, the gateway forwards the stream without blocking on cache writes; if a full response is assembled cleanly, optional cache population must not delay chunk delivery to the client.

## Requirements *(mandatory)*

### Functional Requirements

- **FR-001**: System MUST maintain a thread-safe per-provider connection pool for persistent HTTP/HTTPS upstream connections with configurable max idle connections per provider and idle expiration timeout.
- **FR-002**: System MUST automatically detect stale/closed pooled connections on initial request write/EOF and perform one transparent retry on a freshly established connection before reporting an upstream failure.
- **FR-003**: System MUST support incremental upstream streaming (`ExecuteStream`) for chunked transfer-encoded and SSE (`text/event-stream`) provider responses, invoking a per-chunk callback as data arrives without buffering the full completion body.
- **FR-004**: System MUST wire incremental upstream streaming into the gateway completion pipeline and HTTP ingress so `stream=true` requests deliver token deltas to clients as they arrive from the upstream provider.
- **FR-005**: System MUST update `RediSearchVectorStore::Search` to filter KNN queries by `@model:{<escaped_model>}` and explicitly request `"score"` alongside `"prompt"`, `"response"`, and `"model"` in `RETURN` fields.
- **FR-006**: System MUST escape RediSearch tag punctuation in model names when constructing `@model:{...}` filter expressions, and ensure `MockVectorIndex::Search` enforces the same model-matching semantics when a model filter is supplied.
- **FR-007**: System MUST parse and propagate valid W3C `traceparent` headers across HTTP ingress, structured logs, and upstream HTTP requests, generating a new trace context when absent or invalid.
- **FR-008**: System MUST expose per-model and bounded per-tenant labels (using safe key IDs/hashes rather than raw secrets) on gateway request, cache-hit, and latency Prometheus metrics without breaking existing metric names.
- **FR-009**: System MUST include a live Redis Stack integration verification path in CI exercising `SocketRedisClient` (`AUTH`, `EVALSHA`/`NOSCRIPT`) and `RediSearchVectorStore` (`FT.CREATE`, `HSET`, model-filtered `FT.SEARCH`, `SCAN`+`DEL`) against the Redis Stack service container.
- **FR-010**: All new connection pooling, streaming, RediSearch filtering, and telemetry components MUST compile cleanly with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) and pass unit, loopback TLS/streaming, concurrency, and ASan/UBSan test suites.

### Key Entities

- **UpstreamConnectionPool**: Per-provider thread-safe pool managing reusable TCP/TLS socket handles, idle timestamps, and stale-connection eviction.
- **StreamChunkCallback**: Incremental delivery callback invoked as upstream SSE/chunked token deltas arrive, carrying chunk payload and completion/error status.
- **TraceContext**: Parsed W3C `traceparent` metadata (`trace_id`, `parent_id`, `trace_flags`) attached to request context for log correlation and upstream propagation.

## Success Criteria *(mandatory)*

### Measurable Outcomes

- **SC-001**: For a `stream=true` request against a delayed-chunk loopback upstream (e.g., 50 ms between chunks), the first streamed SSE delta reaches the HTTP client within 25 ms of the upstream emitting its first chunk (proving non-buffered incremental forwarding).
- **SC-002**: Sequential non-streaming requests to the same provider reuse the pooled connection in >= 90% of warm calls, reducing per-request connection setup overhead and transparently recovering from 100% of simulated idle server closes without caller error.
- **SC-003**: Model-filtered semantic lookups achieve 0% cross-model false hits when identical prompts exist under different model tags, including models containing `/`, `.`, `-`, and `:` characters.
- **SC-004**: Prometheus `/metrics` exposition passes all format validation checks while exposing per-model and hashed per-tenant breakdowns, and `traceparent` headers appear on forwarded upstream requests with matching trace IDs.
- **SC-005**: 100% of unit, integration (including live Redis Stack verification in CI), concurrency, and ASan/UBSan sanitizer tests pass with zero memory leaks or undefined behavior.

## Assumptions

- Connection pooling applies to non-streaming requests and cleanly completed/reusable HTTP/1.1 keep-alive responses; prematurely aborted or non-keep-alive streams close and discard the socket rather than returning it to the pool.
- On `stream=true` cache misses, responses are streamed directly from the upstream provider to the client; cache-hit streaming continues to synthesize SSE chunks from the cached response.
- Per-tenant Prometheus labels use the gateway's existing non-secret key identifier (e.g., SHA-256 prefix `key_<hex>` or `"anonymous"` for unauthenticated ingress) to prevent secret leakage and bound cardinality.
