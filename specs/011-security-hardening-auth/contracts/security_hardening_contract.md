# Interface Contracts: Security Hardening (011)

**Feature**: `011-security-hardening-auth`  
**Date**: 2026-12-04

---

## 1. Environment & CLI Contracts (`gateway_server`, `gateway_client`, `.env`)

### Server Configuration Variables & Flags (`src/main.cpp`)
| Env Variable | CLI Flag | Default | Semantics |
|---|---|---|---|
| `GATEWAY_API_KEYS` | `--api-keys=<csv>` | `""` (auth disabled) | Comma-separated accepted client tokens (`tok` or `tok:rpm`). Empty entries ignored; malformed `:rpm` fails startup cleanly. |
| `GATEWAY_CLIENT_RPM` | `--client-rpm=<n>` | `0` (disabled) | Default per-client RPM limit for HTTP & RPC ingress when `> 0`. |
| `CORS_ALLOW_ORIGIN` | `--cors-allow-origin=<val>` | `"*"` | Value for `Access-Control-Allow-Origin` on OpenAI HTTP routes (`"none"` or `""` disables CORS headers). |
| `TESSERA_TLS_CA_FILE` | `--tls-ca-file=<path>` | `""` (OS roots) | Custom PEM CA bundle path for upstream `https://` validation; startup fails non-zero if path is missing or invalid PEM. |

### Client CLI (`tools/gateway_client.cpp`)
- `GATEWAY_API_KEY` env var / `--api-key=<token>` flag attaches `Bearer <token>` on `--http` / `--stream` requests and `authorization` metadata/envelope field on RPC requests.

---

## 2. HTTP Security, Error & CORS Contracts (`HTTP_PORT`, default `8080`)

### Unauthorized Responses (`401 Unauthorized`)
Applies to `GET /v1/models` and `POST /v1/chat/completions` when `GATEWAY_API_KEYS` is active and valid `Authorization: Bearer <token>` is missing/invalid:
- **Status**: `401 Unauthorized`
- **Headers**: `Content-Type: application/json`, `WWW-Authenticate: Bearer realm="tessera"`, plus configured CORS headers (when CORS is enabled).
- **Body**:
  ```json
  {
    "error": {
      "message": "Invalid or missing API key",
      "type": "authentication_error",
      "code": "invalid_api_key"
    }
  }
  ```

### Per-Client Rate-Limit Exhaustion (`429 Too Many Requests`)
- **Status**: `429 Too Many Requests`
- **Headers**: `Content-Type: application/json`, `Retry-After: <seconds>`, plus configured CORS headers (when CORS is enabled).
- **Body**:
  ```json
  {
    "error": {
      "message": "Client rate limit exceeded. Retry after <ms>ms",
      "type": "rate_limit_error",
      "code": "rate_limit_exceeded"
    }
  }
  ```

> **Note**: Configured CORS response headers apply uniformly across all OpenAI ingress responses (`200`, SSE `BeginSseStream`, `400`, `401`, `413`, `429`, `503`).

### CORS Preflight (`OPTIONS` on `/v1/chat/completions`, `/v1/models`, `/health`)
When `cors_allow_origin` is non-empty and not `"none"`:
- **Status**: `204 No Content`
- **Headers**:
  - `Access-Control-Allow-Origin: <cors_allow_origin>`
  - `Access-Control-Allow-Methods: GET, POST, OPTIONS`
  - `Access-Control-Allow-Headers: Authorization, Content-Type, Cache-Control, X-Correlation-Id`
  - `Access-Control-Max-Age: 86400`
  - `Vary: Origin` (when `cors_allow_origin != "*"`)
- Bypasses bearer auth and completion pipelines cleanly.
- When `cors_allow_origin` is `"none"` or empty, CORS headers are omitted and `OPTIONS` fails cleanly with `405 Method Not Allowed`.

### Unauthenticated Operational Endpoints
- `GET /health` (`HTTP_PORT` & `METRICS_PORT`) and `GET /metrics` (`METRICS_PORT`) remain accessible without Bearer credentials.

---

## 3. RPC Authentication & Quota Contracts (`GATEWAY_PORT`, default `50051`)

- **`GatewayService/ChatCompletion`**:
  - Extracts `"authorization"` metadata (case-insensitive metadata key under gRPC; `"authorization"` JSON string field in TCP RPC envelope).
  - Requires canonical `"Bearer <token>"` format (case-insensitive `"Bearer "` prefix with trimmed token); `gateway_client --api-key` transmits `"Bearer <token>"` cleanly on both transports.
  - Peer host IP is normalized without `:port` (stripping `"ipv4:"`/`"ipv6:"` and port suffix from gRPC `ctx.peer()`, matching POSIX `inet_ntop` peer IP from TCP `accept()`).
  - Unauthenticated -> `StatusCode::UNAUTHENTICATED` (never hits cache or upstreams).
  - Client quota exceeded -> `StatusCode::RESOURCE_EXHAUSTED` with retry-after context (fail-open if Redis pool is disconnected/unconfigured, matching `DistributedRateLimiter` convention).
- **`GatewayService/Check`**: Remains unauthenticated so orchestrator TCP/gRPC health probes work cleanly.

---

## 4. Internal C++ Contracts

### `GatewayAuthRegistry` (`include/tessera/server/auth.hpp`)
- `static std::optional<GatewayAuthRegistry> CreateFromCsv(std::string_view csv, std::string* error_msg = nullptr);`
- `[[nodiscard]] bool IsEnabled() const noexcept;`
- `[[nodiscard]] AuthCheckResult AuthorizeHeader(std::string_view auth_header) const;`
- `[[nodiscard]] AuthCheckResult VerifyToken(std::string_view raw_token) const;`

### `HttpUpstreamClient` (`include/tessera/backend/upstream_client.hpp`)
- Shared `std::shared_ptr<void>` / `SSL_CTX` wrapper created at construction; `[[nodiscard]] bool IsTlsConfigValid(std::string* error_msg = nullptr) const noexcept;` and `[[nodiscard]] static bool ValidateTlsCaFile(std::string_view ca_file, std::string* error_msg = nullptr);` (usable at `main.cpp` startup regardless of `--mock-upstreams`).
- Strict TLS verification enforced on every `https://` request in `Execute()`.

### `DistributedRateLimiter` (`include/tessera/ratelimit/rate_limiter.hpp`)
- `RateLimitResult CheckAndConsumeRule(std::string_view redis_key, const RateLimitRule& rule, double tokens_requested = 1.0);`
