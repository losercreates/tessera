#include "tessera/cache/onnx_embedding.hpp"
#include "tessera/common/logger.hpp"
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <numeric>

#ifdef TESSERA_HAS_ONNXRUNTIME
#include <onnxruntime_cxx_api.h>
#endif

namespace tessera {

MockEmbeddingEngine::MockEmbeddingEngine(size_t max_sequence_length)
    : tokenizer_(max_sequence_length) {}

PromptEmbedding MockEmbeddingEngine::GenerateEmbedding(std::string_view text) {
  PromptEmbedding emb;
  TokenizedPrompt tokens = tokenizer_.Tokenize(text);

  // Semantic feature hashing with term-frequency weighting
  // Maps tokens deterministically to 384 dimensions
  for (size_t i = 0; i < tokens.input_ids.size(); ++i) {
    if (tokens.attention_mask[i] == 0) continue;
    int64_t id = tokens.input_ids[i];
    if (id == BertTokenizer::kPadTokenId || id == BertTokenizer::kClsTokenId || id == BertTokenizer::kSepTokenId) {
      continue;
    }

    // Hash token id to prime dimensions
    for (size_t d = 0; d < 8; ++d) {
      size_t dim = (static_cast<size_t>(id) * 31 + d * 47) % PromptEmbedding::kDimension;
      float weight = 1.0f + (d == 0 ? 0.5f : 0.0f);
      emb.values[dim] += weight;
    }
  }

  // Ensure minimum baseline vector if text was empty or had no active words
  if (emb.Norm() < 1e-6f) {
    for (size_t d = 0; d < PromptEmbedding::kDimension; ++d) {
      emb.values[d] = 1.0f / std::sqrt(static_cast<float>(PromptEmbedding::kDimension));
    }
  }

  // Principle III Mandate: L2 Unit Normalization
  emb.Normalize();
  return emb;
}

// ==========================================
// OnnxEmbeddingEngine Implementation
// ==========================================

struct OnnxEmbeddingEngine::OrtImpl {
#ifdef TESSERA_HAS_ONNXRUNTIME
  Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "tessera"};
  std::unique_ptr<Ort::Session> session;
  std::unique_ptr<Ort::MemoryInfo> memory_info;
#endif
};

OnnxEmbeddingEngine::OnnxEmbeddingEngine(
    std::string model_path,
    std::string vocab_path,
    size_t max_sequence_length)
    : model_path_(std::move(model_path)),
      vocab_path_(std::move(vocab_path)),
      max_sequence_length_(max_sequence_length),
      fallback_engine_(std::make_unique<MockEmbeddingEngine>(max_sequence_length)),
      tokenizer_(std::make_unique<BertTokenizer>(max_sequence_length)) {}

OnnxEmbeddingEngine::~OnnxEmbeddingEngine() = default;

PromptEmbedding OnnxEmbeddingEngine::MeanPoolAndNormalize(
    std::span<const float> hidden_states,
    std::span<const int64_t> attention_mask,
    size_t seq_len,
    size_t hidden_dim) {
  PromptEmbedding emb;
  if (seq_len == 0 || hidden_dim == 0 ||
      hidden_states.size() < seq_len * hidden_dim ||
      attention_mask.size() < seq_len) {
    for (size_t d = 0; d < PromptEmbedding::kDimension; ++d) {
      emb.values[d] = 1.0f / std::sqrt(static_cast<float>(PromptEmbedding::kDimension));
    }
    emb.Normalize();
    return emb;
  }

  const size_t dims = std::min(hidden_dim, PromptEmbedding::kDimension);
  double active_tokens = 0.0;

  for (size_t t = 0; t < seq_len; ++t) {
    if (attention_mask[t] <= 0) continue;
    active_tokens += 1.0;
    const size_t base = t * hidden_dim;
    for (size_t d = 0; d < dims; ++d) {
      float v = hidden_states[base + d];
      if (std::isfinite(v)) {
        emb.values[d] += v;
      }
    }
  }

  if (active_tokens > 0.0) {
    const float inv = static_cast<float>(1.0 / active_tokens);
    for (size_t d = 0; d < dims; ++d) {
      emb.values[d] *= inv;
    }
  }

  if (emb.Norm() < 1e-6f) {
    for (size_t d = 0; d < PromptEmbedding::kDimension; ++d) {
      emb.values[d] = 1.0f / std::sqrt(static_cast<float>(PromptEmbedding::kDimension));
    }
  }

  emb.Normalize();
  return emb;
}

bool OnnxEmbeddingEngine::Initialize() {
  is_initialized_ = false;
  using_fallback_ = true;

  if (!vocab_path_.empty()) {
    if (::access(vocab_path_.c_str(), R_OK) != 0) {
      TESSERA_LOG_ERROR("OnnxEmbeddingEngine: ONNX_VOCAB_PATH unreadable: {}", vocab_path_);
      return false;
    }
    std::ifstream vf(vocab_path_);
    std::string line;
    bool has_entry = false;
    while (std::getline(vf, line)) {
      if (!line.empty()) {
        has_entry = true;
        break;
      }
    }
    if (!has_entry || !tokenizer_->LoadVocabFromFile(vocab_path_)) {
      TESSERA_LOG_ERROR("OnnxEmbeddingEngine: Failed to load non-empty vocab from {}", vocab_path_);
      return false;
    }
  }

  if (model_path_.empty()) {
    TESSERA_LOG_INFO("OnnxEmbeddingEngine: No model path specified, using high-speed embedded engine");
    is_initialized_ = true;
    using_fallback_ = true;
    return true;
  }

  if (::access(model_path_.c_str(), R_OK) != 0) {
    TESSERA_LOG_ERROR("OnnxEmbeddingEngine: ONNX_MODEL_PATH unreadable: {}", model_path_);
    return false;
  }

#ifdef TESSERA_HAS_ONNXRUNTIME
  try {
    ort_impl_ = std::make_unique<OrtImpl>();
    Ort::SessionOptions opts;
    opts.SetIntraOpNumThreads(1);
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    ort_impl_->session = std::make_unique<Ort::Session>(ort_impl_->env, model_path_.c_str(), opts);
    ort_impl_->memory_info = std::make_unique<Ort::MemoryInfo>(
        Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault));
    using_fallback_ = false;
    is_initialized_ = true;
    TESSERA_LOG_INFO("OnnxEmbeddingEngine: Loaded ONNX model {}", model_path_);
    return true;
  } catch (const Ort::Exception& e) {
    TESSERA_LOG_ERROR("OnnxEmbeddingEngine: Failed to initialize ONNX Runtime session: {}", e.what());
    ort_impl_.reset();
    return false;
  }
#else
  TESSERA_LOG_INFO("OnnxEmbeddingEngine: ONNX Runtime SDK not linked, using MockEmbeddingEngine fallback");
  is_initialized_ = true;
  using_fallback_ = true;
  return true;
#endif
}

PromptEmbedding OnnxEmbeddingEngine::GenerateEmbedding(std::string_view text) {
#ifdef TESSERA_HAS_ONNXRUNTIME
  if (is_initialized_ && !using_fallback_ && ort_impl_ && ort_impl_->session && ort_impl_->memory_info) {
    try {
      TokenizedPrompt tokens = tokenizer_->Tokenize(text);
      const size_t seq_len = tokens.input_ids.size();
      std::vector<int64_t> token_type_ids(seq_len, 0);
      std::array<int64_t, 2> shape{1, static_cast<int64_t>(seq_len)};

      std::array<Ort::Value, 3> input_tensors{
          Ort::Value::CreateTensor<int64_t>(
              *ort_impl_->memory_info, tokens.input_ids.data(), seq_len, shape.data(), shape.size()),
          Ort::Value::CreateTensor<int64_t>(
              *ort_impl_->memory_info, tokens.attention_mask.data(), seq_len, shape.data(), shape.size()),
          Ort::Value::CreateTensor<int64_t>(
              *ort_impl_->memory_info, token_type_ids.data(), seq_len, shape.data(), shape.size())};

      const char* input_names[] = {"input_ids", "attention_mask", "token_type_ids"};
      const char* output_names[] = {"last_hidden_state"};

      auto outputs = ort_impl_->session->Run(
          Ort::RunOptions{nullptr},
          input_names,
          input_tensors.data(),
          input_tensors.size(),
          output_names,
          1);

      if (!outputs.empty() && outputs[0].IsTensor()) {
        auto info = outputs[0].GetTensorTypeAndShapeInfo();
        auto out_shape = info.GetShape();
        if (out_shape.size() == 3 && out_shape[1] > 0 && out_shape[2] > 0) {
          const float* data = outputs[0].GetTensorData<float>();
          const size_t out_seq = static_cast<size_t>(out_shape[1]);
          const size_t hidden_dim = static_cast<size_t>(out_shape[2]);
          return MeanPoolAndNormalize(
              std::span<const float>(data, out_seq * hidden_dim),
              std::span<const int64_t>(tokens.attention_mask.data(), tokens.attention_mask.size()),
              out_seq,
              hidden_dim);
        }
      }
    } catch (const Ort::Exception& e) {
      TESSERA_LOG_WARN("OnnxEmbeddingEngine: Inference error, falling back: {}", e.what());
    }
  }
#endif

  if (fallback_engine_ != nullptr) {
    return fallback_engine_->GenerateEmbedding(text);
  }
  PromptEmbedding emb;
  emb.Normalize();
  return emb;
}

}  // namespace tessera

