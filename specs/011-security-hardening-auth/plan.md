# Implementation Plan: Security Hardening (Upstream TLS Verification, Structured JSON & Ingress Auth)

**Branch**: `011-security-hardening-auth` | **Date**: 2026-12-04 | **Spec**: [spec.md](file:///home/mayukh/projects/tessera/specs/011-security-hardening-auth/spec.md)  
**Input**: Feature specification from `/specs/011-security-hardening-auth/spec.md`

---

## Summary

Harden Tessera's outbound and inbound security boundaries across four cohesive pillars: (1) enforce strict OpenSSL peer certificate and SAN hostname/IP verification (`SSL_VERIFY_PEER`, `SSL_set1_host` / `X509_VERIFY_PARAM_set1_ip_asc`, `X509_V_OK`) across all `https://` connections in `HttpUpstreamClient` using a reused thread-safe `SSL_CTX` and fail-fast optional `TESSERA_TLS_CA_FILE` custom CA loading; (2) replace hand-rolled string concatenation and substring scraping in `HttpUpstreamClient` request serialization and response parsing with Tessera's depth-bounded `JsonValue` codec; (3) introduce `GatewayAuthRegistry` providing constant-time SHA-256 + `CRYPTO_memcmp` Bearer authentication (`GATEWAY_API_KEYS`), CORS preflight (`CORS_ALLOW_ORIGIN` defaulting to `*`), and stateless Redis Lua per-client/API-key rate limiting (`GATEWAY_CLIENT_RPM` + `key:rpm` overrides) wired across HTTP and RPC (gRPC + TCP JSON) ingress while keeping `/health` and `/metrics` probes intact and extending `gateway_client` with `--api-key` / `GATEWAY_API_KEY`; and (4) validate everything offline under ASan/UBSan with in-process loopback TLS servers using X.509 test certificates generated via OpenSSL EVP/X509 APIs.

---

## Technical Context

**Language/Version**: C++20 (`-std=gnu++20`, `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`)  
**Primary Dependencies**: OpenSSL (`libssl`, `libcrypto`: `SSL_CTX`, `X509_VERIFY_PARAM`, `CRYPTO_memcmp`, X.509 test cert generation in tests), POSIX sockets (`sys/socket.h`, `arpa/inet.h`), existing `JsonValue` & `Sha256` utilities, optional Protobuf + gRPC++ (`TESSERA_HAS_SYSTEM_GRPC`)  
**Storage**: Reuses `DistributedRateLimiter` + Redis Lua buckets (`ratelimit:client:<subject>:minute`) and existing two-tier cache; zero external third-party runtime dependencies added  
**Testing**: CTest (`unit_tests`, `integration_tests`, `ratelimit_concurrency_test`, `concurrency_test`) under Debug + ASan/UBSan (`-fsanitize=address,undefined`), adding unit tests (`test_auth.cpp`, extended `tests/unit/test_json.cpp`) and loopback TLS + auth + CORS + per-client quota tests (`test_security_hardening.cpp`)  
**Target Platform**: Linux (x86_64/arm64, CMake 3.25+ Ninja with GCC/Clang; compatible with both gRPC-enabled and TCP-RPC fallback builds)  
**Project Type**: Native C++20 API gateway library (`tessera_core`), server daemon (`gateway_server`), and remote CLI client (`gateway_client`)  
**Performance Goals**: `< 10 µs` auth & constant-time comparison overhead; eliminate per-request system trust-store loading via shared `SSL_CTX` reuse; zero blocking of healthy clients on rejected unauthorized or quota-limited peers  
**Constraints**: Zero raw TLS/socket leaks (`unique_ptr` custom deleters + `ScopedFd`); zero secret logging; fail closed on untrusted/mismatched HTTPS certs and unreadable explicit `TESSERA_TLS_CA_FILE`; 100% backward compatible when auth and per-client quotas are left unset  
**Scale/Scope**: Adds modular `server/auth.*` and security test files (`test_auth.cpp`, `test_security_hardening.cpp`); updates `upstream_client.*`, `gateway_server.*`, `http_server.*`, `rpc_server.*`, `rpc_client.*`, `rate_limiter.*`, `server_config.hpp`, `provider_registry.cpp`, `main.cpp`, `tools/gateway_client.cpp`, `CMakeLists.txt`, and `.env.example` / `deploy/.env.example`

---

## Constitution Check

*GATE: Must pass before Phase 0 research. Re-check after Phase 1 design.*

| Principle | Pre-Design Check | Post-Design Check | Notes |
|---|---|---|---|
| **I. Modern C++20 Architecture & Async Concurrency** | PASS | PASS | Wraps `SSL_CTX` / `SSL` / socket handles cleanly in RAII smart pointers; keeps shared `SSL_CTX` immutable across workers; adds cohesive `GatewayAuthRegistry` boundary cleanly. |
| **II. Determinism, Reliability & Fault-Tolerant Routing** | PASS | PASS | Fails closed deterministically on TLS cert/hostname mismatches (`502` triggering circuit breaker/failover), validates auth before quota/cache/routing (`401`/`UNAUTHENTICATED`), and reuses atomic Lua token buckets for per-client limits (`429`). |
| **III. Embedded Local Semantic Inference & Two-Tier Caching** | PASS | PASS | Unauthenticated callers never reach or pollute cache tiers; authorized requests preserve exact and semantic cache preemption cleanly. |
| **IV. Strict Quality Gate & Testing Mandate** | PASS | PASS | Deterministic offline loopback TLS certs (trusted CA, untrusted self-signed, wrong SAN hostname), JSON edge-case parsing, auth timing/format checks, CORS `OPTIONS`, and isolated client quota concurrency verified under ASan/UBSan. |
| **V. CI/CD Reproducibility, Tooling & Observability** | PASS | PASS | Compiles cleanly with strict `-Wconversion`/`-Wsign-conversion`; leaves `/health` and `/metrics` functional for existing CI healthcheck and `verify_metrics_format.sh`; documents new env vars in `.env.example` / Compose. |

---

## Project Structure

### Documentation (this feature)

```text
specs/011-security-hardening-auth/
├── plan.md                                  # This file
├── research.md                              # Phase 0 OpenSSL, constant-time auth & client quota design
├── data-model.md                            # Phase 1 entities, config extensions, & auth/quota flow
├── quickstart.md                            # Phase 1 end-to-end TLS, JSON, Auth, CORS & quota verification
├── contracts/
│   └── security_hardening_contract.md       # Phase 1 C++, HTTP/401/429/CORS, RPC metadata & env contracts
└── tasks.md                                 # Phase 2 output (/speckit-tasks command)
```

### Source Code (repository root)

```text
include/tessera/
├── backend/upstream_client.hpp              # Add TlsConfig/ValidateTlsConfig + shared SSL_CTX lifecycle
├── ratelimit/rate_limiter.hpp               # Add CheckAndConsumeRule(redis_key, rule, tokens)
├── routing/circuit_types.hpp                # Add optional tls_ca_file to UpstreamProviderConfig / ProviderConfig
└── server/
    ├── auth.hpp                             # New GatewayAuthRegistry, AuthResult, ClientIdentity (SHA-256 + CRYPTO_memcmp)
    ├── gateway_server.hpp                   # Integrate auth, CORS, and per-client limiter on HTTP + RPC ingress
    ├── http_server.hpp                      # Populate HttpRequest::client_ip + expose cors/peer context
    ├── rpc_server.hpp                       # Pass optional authorization + normalized client_ip metadata through RPC calls
    ├── rpc_client.hpp                       # Optional bearer token arg on RpcClient (HTTP uses HttpRequestSync headers)
    └── server_config.hpp                    # Add api_keys_raw, cors_allow_origin, client_rpm, tls_ca_file

src/
├── main.cpp                                 # Parse GATEWAY_API_KEYS, CORS_ALLOW_ORIGIN, GATEWAY_CLIENT_RPM, TESSERA_TLS_CA_FILE (fail-fast checks)
├── backend/upstream_client.cpp              # Enforce OpenSSL peer+hostname verification + shared SSL_CTX + JsonValue codec
├── ratelimit/rate_limiter.cpp               # Implement CheckAndConsumeRule sharing EvalLuaBucket helper cleanly
├── routing/provider_registry.cpp            # Pass TESSERA_TLS_CA_FILE into default/configured ProviderConfig
└── server/
    ├── auth.cpp                             # Parse GATEWAY_API_KEYS (key[:rpm]), SHA-256 + CRYPTO_memcmp verifier
    ├── gateway_server.cpp                   # Authenticate HTTP & RPC calls, handle CORS OPTIONS/headers, enforce client RPM
    ├── http_server.cpp                      # Extract peer IP string in HandleConnection
    ├── rpc_server.cpp                       # Extract gRPC authorization metadata / TCP JSON authorization & peer IP
    └── rpc_client.cpp                       # Attach Authorization Bearer metadata / TCP envelope auth token

tools/
└── gateway_client.cpp                       # Add --api-key / GATEWAY_API_KEY support for RPC & HTTP calls

tests/
├── unit/
│   ├── test_auth.cpp                        # Constant-time key verification, key[:rpm] parsing, CheckAndConsumeRule
│   └── test_json.cpp                        # Upstream JsonValue request serialization & response/error edge-case tests
└── integration/
    └── test_security_hardening.cpp          # Loopback HTTPS valid/self-signed/wrong-host certs, custom CA, 401/OPTIONS/429 isolation

deploy & config & build:
├── CMakeLists.txt                           # Add src/server/auth.cpp, test_auth.cpp, test_security_hardening.cpp
├── .env.example & deploy/.env.example       # Document GATEWAY_API_KEYS, GATEWAY_CLIENT_RPM, CORS_ALLOW_ORIGIN, TESSERA_TLS_CA_FILE
└── deploy/docker-compose.yml                # Passthrough optional security env vars without clobbering .env
```

**Structure Decision**: Keep changes modular inside existing `tessera_core` directories—adding a cohesive `server/auth.*` module rather than bloating `gateway_server.cpp`, reusing existing `common/json.hpp` and `DistributedRateLimiter` Lua execution paths cleanly, and testing real TLS handshakes locally via OpenSSL X.509 certs generated directly inside `test_security_hardening.cpp`.

## Complexity Tracking

No Constitution violations—all new capabilities extend existing interfaces cleanly without adding third-party dependencies or bypassing ASan/UBSan or existing routing/caching layers.
