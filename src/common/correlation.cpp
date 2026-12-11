#include "tessera/common/correlation.hpp"
#include <random>
#include <sstream>
#include <iomanip>
#include <regex>

namespace tessera {

std::string CorrelationId::Generate() {
  thread_local std::random_device rd;
  thread_local std::mt19937_64 gen(rd());
  thread_local std::uniform_int_distribution<uint64_t> dis;

  uint64_t part1 = dis(gen);
  uint64_t part2 = dis(gen);

  // Set RFC 4122 version 4 bits: 0100xxxx
  part1 = (part1 & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
  // Set variant 1 bits: 10xxxxxx
  part2 = (part2 & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

  std::ostringstream oss;
  oss << std::hex << std::setfill('0')
      << std::setw(8) << (part1 >> 32) << "-"
      << std::setw(4) << ((part1 >> 16) & 0xFFFF) << "-"
      << std::setw(4) << (part1 & 0xFFFF) << "-"
      << std::setw(4) << (part2 >> 48) << "-"
      << std::setw(12) << (part2 & 0xFFFFFFFFFFFFULL);

  return oss.str();
}

bool CorrelationId::IsValid(const std::string& id) {
  static const std::regex uuid_regex(
      "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-4[0-9a-fA-F]{3}-[89abAB][0-9a-fA-F]{3}-[0-9a-fA-F]{12}$");
  return std::regex_match(id, uuid_regex);
}

namespace {

bool IsHexStr(std::string_view sv, bool& all_zero) {
  all_zero = true;
  for (char c : sv) {
    bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!is_hex) return false;
    if (c != '0') all_zero = false;
  }
  return !sv.empty();
}

std::string ToLowerHex(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    if (c >= 'A' && c <= 'F') out.push_back(static_cast<char>(c - 'A' + 'a'));
    else out.push_back(c);
  }
  return out;
}

}  // namespace

bool TraceContext::ParseTraceparent(std::string_view header, TraceContext* out) {
  while (!header.empty() && (header.front() == ' ' || header.front() == '\t')) header.remove_prefix(1);
  while (!header.empty() && (header.back() == ' ' || header.back() == '\t')) header.remove_suffix(1);
  if (header.size() != 55) return false;
  if (header[2] != '-' || header[35] != '-' || header[52] != '-') return false;
  if (header.substr(0, 2) != "00") return false;

  std::string_view tid = header.substr(3, 32);
  std::string_view sid = header.substr(36, 16);
  std::string_view flg = header.substr(53, 2);

  bool tid_zero = false;
  bool sid_zero = false;
  bool flg_zero = false;
  if (!IsHexStr(tid, tid_zero) || tid_zero) return false;
  if (!IsHexStr(sid, sid_zero) || sid_zero) return false;
  if (!IsHexStr(flg, flg_zero)) return false;

  if (out) {
    out->trace_id = ToLowerHex(tid);
    out->span_id = ToLowerHex(sid);
    out->trace_flags = ToLowerHex(flg);
    out->traceparent = "00-" + out->trace_id + "-" + out->span_id + "-" + out->trace_flags;
  }
  return true;
}

TraceContext TraceContext::GenerateTraceContext() {
  thread_local std::random_device rd;
  thread_local std::mt19937_64 gen(rd());
  thread_local std::uniform_int_distribution<uint64_t> dis;

  uint64_t t1 = dis(gen) | 1ULL;
  uint64_t t2 = dis(gen);
  uint64_t s1 = dis(gen) | 1ULL;

  std::ostringstream oss_t;
  oss_t << std::hex << std::setfill('0') << std::setw(16) << t1 << std::setw(16) << t2;
  std::ostringstream oss_s;
  oss_s << std::hex << std::setfill('0') << std::setw(16) << s1;

  TraceContext ctx;
  ctx.trace_id = oss_t.str();
  ctx.span_id = oss_s.str();
  ctx.trace_flags = "01";
  ctx.traceparent = "00-" + ctx.trace_id + "-" + ctx.span_id + "-" + ctx.trace_flags;
  return ctx;
}

TraceContext TraceContext::ParseOrGenerate(std::string_view header) {
  TraceContext ctx;
  if (ParseTraceparent(header, &ctx)) {
    return ctx;
  }
  return GenerateTraceContext();
}

}  // namespace tessera

