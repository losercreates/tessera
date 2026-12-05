# Quickstart & Validation Guide: Security Hardening

**Feature**: `011-security-hardening-auth`  
**Date**: 2026-12-04  
**Status**: Verified (Debug + ASan/UBSan 0-warning build, `4/4` CTest targets, `verify_metrics_format.sh`, and Scenario 1 authenticated CLI/`curl`/CORS/per-key quota isolation passed)

---

## 1. Prerequisites

Build cleanly under Debug + ASan/UBSan:

```bash
cmake -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_SANITIZERS=ON \
  -DBUILD_TESTS=ON

cmake --build build --parallel $(nproc)
```

---

## 2. End-to-End Validation Scenarios

### Scenario 1: Authenticated Gateway + Probes + CORS + Per-Client Rate Limit
Starts `gateway_server` with Bearer auth (`GATEWAY_API_KEYS`), per-client RPM cap (`GATEWAY_CLIENT_RPM`), and CORS enabled in offline mock mode:

```bash
GATEWAY_API_KEYS="client-alpha:2,client-beta:5" \
GATEWAY_CLIENT_RPM=5 \
CORS_ALLOW_ORIGIN="*" \
./build/gateway_server --mock-redis --mock-upstreams --port=15051 --http-port=18080 --metrics-port=19090 &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null; wait $SERVER_PID 2>/dev/null' EXIT

# 1. Health and Prometheus metrics probes stay accessible without API keys
curl -sf http://127.0.0.1:18080/health
curl -sf http://127.0.0.1:19090/metrics | grep -q '# TYPE'
./build/gateway_client --host=127.0.0.1 --port=15051 --health

# 2. CORS preflight succeeds without Authorization header
curl -i -s -X OPTIONS http://127.0.0.1:18080/v1/chat/completions \
  -H "Origin: https://app.example.com" \
  -H "Access-Control-Request-Method: POST" | grep -q "204"

# 3. Unauthenticated or invalid requests fail 401 / UNAUTHENTICATED
test "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:18080/v1/models)" = "401"
! ./build/gateway_client --host=127.0.0.1 --port=15051 --message="Unauthorized"

# 4. Authenticated calls succeed and enforce isolated per-key RPM quota
./build/gateway_client --host=127.0.0.1 --port=15051 --api-key="client-alpha" --message="First allowed"
./build/gateway_client --host=127.0.0.1 --http-port=18080 --http --api-key="client-alpha" --message="Second allowed"
# Third client-alpha call returns 429 while client-beta still succeeds
```

**Expected Outcome**:
- `/health` and `/metrics` remain operational without credentials.
- Invalid/missing tokens fail immediately with HTTP `401` / RPC `UNAUTHENTICATED`.
- Per-key exhaustion of `client-alpha` returns `429` (`Retry-After`) while `client-beta` continues succeeding with zero interference.

---

### Scenario 2: Full Unit, Loopback TLS & Sanitizer Suite

```bash
ctest --test-dir build --output-on-failure --parallel $(nproc)
```

**Expected Outcome**:
- 100% pass rate across `unit_tests` (including `test_auth.cpp` constant-time verification and structured upstream JSON tests), `integration_tests` (including `test_security_hardening.cpp` loopback HTTPS CA/self-signed/wrong-hostname/custom-CA tests, `401`, `OPTIONS`, and concurrent multi-key rate isolation), `concurrency_test`, and `ratelimit_concurrency_test` under ASan/UBSan with zero warnings or memory/FD leaks.
