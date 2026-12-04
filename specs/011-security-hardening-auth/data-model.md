# Data Model: Security Hardening (011)

**Feature**: `011-security-hardening-auth`  
**Date**: 2026-12-04

---

## 1. Security Configuration Extensions (`ServerConfig`, `UpstreamProviderConfig`, `ProviderConfig`)

| Entity / Struct | Field | Type | Default | Description / Validation |
|---|---|---|---|---|
| `ServerConfig` | `api_keys_raw` | `std::string` | `""` | Comma-separated `GATEWAY_API_KEYS` (`token` or `token:rpm`). Empty disables ingress auth (`backward-compatible`). |
| `ServerConfig` | `cors_allow_origin` | `std::string` | `"*"` | CORS origin header value on OpenAI HTTP routes & preflight (`"*"`, exact origin string, or `"none"`/`""` to disable). |
| `ServerConfig` | `client_rpm` | `uint32_t` | `0` | Default per-client requests-per-minute limit when `> 0` (`GATEWAY_CLIENT_RPM`, `0` = disabled). |
| `ServerConfig` | `tls_ca_file` | `std::string` | `""` | Optional PEM CA bundle path (`TESSERA_TLS_CA_FILE`). When non-empty, must exist & load cleanly or startup fails fast. |
| `UpstreamProviderConfig` / `ProviderConfig` | `tls_ca_file` | `std::string` | `""` | Custom CA bundle passed from environment/config into `HttpUpstreamClient`. |

---

## 2. Authentication Entities (`include/tessera/server/auth.hpp`)

- **`ApiKeyEntry`**:
  - `std::string sha256_hex`: 64-char lowercase SHA-256 hex digest of the raw API token (never logs or retains plaintext key inside logs/errors).
  - `std::string key_id`: Truncated 12-char SHA-256 prefix (`sha256_hex.substr(0, 12)`) for safe diagnostic logs and Redis rate-limit bucket naming.
  - `std::optional<uint32_t> rpm_override`: Optional positive RPM parsed from `<token>:<rpm>` syntax.

- **`AuthCheckResult`**:
  - `bool enabled`: `false` when zero configured keys (`open access`).
  - `bool authorized`: `true` when `!enabled` OR constant-time SHA-256 + `CRYPTO_memcmp` matched one configured key.
  - `std::string key_id`: Identifier of matched key (empty if unauthenticated or auth disabled).
  - `std::optional<uint32_t> rpm_override`: Per-key limit if defined.

- **Auth State Transitions**:
  1. HTTP `/health` or `/metrics` or `OPTIONS` -> bypasses bearer check cleanly (`200`/`503` or `204`).
  2. Auth disabled (`GATEWAY_API_KEYS` empty) -> proceed as `"ip_<client_ip>"` client quota subject (only if `client_rpm > 0`).
  3. Auth enabled -> extract `Authorization` header (or gRPC `authorization` metadata / TCP JSON `"authorization"` field) -> validate case-insensitive `Bearer <token>` -> constant-time check against all `ApiKeyEntry` items -> reject mismatch with `401` / `UNAUTHENTICATED` BEFORE client quota / cache lookup!

---

## 3. Per-Client Quota Model (`DistributedRateLimiter`)

- **Effective Limit Resolution**:
  1. If authenticated key has `rpm_override`: `effective_rpm = *rpm_override`.
  2. Else if `ServerConfig::client_rpm > 0`: `effective_rpm = config_.client_rpm`.
  3. Else: client quota disabled (skip Redis client bucket call).
- **Bucket Key Format**:
  - Authenticated caller: `ratelimit:client:key_<key_id>:minute`
  - Unauthenticated caller (when auth disabled & `client_rpm > 0`): `ratelimit:client:ip_<sanitized_ip>:minute`
- **Token Bucket Rule**:
  - `window_name = "minute"`, `capacity = static_cast<double>(effective_rpm)`, `refill_rate_per_sec = static_cast<double>(effective_rpm) / 60.0`, `ttl_seconds = 60`.
  - Executed atomically via existing Redis Lua script (`DistributedRateLimiter::CheckAndConsumeRule`).

---

## 4. Upstream TLS Context & Verification State (`HttpUpstreamClient`)

- **`SharedTlsContext` (RAII `std::shared_ptr<SSL_CTX>`)**:
  - Constructed once at `HttpUpstreamClient` construction (or shared factory) when `endpoint` starts with `https://` or `tls_ca_file` is provided.
  - Configures:
    - `TLS_client_method()`, minimum protocol `TLS1_2_VERSION`.
    - `SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr)`.
    - If `tls_ca_file` is non-empty -> `SSL_CTX_load_verify_locations(ctx, tls_ca_file.c_str(), nullptr)`; failure sets `tls_init_error_` so `IsTlsValid()` / startup validation fails fast and any HTTPS `Execute()` fails closed (`502 Bad Gateway`).
    - Otherwise -> `SSL_CTX_set_default_verify_paths(ctx)`.
- **Per-Connection Hostname / IP SAN Check**:
  - If `host` parses as IPv4/IPv6 via `inet_pton`: `X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host.c_str())`.
  - Otherwise: `SSL_set1_host(ssl, host.c_str())` + `SSL_set_tlsext_host_name(ssl, host.c_str())`.
  - Fail closed with `502` if `SSL_connect(ssl) <= 0` OR `SSL_get_verify_result(ssl) != X509_V_OK`.

---

## 5. Structured Upstream Request / Response Schema (`JsonValue`)

- **Outbound Request Payload** (`HttpUpstreamClient::SerializeOpenAIRequest`):
  - Root JSON object built via `JsonValue::MakeObject()`:
    - `"model"`: `req.model` (or `"default"` if empty)
    - `"messages"`: `JsonValue::MakeArray()` of objects `{ "role": m.role, "content": m.content, ("name": m.name if non-empty) }`
    - `"temperature"`, `"max_tokens"`
- **Inbound Response Parsing** (`HttpUpstreamClient::ParseOpenAIResponse`):
  - Parses body via `JsonValue::Parse(body, &root, &err)` (depth limit `64`).
  - HTTP `2xx`:
    - Requires valid JSON object; on parse error, fails cleanly with status `502` (`Malformed JSON from upstream provider`).
    - Reads `choices[0].message.content` cleanly; missing/empty `choices` handled safely without crash; reads optional top-level `model` and `usage.{prompt_tokens, completion_tokens, total_tokens}`.
  - Non-`2xx`:
    - If valid JSON with `error.message` (string), extracts `error_message`; otherwise falls back safely to HTTP status + bounded raw body snippet so upstream 429/5xx failover triggers normally.
