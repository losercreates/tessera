#include <gtest/gtest.h>
#include "tessera/cache/redis_client.hpp"
#include "tessera/cache/redis_pool.hpp"
#include "tessera/ratelimit/rate_limiter.hpp"
#include "tessera/server/auth.hpp"
#include <memory>
#include <string>

using namespace tessera;

TEST(GatewayAuthTest, EmptyAndWhitespaceCsvDisablesAuth) {
  std::string err;
  auto reg = GatewayAuthRegistry::CreateFromCsv(" , \t , ", &err);
  ASSERT_TRUE(reg.has_value());
  EXPECT_FALSE(reg->IsEnabled());
  EXPECT_EQ(reg->KeyCount(), 0u);

  auto res = reg->AuthorizeHeader("");
  EXPECT_FALSE(res.enabled);
  EXPECT_TRUE(res.authorized);
}

TEST(GatewayAuthTest, RejectsMalformedRpmOverrides) {
  std::string err;
  EXPECT_FALSE(GatewayAuthRegistry::CreateFromCsv(":10", &err).has_value());
  EXPECT_FALSE(GatewayAuthRegistry::CreateFromCsv("tok:", &err).has_value());
  EXPECT_FALSE(GatewayAuthRegistry::CreateFromCsv("tok:0", &err).has_value());
  EXPECT_FALSE(GatewayAuthRegistry::CreateFromCsv("tok:abc", &err).has_value());
  EXPECT_FALSE(GatewayAuthRegistry::CreateFromCsv("tok:-5", &err).has_value());
}

TEST(GatewayAuthTest, ParsesKeysAndVerifiesBearerTokens) {
  std::string err;
  auto reg = GatewayAuthRegistry::CreateFromCsv("alpha-secret:30, beta-secret , alpha-secret:60", &err);
  ASSERT_TRUE(reg.has_value());
  EXPECT_TRUE(reg->IsEnabled());
  EXPECT_EQ(reg->KeyCount(), 2u);  // deduplicated

  // Valid headers (case-insensitive Bearer scheme + whitespace trimming)
  auto ok1 = reg->AuthorizeHeader("Bearer alpha-secret");
  EXPECT_TRUE(ok1.enabled);
  EXPECT_TRUE(ok1.authorized);
  EXPECT_EQ(ok1.key_id.size(), 12u);
  ASSERT_TRUE(ok1.rpm_override.has_value());
  EXPECT_EQ(*ok1.rpm_override, 60u);

  auto ok2 = reg->AuthorizeHeader("  bearer\t beta-secret  ");
  EXPECT_TRUE(ok2.enabled);
  EXPECT_TRUE(ok2.authorized);
  EXPECT_FALSE(ok2.rpm_override.has_value());
  EXPECT_NE(ok1.key_id, ok2.key_id);

  // Invalid headers & prefix mismatches
  EXPECT_FALSE(reg->AuthorizeHeader("").authorized);
  EXPECT_FALSE(reg->AuthorizeHeader("Basic alpha-secret").authorized);
  EXPECT_FALSE(reg->AuthorizeHeader("Beareralpha-secret").authorized);
  EXPECT_FALSE(reg->AuthorizeHeader("Bearer   ").authorized);
  EXPECT_FALSE(reg->AuthorizeHeader("Bearer alpha-secre").authorized);
  EXPECT_FALSE(reg->AuthorizeHeader("Bearer alpha-secret-extra").authorized);
  EXPECT_FALSE(reg->VerifyToken("").authorized);
}

TEST(GatewayAuthTest, CheckAndConsumeRuleIsolatesPerClientBuckets) {
  auto mock_redis = std::make_shared<MockRedisClient>();
  RedisPoolConfig pcfg;
  pcfg.min_connections = 1;
  pcfg.max_connections = 4;
  auto pool = std::make_shared<RedisConnectionPool>(pcfg, mock_redis);
  DistributedRateLimiter limiter(pool);

  RateLimitRule rule_a{
      .provider = "client_a",
      .window_name = "minute",
      .capacity = 2.0,
      .refill_rate_per_sec = 0.0,
      .ttl_seconds = 60,
  };
  RateLimitRule rule_b{
      .provider = "client_b",
      .window_name = "minute",
      .capacity = 2.0,
      .refill_rate_per_sec = 0.0,
      .ttl_seconds = 60,
  };

  EXPECT_TRUE(limiter.CheckAndConsumeRule("ratelimit:client:key_a:minute", rule_a).allowed);
  EXPECT_TRUE(limiter.CheckAndConsumeRule("ratelimit:client:key_a:minute", rule_a).allowed);
  auto blocked = limiter.CheckAndConsumeRule("ratelimit:client:key_a:minute", rule_a);
  EXPECT_FALSE(blocked.allowed);

  // Client B stays completely unaffected
  EXPECT_TRUE(limiter.CheckAndConsumeRule("ratelimit:client:key_b:minute", rule_b).allowed);
}
