# Tasks: Real Semantic Data Plane (RediSearch HNSW, ONNX Embeddings & Hardened RESP2 Redis)

**Input**: Design documents from `/specs/012-real-semantic-data-plane/`  
**Prerequisites**: [plan.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/plan.md) (required), [spec.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/spec.md) (required), [research.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/research.md), [data-model.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/data-model.md), [semantic_data_plane_contract.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/contracts/semantic_data_plane_contract.md), [quickstart.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/quickstart.md)

**Tests**: Explicitly requested per specification (`FR-011`) and Constitution Principle IV (unit tests, loopback RESP2/RediSearch tests, ONNX math/fallback tests, negative eval precision tests, and ASan/UBSan cleanliness).

**Organization**: Tasks are grouped by user story (`US1` -> `US2` -> `US3` -> `US4`) so each increment is independently buildable and testable.

## Format: `[ID] [P?] [Story] Description`

- **[P]**: Can execute in parallel (different files, no dependencies on incomplete tasks)
- **[Story]**: User story label (`US1`, `US2`, `US3`, `US4`) for story phases only
- Every task includes exact file paths and field/protocol constraints from `data-model.md` / `semantic_data_plane_contract.md`

---

## Phase 1: Setup (CMake Optional ONNX & Pool Config)

**Purpose**: Add optional ONNX Runtime CMake detection, register new integration test target, and extend `RedisPoolConfig`.

- [x] T001 Add optional `find_package(onnxruntime QUIET)` (`TESSERA_HAS_ONNXRUNTIME=1` when found, non-fatal when absent) and register `tests/integration/test_semantic_data_plane.cpp` in `integration_tests` in `CMakeLists.txt`
- [x] T002 [P] Extend `RedisPoolConfig` with `std::string password` (`REDIS_PASSWORD`, default `""`) in `include/tessera/cache/redis_pool.hpp` and pass `config_.password` into `SocketRedisClient` creation in `src/cache/redis_pool.cpp`

---

## Phase 2: User Story 1 - Hardened RESP2 Redis Client with Auth & `EVALSHA` (Priority: P1) 🎯 MVP

**Goal**: Upgrade `SocketRedisClient` with buffered binary-safe RESP2 parsing (`RespValue` nested arrays, null bulk/arrays, errors), `AUTH <password>` on connect/reconnect, and OpenSSL SHA-1 `EVALSHA` with `NOSCRIPT` fallback to `EVAL`.

**Independent Test**: Run `SocketRedisClient` against a loopback RESP2 server testing password `AUTH`, `EVALSHA` -> `NOSCRIPT` -> `EVAL` -> `EVALSHA`, nested `FT.SEARCH`-shaped arrays, null replies, and binary `\0`-containing 1,536-byte float32 vectors.

- [x] T003 [US1] Add `RespType` (`SimpleString`, `Error`, `Integer`, `BulkString`, `Null`, `Array`), `RespValue`, and `virtual std::optional<RespValue> Command(const std::vector<std::string>& args)` (defaulting to `std::nullopt` so `MockRedisClient` exercises fail-open) on `IRedisClient`, plus `std::string password` and cached script SHA-1 on `SocketRedisClient` in `include/tessera/cache/redis_client.hpp`
- [x] T004 [US1] Implement binary-safe buffered TCP RESP2 parser (`read_buffer_`, `$-1`/`*-1` nulls, nested arrays, `\0`-safe bulk payloads), `AUTH` on `Connect()`, and OpenSSL `SHA1` `EVALSHA` with single-retry `NOSCRIPT` fallback to `EVAL` in `src/cache/redis_client.cpp` (depends on T002, T003)
- [x] T005 [P] [US1] Add unit tests covering `RespValue` binary bulk strings, nested arrays, null bulk/array decoding, and error replies in `tests/unit/test_redis_pool.cpp` (depends on T003, T004)
- [x] T006 [US1] Create loopback RESP2 TCP test server and integration tests validating `AUTH` success/failure, `EVALSHA`/`NOSCRIPT` fallback, reconnect re-auth, and binary 1,536-byte vector roundtrips in `tests/integration/test_semantic_data_plane.cpp` (depends on T001, T004)

**Checkpoint**: User Story 1 (MVP) complete. Binary-safe RESP2 protocol, `AUTH`, and `EVALSHA` script caching operate cleanly.

---

## Phase 3: User Story 2 - Distributed RediSearch HNSW Vector Cache (Priority: P1)

**Goal**: Implement real `FT.CREATE`, `HSET`+`EXPIRE`, `FT.SEARCH ... KNN 1`, and cursor-based `SCAN`+`DEL` `Clear()` in `RediSearchVectorStore` with fail-open resilience when RediSearch is missing.

**Independent Test**: Exercise `RediSearchVectorStore` against the loopback RESP2 server simulating Redis Stack HNSW responses and against `-ERR unknown command 'FT.CREATE'` fail-open responses.

- [x] T007 [US2] Implement `RediSearchVectorStore::InitializeSchema` (`FT.CREATE` 384-d `FLOAT32` `HNSW` `COSINE` treating `Index already exists` idempotently), `Store` (`HSET` + `EXPIRE` binary embedding blob + serialized response), `Search` (`FT.SEARCH ... KNN 1` matching returned fields by name `"prompt"`, `"response"`, `"model"`, `"score"` and computing `similarity = 1.0f - distance >= min_similarity`, failing open on RediSearch errors), and `Clear` (`SCAN` cursor `COUNT 100` + `DEL`) in `include/tessera/cache/vector_store.hpp` and `src/cache/vector_store.cpp` (depends on T003, T004)
- [x] T008 [P] [US2] Add unit tests verifying `RediSearchVectorStore` fail-open behavior on disconnected/unhealthy pools in `tests/unit/test_vector_store.cpp` (depends on T007)
- [x] T009 [US2] Add loopback Redis Stack integration tests verifying `FT.CREATE` idempotency, `HSET`+`EXPIRE` binary vector storage, `FT.SEARCH` cosine similarity hit/miss threshold, `SCAN`+`DEL` `Clear()`, and graceful fail-open when RediSearch commands are unsupported in `tests/integration/test_semantic_data_plane.cpp` (depends on T006, T007)

**Checkpoint**: User Story 2 complete. Distributed RediSearch HNSW vector indexing and lookup work over RESP2 with fail-open safety.

---

## Phase 4: User Story 3 - Optional ONNX Embeddings & `main.cpp` Data-Plane Wiring (Priority: P1)

**Goal**: Wire optional ONNX Runtime CPU inference (`TESSERA_HAS_ONNXRUNTIME`) + fail-fast explicit path checks into `OnnxEmbeddingEngine`, and wire `OnnxEmbeddingEngine`, `RediSearchVectorStore`, `REDIS_PASSWORD`, `ONNX_MODEL_PATH`, `ONNX_VOCAB_PATH`, and `--mock-vector-store` into `src/main.cpp`.

**Independent Test**: Verify `MeanPoolAndNormalize`, fail-fast on missing `ONNX_MODEL_PATH`/`ONNX_VOCAB_PATH`, clean fallback when unset, and `gateway_server` startup with `--mock-redis --mock-vector-store` vs invalid `--onnx-model`.

- [x] T010 [P] [US3] Implement `OnnxImpl` PIMPL, static `MeanPoolAndNormalize(hidden_states, attention_mask, seq_len, hidden_dim)` helper (`384`-d L2-normalized), fail-fast `R_OK` & non-empty `LoadVocabFromFile` checks inside `Initialize()` when `model_path_` or `vocab_path_` is explicitly non-empty, and `#ifdef TESSERA_HAS_ONNXRUNTIME` `Ort::Env`/`Ort::Session` execution with `MockEmbeddingEngine` fallback in `include/tessera/cache/onnx_embedding.hpp` and `src/cache/onnx_embedding.cpp` (depends on T001)
- [x] T011 [P] [US3] Add unit tests verifying `MeanPoolAndNormalize` (attention-mask exclusion, `|Norm() - 1.0f| < 1e-4f`, zero-mask safety), `Initialize()` failure on missing explicit `model_path`/`vocab_path`, and fallback success when unset in `tests/unit/test_embedding.cpp` (depends on T010)
- [x] T012 [US3] Update `src/main.cpp` to parse `REDIS_PASSWORD` (`--redis-password=`), `ONNX_MODEL_PATH` (`--onnx-model=`), `ONNX_VOCAB_PATH` (`--onnx-vocab=`), and `--mock-vector-store`, initialize `OnnxEmbeddingEngine` (exiting non-zero if `Initialize()` fails), and select `MockVectorIndex` on `--mock-redis`/`--mock-vector-store` or `RediSearchVectorStore` (`InitializeSchema()` fail-open) otherwise in `src/main.cpp` (depends on T002, T007, T010)
- [x] T013 [P] [US3] Document `REDIS_PASSWORD`, `ONNX_MODEL_PATH`, and `ONNX_VOCAB_PATH` in `.env.example` and `deploy/.env.example`, and pass them cleanly in `deploy/docker-compose.yml`
- [x] T014 [US3] Add in-process integration assertions validating `TwoTierCacheService` + `OnnxEmbeddingEngine` + `RediSearchVectorStore` wiring end-to-end (leaving `gateway_server` CLI exit-code checks in `T019`) in `tests/integration/test_semantic_data_plane.cpp` (depends on T012)

**Checkpoint**: User Story 3 complete. Production data plane uses real `OnnxEmbeddingEngine` and `RediSearchVectorStore` with clean offline mock overrides.

---

## Phase 5: User Story 4 & Polish - Calibrated Evaluation & Full Verification (Priority: P2)

**Goal**: Add non-paraphrase negative queries + false-positive metrics to `EvaluationDataset`/`EvaluationRunner`, update validation docs, and verify all test & CI gates under ASan/UBSan.

- [x] T015 [P] [US4] Extend `EvaluationQuery` with `bool is_negative{false}` and generate distinct non-paraphrase negative queries (`expected_tier = "upstream"`) in `include/tessera/eval/evaluation_dataset.hpp` and `src/eval/evaluation_dataset.cpp`
- [x] T016 [US4] Extend `EvaluationReport` with `negative_queries`, `false_positive_hits`, and `semantic_false_positive_rate_pct` and render them in `EvaluationRunner::Run`, `FormatMarkdownReport`, and `FormatJsonReport` without breaking existing JSON keys in `include/tessera/eval/evaluation_runner.hpp` and `src/eval/evaluation_runner.cpp` (depends on T015)
- [x] T017 [P] [US4] Add tests verifying negative query labeling and `negative_queries` / `semantic_false_positive_rate_pct` reporting in `tests/integration/test_eval_integration.cpp` (depends on T016)
- [x] T018 [P] Update [quickstart.md](file:///home/mayukh/projects/tessera/specs/012-real-semantic-data-plane/quickstart.md) status and verified results after running validation scenarios in `specs/012-real-semantic-data-plane/quickstart.md`
- [x] T019 Compile all targets under Debug + ASan/UBSan (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) with 0 warnings, run `ctest --test-dir build --output-on-failure --parallel $(nproc)`, run `bash scripts/verify_metrics_format.sh`, run `./build/evaluation_harness --queries=1000 --threads=4` + `python3 scripts/verify_ci_gates.py`, and run Scenario 1 from `specs/012-real-semantic-data-plane/quickstart.md`

---

## Dependencies & Execution Order

```mermaid
flowchart LR
    Phase1[Phase 1: CMake & Pool Config] --> Phase2[Phase 2: US1 - RESP2, AUTH & EVALSHA]
    Phase2 --> Phase3[Phase 3: US2 - RediSearch HNSW VectorStore]
    Phase1 --> Phase4[Phase 4: US3 - ONNX Embeddings & main.cpp]
    Phase3 --> Phase4
    Phase4 --> Phase5[Phase 5: US4 - Calibrated Eval & Full Verification]
```

### Parallel Opportunities
- `T002` (`redis_pool.*`) runs in parallel with `T001` (`CMakeLists.txt`).
- `T010` (`onnx_embedding.*`), `T013` (`.env.example` / `deploy/`), and `T015` (`evaluation_dataset.*`) touch disjoint files and can run in parallel.
- `T005` (`test_redis_pool.cpp`), `T008` (`test_vector_store.cpp`), `T011` (`test_embedding.cpp`), and `T017` (`test_eval_integration.cpp`) touch disjoint test files.
