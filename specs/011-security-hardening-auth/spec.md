# Feature Specification: Security Hardening (Upstream TLS Verification, Structured JSON & Ingress Auth)

**Feature Branch**: `011-security-hardening-auth`  
**Created**: 2026-12-04  
**Status**: Draft  
**Input**: User description: "Security Hardening: Upstream TLS Verification, Structured JSON & Ingress Auth: Enforce strict OpenSSL peer certificate and hostname verification (SSL_VERIFY_PEER, SSL_set1_host, and X509_V_OK check with shared SSL_CTX reuse and optional custom CA path) across all HTTPS requests in HttpUpstreamClient, failing closed on verification errors. Replace raw string concatenation and substring extraction in HttpUpstreamClient::SerializeOpenAIRequest and ParseOpenAIResponse with Tessera's bounded JsonValue codec so all outbound payloads and upstream responses/errors handle escaping and malformed JSON safely. Add optional gateway ingress authentication via GATEWAY_API_KEYS using constant-time Bearer token validation (returning OpenAI 401 authentication_error on /v1/chat/completions and /v1/models and UNAUTHENTICATED on RPC calls when enabled, while keeping /health and /metrics probes intact), CORS preflight (OPTIONS) support, and per-client/API-key ingress rate limiting backed by unit and ASan/UBSan loopback TLS and auth integration tests."

---

## User Scenarios & Testing *(mandatory)*

### User Story 1 - Strict Upstream TLS Certificate & Hostname Verification (Priority: P1) 🎯 MVP

As a security engineer operating Tessera with cloud LLM providers, I want every HTTPS upstream connection to verify both the server's certificate chain and its hostname against trusted root certificates (or a configured custom CA bundle) while reusing the verified TLS context across calls, so that third-party LLM API keys and customer prompts cannot be intercepted via forged or mismatched certificates.

**Why this priority**: Sending bearer API keys over HTTPS without peer and hostname verification leaves every outbound provider request vulnerable to active man-in-the-middle interception. Reusing a shared TLS context also avoids repeated trust-store loading on every cache miss.

**Independent Test**:
1. Start a local loopback HTTPS test server presenting (a) a valid CA-signed certificate matching the dialed hostname, (b) an untrusted self-signed certificate, and (c) a valid CA-signed certificate issued for a different hostname.
2. Execute requests against all three endpoints with system/custom CA configuration.
3. Verify only the trusted hostname-matched endpoint succeeds, while untrusted and hostname-mismatched certificates fail closed before transmitting request headers or bearer credentials.

**Acceptance Scenarios**:
1. **Given** an HTTPS upstream provider whose server presents a certificate signed by a trusted CA and valid for the target hostname,  
   **When** the gateway executes a completion request over HTTPS,  
   **Then** certificate chain and hostname checks pass and the upstream request completes normally using the reused shared TLS context.
2. **Given** an HTTPS upstream provider presenting an untrusted, expired, self-signed, or hostname-mismatched certificate,  
   **When** the gateway attempts to connect,  
   **Then** the handshake or verification fails closed immediately with an upstream unavailability/gateway error (`502` / `UNAVAILABLE`) without transmitting the API key or prompt payload.
3. **Given** an optional custom CA bundle path configured for private or internal enterprise HTTPS endpoints,  
   **When** the gateway starts or connects to an HTTPS upstream signed by that private CA,  
   **Then** verification trusts the configured CA bundle, and if an explicitly configured `TESSERA_TLS_CA_FILE` path is missing or unreadable, server/TLS initialization fails fast with a clear configuration error rather than silently downgrading trust.
4. **Given** an explicit plaintext `http://` local cluster endpoint (such as local Ollama or vLLM),  
   **When** the gateway routes a completion to it,  
   **Then** plaintext local HTTP routing continues functioning without failing TLS checks, while `https://` connections never skip verification by default.

---

### User Story 2 - Structured & Properly Escaped Upstream JSON Handling (Priority: P1)

As an application developer sending arbitrary user prompts, special characters, model names, and system roles through the gateway, I want outbound upstream requests and inbound upstream responses/errors to be serialized and parsed via a strict, bounded JSON processor rather than string concatenation and substring scanning, so that control characters, quotes, Unicode escapes, nested provider objects, and malformed error bodies are handled accurately and safely.

**Why this priority**: Ad-hoc string building can emit invalid JSON when model or role strings contain special characters or unescaped control bytes, and naive `"content":` substring scanning can extract the wrong field or misparse escaped strings in multi-field provider payloads.

**Independent Test**:
1. Submit completion requests containing quotes, backslashes, newlines, tabs, control characters (`0x00`–`0x1F`), UTF-16/UTF-8 emoji, and `"content":` decoy substrings inside metadata or reasoning fields.
2. Inject both nested valid upstream completion/error payloads and truncated or overly deeply nested JSON responses from a mock upstream server.
3. Verify outbound request JSON is strictly valid according to JSON grammar and inbound parsing accurately extracts completion content, model, usage counters, and error messages while safely rejecting malformed or depth-exceeded upstream payloads.

**Acceptance Scenarios**:
1. **Given** a completion request containing unescaped quotes, control characters, Unicode characters, or special characters in `model`, `role`, or `content`,  
   **When** the gateway formats the upstream provider payload,  
   **Then** all keys and values are strictly JSON-escaped and produce a valid JSON document parseable by strict decoders.
2. **Given** a valid upstream HTTP `200` or error (`4xx`/`5xx`) JSON payload containing escaped quotes, `\uXXXX` sequences, nested objects, or extra fields,  
   **When** the gateway parses the upstream response,  
   **Then** exact completion text, model identifier, token usage metrics, and error messages are extracted without truncating on escaped quotes or matching unrelated fields.
3. **Given** a corrupted, truncated, type-mismatched, or excessively nested JSON body returned by an upstream provider,  
   **When** the gateway processes the response,  
   **Then** the parser rejects the malformed payload within bounded recursion depth and maps the failure cleanly without crashing or leaking memory.

---

### User Story 3 - Gateway Ingress Bearer Authentication, CORS Preflight & Per-Client Quotas (Priority: P1)

As a platform administrator deploying Tessera as a shared service, I want optional bearer-token authentication on completion and model-discovery endpoints using constant-time credential verification, CORS preflight support for web/SDK clients, and per-client/API-key ingress rate limiting, so that unauthorized callers cannot consume upstream LLM quota and individual tenants cannot starve shared capacity.

**Why this priority**: Currently any client able to reach the HTTP or RPC ingress port can invoke paid upstream LLM providers without authentication and can exhaust shared provider quotas for all other callers.

**Independent Test**:
1. Start the gateway with `GATEWAY_API_KEYS` configured (and optional per-client rate limits enabled).
2. Send unauthorized, malformed, and valid-token requests to `/v1/chat/completions`, `/v1/models`, RPC completion/health endpoints, HTTP `/health`, `/metrics`, and `OPTIONS` preflight requests.
3. Verify missing/invalid bearer tokens fail with HTTP `401` (`authentication_error`) or RPC `UNAUTHENTICATED` in constant time, `/health` and `/metrics` remain reachable for probes, `OPTIONS` returns valid CORS headers, and exceeding per-client quota returns `429` (`Retry-After`) before reaching upstream providers.

**Acceptance Scenarios**:
1. **Given** `GATEWAY_API_KEYS` contains one or more configured API keys,  
   **When** an HTTP client calls `/v1/chat/completions` or `/v1/models` (or an RPC client invokes chat completion) without a matching `Bearer` token,  
   **Then** the gateway rejects the request before cache lookup or upstream routing with HTTP `401 Unauthorized` and an OpenAI-formatted `authentication_error` JSON payload (or RPC `UNAUTHENTICATED` status), comparing credentials in constant time to prevent timing side-channels.
2. **Given** `GATEWAY_API_KEYS` is configured and active,  
   **When** monitoring infrastructure scrapes `/health` or `/metrics` (or RPC health check runs for container readiness),  
   **Then** liveness/readiness probes and Prometheus metrics remain operational without breaking container health checks or scraper jobs.
3. **Given** `GATEWAY_API_KEYS` is empty or unset,  
   **When** a client sends requests to HTTP or RPC endpoints,  
   **Then** the gateway preserves backward-compatible open-ingress behavior unless authentication is configured.
4. **Given** a browser or JavaScript SDK sends a CORS `OPTIONS` preflight request to OpenAI HTTP endpoints (or sends cross-origin requests),  
   **When** the HTTP ingress processes the request,  
   **Then** it responds with HTTP `204 No Content` and appropriate CORS `Access-Control-Allow-*` headers including `Authorization` and `Content-Type` without invoking upstream completion pipelines, defaulting `CORS_ALLOW_ORIGIN` to `*` on OpenAI routes (and overridable to specific origins or `"none"` to disable CORS emission).
5. **Given** per-client ingress rate limiting is configured,  
   **When** a single client/API key exceeds its configured request quota within the window,  
   **Then** the gateway rejects excess requests immediately with HTTP `429 Too Many Requests` (including `Retry-After`) or RPC `RESOURCE_EXHAUSTED` without affecting distinct authenticated clients' quotas; quotas are configured via `GATEWAY_CLIENT_RPM` (default `0`, disabled unless configured for backward compatibility) plus optional `key:rpm` overrides in `GATEWAY_API_KEYS`, and enforced via the distributed Redis Lua token bucket keyed by API key SHA-256 hash (or peer client IP when unauthenticated).

---

### User Story 4 - Loopback TLS, Auth & Fault Verification Under Sanitizers (Priority: P2)

As a maintainer relying on automated CI gates under Debug ASan/UBSan and GCC Release, I want self-contained unit and loopback network integration tests validating TLS verification failures, structured upstream JSON edge cases, constant-time token checks, CORS preflight, and isolated per-client quotas without external network dependencies, so that security guarantees cannot regress silently.

**Why this priority**: Security controls that depend on manual external testing frequently regress; deterministic loopback tests under ASan/UBSan verify memory safety, FD cleanup on TLS/auth abort paths, and multi-threaded correctness.

**Independent Test**: Execute the full test suite (`unit_tests`, `integration_tests`, `ratelimit_concurrency_test`, `concurrency_test`) under Debug + ASan/UBSan with zero external network access.

**Acceptance Scenarios**:
1. **Given** loopback TLS servers presenting valid, untrusted, and hostname-mismatched certificates,  
   **When** integration tests run offline in CI,  
   **Then** every verification pass/fail assertion runs deterministically against loopback sockets with zero socket, TLS context, or memory leaks reported by ASan/UBSan.
2. **Given** concurrent requests from multiple distinct API keys and unauthorized callers,  
   **When** tested under multi-threaded load,  
   **Then** auth checks are thread-safe, per-client quotas isolate noisy tenants from compliant tenants, and all test binaries pass with zero compiler warnings.

---

### Edge Cases

- What happens when `Authorization` header has mixed casing (`bearer <token>`, extra whitespace, empty token, or missing `Bearer ` prefix)? Mixed-case scheme (`Bearer`) is matched case-insensitively with trimmed token whitespace; empty or non-Bearer credentials are rejected with `401` / `UNAUTHENTICATED`.
- What happens when `GATEWAY_API_KEYS` contains whitespace, trailing commas, or duplicate entries? Empty entries are ignored cleanly and duplicate keys are deduplicated without rejecting valid keys or unintentionally allowing empty-string authentication!
- What happens when an API key matches a valid prefix of another configured key (different lengths)? Constant-time comparison MUST NOT early-return or accept prefix matches; equal-length and unequal-length candidate comparisons must both reject mismatches cleanly without leaking secret lengths across configured keys when checking all entries.
- What happens when an HTTPS upstream URL specifies a numeric IP literal (e.g., `https://127.0.0.1:<port>/...`) vs DNS hostname (e.g., `https://localhost:<port>/...`)? Hostname verification validates DNS names via standard subjectAltName DNS matching and IP literals via SAN IP matching so loopback IP/hostname tests behave accurately.
- What happens when an upstream returns HTTP `200` with `choices: []` or missing `message.content` (or returns HTTP `429`/`500` with non-JSON HTML error page)? Missing fields fail gracefully without null-dereference or segfault; non-JSON error responses preserve the HTTP status code and fall back to status/raw-snippet error context so upstream circuit breakers and failovers trigger properly.
- What happens if client-rate-limit rejection occurs BEFORE authentication? Authentication MUST execute BEFORE client quota deduction and BEFORE cache lookup so unauthenticated callers cannot exhaust valid clients' quotas or probe cached answers.
- What happens when an authenticated client connects via HTTP vs `gateway_client` CLI? `gateway_client` supports passing an API key via CLI flag or environment variable on both RPC and HTTP requests.

---

## Requirements *(mandatory)*

### Functional Requirements

- **FR-001**: System MUST enable strict TLS peer certificate validation and hostname verification by default on all `https://` upstream provider connections using trusted root certificates.
- **FR-002**: System MUST fail closed on untrusted, expired, self-signed (when not in trusted roots), or hostname-mismatched upstream certificates, returning an upstream unavailability status without sending request headers or bearer credentials.
- **FR-003**: System MUST reuse a shared, thread-safe TLS configuration context across upstream HTTPS calls rather than re-initializing trust stores per request, and MUST support an optional custom CA bundle path configuration (`TESSERA_TLS_CA_FILE`) for private/internal roots.
- **FR-004**: System MUST serialize outbound upstream completion payloads and parse inbound upstream success and error payloads using the shared bounded structured JSON processor, properly handling control characters, escaped quotes, Unicode escapes, nested objects, empty choices, and non-JSON error responses.
- **FR-005**: System MUST support configuring accepted gateway bearer keys via `GATEWAY_API_KEYS` (supporting comma-separated tokens) and disable ingress auth when no non-empty keys are configured.
- **FR-006**: When gateway authentication is enabled, the system MUST authenticate every request to `/v1/chat/completions`, `/v1/models`, and RPC `ChatCompletion` before cache lookup, rate limiting, or upstream dispatch, returning HTTP `401 Unauthorized` (`authentication_error` JSON) on HTTP ingress and `UNAUTHENTICATED` status on RPC ingress for missing, malformed, or unrecognized tokens.
- **FR-007**: Credential verification MUST use constant-time comparison logic across candidate keys without short-circuiting on byte mismatch, and MUST never log raw bearer keys or upstream API keys in logs or error payloads.
- **FR-008**: Liveness/readiness probes (`GET /health` and RPC `Check`) and Prometheus telemetry (`GET /metrics` on `METRICS_PORT`) MUST remain accessible without bearer tokens so container orchestrators and Prometheus scrapers operate seamlessly when `GATEWAY_API_KEYS` is set.
- **FR-009**: HTTP ingress MUST handle CORS `OPTIONS` preflight requests cleanly (without auth blocking preflight or calling completions) and attach configured CORS headers on OpenAI endpoint responses (`Authorization` and `Content-Type` allowed).
- **FR-010**: System MUST support optional per-client/API-key ingress rate limiting evaluated after authentication and before cache/upstream routing, returning HTTP `429` (with `Retry-After`) or RPC `RESOURCE_EXHAUSTED` when exceeded without disrupting independent clients' quotas.
- **FR-011**: System MUST update `gateway_client` to accept a gateway API key flag (`--api-key`) and environment variable (`GATEWAY_API_KEY`), transmitting it on both HTTP `Authorization: Bearer` headers and RPC metadata/envelopes.
- **FR-012**: System MUST include deterministic unit and loopback integration tests covering valid/untrusted/mismatched HTTPS TLS certs, custom CA trust, JSON escaping & malformed-response handling, constant-time bearer auth, probe accessibility, CORS preflight, and isolated per-client rate limiting under Debug + ASan/UBSan.

### Key Entities

- **Upstream TLS Context**: Shared validated certificate verification configuration holding system/custom CA trust roots and verification callbacks reused across outbound HTTPS requests.
- **Gateway Auth Registry**: Immutable or synchronized collection of configured valid API keys providing constant-time verification and stable opaque key identifiers (e.g., hashed IDs) safe for logging and quota keying.
- **Client Quota Policy**: Per-caller request rate limit rule (capacity, refill rate, window TTL) keyed by authenticated API key identifier or caller identity, distinct from downstream upstream provider quotas.
- **CORS Configuration**: Policy controlling allowed cross-origin origin headers, allowed request headers (`Authorization`, `Content-Type`), and preflight methods on OpenAI HTTP ingress.

---

## Success Criteria *(mandatory)*

### Measurable Outcomes

- **SC-001**: 100% of simulated MITM TLS attacks (self-signed untrusted certs and wrong-hostname certs) over loopback HTTPS are rejected closed before upstream credential/prompt transmission, while CA-trusted hostname-matched HTTPS calls succeed 100% of the time with zero FD/TLS leaks.
- **SC-002**: 100% of adversarial JSON payloads (nested quotes, control bytes `0x00`–`0x1F`, UTF-16 surrogates, decoy key strings, truncated JSON, deeply nested JSON, non-JSON `5xx` HTML) serialize/parse safely without crash, corruption, or memory violation.
- **SC-003**: When `GATEWAY_API_KEYS` is enabled, 100% of unauthenticated or invalid-key calls to `/v1/chat/completions`, `/v1/models`, and RPC completions return `401` / `UNAUTHENTICATED` within < 1 ms without hitting cache or upstream providers, while valid-key requests and `/health` / `/metrics` probes succeed cleanly.
- **SC-004**: When per-client rate limiting is enabled and Client A exhausts 100% of its quota (`429`), concurrent Client B continues experiencing 100% request success with zero cross-tenant quota interference.
- **SC-005**: 100% of existing and newly added unit, integration, and concurrency test suites compile cleanly with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`) and pass under AddressSanitizer and UndefinedBehaviorSanitizer.

---

## Assumptions

- Outbound TLS strict verification applies strictly to `https://` upstream endpoints; explicit `http://` endpoints (for trusted loopback or internal cluster local models like Ollama/vLLM) continue using plaintext HTTP.
- Real upstream provider API keys remain sensitive credentials and must never be echoed in `401`/`502` responses or structured logs.
- No breaking changes are made to OpenAI client request/response bodies or existing cache/failover routing behavior when optional auth and per-client rate limits are left unconfigured.
