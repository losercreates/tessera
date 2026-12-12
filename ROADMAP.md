# Project Roadmap: Tessera Distributed LLM API Gateway

## Overview

Tessera is a high-throughput, fault-tolerant C++20 API gateway sitting between client applications and LLM providers. It exposes OpenAI-compatible HTTP/REST + SSE and gRPC/Protobuf ingress, enforces distributed Redis token-bucket quotas, and cuts latency and token spend via SHA-256 exact caching and ONNX + RediSearch HNSW semantic caching.

---

## Current System Architecture

```mermaid
flowchart LR
    Client["Client Apps / SDKs"] -->|HTTP/1.1 REST + SSE / gRPC| Ingress["GatewayServer (Auth, CORS, traceparent)"]
    Ingress --> T1["Tier 1: Redis Exact Cache (SHA-256)"]
    T1 -- Miss --> T2["Tier 2: Semantic Cache (ONNX + RediSearch HNSW @model)"]
    T2 -- Miss --> Router["ModelRouter & Cascade Engine"]
    Router --> CB["3-State Circuit Breaker & Redis EVALSHA Quota"]
    CB --> Pool["HttpUpstreamClient (TLS 1.2+ & Keep-Alive Pool)"]
    Pool -->|Primary| P1["Local Ollama / vLLM"]
    Pool -->|Failover on 429/5xx| P2["Cloud Providers (Groq, DeepSeek, OpenRouter)"]
    Ingress & Pool --> Metrics["Prometheus /metrics & Trace Correlation"]
```

---

## Delivery Board

| Phase | Feature Directory | Focus Area | Key Deliverables | Status |
|---|---|---|---|---|
| **M1** | [`specs/001-grpc-gateway-foundation`](specs/001-grpc-gateway-foundation) | API & Async Ingestion | Unified Protobuf v3 contracts, async gRPC `ServerCompletionQueue` server, CMake 3.25+ build, unit/integration suite | ✅ Completed |
| **M2** | [`specs/002-redis-exact-cache-ratelimit`](specs/002-redis-exact-cache-ratelimit) | Exact Cache & Quotas | Redis connection pool, SHA-256 exact-match cache (`< 2 ms` p95), atomic Lua distributed token bucket | ✅ Completed |
| **M3** | [`specs/003-onnx-semantic-cache`](specs/003-onnx-semantic-cache) | Semantic Inference | `all-MiniLM-L6-v2` 384-d embeddings, L2 normalization, cosine similarity vector store (`> 0.95` threshold) | ✅ Completed |
| **M4** | [`specs/004-circuit-breaker-failover`](specs/004-circuit-breaker-failover) | Resilience & Failover | 3-state Circuit Breaker (`CLOSED`, `OPEN`, `HALF-OPEN`), jittered exponential backoff, chaos failover tests | ✅ Completed |
| **M5** | [`specs/005-benchmarks-and-telemetry`](specs/005-benchmarks-and-telemetry) | Telemetry & Evaluation | Prometheus exporter, Docker Compose environment, 1,000-query synthetic evaluation harness | ✅ Completed |
| **M6** | [`specs/006-ci-matrix-container-release`](specs/006-ci-matrix-container-release) | CI/CD & Containers | Dual-compiler GitHub Actions matrix (GCC Release & Clang ASan/UBSan), SLA gate verification, Docker smoke test | ✅ Completed |
| **M7** | [`specs/007-provider-agnostic-routing`](specs/007-provider-agnostic-routing) | Extensible Routing | `ProviderRegistry`, `ModelRouter`, $N$-tier `CascadeRouter`, isolated per-provider quotas & breakers | ✅ Completed |
| **M8** | [`specs/008-cache-first-quota-cascade`](specs/008-cache-first-quota-cascade) | Cache-First Admission | Cache hits bypass upstream quota deduction; quota-aware cascade failover and `429`/`RESOURCE_EXHAUSTED` mapping | ✅ Completed |
| **M9** | [`specs/009-zero-preseed-providers`](specs/009-zero-preseed-providers) | Zero-Preseed Config | Purely declarative provider registration via env/config without hardcoded vendor defaults | ✅ Completed |
| **M10** | [`specs/010-live-network-ingress`](specs/010-live-network-ingress) | Live Network Ingress | POSIX HTTP/1.1 + SSE server (`/v1/chat/completions`, `/v1/models`, `/health`, `/metrics`) & native/gRPC `RpcServer` | ✅ Completed |
| **M11** | [`specs/011-security-hardening-auth`](specs/011-security-hardening-auth) | Security & Auth | OpenSSL TLS 1.2+ SAN verification, structured `JsonValue` codec, SHA-256 Bearer auth (`GATEWAY_API_KEYS`), CORS & per-client quotas | ✅ Completed |
| **M12** | [`specs/012-real-semantic-data-plane`](specs/012-real-semantic-data-plane) | Real Semantic Data Plane | Binary-safe RESP2 parser, `REDIS_PASSWORD` `AUTH`, `EVALSHA`/`NOSCRIPT`, RediSearch HNSW index, optional ONNX Runtime (`TESSERA_HAS_ONNXRUNTIME`), negative eval precision tracking | ✅ Completed |
| **M13** | [`specs/013-streaming-pool-observability`](specs/013-streaming-pool-observability) | Streaming, Pool & Traces | Per-provider keep-alive connection pool with stale-socket retry, incremental `ExecuteStream` SSE proxy, `@model:{...}` RediSearch KNN filter, W3C `traceparent`, per-model/tenant metrics, live Redis Stack CI verification | ✅ Completed |

---

## Verified Quality Gates

- **Compilation & Sanitizers**: Zero-warning C++20 builds (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) passing `unit_tests`, `integration_tests`, `concurrency_test`, and `ratelimit_concurrency_test` under Debug + `ASan`/`UBSan` and Release.
- **Evaluation SLA (`1,000` queries, `4` threads, Debug + ASan/UBSan)**: `100.0%` success rate, `98.4%` p95 latency reduction (`29.09 ms` cold -> `0.47 ms` warm), `89.3%` token savings, `1.0%` negative-query false-positive rate, `63.7 MB` peak RSS.
- **Metrics & Container**: `scripts/verify_metrics_format.sh` and multi-stage `deploy/Dockerfile` + `deploy/docker-compose.yml` smoke tests passing in CI.
