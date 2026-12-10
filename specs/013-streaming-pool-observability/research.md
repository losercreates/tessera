# Research & Design Decisions: Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability

**Feature**: `013-streaming-pool-observability`  
**Date**: 2026-12-10

## 1. Per-Provider HTTP/TLS Keep-Alive Connection Pooling
- **Decision**: Add an internal thread-safe `UpstreamConnectionPool` inside `HttpUpstreamClient` (`std::mutex` + `std::deque<PooledConn>`, configurable `max_idle_per_provider` defaulting to `8` and `idle_timeout` defaulting to `30s`) storing `{int fd, SSL* ssl, std::chrono::steady_clock::time_point last_used}`.
- **Rationale**: Eliminates repeated TCP 3-way and TLS 1.2/1.3 handshakes on cache-miss upstream requests while bounding open file descriptors per provider.
- **Stale-Socket Retry**: When `Execute()` checks out an idle connection (`from_pool == true`), if the initial `SendAll` or header `Read` fails before any response status is parsed (`bytes_received == 0`), the client closes that connection cleanly and retries once on a fresh TCP/TLS connection.
- **Keep-Alive Reuse Rule**: Responses with `Connection: close` (case-insensitive) or HTTP/1.0 without `Connection: keep-alive`, or incomplete/errored reads, are closed instead of returned to the pool. Both `Content-Length` and `Transfer-Encoding: chunked` framed responses drain the exact body boundary so the socket stays synchronized for reuse.

## 2. True Incremental Upstream Streaming (`ExecuteStream`)
- **Decision**: Add `using UpstreamStreamCallback = std::function<bool(std::string_view sse_chunk)>;` and `virtual UpstreamResponse ExecuteStream(const UpstreamRequest& request, const UpstreamStreamCallback& on_chunk)` on `IUpstreamClient` (defaulting to calling `Execute(request)` and emitting synthesized SSE chunks for mock/non-streaming adapters), plus `ICompletionBackend::CompleteStream(const ChatCompletionRequest& req, const StreamChunkCallback& on_chunk, ChatCompletionResponse* summary = nullptr)` (defaulting to `Complete(...)` so existing mocks/decorators work seamlessly).
- **Rationale**: Default implementations on `IUpstreamClient` and `ICompletionBackend` preserve binary/source compatibility for all existing unit/integration tests while allowing `HttpUpstreamClient`, `FailoverRouter`, `ModelRouter`, `CachedCompletionBackend`, `GatewayServer`, and `HttpServer` to pass streaming chunks incrementally without full-body buffering.
- **Framing**: `HttpUpstreamClient::ExecuteStream` parses HTTP response status & headers incrementally, strips `Transfer-Encoding: chunked` framing if present, splits incoming SSE frames on `\n\n` (or `\r\n\r\n`), and invokes `on_chunk` immediately for each complete SSE `data: ...` event. Returning `false` from `on_chunk` (e.g., client disconnected) aborts the upstream read loop cleanly without returning the socket to the pool.

## 3. Model-Scoped RediSearch KNN Lookups
- **Decision**: Update `RediSearchVectorStore::Search(const PromptEmbedding& query_embedding, float min_similarity, std::string_view model_filter = "")` (keeping a default empty `model_filter` for backward compatibility) and `MockVectorIndex::Search(...)` with the same signature.
- **Query Format**:
  - When `model_filter` is non-empty, use pre-filter `(@model:{<escaped_model>})=>[KNN 1 @vector $vec AS score]` with `DIALECT 2`; when empty, use `*=>[KNN 1 @vector $vec AS score]`.
  - Explicitly request `"RETURN", "4", "prompt", "response", "model", "score"` so Redis Stack always includes the `score` cosine distance field.
- **Tag Escaping**: Escape RediSearch TAG special characters (`-`, `.`, `/`, `:`, `,`, `@`, `!`, `{`, `}`, `(`, `)`, `[`, `]`, `"`, `'`, `\`, ` `) with backslash `\` before embedding inside `@model:{...}`.

## 4. W3C `traceparent` Propagation & Bounded Prometheus Labels
- **Decision**:
  - Add `TraceContext` (`trace_id`, `span_id`, `trace_flags`, `traceparent` string) parsed from incoming HTTP `traceparent` headers (`00-<32-hex>-<16-hex>-<2-hex>`). If missing or malformed, generate a valid 128-bit `trace_id` and 64-bit `span_id`, attach `traceparent` to `ChatCompletionRequest` / `UpstreamRequest` (forwarding `traceparent: ...` on upstream HTTP requests), and include `trace_id` in correlation/logging.
  - Extend `TelemetryRegistry` with optional `tenant_id` (`std::string_view`, e.g., `key_<hash>` or `"anonymous"`) and `model` tracking while keeping all existing metric names (`gateway_requests_total`, `gateway_cache_hits_total`, `circuit_breaker_state`, `upstream_latency_ms`, `gateway_ratelimit_skips_total`) and existing method signatures compatible (`scripts/verify_metrics_format.sh` continues to pass unchanged).

## 5. Live Redis Stack CI Integration Verification
- **Decision**: Add a dedicated integration test (or CTest target / env-gated test `TESSERA_LIVE_REDIS_HOST`) that connects `SocketRedisClient` and `RediSearchVectorStore` to the running `redis-stack-server` service container in `.github/workflows/ci.yml` (`TESSERA_LIVE_REDIS_HOST=127.0.0.1`), verifying `FT.CREATE`, `HSET` + `EXPIRE`, model-filtered `FT.SEARCH`, `EVALSHA`/`NOSCRIPT`, and `SCAN` + `DEL` `Clear()`. When `TESSERA_LIVE_REDIS_HOST` is unset (e.g., offline local machines), the live test skips cleanly while loopback tests still run.
