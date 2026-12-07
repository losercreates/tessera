#include <gtest/gtest.h>
#include "tessera/cache/embedding_engine.hpp"
#include "tessera/cache/onnx_embedding.hpp"
#include <sys/resource.h>
#include <cmath>
#include <vector>

using namespace tessera;

TEST(PromptEmbeddingTest, L2UnitNormalization) {
  PromptEmbedding emb;
  for (size_t i = 0; i < emb.values.size(); ++i) {
    emb.values[i] = static_cast<float>(i + 1);
  }

  EXPECT_FALSE(emb.IsNormalized());
  emb.Normalize();
  EXPECT_TRUE(emb.IsNormalized());
  EXPECT_NEAR(emb.Norm(), 1.0f, 1e-4f);
}

TEST(PromptEmbeddingTest, BinaryBlobSerializationRoundtrip) {
  PromptEmbedding orig;
  for (size_t i = 0; i < orig.values.size(); ++i) {
    orig.values[i] = static_cast<float>(static_cast<double>(i) * 0.123);
  }
  orig.Normalize();

  std::vector<uint8_t> blob = orig.ToBinaryBlob();
  EXPECT_EQ(blob.size(), PromptEmbedding::kDimension * sizeof(float));

  PromptEmbedding restored = PromptEmbedding::FromBinaryBlob(blob);
  EXPECT_EQ(restored.values.size(), orig.values.size());
  for (size_t i = 0; i < PromptEmbedding::kDimension; ++i) {
    EXPECT_FLOAT_EQ(restored.values[i], orig.values[i]);
  }
}

TEST(EmbeddingEngineTest, BoundedMemoryUnder1000Queries) {
  MockEmbeddingEngine engine;

  // Track initial memory
  struct rusage usage_before;
  getrusage(RUSAGE_SELF, &usage_before);

  constexpr size_t kQueries = 1000;
  for (size_t i = 0; i < kQueries; ++i) {
    std::string text = "Query prompt variation number " + std::to_string(i) + " for semantic embedding test.";
    PromptEmbedding emb = engine.GenerateEmbedding(text);
    ASSERT_EQ(emb.Dimension(), 384u);
    ASSERT_TRUE(emb.IsNormalized());
  }

  struct rusage usage_after;
  getrusage(RUSAGE_SELF, &usage_after);

  // Maximum RSS in kilobytes
  long max_rss_kb = usage_after.ru_maxrss;
  long max_rss_mb = max_rss_kb / 1024;

  // Principle III Constraint: strictly < 500MB
  EXPECT_LT(max_rss_mb, 500);
}

TEST(OnnxEmbeddingEngineTest, MeanPoolAndNormalizeRespectsAttentionMask) {
  constexpr size_t kSeq = 3;
  constexpr size_t kDim = PromptEmbedding::kDimension;
  std::vector<float> hidden(kSeq * kDim, 0.0f);
  // Token 0: dim 0 = 2.0, Token 1: dim 1 = 4.0, Token 2 (masked out): dim 2 = 999.0
  hidden[0 * kDim + 0] = 2.0f;
  hidden[1 * kDim + 1] = 4.0f;
  hidden[2 * kDim + 2] = 999.0f;
  std::vector<int64_t> mask = {1, 1, 0};

  PromptEmbedding pooled = OnnxEmbeddingEngine::MeanPoolAndNormalize(hidden, mask, kSeq, kDim);
  EXPECT_NEAR(pooled.Norm(), 1.0f, 1e-4f);
  // Mean over 2 active tokens -> (1.0, 2.0, 0, ...) -> normalized: 1/sqrt(5), 2/sqrt(5), 0
  EXPECT_NEAR(pooled.values[0], 1.0f / std::sqrt(5.0f), 1e-4f);
  EXPECT_NEAR(pooled.values[1], 2.0f / std::sqrt(5.0f), 1e-4f);
  EXPECT_NEAR(pooled.values[2], 0.0f, 1e-6f);

  // Zero attention mask safety -> no NaNs, unit norm
  std::vector<int64_t> zero_mask = {0, 0, 0};
  PromptEmbedding safe_vec = OnnxEmbeddingEngine::MeanPoolAndNormalize(hidden, zero_mask, kSeq, kDim);
  EXPECT_NEAR(safe_vec.Norm(), 1.0f, 1e-4f);
  EXPECT_FALSE(std::isnan(safe_vec.values[0]));
}

TEST(OnnxEmbeddingEngineTest, FailFastOnMissingExplicitPathsAndFallbackWhenUnset) {
  OnnxEmbeddingEngine bad_model("/nonexistent/tessera_missing_model.onnx", "");
  EXPECT_FALSE(bad_model.Initialize());
  EXPECT_FALSE(bad_model.IsInitialized());

  OnnxEmbeddingEngine bad_vocab("", "/nonexistent/tessera_missing_vocab.txt");
  EXPECT_FALSE(bad_vocab.Initialize());
  EXPECT_FALSE(bad_vocab.IsInitialized());

  OnnxEmbeddingEngine fallback("", "");
  EXPECT_TRUE(fallback.Initialize());
  EXPECT_TRUE(fallback.IsInitialized());
  EXPECT_TRUE(fallback.UsingFallback());

  PromptEmbedding emb = fallback.GenerateEmbedding("What is semantic caching?");
  EXPECT_NEAR(emb.Norm(), 1.0f, 1e-4f);
}
