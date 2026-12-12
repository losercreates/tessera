# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in Tessera, please **do not** open a public GitHub issue. Instead, report it privately to the maintainers via GitHub Security Advisories (`Security` -> `Advisories` -> `New draft security advisory` in `losercreates/tessera`) with:

- A clear description of the vulnerability and affected component(s)
- Minimal reproduction steps or proof-of-concept
- Potential impact (e.g., auth bypass, TLS validation bypass, memory corruption, secret exposure)

We will acknowledge reports within 48 hours and coordinate a fix before public disclosure.

---

## Security Architecture & Production Hardening Checklist

Tessera implements defense-in-depth controls across ingress, upstream transport, Redis state, and observability:

### 1. Gateway Ingress Authentication & Rate Limiting
- **Bearer Token Authentication (`GATEWAY_API_KEYS`)**:
  - Tokens are hashed with SHA-256 at startup and compared in constant time via OpenSSL `CRYPTO_memcmp` (`GatewayAuthRegistry`).
  - Supports per-key RPM overrides (`token1:60,token2:120`). Rejects malformed overrides (`<= 0`) fail-fast at startup.
  - `/health` and `/metrics` remain unauthenticated for infrastructure readiness/scrape probes, while `/v1/chat/completions`, `/v1/models`, and gRPC `ChatCompletion` enforce auth (`401 Unauthorized` / `UNAUTHENTICATED`).
- **Per-Client Quotas (`GATEWAY_CLIENT_RPM`)**:
  - Enforces isolated Redis Lua token buckets per hashed key identifier (`key_<hex>`) or client IP (`429 Too Many Requests` / `RESOURCE_EXHAUSTED` with `Retry-After`).
- **CORS Policy (`CORS_ALLOW_ORIGIN`)**:
  - Explicit origin allowlisting (or `none` to disable CORS headers and `OPTIONS` preflight).

### 2. Upstream TLS & Payload Safety
- **Strict TLS 1.2+ Verification**:
  - `HttpUpstreamClient` enforces `SSL_VERIFY_PEER`, `TLS1_2_VERSION` minimum, hostname (`SSL_set1_host` + SNI) and IP SAN (`X509_VERIFY_PARAM_set1_ip_asc`) verification, and `X509_V_OK`.
  - Custom CA bundles (`TESSERA_TLS_CA_FILE` / `--tls-ca-file`) are validated fail-fast at server startup.
- **Bounded JSON & Request Limits**:
  - All JSON parsing enforces nesting depth bounds (`JsonValue::Parse`, default depth 64) and `max_message_size` payload limits.
  - W3C `traceparent` headers are strictly validated (`00-<32-hex>-<16-hex>-<2-hex>`) to prevent header/CRLF injection.

### 3. Redis & Embedding Data Plane
- **Redis Authentication (`REDIS_PASSWORD`)**:
  - `SocketRedisClient` authenticates via `AUTH` on initial connection and every reconnect.
- **Model-Scoped Semantic Cache**:
  - `RediSearchVectorStore::Search` escapes model tag punctuation and filters KNN queries by `@model:{...}` so prompts never leak responses across distinct models.
- **Fail-Fast ONNX Path Validation**:
  - Explicitly configured `ONNX_MODEL_PATH` / `ONNX_VOCAB_PATH` paths are verified readable (`R_OK`) and non-empty at startup before serving traffic.

### 4. Telemetry & Container Runtime
- **Zero Secret Leakage in Metrics**:
  - Prometheus tenant labels (`gateway_tenant_requests_total`, `gateway_tenant_cache_hits_total`, `gateway_model_latency_ms`) use bounded non-secret SHA-256 prefixes (`key_<hex>`) or `"anonymous"`—raw API keys are never logged or exported.
- **Memory & Container Hardening**:
  - Compiled and tested with `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion` and AddressSanitizer + UndefinedBehaviorSanitizer (`ASan`/`UBSan`).
  - Production container (`deploy/Dockerfile`) runs as a minimal non-root user.
