#include "tessera/server/auth.hpp"
#include "tessera/cache/sha256.hpp"
#include <cctype>
#include <cstdint>
#include <limits>
#include <openssl/crypto.h>

namespace tessera {

namespace {

std::string_view TrimWs(std::string_view sv) {
  while (!sv.empty()) {
    unsigned char ch = static_cast<unsigned char>(sv.front());
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
      sv.remove_prefix(1);
    } else {
      break;
    }
  }
  while (!sv.empty()) {
    unsigned char ch = static_cast<unsigned char>(sv.back());
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
      sv.remove_suffix(1);
    } else {
      break;
    }
  }
  return sv;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) return false;
  }
  return true;
}

AuthCheckResult OpenResult() {
  AuthCheckResult r;
  r.enabled = false;
  r.authorized = true;
  return r;
}

AuthCheckResult DeniedResult() {
  AuthCheckResult r;
  r.enabled = true;
  r.authorized = false;
  return r;
}

}  // namespace

std::optional<GatewayAuthRegistry> GatewayAuthRegistry::CreateFromCsv(
    std::string_view csv,
    std::string* error_msg) {
  GatewayAuthRegistry registry;
  size_t pos = 0;

  while (pos <= csv.size()) {
    size_t comma = csv.find(',', pos);
    std::string_view raw_item = (comma == std::string_view::npos)
                                    ? csv.substr(pos)
                                    : csv.substr(pos, comma - pos);
    pos = (comma == std::string_view::npos) ? csv.size() + 1 : comma + 1;

    std::string_view item = TrimWs(raw_item);
    if (item.empty()) {
      continue;
    }

    std::string_view token_sv = item;
    std::optional<uint32_t> rpm_override;

    size_t colon = item.rfind(':');
    if (colon != std::string_view::npos) {
      token_sv = TrimWs(item.substr(0, colon));
      std::string_view rpm_sv = TrimWs(item.substr(colon + 1));
      if (token_sv.empty() || rpm_sv.empty()) {
        if (error_msg) {
          *error_msg = "Invalid GATEWAY_API_KEYS entry (empty token or RPM after ':')";
        }
        return std::nullopt;
      }
      for (char ch : rpm_sv) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) {
          if (error_msg) {
            *error_msg = "Invalid GATEWAY_API_KEYS RPM override: expected positive integer";
          }
          return std::nullopt;
        }
      }
      try {
        unsigned long long parsed = std::stoull(std::string(rpm_sv));
        if (parsed == 0 || parsed > std::numeric_limits<uint32_t>::max()) {
          if (error_msg) {
            *error_msg = "Invalid GATEWAY_API_KEYS RPM override: must be in [1, 4294967295]";
          }
          return std::nullopt;
        }
        rpm_override = static_cast<uint32_t>(parsed);
      } catch (...) {
        if (error_msg) {
          *error_msg = "Invalid GATEWAY_API_KEYS RPM override: integer overflow";
        }
        return std::nullopt;
      }
    }

    if (token_sv.empty()) {
      continue;
    }

    std::string digest = Sha256::Hash(token_sv);
    std::string key_id = digest.substr(0, 12);

    bool updated = false;
    for (auto& existing : registry.entries_) {
      if (existing.sha256_hex == digest) {
        existing.rpm_override = rpm_override;
        updated = true;
        break;
      }
    }
    if (!updated) {
      registry.entries_.push_back(ApiKeyEntry{
          .sha256_hex = std::move(digest),
          .key_id = std::move(key_id),
          .rpm_override = rpm_override,
      });
    }
  }

  return registry;
}

AuthCheckResult GatewayAuthRegistry::AuthorizeHeader(std::string_view auth_header) const {
  if (!IsEnabled()) {
    return OpenResult();
  }

  std::string_view trimmed = TrimWs(auth_header);
  if (trimmed.size() <= 7 || !EqualsIgnoreCaseAscii(trimmed.substr(0, 6), "Bearer")) {
    return DeniedResult();
  }

  unsigned char sep = static_cast<unsigned char>(trimmed[6]);
  if (sep != ' ' && sep != '\t') {
    return DeniedResult();
  }

  std::string_view token = TrimWs(trimmed.substr(7));
  return VerifyToken(token);
}

AuthCheckResult GatewayAuthRegistry::VerifyToken(std::string_view raw_token) const {
  if (!IsEnabled()) {
    return OpenResult();
  }
  if (raw_token.empty()) {
    return DeniedResult();
  }

  const std::string candidate_hex = Sha256::Hash(raw_token);
  bool any_match = false;
  size_t matched_idx = 0;

  // Always iterate across all configured keys to avoid timing variation by key index.
  for (size_t i = 0; i < entries_.size(); ++i) {
    const std::string& expected = entries_[i].sha256_hex;
    bool eq = (candidate_hex.size() == expected.size()) &&
              (CRYPTO_memcmp(candidate_hex.data(), expected.data(), expected.size()) == 0);
    if (eq) {
      any_match = true;
      matched_idx = i;
    }
  }

  if (!any_match) {
    return DeniedResult();
  }

  AuthCheckResult ok;
  ok.enabled = true;
  ok.authorized = true;
  ok.key_id = entries_[matched_idx].key_id;
  ok.rpm_override = entries_[matched_idx].rpm_override;
  return ok;
}

AuthCheckResult OpenResult() {
  AuthCheckResult r;
  r.enabled = false;
  r.authorized = true;
  return r;
}

AuthCheckResult DeniedResult() {
  AuthCheckResult r;
  r.enabled = true;
  r.authorized = false;
  return r;
}

}  // namespace tessera
