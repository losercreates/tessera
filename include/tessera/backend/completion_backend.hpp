#pragma once

#include "tessera/common/types.hpp"
#include <functional>
#include <memory>
#include <string_view>

namespace tessera {

using StreamChunkCallback = std::function<bool(std::string_view sse_chunk)>;

void EmitSynthesizedSse(
    const ChatCompletionResponse& resp,
    const StreamChunkCallback& on_chunk);

class ICompletionBackend {
 public:
  virtual ~ICompletionBackend() = default;

  // Process synchronous or asynchronous completion
  virtual Status Complete(const ChatCompletionRequest& request, ChatCompletionResponse* response) = 0;

  // Process streaming completion, emitting SSE frames incrementally
  virtual Status CompleteStream(
      const ChatCompletionRequest& request,
      const StreamChunkCallback& on_chunk,
      ChatCompletionResponse* summary_response = nullptr) {
    ChatCompletionResponse local_resp;
    ChatCompletionResponse* target = summary_response ? summary_response : &local_resp;
    Status st = Complete(request, target);
    if (st.ok() && on_chunk) {
      EmitSynthesizedSse(*target, on_chunk);
    }
    return st;
  }

  // Human-readable backend identifier (e.g. "MockEcho", "RedisExactCache", "GroqPrimary")
  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
};

}  // namespace tessera

