# Implementation Plan: Real Semantic Data Plane (RediSearch HNSW, ONNX Embeddings & Hardened RESP2 Redis)

**Branch**: `012-real-semantic-data-plane` | **Date**: 2026-12-06 | **Spec**: [spec.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/spec.md)  
**Input**: Feature specification from `/specs/012-real-semantic-data-plane/spec.md`

---

## Summary

Upgrade Tessera's Tier 2 semantic cache and Redis transport from single-process mocks and basic RESP line parsing to a real distributed data plane: (1) upgrade `SocketRedisClient` to a binary-safe buffered RESP2 protocol client (`RespValue` nested arrays, null bulk/arrays, errors), add optional `REDIS_PASSWORD` (`AUTH` on connect/reconnect), and execute `EvalRateLimitLua` via OpenSSL SHA-1 `EVALSHA` with automatic `NOSCRIPT` fallback; (2) implement real `RediSearchVectorStore` (`FT.CREATE` HNSW cosine 384-d schema, `HSET` + `EXPIRE` binary float32 embeddings, `FT.SEARCH ... KNN 1` similarity scoring, `SCAN`+`DEL` prefix clearing) with graceful fail-open handling when RediSearch is absent; (3) integrate optional ONNX Runtime CPU inference (`TESSERA_HAS_ONNXRUNTIME`) into `OnnxEmbeddingEngine` with shared masked `MeanPoolAndNormalize`, fail-fast validation for explicit `ONNX_MODEL_PATH`/`ONNX_VOCAB_PATH`, and built-in fallback when unset or unlinked; (4) wire `OnnxEmbeddingEngine`, `RediSearchVectorStore`, `REDIS_PASSWORD`, and `--mock-vector-store` into `src/main.cpp`; and (5) calibrate `EvaluationDataset` / `EvaluationRunner` with negative non-paraphrase queries and false-positive rate tracking, verified via loopback RESP2 + unit + ASan/UBSan tests.

---

## Technical Context

**Language/Version**: C++20 (`-std=gnu++20`, `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`)  
**Primary Dependencies**: POSIX TCP sockets, OpenSSL Crypto (`SHA1` for `EVALSHA`, already linked in `tessera_core`), optional ONNX Runtime C++ (`TESSERA_HAS_ONNXRUNTIME=1` when `onnxruntime` found by CMake), existing `BertTokenizer`, `ExactCacheService` serialization, and `EvaluationRunner`  
**Storage**: Redis / Redis Stack (`RediSearch` HNSW cosine index `idx:semantic_cache`, prefix `cache:semantic:`, binary 1,536-byte float32 vectors, atomic Lua buckets) with `MockRedisClient` / `MockVectorIndex` for offline testing  
**Testing**: CTest (`unit_tests`, `integration_tests`, `ratelimit_concurrency_test`, `concurrency_test`) under Debug + ASan/UBSan, adding RESP2/ONNX/eval unit tests (`test_redis_pool.cpp` / `test_embedding.cpp` / `test_vector_store.cpp`) and loopback RESP2 + `RediSearchVectorStore` + `EVALSHA`/`AUTH` integration tests (`test_semantic_data_plane.cpp`)  
**Target Platform**: Linux (x86_64/arm64, CMake 3.25+ Ninja with GCC/Clang; builds cleanly with or without `onnxruntime` installed)  
**Project Type**: Native C++20 API gateway library (`tessera_core`), server daemon (`gateway_server`), and evaluation harness (`evaluation_harness`)  
**Performance Goals**: Zero redundant Lua source transmission on warm `EVALSHA` calls; buffered binary-safe socket I/O eliminating 1-byte `recv()` syscalls; sub-20 ms HNSW search latency  
**Constraints**: Zero raw socket/ONNX resource leaks under ASan/UBSan; fail-fast on unreadable explicit `ONNX_MODEL_PATH`/`ONNX_VOCAB_PATH`; fail-open on missing RediSearch module; preserve 100% pass on `scripts/verify_ci_gates.py`  
**Scale/Scope**: Updates `redis_client.*`, `redis_pool.*`, `vector_store.*`, `onnx_embedding.*`, `main.cpp`, `evaluation_dataset.*`, `evaluation_runner.*`, `CMakeLists.txt`, `.env.example`, `deploy/.env.example`, `deploy/docker-compose.yml`, and adds loopback RESP2 + semantic integration tests

---

## Constitution Check

*GATE: Must pass before Phase 0 research. Re-check after Phase 1 design.*

| Principle | Pre-Design Check | Post-Design Check | Notes |
|---|---|---|---|
| **I. Modern C++20 Architecture & Async Concurrency** | PASS | PASS | Uses RAII socket/ONNX PIMPL ownership, `std::span` / binary-safe buffers, zero blocking of gateway accept loops, clean `IRedisClient` / `ISemanticCacheStore` / `IEmbeddingEngine` boundaries. |
| **II. Determinism, Reliability & Fault-Tolerant Routing** | PASS | PASS | `EVALSHA`/`NOSCRIPT` preserves atomic Lua rate limiting; `RediSearchVectorStore` fails open cleanly if RediSearch is absent without interrupting exact cache or routing. |
| **III. Embedded Local Semantic Inference & Two-Tier Caching** | PASS | PASS | Directly fulfills Principle III by wiring real `OnnxEmbeddingEngine` (masked mean pooling + L2 unit normalization, 384-d) and real `RediSearchVectorStore` HNSW cosine search into `main.cpp`. |
| **IV. Strict Quality Gate & Testing Mandate** | PASS | PASS | Tests binary RESP2 arrays/`AUTH`/`EVALSHA`, `RediSearchVectorStore` over real loopback TCP sockets, `MeanPoolAndNormalize`, and negative eval queries under Debug ASan/UBSan. |
| **V. CI/CD Reproducibility, Tooling & Observability** | PASS | PASS | Optional `onnxruntime` detection keeps CI/local builds reproducible; `EvaluationReport` preserves all keys verified by `scripts/verify_ci_gates.py`. |

---

## Project Structure

### Documentation (this feature)

```text
specs/012-real-semantic-data-plane/
├── plan.md                                  # This file
├── research.md                              # Phase 0 RESP2, RediSearch HNSW, ONNX & eval decisions
├── data-model.md                            # Phase 1 RespValue, RedisPoolConfig, HNSW schema & EvalReport
├── quickstart.md                            # Phase 1 validation scenarios
├── contracts/
│   └── semantic_data_plane_contract.md      # Phase 1 C++, RESP2, RediSearch & CLI/env contracts
└── tasks.md                                 # Phase 2 output (/speckit-tasks command)
```

### Source Code (repository root)

```text
include/tessera/
├── cache/
│   ├── redis_client.hpp                     # Add RespValue, IRedisClient::Command, password + EVALSHA SHA-1 on SocketRedisClient
│   ├── redis_pool.hpp                       # Add password to RedisPoolConfig
│   ├── vector_store.hpp                     # Add RediSearchVectorStore schema/search/clear helpers
│   └── onnx_embedding.hpp                   # Add OnnxImpl PIMPL, MeanPoolAndNormalize helper, fallback diagnostics
└── eval/
    ├── evaluation_dataset.hpp               # Add is_negative flag to EvaluationQuery
    └── evaluation_runner.hpp                # Add negative_queries, false_positive_hits, semantic_false_positive_rate_pct

src/
├── main.cpp                                 # Wire REDIS_PASSWORD, ONNX_MODEL_PATH, ONNX_VOCAB_PATH, --mock-vector-store, OnnxEmbeddingEngine & RediSearchVectorStore
├── cache/
│   ├── redis_client.cpp                     # Buffered binary-safe RESP2 parser, AUTH, EVALSHA/NOSCRIPT fallback
│   ├── redis_pool.cpp                       # Pass config_.password into SocketRedisClient
│   ├── vector_store.cpp                     # FT.CREATE, HSET+EXPIRE, FT.SEARCH KNN 1, SCAN+DEL Clear, fail-open handling
│   └── onnx_embedding.cpp                   # Optional ONNX Runtime session + MeanPoolAndNormalize + explicit path validation
└── eval/
    ├── evaluation_dataset.cpp               # Add distinct non-paraphrase negative queries
    └── evaluation_runner.cpp                # Track negative false-positive semantic hits in Markdown & JSON reports

tests/
├── unit/
│   ├── test_embedding.cpp                   # Verify MeanPoolAndNormalize, L2 unit norm, invalid path failure & fallback
│   └── test_eval_integration.cpp / unit     # Verify negative query generation & false-positive metrics
└── integration/
    └── test_semantic_data_plane.cpp         # Loopback RESP2 server testing AUTH, EVALSHA/NOSCRIPT, binary vectors, FT.CREATE/HSET/FT.SEARCH/Clear, & fail-open

build & config:
├── CMakeLists.txt                           # Optional onnxruntime detection (TESSERA_HAS_ONNXRUNTIME) + test_semantic_data_plane.cpp
├── .env.example & deploy/.env.example       # Document REDIS_PASSWORD, ONNX_MODEL_PATH, ONNX_VOCAB_PATH
└── deploy/docker-compose.yml                # Pass REDIS_PASSWORD, ONNX_MODEL_PATH, ONNX_VOCAB_PATH
```

**Structure Decision**: Extend existing cache and evaluation modules in-place (`redis_client.*`, `vector_store.*`, `onnx_embedding.*`, `evaluation_*.*`) with optional ONNX Runtime detection in `CMakeLists.txt`, testing the real `SocketRedisClient` + `RediSearchVectorStore` wire protocol end-to-end against an in-process loopback RESP2 TCP server in `tests/integration/test_semantic_data_plane.cpp`.

## Complexity Tracking

No Constitution violations—all additions implement existing architectural mandates from Constitution Principle III without breaking builds where ONNX Runtime or Redis Stack is absent.
