# Tasks: Security Hardening (Upstream TLS Verification, Structured JSON & Ingress Auth)

**Input**: Design documents from `/specs/011-security-hardening-auth/`  
**Prerequisites**: [plan.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/plan.md) (required), [spec.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/spec.md) (required), [research.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/research.md), [data-model.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/data-model.md), [security_hardening_contract.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/contracts/security_hardening_contract.md), [quickstart.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/quickstart.md)

**Tests**: Explicitly requested per specification (`FR-012`) and Tessera Constitution Principle IV (unit tests, loopback HTTPS OpenSSL cert verification, auth/CORS/quota tests, and ASan/UBSan cleanliness).

**Organization**: Tasks are grouped by user story in priority order (`US1` -> `US2` -> `US3` -> `US4`) so each increment is independently buildable and testable.

## Format: `[ID] [P?] [Story] Description`

- **[P]**: Can execute in parallel (different files, no dependencies on incomplete tasks)
- **[Story]**: User story label (`US1`, `US2`, `US3`, `US4`) for story phases only
- Every task includes exact file paths and field/constraint specifications from `data-model.md` / `security_hardening_contract.md`

---

## Phase 1: Setup (Build Registration & Security Config Extensions)

**Purpose**: Register new modular auth/test files and extend shared configuration structs and environment propagation.

- [x] T001 Register `src/server/auth.cpp` in `CORE_SOURCES`, `tests/unit/test_auth.cpp` in `unit_tests`, and `tests/integration/test_security_hardening.cpp` in `integration_tests` in `CMakeLists.txt`
- [x] T002 [P] Extend `ServerConfig` with `api_keys_raw` (default `""`), `cors_allow_origin` (default `"*"`), `client_rpm` (`uint32_t`, default `0` = disabled), and `tls_ca_file` (default `""`) in `include/tessera/server/server_config.hpp`, and add `tls_ca_file` (default `""`) to `UpstreamProviderConfig` and `ProviderConfig` in `include/tessera/routing/circuit_types.hpp`
- [x] T003 [P] Read optional `TESSERA_TLS_CA_FILE` environment variable in provider loading (`DefaultGroqConfig`, `DefaultOpenRouterConfig`, indexed `PROVIDER_*`, named `TESSERA_PROVIDERS`) and populate `ProviderConfig::tls_ca_file` in `src/routing/provider_registry.cpp` (depends on T002)

---

## Phase 2: Foundational (Auth Registry & Stateless Per-Client Quota Primitive)

**Purpose**: Core constant-time Bearer credential verifier, stateless Redis Lua client-quota helper, and unit tests blocking downstream story work.

**⚠️ CRITICAL**: Complete Phase 2 before `US3` implementation cleanly integrates auth and per-client quotas.

- [x] T004 [P] Implement `GatewayAuthRegistry`, `ApiKeyEntry` (`sha256_hex` 64-char lowercase hex, `key_id` 12-char SHA-256 prefix, optional positive integer `rpm_override`), and `AuthCheckResult` with strict CSV parsing (`<token>` or `<token>:<positive_int_rpm>`, ignoring empty entries cleanly, rejecting missing token or `:rpm <= 0`), case-insensitive `Bearer ` header trimming, and constant-time comparison across all entries via `Sha256::Hash` + OpenSSL `CRYPTO_memcmp` without early break in `include/tessera/server/auth.hpp` and `src/server/auth.cpp`
- [x] T005 [P] Add `DistributedRateLimiter::CheckAndConsumeRule(std::string_view redis_key, const RateLimitRule& rule, double tokens_requested = 1.0)` sharing the existing `EvalRateLimitLua` helper cleanly without mutating `rules_by_provider_` in `include/tessera/ratelimit/rate_limiter.hpp` and `src/ratelimit/rate_limiter.cpp`
- [x] T006 Create unit tests verifying `GATEWAY_API_KEYS` CSV parsing, malformed `:rpm` rejection, constant-time Bearer token acceptance/rejection (`Bearer ` case-insensitivity, trimmed whitespace, prefix non-match, empty-token rejection), key-ID derivation (`12` hex chars), and `CheckAndConsumeRule` Redis bucket isolation in `tests/unit/test_auth.cpp` (depends on T001, T004, T005)

**Checkpoint**: Auth registry and distributed client quota helper implemented and unit-tested.

---

## Phase 3: User Story 1 - Strict Upstream TLS Certificate & Hostname Verification (Priority: P1) 🎯 MVP

**Goal**: Enforce strict OpenSSL peer certificate and SAN hostname/IP verification (`SSL_VERIFY_PEER`, `SSL_set1_host` / `X509_VERIFY_PARAM_set1_ip_asc`, `X509_V_OK`) across all `https://` upstream calls using a reused shared `SSL_CTX` and fail-fast custom CA path handling.

**Independent Test**: Spin up offline loopback HTTPS servers in C++ using OpenSSL X.509 test certificates (trusted CA + `SAN DNS:localhost`/`IP:127.0.0.1`, untrusted self-signed, expired, wrong-hostname) and verify fail-closed `502` vs `200` and fail-fast missing `TESSERA_TLS_CA_FILE`.

### Tests for User Story 1

- [x] T007 [P] [US1] Create loopback HTTPS TLS verification integration test suite generating temporary OpenSSL X.509 CA/leaf certificates covering trusted DNS/IP SAN success, untrusted self-signed fail-closed `502`, expired cert rejection, wrong-hostname SAN rejection, custom `tls_ca_file` trust, fail-fast unreadable CA path detection, and plaintext local `http://` continuity in `tests/integration/test_security_hardening.cpp` (depends on T001, T002)

### Implementation for User Story 1

- [x] T008 [US1] Implement immutable RAII shared `SSL_CTX` (`TLS1_2_VERSION`, `SSL_VERIFY_PEER`, fail-fast `SSL_CTX_load_verify_locations` when `tls_ca_file` set or `SSL_CTX_set_default_verify_paths` otherwise), `HttpUpstreamClient::IsTlsConfigValid(std::string* error_msg = nullptr)` and static `ValidateTlsCaFile(...)`, per-connection SAN verification (`X509_VERIFY_PARAM_set1_ip_asc` for `inet_pton` IP literals, `SSL_set1_host` + SNI for DNS hosts), and explicit `SSL_get_verify_result(ssl) == X509_V_OK` enforcement failing closed with HTTP `502` before `SSL_write` in `include/tessera/backend/upstream_client.hpp` and `src/backend/upstream_client.cpp` (depends on T002, T003)
- [x] T009 [US1] Validate explicit `TESSERA_TLS_CA_FILE` (`--tls-ca-file=`) readability/PEM loading directly via `HttpUpstreamClient::ValidateTlsCaFile` at gateway startup (even when `--mock-upstreams` is enabled) and exit non-zero cleanly with an explicit error log if invalid or missing in `src/main.cpp` (depends on T008)

**Checkpoint**: User Story 1 (MVP) complete. Upstream HTTPS traffic strictly verifies peer certificates & hostnames with shared `SSL_CTX` reuse.

---

## Phase 4: User Story 2 - Structured & Properly Escaped Upstream JSON Handling (Priority: P1)

**Goal**: Replace raw string concatenation and ad-hoc substring scanning in `HttpUpstreamClient` outbound formatting and inbound response/error extraction with Tessera's depth-bounded `JsonValue` codec.

**Independent Test**: Submit prompts containing quotes, backslashes, `0x00`–`0x1F` control chars, UTF-16 surrogates, and decoy `"content":` keys, plus inject empty `choices: []`, nested `error.message`, truncated JSON, depth `> 64`, and HTML `5xx` responses against `HttpUpstreamClient`.

### Tests for User Story 2

- [x] T010 [P] [US2] Add unit tests validating `HttpUpstreamClient::SerializeOpenAIRequest` (full escaping across `model`, `role`, `content`, optional `name`) and `ParseOpenAIResponse` (escaped content/decoy substrings, `usage`, empty `choices: []`, nested `error.message`, corrupted `2xx` JSON mapped to `502`, depth `> 64` rejection, non-JSON `5xx` HTML fallback) in `tests/unit/test_json.cpp`

### Implementation for User Story 2

- [x] T011 [US2] Refactor `HttpUpstreamClient::SerializeOpenAIRequest` and `HttpUpstreamClient::ParseOpenAIResponse` to use `JsonValue::MakeObject` / `JsonValue::MakeArray` / `Dump` and `JsonValue::Parse(..., max_depth = 64)` cleanly, handling `choices: []`, nested `error.message`, malformed `2xx` JSON (`502`), and non-JSON `4xx`/`5xx` error bodies safely in `src/backend/upstream_client.cpp` (depends on T008)

**Checkpoint**: User Story 2 complete. All upstream JSON formatting and response decoding is strictly escaped and depth-bounded.

---

## Phase 5: User Story 3 - Gateway Bearer Authentication, CORS Preflight & Per-Client Quotas (Priority: P1)

**Goal**: Enforce optional `GATEWAY_API_KEYS` constant-time Bearer auth (`401 authentication_error` / RPC `UNAUTHENTICATED`), CORS `OPTIONS` `204` + OpenAI response headers (`CORS_ALLOW_ORIGIN` default `*`, `"none"` to disable), and per-client distributed Redis quotas (`GATEWAY_CLIENT_RPM` / `<key>:<rpm>`) across HTTP & RPC ingress while leaving `/health` and `/metrics` unauthenticated, and update `gateway_client` with `--api-key`.

**Independent Test**: Run `gateway_server` with `GATEWAY_API_KEYS="alpha:2,beta:5"`, verify `/health` and `/metrics` remain `200`, `OPTIONS` returns `204` with CORS headers, missing/bad tokens return `401`/`UNAUTHENTICATED`, and exhausting `alpha` yields `429` (`Retry-After`) while `beta` stays unaffected.

### Tests for User Story 3

- [x] T012 [US3] Add live HTTP & RPC integration tests covering `GATEWAY_API_KEYS` enforcement (`401 authentication_error` + `WWW-Authenticate` on `/v1/chat/completions` & `/v1/models`, `UNAUTHENTICATED` on RPC `ChatCompletion`), unauthenticated `/health` & `/metrics` access, backward-compatible open ingress when unset, CORS `OPTIONS` `204` & `CORS_ALLOW_ORIGIN` (`*`, specific origin with `Vary: Origin`, `"none"`), and per-key `429` + `Retry-After` isolation in `tests/integration/test_security_hardening.cpp` (depends on T007)

### Implementation for User Story 3

- [x] T013 [P] [US3] Populate normalized host `HttpRequest::client_ip` (without `:port`) from `accept()` / `getpeername()` in `include/tessera/server/http_server.hpp` and `src/server/http_server.cpp`, and propagate optional `authorization` header/metadata plus normalized host `client_ip` (stripping `"ipv4:"`/`"ipv6:"` and `:port` from gRPC `ctx.peer()`) cleanly through gRPC `ServerContext` and TCP JSON RPC envelopes in `include/tessera/server/rpc_server.hpp` and `src/server/rpc_server.cpp`
- [x] T014 [US3] Wire `GatewayAuthRegistry` (failing `Start()` cleanly on invalid `api_keys_raw`), CORS `OPTIONS` (`204 No Content` when enabled; `405` without CORS headers when `"none"`) + uniform CORS headers on all OpenAI responses (`200`, SSE `BeginSseStream`, `400`/`401`/`413`/`429`/`503`; `Vary: Origin` when specific origin), optional `SetClientRateLimiter(std::shared_ptr<DistributedRateLimiter>)` executing `CheckAndConsumeRule` AFTER auth and BEFORE cache lookup (`ratelimit:client:key_<key_id>:minute` or `ratelimit:client:ip_<ip>:minute`), zero raw-secret logging, and `401` / `429` / `UNAUTHENTICATED` mapping into HTTP & RPC dispatch in `include/tessera/server/gateway_server.hpp` and `src/server/gateway_server.cpp` (depends on T004, T005, T013)
- [x] T015 [P] [US3] Add optional `api_key` support on `RpcClient` (`authorization: Bearer <token>` metadata on gRPC and `"authorization": "Bearer <token>"` field on TCP JSON RPC) in `include/tessera/server/rpc_client.hpp` and `src/server/rpc_client.cpp`, and add `--api-key=<token>` / `GATEWAY_API_KEY` env support across RPC & HTTP modes (passing `Authorization: Bearer <token>` via `HttpRequestSync`'s headers vector) in `tools/gateway_client.cpp`
- [x] T016 [US3] Parse `GATEWAY_API_KEYS` (`--api-keys=`), `GATEWAY_CLIENT_RPM` (`--client-rpm=`), `CORS_ALLOW_ORIGIN` (`--cors-allow-origin=`), and `--tls-ca-file=` / `TESSERA_TLS_CA_FILE` in `src/main.cpp`, attach `rate_limiter` via `GatewayServer::SetClientRateLimiter`, and fail startup non-zero cleanly on invalid auth/TLS configuration (depends on T009, T014)
- [x] T017 [P] [US3] Document `GATEWAY_API_KEYS`, `GATEWAY_CLIENT_RPM`, `CORS_ALLOW_ORIGIN`, and `TESSERA_TLS_CA_FILE` in `.env.example` and `deploy/.env.example`, and pass them cleanly as optional passthrough variables in `deploy/docker-compose.yml`

**Checkpoint**: User Story 3 complete. Full ingress authentication, CORS preflight, per-client distributed rate limits, and authenticated remote CLI are operational.

---

## Phase 6: User Story 4 - Concurrency, Security Faults & Polish (Priority: P2)

**Purpose**: Stress-test concurrent multi-key quota isolation and unauthorized abort safety under ASan/UBSan, update validation guide, and run full verification gates.

- [x] T018 [US4] Add multi-threaded concurrent multi-key auth and per-client quota isolation stress test + invalid-TLS/auth FD leak regression test in `tests/integration/test_security_hardening.cpp` (depends on T012, T014, T015, T016)
- [x] T019 [P] Update [quickstart.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/quickstart.md) status and verified commands after execution in `specs/011-security-hardening-auth/quickstart.md`
- [x] T020 Compile all targets cleanly under Debug + ASan/UBSan (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) with 0 warnings, pass full `ctest --test-dir build --output-on-failure --parallel $(nproc)` (`unit_tests`, `integration_tests`, `concurrency_test`, `ratelimit_concurrency_test`), run `bash scripts/verify_metrics_format.sh`, and run Scenario 1 authenticated CLI/`curl` verification from `specs/011-security-hardening-auth/quickstart.md`

---

## Dependencies & Execution Order

### Phase Dependencies

```mermaid
flowchart LR
    Phase1[Phase 1: Config & CMake] --> Phase2[Phase 2: GatewayAuthRegistry & Client Rate Helper]
    Phase2 --> Phase3[Phase 3: US1 - Strict Upstream TLS Verification]
    Phase3 --> Phase4[Phase 4: US2 - Structured Upstream JsonValue Codec]
    Phase2 --> Phase5[Phase 5: US3 - Bearer Auth, CORS & Per-Client Quotas]
    Phase4 --> Phase6[Phase 6: US4 - Concurrency Hardening & Full ASan/UBSan Verification]
    Phase5 --> Phase6
```

### Parallel Opportunities

- **Phase 1 & 2**: `T002` (`server_config.hpp` + `circuit_types.hpp`), `T004` (`server/auth.*`), and `T005` (`rate_limiter.*`) can be developed in parallel on disjoint files right alongside/after `T001` (`CMakeLists.txt`).
- **Phase 3 & 4**: `T007` (`test_security_hardening.cpp`) and `T008` (`upstream_client.*`) operate on disjoint files; `T010` (`test_json.cpp`) runs in parallel with `T011` (`upstream_client.cpp`).
- **Phase 5**: `T013` (`http_server.*` + `rpc_server.*`), `T015` (`rpc_client.*` + `gateway_client.cpp`), and `T017` (`.env.example` + `deploy/.env.example` + `deploy/docker-compose.yml`) touch disjoint files and execute cleanly in parallel before `T014` (`gateway_server.*`) & `T016` (`main.cpp`).

---

## Implementation Strategy

### MVP First (User Story 1 Only)
1. Complete Phase 1 (`T001`–`T003`) + Phase 3 (`T007`–`T009`) to close the critical MITM vulnerability in `HttpUpstreamClient` (`SSL_VERIFY_PEER`, hostname/IP SAN verification, shared `SSL_CTX`, fail-fast CA bundle).
2. Verify loopback HTTPS tests (`T007`) under ASan/UBSan cleanly.

### Full Incremental Security Hardening
1. Add Structured JSON codec in `HttpUpstreamClient` (`US2`: `T010`–`T011`).
2. Add constant-time Bearer auth, CORS preflight, distributed per-client quotas, and authenticated CLI (`US3`: `T012`–`T017`).
3. Finish multi-threaded stress checks and full CTest + quickstart validation (`US4`: `T018`–`T020`).
