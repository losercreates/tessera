#pragma once

#include "tessera/routing/circuit_types.hpp"
#include "tessera/telemetry/telemetry_types.hpp"
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace tessera {

class TelemetryRegistry {
 public:
  static TelemetryRegistry& Instance();

  // Metrics collection API (< 1 microsecond overhead, thread-safe)
  void IncrementRequestsTotal(
      std::string_view model,
      std::string_view provider,
      std::string_view status_code);

  void IncrementCacheHitsTotal(std::string_view tier); // "exact", "semantic", "miss"

  void IncrementRateLimitSkipsTotal(std::string_view provider);

  void SetCircuitBreakerState(std::string_view provider, CircuitState state);

  void RecordUpstreamLatency(std::string_view provider, double latency_ms);

  // Additive bounded per-model / per-tenant observability helpers
  void IncrementTenantRequestsTotal(
      std::string_view model,
      std::string_view tenant_id,
      std::string_view status_code);
  void IncrementTenantCacheHitsTotal(
      std::string_view tier,
      std::string_view model,
      std::string_view tenant_id);
  void RecordModelLatency(
      std::string_view model,
      std::string_view tenant_id,
      double latency_ms);
  [[nodiscard]] uint64_t GetTenantRequestsTotal(
      std::string_view model,
      std::string_view tenant_id,
      std::string_view status_code) const;

  // Dynamically registers an upstream provider for gauge and histogram tracking
  void RegisterProvider(std::string_view provider);

  // Explicit opt-in helper for standalone unit tests expecting preset providers
  void RegisterStandardProviders();

  // Serializes all captured metrics into standard Prometheus text format
  [[nodiscard]] std::string ToPrometheusFormat() const;

  // Test inspection hooks
  [[nodiscard]] uint64_t GetRequestsTotal(std::string_view model, std::string_view provider, std::string_view status_code) const;
  [[nodiscard]] uint64_t GetCacheHitsTotal(std::string_view tier) const;
  [[nodiscard]] uint64_t GetRateLimitSkipsTotal(std::string_view provider) const;
  [[nodiscard]] uint32_t GetCircuitBreakerState(std::string_view provider) const;
  [[nodiscard]] HistogramSnapshot GetUpstreamLatencySnapshot(std::string_view provider) const;
  [[nodiscard]] std::vector<std::string> GetTrackedProviders() const;

  // Resets all metrics (for hermetic unit testing)
  void Reset();

 private:
  TelemetryRegistry();
  ~TelemetryRegistry() = default;

  mutable std::mutex mutex_;

  // Requests counter map: key = "model:provider:status" -> atomic counter
  std::map<std::string, std::shared_ptr<std::atomic<uint64_t>>> requests_counters_;

  // Local rate limit skip counters: provider -> atomic counter
  std::map<std::string, std::shared_ptr<std::atomic<uint64_t>>> ratelimit_skips_counters_;

  // Cache hits counter map: key = tier ("exact", "semantic", "miss") -> atomic counter
  std::atomic<uint64_t> exact_cache_hits_{0};
  std::atomic<uint64_t> semantic_cache_hits_{0};
  std::atomic<uint64_t> cache_misses_{0};

  // Circuit breaker state gauges: provider -> atomic uint32_t
  std::map<std::string, std::shared_ptr<std::atomic<uint32_t>>> circuit_gauges_;

  // Upstream latency histograms: provider -> Histogram
  std::map<std::string, std::shared_ptr<Histogram>> latency_histograms_;

  // Bounded per-model / per-tenant counters & histograms
  std::map<std::string, std::shared_ptr<std::atomic<uint64_t>>> tenant_requests_counters_;
  std::map<std::string, std::shared_ptr<std::atomic<uint64_t>>> tenant_cache_counters_;
  std::map<std::string, std::shared_ptr<Histogram>> model_latency_histograms_;
};

}  // namespace tessera

