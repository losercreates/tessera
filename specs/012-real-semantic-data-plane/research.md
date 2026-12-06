# Research & Architectural Decisions: Real Semantic Data Plane (012)

**Feature**: `012-real-semantic-data-plane`  
**Date**: 2026-12-06  
**Scope**: Binary-safe RESP2 protocol decoder, `REDIS_PASSWORD` auth, `EVALSHA`/`NOSCRIPT` caching, real `RediSearchVectorStore` HNSW operations, optional ONNX Runtime CPU embeddings (`TESSERA_HAS_ONNXRUNTIME`), `main.cpp` wiring, and calibrated semantic evaluation metrics.

---

## 1. Binary-Safe Buffered RESP2 Client & `EVALSHA`

- **Decision**: Implement a recursive `RespValue` AST (`SimpleString`, `Error`, `Integer`, `BulkString`, `Null`, `Array`) and a buffered TCP stream parser inside `SocketRedisClient` (`include/tessera/cache/redis_client.hpp`, `src/cache/redis_client.cpp`) using `read_buffer_` to consume exact CRLF-terminated headers and exact `len`-byte bulk payloads (`std::string` supporting embedded `\0` bytes for `1,536`-byte float32 embeddings). Expose `virtual std::optional<RespValue> Command(const std::vector<std::string>& args)` on `IRedisClient`. Add `std::string password` to `RedisPoolConfig` and `SocketRedisClient`; on `Connect()`, execute `AUTH <password>` before returning `true`. For `EvalRateLimitLua`, compute the 40-char lowercase SHA-1 digest of the Lua script once using OpenSSL `SHA1` (already linked via `OpenSSL::Crypto`), call `EVALSHA <sha1> ...`, and fall back to `EVAL <script> ...` only on `NOSCRIPT`.
- **Rationale**:
  - Previous byte-by-byte `recv(..., 1, 0)` and `ReadLine()` lacked nested RESP2 array parsing (needed by `FT.SEARCH` and `SCAN`) and could desynchronize on fragmented reads or errors.
  - Using buffered reads with exact length tracking cleanly handles binary float32 vectors containing `\0` bytes.
  - `EVALSHA` removes sending ~1 KB of Lua text on every rate-limit check in multi-replica deployments.
- **Alternatives Considered**:
  - Adding `hiredis` as a mandatory system dependency: Rejected to preserve zero-dependency hermetic Linux/CI builds and consistent behavior with existing `SocketRedisClient`.

---

## 2. Real `RediSearchVectorStore` HNSW Operations & Fail-Open Policy

- **Decision**: Implement `RediSearchVectorStore` (`src/cache/vector_store.cpp`) over `IRedisClient::Command(...)`:
  - `InitializeSchema()`: executes `FT.CREATE <index_name> ON HASH PREFIX 1 <key_prefix> SCHEMA prompt TEXT NOSTEM model TAG vector VECTOR HNSW 6 TYPE FLOAT32 DIM 384 DISTANCE_METRIC COSINE response TEXT NOSTEM created_at_ms NUMERIC`. Treats `+OK` and `Index already exists` errors as success; treats missing RediSearch (`unknown command`) as graceful fail-open (`schema_initialized_ = false`, returning `false` without throwing).
  - `Store()`: serializes `PromptEmbedding::ToBinaryBlob()` (`1536` bytes) and `ExactCacheService::SerializeResponse(record.response)`, calls `HSET <key> prompt ... model ... vector <blob> response ... created_at_ms ...`, and calls `EXPIRE <key> <ttl_seconds>` when `ttl_seconds > 0`.
  - `Search()`: executes `FT.SEARCH <index_name> "*=>[KNN 1 @vector $blob AS score]" PARAMS 2 blob <1536B> SORTBY score RETURN 4 prompt response model score DIALECT 2`, parses field/value pairs from the RESP2 array, converts cosine distance `score` via `similarity = 1.0f - distance`, and returns a semantic hit (`cache_tier = "semantic"`) if `similarity >= min_similarity`.
  - `Clear()`: iterates `SCAN <cursor> MATCH <key_prefix>* COUNT 100` and issues batched `DEL` until cursor returns `"0"`.
- **Rationale**: Shares vector state horizontally across gateway replicas in Redis Stack while remaining non-fatal if Redis lacks the RediSearch module (`Q2: A`).

---

## 3. Optional ONNX Runtime CPU Embeddings (`TESSERA_HAS_ONNXRUNTIME`) & `main.cpp` Policy

- **Decision**: Add optional `find_package(onnxruntime QUIET)` in `CMakeLists.txt` defining `TESSERA_HAS_ONNXRUNTIME=1` when installed. Refactor `OnnxEmbeddingEngine` (`include/tessera/cache/onnx_embedding.hpp`, `src/cache/onnx_embedding.cpp`) with a PIMPL `OrtImpl` holding `Ort::Env` and `Ort::Session`, running `BertTokenizer` -> `[1, seq_len]` `int64_t` tensors (`input_ids`, `attention_mask`, `token_type_ids`), and passing output hidden states through a shared static helper `MeanPoolAndNormalize(hidden_states, attention_mask, seq_len, hidden_dim)` (`384`-d float vector, `Norm() == 1.0f`). When `ONNX_MODEL_PATH` or `ONNX_VOCAB_PATH` is explicitly set, `Initialize()` validates file readability (`::access(..., R_OK) == 0`) and returns `false` if missing/unreadable so `main.cpp` fails fast (`Q1: A`). When unset or when `TESSERA_HAS_ONNXRUNTIME` is absent, `OnnxEmbeddingEngine` falls back cleanly to `MockEmbeddingEngine`. In `main.cpp`, wire `OnnxEmbeddingEngine` and select `RediSearchVectorStore` by default unless `--mock-redis` or `--mock-vector-store` is set (`Q2: A`).
- **Rationale**: Keeps local/CI builds working seamlessly without requiring `libonnxruntime-dev` while enabling real `all-MiniLM-L6-v2` inference in production builds and testing `MeanPoolAndNormalize` deterministically across both build configurations.

---

## 4. Calibrated `EvaluationDataset` Negative Queries & Precision Reporting

- **Decision**: Extend `EvaluationQuery` (`is_negative{false}`) and `EvaluationReport` (`negative_queries`, `false_positive_hits`, `semantic_false_positive_rate_pct`) in `include/tessera/eval/`. Populate `EvaluationDataset::GenerateDataset` with explicit distinct non-paraphrase negative queries (`is_negative = true`, `expected_tier = "upstream"`) alongside paraphrase pairs so `EvaluationRunner` tracks semantic false-positive rate in Markdown and JSON output while keeping all existing JSON keys required by `scripts/verify_ci_gates.py`.
- **Rationale**: Prevents synthetic evaluation metrics from hiding threshold miscalibration when distinct topics collide under lightweight token hashing, while staying 100% compatible with existing CI SLA gate verification.
