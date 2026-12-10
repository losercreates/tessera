# Contract: Streaming Proxy, Connection Pool, RediSearch Filtering & Trace Observability

**Feature**: `013-streaming-pool-observability`  
**Date**: 2026-12-10

## 1. Upstream HTTP/TLS Connection Pool & Streaming Contract
1. `HttpUpstreamClient` pools persistent HTTP/1.1 keep-alive connections per `(host, port, is_https)` up to `max_idle` (`8`) with `idle_ttl` (`30s`).
2. `Execute()` sends `Connection: keep-alive` (never `Connection: close`) and reads exact `Content-Length` or `Transfer-Encoding: chunked` framing before returning healthy sockets to the pool.
3. On stale-socket failure before any HTTP status is received (`from_pool == true`), `Execute()` discards the stale socket and retries once on a fresh connection.
4. `ExecuteStream(request, on_chunk)` streams SSE `data: ...` events incrementally as received from the socket; aborting `on_chunk` (`return false`) closes the socket without returning it to the pool.

## 2. RediSearch Model-Filtered KNN Contract
1. `RediSearchVectorStore::Search(embedding, min_similarity, model_filter)` issues:
   - `FT.SEARCH <index> (@model:{<escaped_model>})=>[KNN 1 @vector $vec AS score] PARAMS 2 vec <1536B> RETURN 4 prompt response model score SORTBY score DIALECT 2` when `model_filter` is non-empty.
   - `*=>[KNN 1 @vector $vec AS score]` when `model_filter` is empty.
2. `SemanticCacheService::Lookup(prompt, model)` passes `model` as `model_filter` to `ISemanticCacheStore::Search`.

## 3. W3C `traceparent` & Prometheus Metrics Contract
1. `HttpServer` parses `traceparent` header (`00-<32-hex>-<16-hex>-<2-hex>`); if invalid/absent, generates a fresh valid `traceparent`.
2. `HttpUpstreamClient` forwards `traceparent: <value>` when present on `UpstreamRequest`.
3. `TelemetryRegistry::ToPrometheusFormat()` preserves all existing metrics verified by `scripts/verify_metrics_format.sh` and adds bounded `tenant` (`key_<hex>` / `"anonymous"`) and `model` observability series.
