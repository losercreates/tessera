#include "tessera/cache/redis_client.hpp"
#include "tessera/common/logger.hpp"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <poll.h>
#include <openssl/evp.h>
#include <array>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace tessera {

// ==========================================
// MockRedisClient Implementation
// ==========================================

MockRedisClient::MockRedisClient()
    : state_(std::make_shared<MockRedisSharedState>()) {}

MockRedisClient::MockRedisClient(std::shared_ptr<MockRedisSharedState> shared_state)
    : state_(std::move(shared_state)) {
  if (!state_) {
    state_ = std::make_shared<MockRedisSharedState>();
  }
}

std::optional<std::string> MockRedisClient::Get(const std::string& key) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->simulate_failure || !state_->connected) return std::nullopt;

  auto it = state_->store.find(key);
  if (it == state_->store.end()) {
    return std::nullopt;
  }

  if (it->second.has_ttl) {
    auto now = std::chrono::steady_clock::now();
    if (now >= it->second.expires_at) {
      state_->store.erase(it);
      return std::nullopt;
    }
  }

  return it->second.data;
}

bool MockRedisClient::Set(const std::string& key, const std::string& value, uint32_t ttl_seconds) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->simulate_failure || !state_->connected) return false;

  MockRedisSharedState::ValueEntry entry;
  entry.data = value;
  if (ttl_seconds > 0) {
    entry.has_ttl = true;
    entry.expires_at = std::chrono::steady_clock::now() + std::chrono::seconds(ttl_seconds);
  } else {
    entry.has_ttl = false;
  }

  state_->store[key] = std::move(entry);
  return true;
}

bool MockRedisClient::Del(const std::string& key) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->simulate_failure || !state_->connected) return false;

  return state_->store.erase(key) > 0;
}

std::vector<int64_t> MockRedisClient::EvalRateLimitLua(
    const std::string& key,
    double requested,
    double capacity,
    double fill_rate,
    uint32_t /*ttl_seconds*/) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->lua_eval_count.fetch_add(1, std::memory_order_relaxed);
  if (state_->simulate_failure || !state_->connected) {
    return {1, static_cast<int64_t>(capacity), 0};  // fail-open
  }

  auto now = std::chrono::system_clock::now();
  int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();

  auto& bucket = state_->ratelimit_store[key];
  if (bucket.last_refill_ms == 0) {
    bucket.tokens = capacity;
    bucket.last_refill_ms = now_ms;
  } else {
    double elapsed_sec = std::max(0.0, static_cast<double>(now_ms - bucket.last_refill_ms) / 1000.0);
    bucket.tokens = std::min(capacity, bucket.tokens + (elapsed_sec * fill_rate));
    bucket.last_refill_ms = now_ms;
  }

  if (bucket.tokens >= requested) {
    bucket.tokens -= requested;
    return {1, static_cast<int64_t>(std::floor(bucket.tokens)), 0};
  } else {
    double needed = requested - bucket.tokens;
    int64_t retry_after_ms = static_cast<int64_t>(std::ceil((needed / fill_rate) * 1000.0));
    return {0, static_cast<int64_t>(std::floor(bucket.tokens)), retry_after_ms};
  }
}

// ==========================================
// SocketRedisClient (RESP Protocol) Implementation
// ==========================================

namespace {

const std::string& RateLimitLuaScript() {
  static const std::string kScript =
      "local key = KEYS[1]\n"
      "local requested = tonumber(ARGV[1])\n"
      "local capacity = tonumber(ARGV[2])\n"
      "local fill_rate = tonumber(ARGV[3])\n"
      "local ttl = tonumber(ARGV[4])\n"
      "local time = redis.call('TIME')\n"
      "local now_ms = (tonumber(time[1]) * 1000) + math.floor(tonumber(time[2]) / 1000)\n"
      "local data = redis.call('HMGET', key, 'tokens', 'last_refill_ms')\n"
      "local current_tokens = capacity\n"
      "local last_refill_ms = now_ms\n"
      "if data[1] and data[2] then\n"
      "    current_tokens = tonumber(data[1])\n"
      "    last_refill_ms = tonumber(data[2])\n"
      "    local elapsed_sec = math.max(0, (now_ms - last_refill_ms) / 1000.0)\n"
      "    current_tokens = math.min(capacity, current_tokens + (elapsed_sec * fill_rate))\n"
      "end\n"
      "if current_tokens >= requested then\n"
      "    current_tokens = current_tokens - requested\n"
      "    redis.call('HMSET', key, 'tokens', tostring(current_tokens), 'last_refill_ms', tostring(now_ms))\n"
      "    redis.call('EXPIRE', key, ttl)\n"
      "    return { 1, math.floor(current_tokens), 0 }\n"
      "else\n"
      "    local needed = requested - current_tokens\n"
      "    local retry_after_ms = math.ceil((needed / fill_rate) * 1000)\n"
      "    redis.call('HMSET', key, 'tokens', tostring(current_tokens), 'last_refill_ms', tostring(now_ms))\n"
      "    redis.call('EXPIRE', key, ttl)\n"
      "    return { 0, math.floor(current_tokens), retry_after_ms }\n"
      "end";
  return kScript;
}

bool ParseInt64Strict(const std::string& s, int64_t& out) {
  if (s.empty()) return false;
  const char* begin = s.data();
  const char* end = s.data() + s.size();
  auto [ptr, ec] = std::from_chars(begin, end, out);
  return ec == std::errc{} && ptr == end;
}

}  // namespace

std::string SocketRedisClient::ComputeSha1Hex(const std::string& input) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> hash{};
  unsigned int hash_len = 0;

  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (!ctx) return "";
  bool ok = EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr) == 1 &&
            EVP_DigestUpdate(ctx, input.data(), input.size()) == 1 &&
            EVP_DigestFinal_ex(ctx, hash.data(), &hash_len) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok) return "";

  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < hash_len; ++i) {
    oss << std::setw(2) << static_cast<unsigned int>(hash[i]);
  }
  return oss.str();
}

SocketRedisClient::SocketRedisClient(
    std::string host,
    uint16_t port,
    std::chrono::milliseconds timeout,
    std::string password)
    : host_(std::move(host)),
      port_(port),
      timeout_(timeout),
      password_(std::move(password)),
      rate_limit_sha1_(ComputeSha1Hex(RateLimitLuaScript())) {}

SocketRedisClient::~SocketRedisClient() {
  Disconnect();
}

bool SocketRedisClient::Connect() {
  if (IsConnected()) return true;

  struct addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  struct addrinfo* res = nullptr;
  std::string port_str = std::to_string(port_);
  int gai_err = getaddrinfo(host_.c_str(), port_str.c_str(), &hints, &res);
  if (gai_err != 0 || res == nullptr) {
    return false;
  }

  socket_fd_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (socket_fd_ < 0) {
    freeaddrinfo(res);
    return false;
  }

  // Set receive/send timeout
  struct timeval tv{};
  tv.tv_sec = static_cast<time_t>(timeout_.count() / 1000);
  tv.tv_usec = static_cast<suseconds_t>((timeout_.count() % 1000) * 1000);
  setsockopt(socket_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(socket_fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  if (connect(socket_fd_, res->ai_addr, res->ai_addrlen) < 0) {
    close(socket_fd_);
    socket_fd_ = -1;
    connected_ = false;
    freeaddrinfo(res);
    return false;
  }

  freeaddrinfo(res);
  connected_ = true;
  read_buffer_.clear();

  if (!password_.empty()) {
    if (!SendCommand({"AUTH", password_})) {
      return false;
    }
    auto auth_resp = ReadRespValue();
    if (!auth_resp || auth_resp->IsError() ||
        (auth_resp->type == RespType::SimpleString && auth_resp->str != "OK")) {
      Disconnect();
      return false;
    }
  }

  return true;
}

void SocketRedisClient::Disconnect() {
  if (socket_fd_ >= 0) {
    close(socket_fd_);
    socket_fd_ = -1;
  }
  connected_ = false;
  read_buffer_.clear();
}

bool SocketRedisClient::EnsureConnected() {
  return IsConnected() || Connect();
}

bool SocketRedisClient::SendCommand(const std::vector<std::string>& args) {
  if (!IsConnected()) return false;

  std::string cmd = "*" + std::to_string(args.size()) + "\r\n";
  for (const auto& arg : args) {
    cmd += "$" + std::to_string(arg.size()) + "\r\n";
    cmd.append(arg);
    cmd += "\r\n";
  }

  size_t total_sent = 0;
  while (total_sent < cmd.size()) {
    ssize_t sent = send(socket_fd_, cmd.data() + total_sent, cmd.size() - total_sent, MSG_NOSIGNAL);
    if (sent <= 0) {
      Disconnect();
      return false;
    }
    total_sent += static_cast<size_t>(sent);
  }
  return true;
}

bool SocketRedisClient::EnsureBuffered(size_t min_bytes) {
  std::array<char, 4096> buf{};
  while (read_buffer_.size() < min_bytes) {
    ssize_t n = recv(socket_fd_, buf.data(), buf.size(), 0);
    if (n <= 0) {
      Disconnect();
      return false;
    }
    read_buffer_.append(buf.data(), static_cast<size_t>(n));
  }
  return true;
}

std::optional<std::string> SocketRedisClient::ReadLine() {
  std::array<char, 4096> buf{};
  while (true) {
    size_t pos = read_buffer_.find("\r\n");
    if (pos != std::string::npos) {
      std::string line = read_buffer_.substr(0, pos);
      read_buffer_.erase(0, pos + 2);
      return line;
    }
    ssize_t n = recv(socket_fd_, buf.data(), buf.size(), 0);
    if (n <= 0) {
      Disconnect();
      return std::nullopt;
    }
    read_buffer_.append(buf.data(), static_cast<size_t>(n));
  }
}

std::optional<std::string> SocketRedisClient::ReadExact(size_t len) {
  if (!EnsureBuffered(len)) return std::nullopt;
  std::string out = read_buffer_.substr(0, len);
  read_buffer_.erase(0, len);
  return out;
}

std::optional<RespValue> SocketRedisClient::ReadRespValue(int depth) {
  if (depth > 16) {
    Disconnect();
    return std::nullopt;
  }

  auto line = ReadLine();
  if (!line || line->empty()) {
    return std::nullopt;
  }

  char prefix = (*line)[0];
  std::string payload = line->substr(1);

  switch (prefix) {
    case '+': {
      RespValue val;
      val.type = RespType::SimpleString;
      val.str = std::move(payload);
      return val;
    }
    case '-': {
      RespValue val;
      val.type = RespType::Error;
      val.str = std::move(payload);
      return val;
    }
    case ':': {
      int64_t num = 0;
      if (!ParseInt64Strict(payload, num)) {
        Disconnect();
        return std::nullopt;
      }
      RespValue val;
      val.type = RespType::Integer;
      val.integer = num;
      return val;
    }
    case '$': {
      int64_t len = 0;
      if (!ParseInt64Strict(payload, len)) {
        Disconnect();
        return std::nullopt;
      }
      if (len < 0) {
        RespValue val;
        val.type = RespType::Null;
        return val;
      }
      auto data = ReadExact(static_cast<size_t>(len));
      auto crlf = ReadExact(2);
      if (!data || !crlf || *crlf != "\r\n") {
        Disconnect();
        return std::nullopt;
      }
      RespValue val;
      val.type = RespType::BulkString;
      val.str = std::move(*data);
      return val;
    }
    case '*': {
      int64_t count = 0;
      if (!ParseInt64Strict(payload, count)) {
        Disconnect();
        return std::nullopt;
      }
      if (count < 0) {
        RespValue val;
        val.type = RespType::Null;
        return val;
      }
      RespValue val;
      val.type = RespType::Array;
      val.array.reserve(static_cast<size_t>(count));
      for (int64_t i = 0; i < count; ++i) {
        auto elem = ReadRespValue(depth + 1);
        if (!elem) return std::nullopt;
        val.array.push_back(std::move(*elem));
      }
      return val;
    }
    default:
      Disconnect();
      return std::nullopt;
  }
}

std::optional<RespValue> SocketRedisClient::Command(const std::vector<std::string>& args) {
  if (!EnsureConnected()) return std::nullopt;
  if (!SendCommand(args)) return std::nullopt;
  return ReadRespValue();
}

bool SocketRedisClient::Ping() {
  auto resp = Command({"PING"});
  return resp && !resp->IsError() && resp->IsString() && resp->str == "PONG";
}

std::optional<std::string> SocketRedisClient::Get(const std::string& key) {
  auto resp = Command({"GET", key});
  if (!resp || resp->IsNull() || resp->IsError() || !resp->IsString()) {
    return std::nullopt;
  }
  return resp->str;
}

bool SocketRedisClient::Set(const std::string& key, const std::string& value, uint32_t ttl_seconds) {
  std::vector<std::string> cmd;
  if (ttl_seconds > 0) {
    cmd = {"SET", key, value, "EX", std::to_string(ttl_seconds)};
  } else {
    cmd = {"SET", key, value};
  }
  auto resp = Command(cmd);
  return resp && !resp->IsError() && resp->IsString() && resp->str == "OK";
}

bool SocketRedisClient::Del(const std::string& key) {
  auto resp = Command({"DEL", key});
  return resp && !resp->IsError() && resp->IsInteger();
}

std::vector<int64_t> SocketRedisClient::EvalRateLimitLua(
    const std::string& key,
    double requested,
    double capacity,
    double fill_rate,
    uint32_t ttl_seconds) {
  const std::string req_str = std::to_string(requested);
  const std::string cap_str = std::to_string(capacity);
  const std::string rate_str = std::to_string(fill_rate);
  const std::string ttl_str = std::to_string(ttl_seconds);

  std::optional<RespValue> resp;
  if (!rate_limit_sha1_.empty()) {
    resp = Command({"EVALSHA", rate_limit_sha1_, "1", key, req_str, cap_str, rate_str, ttl_str});
  }

  if (!resp || (resp->IsError() && resp->str.find("NOSCRIPT") != std::string::npos)) {
    resp = Command({"EVAL", RateLimitLuaScript(), "1", key, req_str, cap_str, rate_str, ttl_str});
  }

  if (!resp || !resp->IsArray() || resp->array.size() < 3) {
    return {1, static_cast<int64_t>(capacity), 0};  // fail-open on network/protocol error
  }

  std::vector<int64_t> results;
  results.reserve(resp->array.size());
  for (const auto& item : resp->array) {
    if (item.IsInteger()) {
      results.push_back(item.integer);
    } else if (item.IsString()) {
      int64_t parsed = 0;
      results.push_back(ParseInt64Strict(item.str, parsed) ? parsed : 0);
    } else {
      results.push_back(0);
    }
  }
  return results;
}

}  // namespace tessera
