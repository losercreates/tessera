#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tessera {

struct ApiKeyEntry {
  std::string sha256_hex;  // 64-character lowercase SHA-256 hex digest
  std::string key_id;      // 12-character SHA-256 prefix safe for logs and bucket keys
  std::optional<uint32_t> rpm_override;
};

struct AuthCheckResult {
  bool enabled{false};
  bool authorized{false};
  std::string key_id;
  std::optional<uint32_t> rpm_override;
};

/**
 * Constant-time API key registry supporting GATEWAY_API_KEYS CSV entries
 * in "<token>" or "<token>:<positive_int_rpm>" format.
 */
class GatewayAuthRegistry {
 public:
  GatewayAuthRegistry() = default;

  [[nodiscard]] static std::optional<GatewayAuthRegistry> CreateFromCsv(
      std::string_view csv,
      std::string* error_msg = nullptr);

  [[nodiscard]] bool IsEnabled() const noexcept { return !entries_.empty(); }
  [[nodiscard]] size_t KeyCount() const noexcept { return entries_.size(); }

  [[nodiscard]] AuthCheckResult AuthorizeHeader(std::string_view auth_header) const;
  [[nodiscard]] AuthCheckResult VerifyToken(std::string_view raw_token) const;

 private:
  std::vector<ApiKeyEntry> entries_;
};

}  // namespace tessera
