# Data Model: Real Semantic Data Plane (012)

**Feature**: `012-real-semantic-data-plane`  
**Date**: 2026-12-06

---

## 1. RESP2 Protocol Representation (`include/tessera/cache/redis_client.hpp`)

- **`RespType`**: `SimpleString`, `Error`, `Integer`, `BulkString`, `Null`, `Array`
- **`RespValue`**:
  - `RespType type{RespType::Null}`
  - `std::string str_val` (for `SimpleString`, `Error`, `BulkString` — binary-safe, preserves embedded `\0`)
  - `int64_t int_val{0}` (for `Integer`)
  - `std::vector<RespValue> array_val` (for `Array`)
  - Helpers: `IsNull()`, `IsError()`, `IsArray()`, `AsString()`, `AsInt()`, `AsArray()`
- **`RedisPoolConfig`** (`include/tessera/cache/redis_pool.hpp`):
  - Adds `std::string password;` (`REDIS_PASSWORD`, default `""` = unauthenticated).

---

## 2. RediSearch HNSW Vector Schema (`RediSearchVectorStore`)

- **Index Name**: `idx:semantic_cache` (default)
- **Key Prefix**: `cache:semantic:` (default)
- **Hash Fields**:
  - `prompt` (`TEXT NOSTEM`)
  - `model` (`TAG`)
  - `vector` (`VECTOR HNSW 6 TYPE FLOAT32 DIM 384 DISTANCE_METRIC COSINE` — 1,536-byte little-endian `float32[384]` binary blob)
  - `response` (`TEXT NOSTEM` — `ExactCacheService::SerializeResponse` payload)
  - `created_at_ms` (`NUMERIC`)
- **Similarity Conversion**:
  - RediSearch `COSINE` distance `d ∈ [0.0, 2.0]` -> `similarity = std::clamp(1.0f - d, -1.0f, 1.0f)`.
  - Semantic hit iff `similarity >= min_similarity` (default `0.95f`).

---

## 3. ONNX Embedding Engine Configuration (`OnnxEmbeddingEngine`)

- **`model_path_`**: Optional path (`ONNX_MODEL_PATH`, default `""`). When non-empty, file MUST exist and be readable (`R_OK`), else `Initialize()` fails (`return false`).
- **`vocab_path_`**: Optional path (`ONNX_VOCAB_PATH`, default `""`). When non-empty, `BertTokenizer::LoadVocabFromFile(vocab_path_)` MUST succeed, else `Initialize()` fails (`return false`).
- **Inference Output**: `PromptEmbedding` (`values.size() == 384`, masked mean pooling over token sequence, L2-normalized so `|Norm() - 1.0f| < 1e-4f`).

---

## 4. Calibrated Evaluation Metrics (`EvaluationQuery`, `EvaluationReport`)

- **`EvaluationQuery`**:
  - Adds `bool is_negative{false};` (`true` for non-paraphrase unrelated negative queries expected to miss semantic cache).
- **`EvaluationReport`**:
  - Adds `uint32_t negative_queries{0};`
  - Adds `uint32_t false_positive_hits{0};` (negative queries falsely resolved from semantic cache)
  - Adds `double semantic_false_positive_rate_pct{0.0};`
  - Preserves all existing JSON & Markdown keys (`total_queries`, `failed_queries`, `p95_latency_reduction_pct`, `token_savings_pct`, `max_rss_mb`, etc.).
