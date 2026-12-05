#include "tessera/ratelimit/rate_limiter.hpp"
#include "tessera/common/logger.hpp"

namespace tessera {

DistributedRateLimiter::DistributedRateLimiter(
    std::shared_ptr<RedisConnectionPool> redis_pool,
    bool load_standard_policies)
    : redis_pool_(std::move(redis_pool)) {
  if (load_standard_policies) {
    LoadStandardPolicies();
  }
}

void DistributedRateLimiter::AddRule(RateLimitRule rule) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto& list = rules_by_provider_[rule.provider];
  for (auto& existing : list) {
    if (existing.window_name == rule.window_name) {
      existing = std::move(rule);
      return;
    }
  }
  list.push_back(std::move(rule));
}

void DistributedRateLimiter::ClearRules(const std::string& provider) {
  std::lock_guard<std::mutex> lock(mutex_);
  rules_by_provider_.erase(provider);
}

void DistributedRateLimiter::ClearAllRules() {
  std::lock_guard<std::mutex> lock(mutex_);
  rules_by_provider_.clear();
}

std::vector<RateLimitRule> DistributedRateLimiter::GetRules(const std::string& provider) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = rules_by_provider_.find(provider);
  if (it != rules_by_provider_.end()) {
    return it->second;
  }
  return {};
}

bool DistributedRateLimiter::HasRules(const std::string& provider) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = rules_by_provider_.find(provider);
  return it != rules_by_provider_.end() && !it->second.empty();
}

void DistributedRateLimiter::LoadStandardPolicies() {
  for (const auto& r : RateLimitPolicies::GroqRules()) {
    AddRule(r);
  }
  for (const auto& r : RateLimitPolicies::OpenRouterRules()) {
    AddRule(r);
  }
}

namespace {

bool EvalRuleWithConn(
    PooledRedisConnection& conn,
    const std::string& redis_key,
    const RateLimitRule& rule,
    double tokens_requested,
    RateLimitResult& result,
    uint32_t& min_remaining) {
  auto lua_res = conn->EvalRateLimitLua(
      redis_key, tokens_requested, rule.capacity, rule.refill_rate_per_sec, rule.ttl_seconds);
  if (lua_res.size() < 3) {
    return true;
  }

  bool window_allowed = (lua_res[0] == 1);
  uint32_t remaining = static_cast<uint32_t>(std::max<int64_t>(0, lua_res[1]));
  uint64_t retry_after = static_cast<uint64_t>(std::max<int64_t>(0, lua_res[2]));

  if (remaining < min_remaining) {
    min_remaining = remaining;
  }

  if (!window_allowed) {
    result.allowed = false;
    result.remaining_tokens = remaining;
    result.retry_after_ms = retry_after;
    return false;
  }
  return true;
}

}  // namespace

RateLimitResult DistributedRateLimiter::CheckAndConsume(const std::string& provider, double tokens_requested) {
  RateLimitResult result;
  result.provider = provider;
  result.allowed = true;

  std::vector<RateLimitRule> rules;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = rules_by_provider_.find(provider);
    if (it != rules_by_provider_.end()) {
      rules = it->second;
    }
  }

  if (rules.empty() || redis_pool_ == nullptr || !redis_pool_->IsHealthy()) {
    result.allowed = true;
    return result;
  }

  PooledRedisConnection conn(*redis_pool_);
  if (!conn.IsValid()) {
    // Fail-open policy if connection unavailable
    result.allowed = true;
    return result;
  }

  uint32_t min_remaining = UINT32_MAX;

  for (const auto& rule : rules) {
    if (!EvalRuleWithConn(conn, rule.RedisKey(), rule, tokens_requested, result, min_remaining)) {
      TESSERA_LOG_WARN("Rate limit exceeded for provider '{}' in window '{}'. Retry after {}ms",
                       provider, rule.window_name, result.retry_after_ms);
      return result;
    }
  }

  result.allowed = true;
  result.remaining_tokens = min_remaining != UINT32_MAX ? min_remaining : 0;
  result.retry_after_ms = 0;
  return result;
}

RateLimitResult DistributedRateLimiter::CheckAndConsumeRule(
    std::string_view redis_key,
    const RateLimitRule& rule,
    double tokens_requested) {
  RateLimitResult result;
  result.provider = rule.provider;
  result.allowed = true;

  if (redis_pool_ == nullptr || !redis_pool_->IsHealthy()) {
    return result;
  }

  PooledRedisConnection conn(*redis_pool_);
  if (!conn.IsValid()) {
    return result;
  }

  uint32_t min_remaining = UINT32_MAX;
  if (!EvalRuleWithConn(conn, std::string(redis_key), rule, tokens_requested, result, min_remaining)) {
    TESSERA_LOG_WARN("Client rate limit exceeded for '{}' in window '{}'. Retry after {}ms",
                     rule.provider, rule.window_name, result.retry_after_ms);
    return result;
  }

  result.allowed = true;
  result.remaining_tokens = min_remaining != UINT32_MAX ? min_remaining : 0;
  result.retry_after_ms = 0;
  return result;
}

}  // namespace tessera
