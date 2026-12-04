# Research & Architectural Decisions: Security Hardening (011)

**Feature**: `011-security-hardening-auth`  
**Date**: 2026-12-04  
**Scope**: Upstream TLS verification, structured upstream JSON, constant-time bearer authentication, CORS preflight, per-client ingress rate limiting, and loopback security verification.

---

## 1. Upstream OpenSSL Verification & Shared `SSL_CTX` Lifecycle

- **Decision**: Construct an immutable, reference-counted shared `SSL_CTX` (`std::shared_ptr<SSL_CTX>` with `SSL_CTX_free` custom deleter) initialized cleanly via `TLS_client_method()`, `SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)`, and `SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr)`. Use `SSL_CTX_load_verify_locations(ctx, ca_file, nullptr)` when `TESSERA_TLS_CA_FILE` (or `ca_file`) is specified (failing fast at config/init if missing or unreadable), and `SSL_CTX_set_default_verify_paths(ctx)` when unset. For each outbound HTTPS connection, verify hostname using SAN IP matching (`X509_VERIFY_PARAM_set1_ip_asc`) when the host parses as an IPv4/IPv6 literal (`inet_pton`) and DNS hostname matching (`SSL_set1_host`) otherwise, then explicitly assert `SSL_get_verify_result(ssl) == X509_V_OK` after `SSL_connect(ssl) > 0`.
- **Rationale**:
  - OpenSSL leaves `SSL_VERIFY_NONE` enabled unless `SSL_CTX_set_verify(..., SSL_VERIFY_PEER, ...)` is explicitly configured; checking only `SSL_set_tlsext_host_name` performs SNI without validating certificate chains or SAN hostnames.
  - Distinguish IP literals vs DNS names because OpenSSL `SSL_set1_host` strictly checks `dNSName` SANs, whereas loopback HTTPS tests (`127.0.0.1`) and internal IP endpoints use `iPAddress` SANs (`X509_VERIFY_PARAM_set1_ip_asc`).
  - Reusing a verified read-only `SSL_CTX` across concurrent requests (thread-safe in OpenSSL 1.1+/3.x for `SSL_new(ctx)`) eliminates repeated filesystem trust-store parsing on cache misses and prevents FD/heap leaks via RAII `UniqueSsl` / `UniqueFd` wrappers.
- **Alternatives Considered**:
  - Per-request `SSL_CTX_new`: Rejected due to high CPU/filesystem trust-store reload overhead on every request and redundant failure modes.
  - Soft fallback to system roots when `TESSERA_TLS_CA_FILE` is unreadable: Rejected per `Q1: A` because silent fallback masks broken private-PKI configuration.

---

## 2. Structured Upstream JSON Serialization & Parsing

- **Decision**: Refactor `HttpUpstreamClient::SerializeOpenAIRequest` and `HttpUpstreamClient::ParseOpenAIResponse` (`src/backend/upstream_client.cpp`) to build and parse JSON exclusively via `tessera::JsonValue` (`include/tessera/common/json.hpp`), reusing strict RFC 8259 string escaping (quotes, backslashes, `\n`, `\r`, `\t`, control bytes `0x00`–`0x1F`), UTF-16 surrogate decoding, nested object extraction, and bounded recursion depth (`max_depth = 64`). Keep chunked transfer-encoding decoding prior to JSON parsing and preserve HTTP status-code mapping (`429`, `5xx`, non-200 non-JSON HTML error fallback).
- **Rationale**: Manual string concatenation did not escape `req.model`, `msg.role`, or arbitrary `0x00`–`0x1F` control bytes, and naive `.find("\"content\":")` could match substrings inside system prompts, decoy metadata fields, or fail on escaped characters. Reusing `JsonValue` eliminates duplicated JSON logic while inheriting all existing unit-tested safeguards.
- **Alternatives Considered**:
  - Adding an external JSON library (`nlohmann/json` or `yyjson`): Unnecessary since `common/json.hpp` already handles depth-bounded OpenAI AST roundtrips with zero external dependencies.

---

## 3. Constant-Time Gateway Authentication & Per-Client Distributed Quotas

- **Decision**: Introduce a focused `GatewayAuthRegistry` module (`include/tessera/server/auth.hpp` + `src/server/auth.cpp`) holding parsed API key entries `{sha256_digest_hex, key_id_prefix, optional_rpm}`. Parse comma-separated `GATEWAY_API_KEYS` supporting `<token>` or `<token>:<rpm>` entries (rejecting empty tokens or malformed `:rpm` values cleanly at startup). Validate inbound Bearer tokens (case-insensitive `"bearer "` scheme + trimmed token) by hashing the candidate with `Sha256::Hash` and comparing against EVERY entry's 64-byte hex digest using OpenSSL `CRYPTO_memcmp` without early break, recording the matched entry index branchlessly. When enabled, enforce auth on `/v1/chat/completions`, `/v1/models`, and RPC `ChatCompletion` BEFORE rate limiting or cache lookup; leave `/health`, `/metrics`, and RPC `Check` open for orchestrator probes and Prometheus scrapers.
- **Rationale**:
  - Hashing candidate tokens with SHA-256 into fixed 64-byte hex before constant-time comparison removes token-length timing leakage and ensures raw secrets never sit directly in rate-limit keys or structured logs (`key_id = digest[0..12)`).
  - Iterating across all configured entries prevents timing leaks over key count/index ordering.
  - Using OpenSSL `CRYPTO_memcmp` avoids compiler optimizations that could re-introduce short-circuiting into hand-written loops.
- **Alternatives Considered**:
  - Storing keys in an `std::unordered_set<std::string>`: Vulnerable to length/bucket hash timing variance and requires careful log sanitization.
  - Authenticating `/health` or `/metrics`: Explicitly rejected by specification (`FR-008`) because container healthchecks and Prometheus scrapers expect unauthenticated probes.

---

## 4. Per-Client Rate Limiting & Stateless Distributed Redis Key Evaluation

- **Decision**: Extend `DistributedRateLimiter` (`include/tessera/ratelimit/rate_limiter.hpp`) with `CheckAndConsumeRule(std::string_view redis_key, const RateLimitRule& rule, double tokens_requested = 1.0)` sharing the exact same `EvalRateLimitLua` helper as `CheckAndConsume(provider)`. Derive the per-client Redis bucket key as `ratelimit:client:key_<key_id>:minute` when authenticated, or `ratelimit:client:ip_<peer_ip>:minute` when unauthenticated and `client_rpm > 0` (`GATEWAY_CLIENT_RPM`). Propagate client peer IP (`HttpRequest::client_ip`, `RpcClientContext` peer IP) from `accept()` / gRPC `ctx.peer()`. When a key specifies `<token>:<rpm>`, that override supersedes `GATEWAY_CLIENT_RPM`.
- **Rationale**:
  - Avoids unbounded memory growth in the gateway's in-process `rules_by_provider_` map when thousands of distinct API keys or IPs hit the server—only expiring Redis Lua keys (`ttl_seconds = 60`) track per-caller windows, shared across replicas cleanly (`Q3: A`).
  - Reuses the exact atomic Redis Lua token bucket logic (`MockRedisClient` / `SocketRedisClient`) already concurrency-tested in `ratelimit_concurrency_test`.

---

## 5. CORS Preflight (`OPTIONS`) & Client CLI Support

- **Decision**: Add `cors_allow_origin` (`"*"` default, `"none"` to disable; configurable via `CORS_ALLOW_ORIGIN` / `--cors-allow-origin=`) to `ServerConfig`. When enabled (`!= ""` and `!= "none"`), `GatewayServer` handles `OPTIONS` requests on `/v1/chat/completions`, `/v1/models`, and `/health` with `204 No Content`, returning `Access-Control-Allow-Origin`, `Access-Control-Allow-Methods: GET, POST, OPTIONS`, `Access-Control-Allow-Headers: Authorization, Content-Type, Cache-Control, X-Correlation-Id`, and `Access-Control-Max-Age: 86400` BEFORE authentication checks, and appends `Access-Control-Allow-Origin` (+ `Vary: Origin` if not `*`) to HTTP responses on OpenAI routes. Update `RpcClient` and `tools/gateway_client.cpp` with `--api-key=<token>` / `GATEWAY_API_KEY` env support sent via HTTP `Authorization: Bearer ...`, gRPC metadata `authorization`, and TCP JSON RPC `"authorization"` field.
- **Rationale**: Browser SDKs issue unauthenticated `OPTIONS` preflight requests prior to `POST /v1/chat/completions`; handling preflight cleanly before bearer checks guarantees web interoperability while preserving zero unauthorized model inference.
