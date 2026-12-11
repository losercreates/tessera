#pragma once

#include <string>
#include <string_view>

namespace tessera {

class CorrelationId {
 public:
  // Generate a random RFC 4122 version 4 UUID
  static std::string Generate();

  // Validate UUIDv4 format
  static bool IsValid(const std::string& id);
};

struct TraceContext {
  std::string trace_id;
  std::string span_id;
  std::string trace_flags{"01"};
  std::string traceparent;

  static bool ParseTraceparent(std::string_view header, TraceContext* out);
  static TraceContext GenerateTraceContext();
  static TraceContext ParseOrGenerate(std::string_view header);
};

}  // namespace tessera

