# Interface Contracts: Real Semantic Data Plane (012)

**Feature**: `012-real-semantic-data-plane`  
**Date**: 2026-12-06

---

## 1. Environment & CLI Contracts (`src/main.cpp`, `.env.example`, `deploy/docker-compose.yml`)

| Env Variable | CLI Flag | Default | Semantics |
|---|---|---|---|
| `REDIS_PASSWORD` | `--redis-password=<pass>` | `""` | Optional password sent via `AUTH` on `SocketRedisClient::Connect()`. |
| `ONNX_MODEL_PATH` | `--onnx-model=<path>` | `""` | Path to `all-MiniLM-L6-v2` `.onnx` file. If explicitly set and unreadable/missing, startup fails non-zero. |
| `ONNX_VOCAB_PATH` | `--onnx-vocab=<path>` | `""` | Path to WordPiece `vocab.txt`. If explicitly set and unreadable/missing, startup fails non-zero. |
| — | `--mock-vector-store` | `false` | Forces `MockVectorIndex` even when live Redis is configured; otherwise `RediSearchVectorStore` is used when `--mock-redis` is unset. |

---

## 2. Redis & RediSearch Wire Contracts

- **`AUTH`**: Sent as `["AUTH", password]` immediately after TCP connect when `password` is non-empty; requires `+OK`.
- **`EVALSHA` / `NOSCRIPT` Fallback**:
  1. Send `["EVALSHA", sha1_hex, "1", key, requested, capacity, fill_rate, ttl_seconds]`.
  2. If reply is `RespType::Error` containing `"NOSCRIPT"`, send `["EVAL", lua_script, "1", key, ...]` once and decode `[allowed, remaining, retry_after_ms]`.
- **`FT.CREATE`**:
  `["FT.CREATE", index_name, "ON", "HASH", "PREFIX", "1", key_prefix, "SCHEMA", "prompt", "TEXT", "NOSTEM", "model", "TAG", "vector", "VECTOR", "HNSW", "6", "TYPE", "FLOAT32", "DIM", "384", "DISTANCE_METRIC", "COSINE", "response", "TEXT", "NOSTEM", "created_at_ms", "NUMERIC"]`
  - Succeeds on `+OK` or `-ERR Index already exists`.
- **`FT.SEARCH`**:
  `["FT.SEARCH", index_name, "*=>[KNN 1 @vector $blob AS score]", "PARAMS", "2", "blob", <1536B binary>, "SORTBY", "score", "RETURN", "4", "prompt", "response", "model", "score", "DIALECT", "2"]`
- **`SCAN` + `DEL`**:
  `["SCAN", cursor, "MATCH", key_prefix + "*", "COUNT", "100"]` -> `["DEL", key1, ...]` until cursor `"0"`.

---

## 3. Internal C++ Contracts

- `IRedisClient::Command(const std::vector<std::string>& args) -> std::optional<RespValue>`
- `OnnxEmbeddingEngine::MeanPoolAndNormalize(std::span<const float> hidden_states, std::span<const int64_t> attention_mask, size_t seq_len, size_t hidden_dim) -> PromptEmbedding`
- `BertTokenizer::LoadVocabFromFile(const std::string& path) -> bool` (already declared; ensure failure returns `false` cleanly).
