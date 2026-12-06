# Feature Specification: Real Semantic Data Plane (RediSearch HNSW, ONNX Embeddings & Hardened RESP2 Redis)

**Feature Branch**: `012-real-semantic-data-plane`  
**Created**: 2026-12-06  
**Status**: Draft  
**Input**: User description: "Real Semantic Data Plane: RediSearch HNSW, ONNX Embeddings & Hardened RESP2 Redis: Extend SocketRedisClient with full RESP2 array/bulk/error parsing, optional REDIS_PASSWORD authentication, and EVALSHA script caching with NOSCRIPT fallback. Implement real RediSearch HNSW vector indexing in RediSearchVectorStore (FT.CREATE index initialization, HSET binary embedding blobs with TTL, FT.SEARCH KNN cosine lookup, and prefix Clear) with fail-open resilience when RediSearch is absent. Integrate optional ONNX Runtime CPU inference (TESSERA_HAS_ONNXRUNTIME) into OnnxEmbeddingEngine for all-MiniLM-L6-v2 384-d embeddings with safe fallback, wire real OnnxEmbeddingEngine and RediSearchVectorStore into main.cpp (via ONNX_MODEL_PATH, ONNX_VOCAB_PATH, REDIS_PASSWORD, and --mock-vector-store), and calibrate EvaluationDataset with negative non-paraphrase queries to measure both semantic precision and recall under unit, integration, and ASan/UBSan tests."

---

## User Scenarios & Testing *(mandatory)*

### User Story 1 - Hardened RESP2 Redis Client with Auth & `EVALSHA` Script Caching (Priority: P1) 🎯 MVP

As a gateway operator running multi-replica Tessera instances against secured Redis / Redis Stack clusters, I want the native Redis socket client to authenticate via optional `REDIS_PASSWORD`, parse full RESP2 protocol replies (simple strings, errors, integers, bulk strings, null bulk/arrays, and nested arrays), and execute atomic rate-limit scripts via `EVALSHA` with automatic `NOSCRIPT` fallback, so that Redis connections never break on multi-line/nested responses, password-protected Redis deployments work securely, and rate limiting avoids transmitting full Lua source on every request.

**Why this priority**: Both distributed vector search (`FT.SEARCH` returns nested RESP2 arrays) and authenticated production Redis (`REDIS_PASSWORD` + `EVALSHA`) depend on a complete, resilient RESP2 protocol client.

**Independent Test**:
1. Connect the RESP2 client to a local loopback mock RESP2 server (or live Redis Stack container) configured with password auth, nested array responses, error frames, and `NOSCRIPT` simulation.
2. Verify `AUTH` executes on connect when `REDIS_PASSWORD` is configured, `EVALSHA` succeeds on subsequent calls after initial `NOSCRIPT` fallback loads the script, and nested arrays/nulls/errors decode safely without socket desynchronization.

**Acceptance Scenarios**:
1. **Given** `REDIS_PASSWORD` is configured,  
   **When** the Redis client establishes a connection,  
   **Then** it sends `AUTH <password>` prior to issuing `PING`, cache, rate-limit, or search commands, and treats invalid-auth responses as unhealthy connection failures rather than passing unauthenticated commands.
2. **Given** atomic rate-limit execution runs repeatedly on a connected Redis instance,  
   **When** the client invokes the Lua rate limiter,  
   **Then** it attempts `EVALSHA <sha1>` first and, only upon receiving a `NOSCRIPT` error, automatically uploads and evaluates via `EVAL` before resuming `EVALSHA` on subsequent requests.
3. **Given** Redis returns nested RESP2 arrays (such as `FT.SEARCH` results), null bulk strings (`$-1`), null arrays (`*-1`), or `-ERR` protocol errors,  
   **When** the RESP2 decoder parses the stream,  
   **Then** every value type is decoded cleanly within bounded allocations and stream alignment is preserved for subsequent commands on the pooled connection.

---

### User Story 2 - Distributed RediSearch HNSW Vector Cache (`RediSearchVectorStore`) (Priority: P1)

As a platform architect scaling Tessera horizontally across multiple gateway replicas, I want Tier 2 semantic cache lookups and writes to execute real RediSearch HNSW vector indexing (`FT.CREATE`, `HSET` with binary float32 embeddings and TTL, `FT.SEARCH ... KNN`, and prefix `Clear`) against Redis Stack while failing open safely if RediSearch is unavailable, so that semantic cache hits are shared across all gateway replicas rather than trapped in single-process RAM.

**Why this priority**: Currently the live server defaults to an in-memory mock vector index while `RediSearchVectorStore::Search()` returns empty misses—preventing cross-replica semantic cache sharing and persisting zero vectors in Redis Stack.

**Independent Test**:
1. Run `RediSearchVectorStore` against a loopback RESP2 server simulating Redis Stack (`FT.CREATE`, `HSET`, `EXPIRE`, `FT.SEARCH ... KNN`, `SCAN`/`DEL`) and against a plain Redis instance returning `-ERR unknown command 'FT.CREATE'`.
2. Verify schema initialization creates the HNSW cosine index idempotently (`Index already exists` treated as success), `Store` persists binary float32 vectors + metadata + TTL, `Search` converts cosine distance (`1.0 - distance`) accurately against `min_similarity`, and missing RediSearch triggers fail-open misses cleanly without crashing.

**Acceptance Scenarios**:
1. **Given** a healthy Redis Stack connection,  
   **When** `RediSearchVectorStore` initializes and stores a semantic cache entry,  
   **Then** it creates the HNSW cosine index (`384` dimensions, float32) idempotently, stores the prompt, model, normalized binary embedding blob, and serialized response in a Redis hash, and applies the configured TTL (`EXPIRE`).
2. **Given** a semantically similar query embedding is searched above `min_similarity`,  
   **When** `RediSearchVectorStore` queries `FT.SEARCH ... KNN 1`,  
   **Then** it parses the returned cosine distance (`similarity = 1.0 - distance`), returns a semantic cache hit (`cache_tier = "semantic"`) if `similarity >= min_similarity`, and returns a miss otherwise.
3. **Given** the connected Redis instance lacks the RediSearch module or returns an error on `FT.CREATE`/`FT.SEARCH`,  
   **When** semantic lookup or storage executes,  
   **Then** the store fails open gracefully as a cache miss without crashing or blocking Tier 1 exact caching or upstream model routing.

---

### User Story 3 - Optional ONNX Runtime CPU Embeddings & Production Data-Plane Wiring (Priority: P1)

As a deployment engineer, I want `OnnxEmbeddingEngine` to optionally execute real neural embedding inference (`all-MiniLM-L6-v2`, 384-d mean-pooled + L2-normalized vectors) when ONNX Runtime is available at build time and a model/vocab path is configured—with seamless built-in fallback otherwise—and I want `gateway_server` wired to use real `OnnxEmbeddingEngine` and `RediSearchVectorStore` by default unless offline mock flags are passed, so that live deployments leverage genuine semantic similarity rather than hardcoded in-memory mocks.

**Why this priority**: Even with RediSearch active, token-hashing mocks cannot capture true semantic paraphrases or distinguish unrelated prompts cleanly without real neural embeddings when deployed with ONNX Runtime.

**Independent Test**:
1. Configure `gateway_server` with `ONNX_MODEL_PATH`, `ONNX_VOCAB_PATH`, `REDIS_PASSWORD`, and `--mock-vector-store` (or live Redis/ONNX when present).
2. Verify builds succeed cleanly both with and without ONNX Runtime installed (`TESSERA_HAS_ONNXRUNTIME`), explicit invalid model paths behave per policy, and `gateway_server` selects live vs mock vector/Redis stores deterministically from flags/environment.

**Acceptance Scenarios**:
1. **Given** the project is built with ONNX Runtime present (`TESSERA_HAS_ONNXRUNTIME`) and valid `ONNX_MODEL_PATH` / `ONNX_VOCAB_PATH`,  
   **When** `OnnxEmbeddingEngine` initializes and embeds a prompt,  
   **Then** it tokenizes via WordPiece (`BertTokenizer`), executes the ONNX session over CPU (`input_ids`, `attention_mask`, `token_type_ids`), mean-pools hidden states using `attention_mask`, and returns a unit L2-normalized 384-dimensional vector.
2. **Given** ONNX Runtime is absent at build time OR `ONNX_MODEL_PATH` is left unset,  
   **When** `OnnxEmbeddingEngine` initializes,  
   **Then** it logs a clear diagnostic and falls back cleanly to the built-in lightweight embedding generator; when `ONNX_MODEL_PATH` or `ONNX_VOCAB_PATH` is explicitly set to a missing or unreadable file, server startup fails fast with an explicit error rather than silently degrading neural embeddings.
3. **Given** `gateway_server` starts up,  
   **When** configuring Tier 2 semantic cache and Redis connection pool,  
   **Then** it wires `OnnxEmbeddingEngine` and selects `RediSearchVectorStore` automatically whenever `--mock-redis` and `--mock-vector-store` are unset (failing open cleanly as cache misses if Redis lacks RediSearch), while selecting `MockVectorIndex` when `--mock-redis` or `--mock-vector-store` is passed.

---

### User Story 4 - Calibrated Semantic Evaluation Dataset & Sanitizer Verification (Priority: P2)

As an ML systems engineer tuning semantic cache thresholds, I want `EvaluationDataset` to include negative non-paraphrase prompt pairs alongside genuine paraphrase clusters, and full unit/integration test coverage across RESP2 parsing, `EVALSHA`, RediSearch KNN queries, ONNX tensor math/fallback, and negative precision metrics under ASan/UBSan, so that evaluation reports reflect true semantic precision/false-positive rates rather than inflated synthetic collisions.

**Why this priority**: Currently synthetic evaluation reports show >99% semantic hit rates on 30%-paraphrase datasets because token hashing collides on distinct prompts; adding explicit negative pairs and false-positive tracking ensures accurate threshold calibration.

**Independent Test**: Run `unit_tests`, `integration_tests` (including RESP2 + RediSearch + ONNX fallback loopback tests), and `evaluation_harness` under Debug + ASan/UBSan and verify precision/false-positive metrics are reported accurately with zero leaks.

**Acceptance Scenarios**:
1. **Given** `EvaluationDataset` generates a mixed evaluation workload of exact repeats, semantic paraphrases, and distinct non-paraphrase queries,  
   **When** `evaluation_harness` completes,  
   **Then** the dataset provides distinct negative non-paraphrase queries with ground-truth labels and reports true-positive semantic hits vs false-positive rate cleanly without breaking CI SLA gates.
2. **Given** unit and integration test suites run under Debug + ASan/UBSan (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`),  
   **When** testing RESP2 nested arrays/`AUTH`/`EVALSHA`, `RediSearchVectorStore` (`FT.CREATE`/`HSET`/`FT.SEARCH`/`Clear`/fail-open), and `OnnxEmbeddingEngine`,  
   **Then** 100% of tests pass with zero warnings or memory/socket leaks.

---

### Edge Cases

- What happens when a Redis TCP reply spans multiple `recv()` packets or contains binary `\0` bytes inside a RESP2 bulk string (e.g., `$1536\r\n<binary float32 embedding>\r\n`)? The RESP2 parser MUST read exact byte lengths (`bulk_len`) via buffered socket I/O rather than stopping at `\0` or scanning line-by-line inside bulk payloads.
- What happens when `SocketRedisClient` receives `NOSCRIPT` during `EVALSHA`? It retries once with `EVAL`, preserves the response, and does not trip rate-limit fail-open unless the retry itself fails.
- What happens when `FT.CREATE` returns `-ERR Index already exists` (case-insensitive)? `RediSearchVectorStore::InitializeSchema()` treats an existing index as valid and idempotent (`return true`).
- What happens when `RediSearchVectorStore::Clear()` runs on a large keyspace? It uses non-blocking `SCAN 0 MATCH <prefix>* COUNT 100` cursor iteration + batched `DEL` rather than blocking `KEYS *`.
- What happens when `OnnxEmbeddingEngine` receives empty text or all-padding tokens? Mean pooling clamps denominator (`std::max(1.0f, mask_sum)`) and `Normalize()` guarantees a valid unit vector (`Norm() ≈ 1.0`, zero NaNs).
- What happens if Redis closes the connection mid-pool (idle timeout / restart)? `SocketRedisClient` detects EOF cleanly, reconnects + re-authenticates (`AUTH` if `REDIS_PASSWORD` is set), and avoids returning stale buffered bytes from prior failed commands.

---

## Requirements *(mandatory)*

### Functional Requirements

- **FR-001**: `SocketRedisClient` MUST implement a buffered, binary-safe RESP2 decoder supporting simple strings (`+`), errors (`-`), integers (`:`), bulk strings (`$` including `$-1` null), and nested arrays (`*` including `*-1` null).
- **FR-002**: `SocketRedisClient` and `RedisPoolConfig` MUST support optional `REDIS_PASSWORD` authentication, automatically executing `AUTH` upon connecting/reconnecting before marking the connection healthy.
- **FR-003**: `SocketRedisClient::EvalRateLimitLua` MUST compute/cache the Lua script SHA-1 once, execute `EVALSHA`, and transparently fall back to `EVAL` on `NOSCRIPT` errors.
- **FR-004**: `RediSearchVectorStore::InitializeSchema` MUST execute `FT.CREATE` for an HNSW cosine float32 index (`384` dims) and handle `Index already exists` idempotently.
- **FR-005**: `RediSearchVectorStore::Store` MUST store prompt, model, binary float32 embedding blob, serialized response, and timestamp via `HSET` (applying `EXPIRE` TTL when `ttl_seconds > 0`).
- **FR-006**: `RediSearchVectorStore::Search` MUST query `FT.SEARCH <index> "*=>[KNN 1 @vector $blob AS score]" PARAMS 2 blob <1536B> SORTBY score RETURN 4 prompt response model score DIALECT 2`, compute `similarity = 1.0f - distance`, and return a hit when `similarity >= min_similarity`, failing open cleanly on RediSearch errors.
- **FR-007**: `RediSearchVectorStore::Clear` MUST remove cached entries under `key_prefix_` using cursor-based `SCAN` + `DEL`.
- **FR-008**: CMake MUST optionally detect ONNX Runtime (`TESSERA_HAS_ONNXRUNTIME`) without breaking builds where ONNX Runtime is absent, and `OnnxEmbeddingEngine` MUST compute 384-d mean-pooled L2-normalized embeddings via ONNX Runtime when enabled and valid, falling back cleanly to `MockEmbeddingEngine` otherwise.
- **FR-009**: `src/main.cpp` MUST read `ONNX_MODEL_PATH`, `ONNX_VOCAB_PATH`, `REDIS_PASSWORD` (`--redis-password=`), and `--mock-vector-store`, wiring `OnnxEmbeddingEngine` and the configured vector store cleanly without hardcoded mocks in production mode.
- **FR-010**: `EvaluationDataset` and `EvaluationRunner` MUST include distinct non-paraphrase negative queries with ground-truth labels and report semantic precision / false-positive metrics alongside recall and SLA gates.
- **FR-011**: Unit and integration tests MUST cover binary-safe RESP2 decoding, `AUTH`, `EVALSHA`/`NOSCRIPT`, `RediSearchVectorStore` (`FT.CREATE`/`HSET`/`FT.SEARCH`/`SCAN`/`DEL`/fail-open), `OnnxEmbeddingEngine` normalization & fallback, and `EvaluationDataset` negative pairs under Debug + ASan/UBSan.

### Key Entities

- **RESP2 Value (`RespValue`)**: Recursive value representation (`SimpleString`, `Error`, `Integer`, `BulkString`, `Null`, `Array`) decoded binary-safely from buffered TCP streams.
- **Redis Connection Config (`RedisPoolConfig`)**: Extended with optional `password` (`REDIS_PASSWORD`) applied across pooled connections on connect/reconnect.
- **RediSearch Vector Index (`RediSearchVectorStore`)**: Schema-managed HNSW cosine vector store storing binary 384-d `FLOAT32` embeddings in Redis hashes with TTL expiration.
- **ONNX Runtime Session (`OnnxEmbeddingEngine`)**: Optional CPU inference session over `all-MiniLM-L6-v2` with WordPiece `BertTokenizer` inputs and mean-pooled L2-normalized outputs.
- **Evaluated Query Ground Truth (`EvaluationQuery`)**: Synthetic evaluation query tagged with expected semantic match vs non-paraphrase negative label for precision/recall calibration.

---

## Success Criteria *(mandatory)*

### Measurable Outcomes

- **SC-001**: 100% of RESP2 response types (including binary 1,536-byte float32 embeddings containing `\0` bytes, fragmented TCP reads, nested arrays, and `NOSCRIPT` fallback) parse cleanly without framing corruption or ASan errors.
- **SC-002**: `RediSearchVectorStore` persists, retrieves by cosine similarity (`>= min_similarity`), expires by TTL, clears via `SCAN`+`DEL`, and fails open gracefully when RediSearch is absent.
- **SC-003**: Builds succeed with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) both with and without `TESSERA_HAS_ONNXRUNTIME`, producing valid unit-normalized 384-d embeddings (`|norm - 1.0| < 1e-4`, zero NaNs).
- **SC-004**: `EvaluationHarness` passes all CI SLA gates (`1,000` queries, `0` failures, `>= 80%` p95 latency reduction, `< 500 MB` RSS) while reporting explicit negative-query false-positive metrics.
- **SC-005**: 100% of `unit_tests`, `integration_tests`, `concurrency_test`, and `ratelimit_concurrency_test` pass under Debug + ASan/UBSan with zero memory or socket leaks.

---

## Assumptions

- Local builds without `libonnxruntime-dev` installed remain first-class: `TESSERA_HAS_ONNXRUNTIME` is purely optional in CMake, identical to how `TESSERA_HAS_SYSTEM_GRPC` is optional.
- `scripts/verify_ci_gates.py` compatibility is preserved so existing 1,000-query CI evaluation SLA gates remain green.
