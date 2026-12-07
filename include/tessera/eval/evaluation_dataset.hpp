#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace tessera {

struct EvaluationQuery {
  uint32_t id{0};
  std::string prompt;
  bool is_paraphrase{false};
  bool is_negative{false};
  std::optional<uint32_t> base_query_id;
  std::string category;
  std::string expected_tier{"upstream"};
};

class EvaluationDataset {
 public:
  /**
   * Generates a deterministic evaluation workload dataset.
   * Default: 1,000 queries with 30% paraphrased duplicates and 10% distinct negative queries.
   */
  [[nodiscard]] static std::vector<EvaluationQuery> GenerateDataset(
      size_t total_queries = 1000,
      double paraphrase_ratio = 0.30,
      double negative_ratio = 0.10);
};

}  // namespace tessera

