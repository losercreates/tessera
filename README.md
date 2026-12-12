# Tessera

**High-throughput, fault-tolerant C++20 LLM API Gateway with Two-Tier Semantic Caching, Distributed Rate Limiting, and Streaming Failover.**

[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://en.cppreference.com/w/cpp/20)
[![CMake](https://img.shields.io/badge/CMake-3.25%2B-brightgreen.svg)](https://cmake.org)
[![Build & Test](https://github.com/losercreates/tessera/actions/workflows/ci.yml/badge.svg)](https://github.com/losercreates/tessera/actions/workflows/ci.yml)
[![Sanitizers](https://img.shields.io/badge/Sanitizers-ASan%20%7C%20UBSan-green.svg)](https://github.com/google/sanitizers)
[![License: Apache 2.0](https://img.shields.io/badge/License-Apache%202.0-blue.svg)](LICENSE)
[![Security Policy](https://img.shields.io/badge/Security-Policy-informational.svg)](SECURITY.md)

Tessera sits between your applications and upstream LLM providers (OpenAI-compatible cloud APIs, Groq, OpenRouter, DeepSeek, or local Ollama/vLLM clusters). It exposes both an **OpenAI-compatible HTTP/REST + SSE streaming API** and a **gRPC/Protobuf service**, enforces distributed token-bucket quotas, and cuts latency and token spend via SHA-256 exact caching and ONNX + RediSearch HNSW semantic caching.

---

## Table of Contents

- [Architecture](#architecture)
- [Key Features](#key-features)
- [Quickstart](#quickstart)
- [Usage Examples](#usage-examples)
- [Configuration](#configuration)
- [Provider-Agnostic Routing & Cascades](#provider-agnostic-routing--cascades)
- [Testing & Verification](#testing--verification)
- [Project Structure](#project-structure)
- [Specifications & Roadmap](#specifications--roadmap)
- [License](#license)

---

## Architecture

```mermaid
flowchart LR
    Client["Client Apps / SDKs"] -->|HTTP/1.1 REST + SSE / gRPC| Ingress["GatewayServer (Auth, CORS, traceparent)"]
    Ingress --> T1["Tier 1: Redis Exact Cache (SHA-256)"]
    T1 -- Miss --> T2["Tier 2: Semantic Cache (ONNX + RediSearch HNSW)"]
    T2 -- Miss --> Router["ModelRouter & Cascade Engine"]
    Router --> CB["3-State Circuit Breaker & Redis Lua Quota"]
    CB --> Pool["HttpUpstreamClient (TLS 1.2+ & Keep-Alive Pool)"]
    Pool -->|Primary| P1["Local Ollama / vLLM"]
    Pool -->|Failover on 429/5xx| P2["Cloud Providers (Groq, DeepSeek, OpenRouter)"]
    Ingress & Pool --> Metrics["Prometheus /metrics & Structured Logs"]
```

---

## Key Features

- **Dual Network Ingress**:
  - **OpenAI-Compatible HTTP/REST + SSE** (`POST /v1/chat/completions`, `GET /v1/models`, `GET /health`, `GET /metrics`) with incremental SSE token streaming (`stream: true`) and CORS preflight support.
  - **gRPC / Protobuf v3** (`protos/gateway.proto`) with async `ServerCompletionQueue` execution (and zero-dependency native TCP RPC fallback when system gRPC is absent).
- **Two-Tier Semantic & Exact Caching**:
  - **Tier 1 (Exact Match)**: SHA-256 prompt hashing in Redis (`< 2 ms` p95).
  - **Tier 2 (Semantic Match)**: 384-dimensional L2-normalized `all-MiniLM-L6-v2` embeddings (optional ONNX Runtime CPU inference via `TESSERA_HAS_ONNXRUNTIME`, with deterministic in-memory fallback) indexed in Redis Stack HNSW cosine search (`FT.CREATE` / `FT.SEARCH`) with `@model:{...}` tag filtering and fail-open safety.
- **Persistent Upstream Pool & Incremental Streaming**:
  - Per-provider HTTP/HTTPS `Keep-Alive` connection pool with idle TTL eviction and transparent single-retry recovery on remotely closed sockets.
  - Incremental chunked/SSE upstream streaming (`ExecuteStream` / `CompleteStream`) delivering token deltas without full-response buffering.
- **Resilient Routing & Distributed Quotas**:
  - Atomic Redis `EVALSHA` Lua token buckets (`NOSCRIPT` fallback to `EVAL`) for both per-provider and per-API-key client quotas.
  - 3-state circuit breakers (`CLOSED`, `OPEN`, `HALF-OPEN`) with $N$-tier provider failover cascades.
- **Security & Observability**:
  - OpenSSL `SSL_VERIFY_PEER` (TLS 1.2+, SAN hostname/IP verification, custom `TESSERA_TLS_CA_FILE`), constant-time SHA-256 Bearer API key auth (`GATEWAY_API_KEYS`), W3C `traceparent` propagation, and Prometheus metrics (`/metrics`) with bounded per-model and hashed per-tenant labels.

---

## Quickstart

### Prerequisites

- **Compiler**: GCC 13+ (`g++`) or Clang 17+ (`clang++`) with C++20 support
- **Build Tools**: CMake 3.25+, Ninja (`ninja-build`), `pkg-config`
- **Required Libraries**: OpenSSL (`libssl-dev`)
- **Optional Libraries**: `libprotobuf-dev`, `protobuf-compiler`, `libgrpc++-dev`, `protobuf-compiler-grpc`, and ONNX Runtime C++ SDK

```bash
# Ubuntu / Debian
sudo apt-get update
sudo apt-get install -y cmake ninja-build build-essential libssl-dev \
  libprotobuf-dev protobuf-compiler libgrpc++-dev protobuf-compiler-grpc
```

### Build

```bash
# Release build
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON
cmake --build build --parallel $(nproc)

# Debug build with AddressSanitizer + UndefinedBehaviorSanitizer
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DBUILD_TESTS=ON
cmake --build build --parallel $(nproc)
```

### Run Standalone (Offline Mock Mode)

```bash
./build/gateway_server \
  --mock-redis \
  --mock-upstreams \
  --mock-vector-store \
  --port=50051 \
  --http-port=8080 \
  --metrics-port=9090 \
  --threads=4
```

### Run with Docker Compose (Redis Stack + Gateway)

```bash
cp .env.example .env
# Edit .env with your provider keys / endpoints (or set TESSERA_MOCK_UPSTREAMS=1)
docker compose -f deploy/docker-compose.yml up -d --build
```

---

## Usage Examples

### OpenAI-Compatible REST & SSE Streaming

```bash
# Non-streaming completion
curl -s http://127.0.0.1:8080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -H "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01" \
  -d '{
    "model": "llama-3.2",
    "messages": [{"role": "user", "content": "Explain Raft consensus in one sentence."}]
  }'

# Incremental SSE streaming
curl -N http://127.0.0.1:8080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "llama-3.2",
    "stream": true,
    "messages": [{"role": "user", "content": "Stream a short haiku about caching."}]
  }'
```

### CLI Client & Metrics

```bash
./build/gateway_client --health
./build/gateway_client --http --health
./build/gateway_client --message "What is semantic caching?"
./build/gateway_client --stream --message "Stream a response"
curl -s http://127.0.0.1:9090/metrics
```

---

## Configuration

See [`.env.example`](.env.example) for a complete template. Key environment variables:

| Category | Variable | Default | Description |
|---|---|---|---|
| **Ingress** | `GATEWAY_PORT`, `HTTP_PORT`, `METRICS_PORT` | `50051`, `8080`, `9090` | gRPC, OpenAI REST/SSE, and Prometheus listener ports |
| **Ingress** | `WORKER_THREADS` | `8` | Worker pool size |
| **Security** | `GATEWAY_API_KEYS` | *(empty / open)* | Comma-separated `token[:rpm]` API keys for Bearer auth |
| **Security** | `GATEWAY_CLIENT_RPM` | `0` | Default per-client/IP RPM limit (`0` = unlimited) |
| **Security** | `CORS_ALLOW_ORIGIN` | `*` | CORS origin (`none` disables CORS headers and `OPTIONS`) |
| **Security** | `TESSERA_TLS_CA_FILE` | *(system CA)* | Custom CA bundle path for upstream TLS verification |
| **Redis** | `REDIS_HOST`, `REDIS_PORT`, `REDIS_PASSWORD` | `127.0.0.1`, `6379`, `""` | Redis Stack endpoint and optional `AUTH` password |
| **Cache / ONNX** | `CACHE_TTL`, `SIMILARITY_THRESHOLD` | `86400`, `0.95` | Entry TTL (seconds) and cosine similarity threshold |
| **Cache / ONNX** | `ONNX_MODEL_PATH`, `ONNX_VOCAB_PATH` | *(unset -> fallback)* | Paths to `all-MiniLM-L6-v2.onnx` and WordPiece `vocab.txt` |
| **Offline Flags** | `TESSERA_MOCK_REDIS`, `TESSERA_MOCK_UPSTREAMS`, `TESSERA_MOCK_VECTOR_STORE` | `0` | Use in-memory mocks for local development/testing |

---

## Provider-Agnostic Routing & Cascades

Providers are configured declaratively via indexed environment variables (`PROVIDER_1_*`, `PROVIDER_2_*`, ...) or named lists (`TESSERA_PROVIDERS`):

```bash
PROVIDER_1_NAME=ollama
PROVIDER_1_ENDPOINT=http://ollama-service:11434/v1/chat/completions
PROVIDER_1_MODEL=llama3.2
PROVIDER_1_SUPPORTED_MODELS=llama3.2,phi3
PROVIDER_1_RPM=120

PROVIDER_2_NAME=groq
PROVIDER_2_ENDPOINT=https://api.groq.com/openai/v1/chat/completions
PROVIDER_2_KEY=gsk_...
PROVIDER_2_MODEL=llama-3.1-8b-instant
PROVIDER_2_RPM=30
```

- **Exact Match**: Requests for `llama3.2` route to `PROVIDER_1` and fail over to `PROVIDER_2` if `PROVIDER_1` hits quota (`429`) or opens its circuit breaker.
- **Wildcard Prefix**: Requests for `ollama/mistral` route to `ollama` with the model identifier remapped to `mistral`.
- **Isolated Buckets**: Each provider maintains its own Redis token bucket and 3-state circuit breaker.

---

## Testing & Verification

```bash
# Run all CTest suites (unit, integration, concurrency, rate-limit concurrency)
ctest --test-dir build --output-on-failure --parallel $(nproc)

# Verify Prometheus exposition format
bash scripts/verify_metrics_format.sh

# Run 1,000-query synthetic evaluation harness & enforce CI SLA gates
./build/evaluation_harness --queries=1000 --threads=4 --output-json=eval_report.json
python3 scripts/verify_ci_gates.py eval_report.json
```

**Verified Debug + ASan/UBSan Evaluation Results (`1,000` queries, `4` threads)**:
- **Success Rate**: `100.0%` (`0` failed queries)
- **p95 Latency Reduction**: `98.4%` (`29.09 ms` cold -> `0.47 ms` warm)
- **Token Cost Savings**: `89.3%`
- **Negative Query Precision**: `1.0%` false-positive rate (`1 / 100` negative queries)
- **Peak Resident Memory**: `63.7 MB` (strictly `< 500 MB`)

To run live Redis Stack integration tests locally against a running Redis Stack container:

```bash
TESSERA_LIVE_REDIS_HOST=127.0.0.1 TESSERA_LIVE_REDIS_PORT=6379 ./build/integration_tests
```

---

## Project Structure

```text
.
├── .github/workflows/ci.yml       # GCC Release + Clang ASan/UBSan CI matrix & live Redis Stack checks
├── CMakeLists.txt                 # CMake 3.25+ build configuration (strict C++20 warnings & sanitizers)
├── protos/gateway.proto           # Protobuf v3 gRPC service contract
├── include/tessera/               # Public C++20 interfaces (server, cache, routing, ratelimit, telemetry)
├── src/                           # Core implementations and gateway_server entrypoint
├── tools/                         # gateway_client, evaluation_harness, cache_benchmark, semantic_benchmark
├── tests/
│   ├── unit/                      # Unit tests (types, JSON, auth, vector store, RESP2, ONNX math)
│   └── integration/               # Integration & concurrency tests (TLS, SSE streaming, Redis Stack, chaos)
├── deploy/                        # Multi-stage Dockerfile and Docker Compose stack
├── scripts/                       # CI SLA gate and Prometheus format verification scripts
└── specs/                         # Spec-Kit specifications, plans, contracts, and task checklists
```

---

## Specifications & Roadmap

This project follows Spec-Driven Development ([`.specify/memory/constitution.md`](.specify/memory/constitution.md) and [`ROADMAP.md`](ROADMAP.md)). Completed specifications:

- `001`–`006`: [gRPC Foundation](specs/001-grpc-gateway-foundation), [Redis Exact Cache & Rate Limit](specs/002-redis-exact-cache-ratelimit), [ONNX Semantic Cache](specs/003-onnx-semantic-cache), [Circuit Breaker Failover](specs/004-circuit-breaker-failover), [Benchmarks & Telemetry](specs/005-benchmarks-and-telemetry), [CI Matrix & Container Release](specs/006-ci-matrix-container-release)
- `007`–`010`: [Provider-Agnostic Routing](specs/007-provider-agnostic-routing), [Cache-First Quota Cascade](specs/008-cache-first-quota-cascade), [Zero-Preseed Providers](specs/009-zero-preseed-providers), [Live Network Ingress](specs/010-live-network-ingress)
- `011`–`013`: [Security Hardening & Auth](specs/011-security-hardening-auth), [Real Semantic Data Plane](specs/012-real-semantic-data-plane), [Streaming Proxy, Connection Pool & Trace Observability](specs/013-streaming-pool-observability)

---

## License

Licensed under the [Apache License, Version 2.0](LICENSE). See [SECURITY.md](SECURITY.md) for security policy and hardening details.
