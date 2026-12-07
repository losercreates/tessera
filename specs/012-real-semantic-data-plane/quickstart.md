# Quickstart & Validation Guide: Real Semantic Data Plane

**Feature**: `012-real-semantic-data-plane`  
**Date**: 2026-12-06  
**Status**: Verified (ASan/UBSan Debug build, 4/4 CTest suites, `verify_metrics_format.sh`, `verify_ci_gates.py`, and Scenario 1 CLI checks passed)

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

## 2. Validation Scenarios

### Scenario 1: Fail-Fast ONNX Path Validation & `--mock-vector-store` Mode

```bash
# Explicit missing ONNX model path fails fast with exit 1
! ./build/gateway_server --mock-redis --mock-upstreams --onnx-model=/tmp/missing_model.onnx

# Offline mode with --mock-redis and --mock-vector-store boots cleanly
./build/gateway_server --mock-redis --mock-upstreams --mock-vector-store --port=15051 --http-port=18080 --metrics-port=19090 &
SRV=$!
trap 'kill $SRV 2>/dev/null; wait $SRV 2>/dev/null' EXIT
./build/gateway_client --host=127.0.0.1 --port=15051 --health
```

### Scenario 2: Unit, Loopback RESP2/RediSearch Integration & Calibrated Evaluation

```bash
ctest --test-dir build --output-on-failure --parallel $(nproc)
./build/evaluation_harness --queries=1000 --threads=4 --output-json=/tmp/eval_012.json
python3 scripts/verify_ci_gates.py /tmp/eval_012.json
rm -f /tmp/eval_012.json
```

**Expected Outcome**:
- `unit_tests` (RESP2 parser, `MeanPoolAndNormalize`, `OnnxEmbeddingEngine` validation & fallback, negative eval metrics) and `integration_tests` (loopback RESP2 `AUTH`, `EVALSHA`/`NOSCRIPT`, binary float32 vectors, `FT.CREATE`/`HSET`/`FT.SEARCH`/`SCAN`+`DEL`, and RediSearch fail-open) pass 100% under ASan/UBSan with zero warnings or leaks.
- `evaluation_harness` passes all CI SLA gates while reporting negative-query false-positive metrics.
