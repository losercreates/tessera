#include "tessera/cache/vector_store.hpp"
#include "tessera/cache/exact_cache.hpp"
#include "tessera/common/logger.hpp"
#include <sstream>
#include <iomanip>

namespace tessera {

// ==========================================
// MockVectorIndex Implementation
// ==========================================

SemanticLookupResult MockVectorIndex::Search(
    const PromptEmbedding& query_embedding,
    float min_similarity,
    std::string_view model_filter) {
  auto start = std::chrono::steady_clock::now();
  SemanticLookupResult result;

  if (!is_healthy_) {
    return result;
  }

  std::shared_lock<std::shared_mutex> lock(mutex_);
  auto now = std::chrono::steady_clock::now();

  float best_similarity = -1.0f;
  const StoredItem* best_item = nullptr;

  for (const auto& item : items_) {
    if (item.has_ttl && now >= item.expires_at) {
      continue;
    }
    if (!model_filter.empty() && item.record.model != model_filter) {
      continue;
    }
    float sim = PromptEmbedding::CosineSimilarity(query_embedding, item.record.embedding);
    if (sim > best_similarity) {
      best_similarity = sim;
      best_item = &item;
    }
  }

  auto end = std::chrono::steady_clock::now();
  result.latency_ms = std::chrono::duration<double, std::milli>(end - start).count();

  if (best_item != nullptr && best_similarity >= min_similarity) {
    result.hit = true;
    result.similarity = best_similarity;
    result.response = best_item->record.response;
    result.response.cache_hit = true;
    result.response.cache_tier = "semantic";
    result.cache_tier = "semantic";
    result.matched_prompt = best_item->record.prompt;
    TESSERA_LOG_DEBUG("MockVectorIndex: HIT with similarity {:.4f} in {:.3f}ms",
                      best_similarity, result.latency_ms);
  } else {
    result.hit = false;
    result.similarity = std::max(0.0f, best_similarity);
  }

  return result;
}

bool MockVectorIndex::Store(const SemanticCacheRecord& record) {
  if (!is_healthy_) return false;

  std::unique_lock<std::shared_mutex> lock(mutex_);
  auto now = std::chrono::steady_clock::now();
  std::erase_if(items_, [&](const StoredItem& entry) {
    return entry.has_ttl && now >= entry.expires_at;
  });
  StoredItem item;
  item.record = record;
  if (record.ttl_seconds > 0) {
    item.has_ttl = true;
    item.expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(record.ttl_seconds);
  } else {
    item.has_ttl = false;
  }

  // Update existing record if same prompt
  for (auto& existing : items_) {
    if (existing.record.prompt == record.prompt) {
      existing = std::move(item);
      return true;
    }
  }

  items_.push_back(std::move(item));
  return true;
}

void MockVectorIndex::Clear() {
  std::unique_lock<std::shared_mutex> lock(mutex_);
  items_.clear();
}

size_t MockVectorIndex::Size() const {
  std::shared_lock<std::shared_mutex> lock(mutex_);
  return items_.size();
}

// ==========================================
// RediSearchVectorStore Implementation
// ==========================================

RediSearchVectorStore::RediSearchVectorStore(
    std::shared_ptr<RedisConnectionPool> pool,
    std::string index_name,
    std::string key_prefix)
    : pool_(std::move(pool)),
      index_name_(std::move(index_name)),
      key_prefix_(std::move(key_prefix)) {}

bool RediSearchVectorStore::InitializeSchema() {
  if (pool_ == nullptr || !pool_->IsHealthy()) return false;
  PooledRedisConnection conn(*pool_);
  if (!conn.IsValid()) return false;

  auto resp = conn->Command({
      "FT.CREATE", index_name_,
      "ON", "HASH",
      "PREFIX", "1", key_prefix_,
      "SCHEMA",
      "prompt", "TEXT", "NOSTEM",
      "model", "TAG",
      "vector", "VECTOR", "HNSW", "6",
      "TYPE", "FLOAT32",
      "DIM", std::to_string(PromptEmbedding::kDimension),
      "DISTANCE_METRIC", "COSINE",
      "response", "TEXT", "NOSTEM",
      "created_at_ms", "NUMERIC"
  });

  if (!resp) {
    return false;
  }

  if (resp->IsError()) {
    if (resp->str.find("Index already exists") != std::string::npos ||
        resp->str.find("index already exists") != std::string::npos) {
      schema_initialized_ = true;
      return true;
    }
    TESSERA_LOG_WARN("RediSearchVectorStore FT.CREATE failed (failing open): {}", resp->str);
    schema_initialized_ = false;
    return false;
  }

  schema_initialized_ = true;
  return true;
}

std::string RediSearchVectorStore::EscapeRediSearchTag(std::string_view tag) {
  static constexpr std::string_view kSpecialChars = ",.<>{}[]\"':;!@#$%^&*()-+=~|/\\ ";
  std::string escaped;
  escaped.reserve(tag.size() + 8);
  for (char c : tag) {
    if (kSpecialChars.find(c) != std::string_view::npos) {
      escaped.push_back('\\');
    }
    escaped.push_back(c);
  }
  return escaped;
}

SemanticLookupResult RediSearchVectorStore::Search(
    const PromptEmbedding& query_embedding,
    float min_similarity,
    std::string_view model_filter) {
  auto start = std::chrono::steady_clock::now();
  SemanticLookupResult result;

  if (!IsHealthy() || pool_ == nullptr || !pool_->IsHealthy()) {
    return result;
  }

  PooledRedisConnection conn(*pool_);
  if (!conn.IsValid()) {
    return result;
  }

  auto raw_blob = query_embedding.ToBinaryBlob();
  std::string vec_str(reinterpret_cast<const char*>(raw_blob.data()), raw_blob.size());
  std::string knn_query = model_filter.empty()
      ? "*=>[KNN 1 @vector $vec AS score]"
      : "(@model:{" + EscapeRediSearchTag(model_filter) + "})=>[KNN 1 @vector $vec AS score]";

  auto resp = conn->Command({
      "FT.SEARCH", index_name_,
      knn_query,
      "PARAMS", "2", "vec", vec_str,
      "RETURN", "4", "prompt", "response", "model", "score",
      "SORTBY", "score",
      "DIALECT", "2"
  });

  auto finish = [&]() -> SemanticLookupResult {
    auto end = std::chrono::steady_clock::now();
    result.latency_ms = std::chrono::duration<double, std::milli>(end - start).count();
    return result;
  };

  if (!resp || resp->IsError() || !resp->IsArray() || resp->array.size() < 3) {
    return finish();
  }

  if (resp->array[0].IsInteger() && resp->array[0].integer <= 0) {
    return finish();
  }

  const auto& fields = resp->array[2];
  if (!fields.IsArray()) {
    return finish();
  }

  std::string matched_prompt;
  std::string serialized_response;
  std::optional<float> distance;

  for (size_t i = 0; i + 1 < fields.array.size(); i += 2) {
    if (!fields.array[i].IsString() || !fields.array[i + 1].IsString()) {
      continue;
    }
    const std::string& field_name = fields.array[i].str;
    const std::string& field_val = fields.array[i + 1].str;

    if (field_name == "prompt") {
      matched_prompt = field_val;
    } else if (field_name == "response") {
      serialized_response = field_val;
    } else if (field_name == "score" || field_name == "__vector_score") {
      try {
        distance = std::stof(field_val);
      } catch (...) {
        distance = std::nullopt;
      }
    }
  }

  if (!distance.has_value() || serialized_response.empty()) {
    return finish();
  }

  float similarity = 1.0f - *distance;
  result.similarity = similarity;
  if (similarity >= min_similarity) {
    auto deserialized = ExactCacheService::DeserializeResponse(serialized_response);
    if (deserialized.has_value()) {
      result.hit = true;
      result.matched_prompt = std::move(matched_prompt);
      result.response = std::move(*deserialized);
    }
  }

  return finish();
}

bool RediSearchVectorStore::Store(const SemanticCacheRecord& record) {
  if (!IsHealthy() || pool_ == nullptr || !pool_->IsHealthy()) {
    return false;
  }

  PooledRedisConnection conn(*pool_);
  if (!conn.IsValid()) return false;

  std::string key = key_prefix_ + record.id;
  std::string serialized_resp = ExactCacheService::SerializeResponse(record.response);
  auto raw_blob = record.embedding.ToBinaryBlob();
  std::string vector_blob(reinterpret_cast<const char*>(raw_blob.data()), raw_blob.size());
  int64_t created_ms = record.created_at_ms > 0
      ? record.created_at_ms
      : std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

  auto resp = conn->Command({
      "HSET", key,
      "prompt", record.prompt,
      "model", record.model,
      "vector", vector_blob,
      "response", serialized_resp,
      "created_at_ms", std::to_string(created_ms)
  });

  if (!resp || resp->IsError()) {
    return false;
  }

  if (record.ttl_seconds > 0) {
    conn->Command({"EXPIRE", key, std::to_string(record.ttl_seconds)});
  }

  return true;
}

bool RediSearchVectorStore::IsHealthy() const noexcept {
  return is_healthy_.load(std::memory_order_acquire);
}

void RediSearchVectorStore::SetHealthy(bool healthy) noexcept {
  is_healthy_.store(healthy, std::memory_order_release);
}

void RediSearchVectorStore::Clear() {
  if (pool_ == nullptr || !pool_->IsHealthy()) return;
  PooledRedisConnection conn(*pool_);
  if (!conn.IsValid()) return;

  std::string cursor = "0";
  for (int iter = 0; iter < 1000; ++iter) {
    auto resp = conn->Command({"SCAN", cursor, "MATCH", key_prefix_ + "*", "COUNT", "100"});
    if (!resp || resp->IsError() || !resp->IsArray() || resp->array.size() < 2) {
      break;
    }
    if (!resp->array[0].IsString()) {
      break;
    }
    cursor = resp->array[0].str;

    if (resp->array[1].IsArray() && !resp->array[1].array.empty()) {
      std::vector<std::string> del_cmd;
      del_cmd.reserve(1 + resp->array[1].array.size());
      del_cmd.push_back("DEL");
      for (const auto& k : resp->array[1].array) {
        if (k.IsString()) {
          del_cmd.push_back(k.str);
        }
      }
      if (del_cmd.size() > 1) {
        conn->Command(del_cmd);
      }
    }

    if (cursor == "0") {
      break;
    }
  }
}

}  // namespace tessera

