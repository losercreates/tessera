# Data Model: Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability

**Feature**: `013-streaming-pool-observability`  
**Date**: 2026-12-10

## 1. `UpstreamConnectionPool` (Internal to `HttpUpstreamClient`)
- **Fields**:
  - `std::mutex mutex_`
  - `std::deque<PooledConnection> idle_conns_` (`int fd`, `SSL* ssl`, `std::chrono::steady_clock::time_point last_used`, `std::string host`, `uint16_t port`, `bool is_https`)
  - `size_t max_idle_{8}`
  - `std::chrono::seconds idle_ttl_{30}`
- **Operations**:
  - `Acquire(host, port, is_https)` -> returns valid non-expired idle connection if available, pruning expired entries.
  - `Release(conn)` -> returns healthy keep-alive connection if `idle_conns_.size() < max_idle_`, otherwise closes socket/`SSL*`.
  - `IdleCount()` -> diagnostic count for unit/integration tests.

## 2. `TraceContext` (`include/tessera/common/correlation.hpp` / `types.hpp`)
- **Fields**:
  - `std::string trace_id` (32 lowercase hex chars)
  - `std::string span_id` (16 lowercase hex chars)
  - `std::string trace_flags` (`"01"`)
  - `std::string traceparent` (`"00-" + trace_id + "-" + span_id + "-" + trace_flags`)
- **Attached To**:
  - `ChatCompletionRequest::traceparent`
  - `UpstreamRequest::traceparent`
  - `AuthContext::key_id` (already `key_<12-hex>` or `"anonymous"`, reused as bounded tenant label)

## 3. `ISemanticCacheStore` / `RediSearchVectorStore` / `MockVectorIndex`
- **Updated Signature**:
  - `Search(const PromptEmbedding& query_embedding, float min_similarity = 0.95f, std::string_view model_filter = "")`
- **Query Construction**:
  - `EscapeRediSearchTag(std::string_view tag)` -> escapes RediSearch tag punctuation with `\`.
  - `FT.SEARCH <index> (<filter>)=>[KNN 1 @vector $vec AS score] PARAMS 2 vec <blob> RETURN 4 prompt response model score SORTBY score DIALECT 2`

## 4. `TelemetryRegistry` Extensions (`include/tessera/telemetry/telemetry_registry.hpp`)
- **Additive Methods (preserving existing signatures)**:
  - `IncrementRequestsTotal(model, provider, status_code, tenant_id = "anonymous")` (or additive `IncrementTenantRequestsTotal(model, tenant_id, status_code)` + `RecordModelLatency(model, tenant_id, latency_ms)`)
  - `IncrementCacheHitsTotal(tier, model = "", tenant_id = "")`
- **Prometheus Series**:
  - Existing metrics preserved 100% (`gateway_requests_total`, `gateway_cache_hits_total`, `circuit_breaker_state`, `upstream_latency_ms`, `gateway_ratelimit_skips_total`)
  - Additive series: `gateway_tenant_requests_total{model="...",tenant="..."}`, `gateway_model_latency_ms_bucket/sum/count{model="..."}` (or labels on existing counters with backward-compatible totals).
