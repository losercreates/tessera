# Quickstart & Validation Guide: Streaming Upstream Proxy, Connection Pooling, RediSearch Query Filtering & Trace Observability

**Feature**: `013-streaming-pool-observability`  
**Date**: 2026-12-10  
**Status**: Verified (ASan/UBSan Debug build with 0 warnings, 4/4 CTest suites, `verify_metrics_format.sh`, and `verify_ci_gates.py` passed)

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

## 2. Validation Scenarios

### Scenario 1: Unit, Loopback Streaming/Pool, RediSearch Filter & ASan/UBSan Tests

```bash
ctest --test-dir build --output-on-failure --parallel $(nproc)
bash scripts/verify_metrics_format.sh
```

### Scenario 2: Live Redis Stack Integration Verification (CI / Local Redis Stack)

```bash
TESSERA_LIVE_REDIS_HOST=127.0.0.1 TESSERA_LIVE_REDIS_PORT=6379 ./build/integration_tests
```

### Scenario 3: Evaluation Harness & CI Quality Gates

```bash
./build/evaluation_harness --queries=1000 --threads=4 --output-json=/tmp/eval_013.json
python3 scripts/verify_ci_gates.py /tmp/eval_013.json
rm -f /tmp/eval_013.json
```
