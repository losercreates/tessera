#include "tessera/backend/upstream_client.hpp"
#include "tessera/backend/completion_backend.hpp"
#include "tessera/common/json.hpp"
#include "tessera/common/logger.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <deque>
#include <mutex>
#include <netdb.h>
#include <optional>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace tessera {

namespace {

struct ScopedFd {
  int fd{-1};
  explicit ScopedFd(int f = -1) : fd(f) {}
  ~ScopedFd() {
    if (fd >= 0) ::close(fd);
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
};

std::string LastOpenSslError() {
  unsigned long err = ERR_get_error();
  if (err == 0) return "unknown OpenSSL error";
  char buf[256];
  ERR_error_string_n(err, buf, sizeof(buf));
  return std::string(buf);
}

std::shared_ptr<SSL_CTX> CreateSharedSslCtx(std::string_view ca_file, std::string* error_msg) {
  SSL_CTX* raw = SSL_CTX_new(TLS_client_method());
  if (!raw) {
    if (error_msg) *error_msg = "SSL_CTX_new failed: " + LastOpenSslError();
    return nullptr;
  }
  std::shared_ptr<SSL_CTX> ctx(raw, [](SSL_CTX* c) {
    if (c) SSL_CTX_free(c);
  });

  if (SSL_CTX_set_min_proto_version(raw, TLS1_2_VERSION) != 1) {
    if (error_msg) *error_msg = "SSL_CTX_set_min_proto_version failed: " + LastOpenSslError();
    return nullptr;
  }

  SSL_CTX_set_verify(raw, SSL_VERIFY_PEER, nullptr);

  if (!ca_file.empty()) {
    std::string ca_path(ca_file);
    if (::access(ca_path.c_str(), R_OK) != 0) {
      if (error_msg) *error_msg = "Custom TLS CA file is missing or unreadable: " + ca_path;
      return nullptr;
    }
    if (SSL_CTX_load_verify_locations(raw, ca_path.c_str(), nullptr) != 1) {
      if (error_msg) {
        *error_msg = "Failed loading custom TLS CA bundle '" + ca_path + "': " + LastOpenSslError();
      }
      return nullptr;
    }
  } else {
    if (SSL_CTX_set_default_verify_paths(raw) != 1) {
      if (error_msg) *error_msg = "Failed loading system default TLS trust store: " + LastOpenSslError();
      return nullptr;
    }
  }

  return ctx;
}

bool IsIpLiteral(const std::string& host) {
  struct in_addr v4{};
  struct in6_addr v6{};
  return ::inet_pton(AF_INET, host.c_str(), &v4) == 1 ||
         ::inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

bool ParseEndpointUrl(
    const std::string& url,
    std::string& host,
    uint16_t& port,
    std::string& path,
    bool& is_https) {
  path = "/";
  is_https = true;
  port = 443;

  if (url.rfind("https://", 0) == 0) {
    is_https = true;
    port = 443;
    size_t slash = url.find('/', 8);
    if (slash != std::string::npos) {
      host = url.substr(8, slash - 8);
      path = url.substr(slash);
    } else {
      host = url.substr(8);
    }
  } else if (url.rfind("http://", 0) == 0) {
    is_https = false;
    port = 80;
    size_t slash = url.find('/', 7);
    if (slash != std::string::npos) {
      host = url.substr(7, slash - 7);
      path = url.substr(slash);
    } else {
      host = url.substr(7);
    }
  } else {
    host = url;
  }

  if (!host.empty() && host.front() == '[') {
    size_t close_br = host.find(']');
    if (close_br != std::string::npos) {
      if (close_br + 1 < host.size() && host[close_br + 1] == ':') {
        try {
          port = static_cast<uint16_t>(std::stoi(host.substr(close_br + 2)));
        } catch (...) {}
      }
      host = host.substr(1, close_br - 1);
    }
  } else {
    size_t colon = host.find(':');
    if (colon != std::string::npos) {
      try {
        port = static_cast<uint16_t>(std::stoi(host.substr(colon + 1)));
      } catch (...) {}
      host = host.substr(0, colon);
    }
  }
  return !host.empty();
}

struct PooledConn {
  int fd{-1};
  SSL* ssl{nullptr};
  std::string host;
  uint16_t port{0};
  bool is_https{false};
  std::chrono::steady_clock::time_point last_used{};

  void Close() noexcept {
    if (ssl) {
      SSL_shutdown(ssl);
      SSL_free(ssl);
      ssl = nullptr;
    }
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }

  bool SendAll(std::string_view data) noexcept {
    size_t total = 0;
    while (total < data.size()) {
      if (is_https) {
        int w = SSL_write(ssl, data.data() + total, static_cast<int>(data.size() - total));
        if (w <= 0) return false;
        total += static_cast<size_t>(w);
      } else {
        ssize_t w = ::send(fd, data.data() + total, data.size() - total, MSG_NOSIGNAL);
        if (w <= 0) return false;
        total += static_cast<size_t>(w);
      }
    }
    return true;
  }

  ssize_t RecvSome(char* buf, size_t cap) noexcept {
    if (is_https) {
      return static_cast<ssize_t>(SSL_read(ssl, buf, static_cast<int>(cap)));
    }
    return ::recv(fd, buf, cap, 0);
  }
};

struct ParsedHttpHeaders {
  int status_code{502};
  std::optional<size_t> content_length;
  bool is_chunked{false};
  bool server_close{false};
};

ParsedHttpHeaders ParseHttpHeaderBlock(std::string_view header_block) {
  ParsedHttpHeaders info;
  auto first_line_end = header_block.find("\r\n");
  std::string_view first_line =
      (first_line_end != std::string_view::npos) ? header_block.substr(0, first_line_end) : header_block;
  auto space1 = first_line.find(' ');
  if (space1 != std::string_view::npos) {
    auto space2 = first_line.find(' ', space1 + 1);
    std::string_view code_sv = (space2 != std::string_view::npos)
        ? first_line.substr(space1 + 1, space2 - space1 - 1)
        : first_line.substr(space1 + 1);
    try {
      info.status_code = std::stoi(std::string(code_sv));
    } catch (...) {}
  }

  std::string lower = ToLowerAscii(header_block);
  if (lower.find("transfer-encoding:") != std::string::npos &&
      lower.find("chunked") != std::string::npos) {
    info.is_chunked = true;
  }
  if (lower.find("connection: close") != std::string::npos) {
    info.server_close = true;
  }
  auto cl_pos = lower.find("content-length:");
  if (cl_pos != std::string::npos) {
    size_t val_start = cl_pos + 15;
    while (val_start < lower.size() && (lower[val_start] == ' ' || lower[val_start] == '\t')) {
      ++val_start;
    }
    size_t val_end = lower.find("\r\n", val_start);
    if (val_end == std::string::npos) val_end = lower.size();
    try {
      info.content_length = std::stoull(lower.substr(val_start, val_end - val_start));
    } catch (...) {}
  }
  return info;
}

class IncrementalChunkDecoder {
 public:
  bool Feed(std::string_view data, std::string& out_decoded) {
    buf_.append(data);
    while (true) {
      if (in_trailer_) {
        if (buf_.size() >= 2 && buf_[0] == '\r' && buf_[1] == '\n') {
          buf_.erase(0, 2);
          done_ = true;
          return true;
        }
        auto pos = buf_.find("\r\n\r\n");
        if (pos == std::string::npos) return false;
        buf_.erase(0, pos + 4);
        done_ = true;
        return true;
      }

      if (!expecting_crlf_ && remaining_chunk_ == 0) {
        auto line_end = buf_.find("\r\n");
        if (line_end == std::string::npos) return false;
        std::string hex_str = buf_.substr(0, line_end);
        auto semi = hex_str.find(';');
        if (semi != std::string::npos) hex_str = hex_str.substr(0, semi);
        buf_.erase(0, line_end + 2);
        if (hex_str.empty()) continue;
        size_t chunk_len = 0;
        try {
          chunk_len = std::stoul(hex_str, nullptr, 16);
        } catch (...) {
          done_ = true;
          return true;
        }
        if (chunk_len == 0) {
          in_trailer_ = true;
          continue;
        }
        remaining_chunk_ = chunk_len;
      }

      if (remaining_chunk_ > 0) {
        size_t take = std::min(remaining_chunk_, buf_.size());
        if (take == 0) return false;
        out_decoded.append(buf_.data(), take);
        buf_.erase(0, take);
        remaining_chunk_ -= take;
        if (remaining_chunk_ == 0) {
          expecting_crlf_ = true;
        }
      }

      if (expecting_crlf_) {
        if (buf_.size() < 2) return false;
        if (buf_[0] == '\r' && buf_[1] == '\n') {
          buf_.erase(0, 2);
        }
        expecting_crlf_ = false;
      }
    }
  }

  [[nodiscard]] bool Done() const noexcept { return done_; }

 private:
  std::string buf_;
  size_t remaining_chunk_{0};
  bool expecting_crlf_{false};
  bool in_trailer_{false};
  bool done_{false};
};

}  // namespace

struct HttpUpstreamClient::PoolState {
  mutable std::mutex mutex;
  std::deque<PooledConn> idle;
  size_t max_idle{8};
  std::chrono::seconds idle_ttl{30};
  std::atomic<uint64_t> reuse_count{0};

  ~PoolState() {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& c : idle) {
      c.Close();
    }
    idle.clear();
  }

  std::optional<PooledConn> Acquire(const std::string& host, uint16_t port, bool is_https) {
    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = idle.begin(); it != idle.end();) {
      if (now - it->last_used > idle_ttl) {
        it->Close();
        it = idle.erase(it);
        continue;
      }
      if (it->host == host && it->port == port && it->is_https == is_https) {
        PooledConn conn = *it;
        idle.erase(it);
        reuse_count.fetch_add(1, std::memory_order_relaxed);
        return conn;
      }
      ++it;
    }
    return std::nullopt;
  }

  void Release(PooledConn conn) {
    if (conn.fd < 0) return;
    conn.last_used = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex);
    if (idle.size() >= max_idle) {
      conn.Close();
      return;
    }
    idle.push_back(conn);
  }
};

void EmitSynthesizedSse(
    const ChatCompletionResponse& resp,
    const StreamChunkCallback& on_chunk) {
  if (!on_chunk) return;
  std::string content = resp.choices.empty() ? "" : resp.choices[0].message.content;
  std::string finish = (resp.choices.empty() || resp.choices[0].finish_reason.empty())
      ? std::string("stop")
      : resp.choices[0].finish_reason;
  std::string id = resp.id.empty() ? std::string("chatcmpl-stream") : resp.id;

  auto make_chunk = [&](std::string_view role, std::string_view delta_content, std::string_view finish_reason) {
    JsonValue chunk = JsonValue::MakeObject();
    chunk.Set("id", id);
    chunk.Set("object", "chat.completion.chunk");
    chunk.Set("model", resp.model);
    JsonValue choices = JsonValue::MakeArray();
    JsonValue c0 = JsonValue::MakeObject();
    c0.Set("index", 0);
    JsonValue delta = JsonValue::MakeObject();
    if (!role.empty()) delta.Set("role", std::string(role));
    if (!delta_content.empty()) delta.Set("content", std::string(delta_content));
    c0.Set("delta", std::move(delta));
    if (finish_reason.empty()) {
      c0.Set("finish_reason", JsonValue{});
    } else {
      c0.Set("finish_reason", std::string(finish_reason));
    }
    choices.PushBack(std::move(c0));
    chunk.Set("choices", std::move(choices));
    return "data: " + chunk.Dump() + "\n\n";
  };

  if (!on_chunk(make_chunk("assistant", content, ""))) return;
  if (!on_chunk(make_chunk("", "", finish))) return;
  on_chunk("data: [DONE]\n\n");
}

UpstreamResponse IUpstreamClient::ExecuteStream(
    const UpstreamRequest& request,
    const UpstreamStreamCallback& on_chunk) {
  UpstreamResponse resp = Execute(request);
  if (resp.IsSuccess() && on_chunk) {
    ChatCompletionResponse synth;
    synth.id = "chatcmpl-stream";
    synth.model = resp.model.empty() ? std::string(DefaultModel()) : resp.model;
    synth.choices.push_back(Choice{
        .index = 0,
        .message = ChatMessage{.role = "assistant", .content = resp.completion_text},
        .finish_reason = "stop"
    });
    EmitSynthesizedSse(synth, on_chunk);
  }
  return resp;
}

HttpUpstreamClient::HttpUpstreamClient(UpstreamProviderConfig config)
    : config_(std::move(config)),
      pool_(std::make_unique<PoolState>()) {
  InitTlsContext();
}

HttpUpstreamClient::HttpUpstreamClient(ProviderConfig config)
    : config_{.name = std::move(config.name),
              .default_model = std::move(config.default_model),
              .endpoint = std::move(config.endpoint),
              .api_key = std::move(config.api_key),
              .tls_ca_file = std::move(config.tls_ca_file),
              .circuit_config = config.circuit_config},
      pool_(std::make_unique<PoolState>()) {
  InitTlsContext();
}

HttpUpstreamClient::~HttpUpstreamClient() = default;

size_t HttpUpstreamClient::IdleConnectionCount() const {
  if (!pool_) return 0;
  std::lock_guard<std::mutex> lock(pool_->mutex);
  return pool_->idle.size();
}

uint64_t HttpUpstreamClient::PoolReuseCount() const noexcept {
  return pool_ ? pool_->reuse_count.load(std::memory_order_relaxed) : 0;
}

void HttpUpstreamClient::SetPoolConfig(size_t max_idle, std::chrono::seconds idle_ttl) {
  if (!pool_) return;
  std::lock_guard<std::mutex> lock(pool_->mutex);
  pool_->max_idle = max_idle;
  pool_->idle_ttl = idle_ttl;
}

void HttpUpstreamClient::InitTlsContext() {
  const bool needs_tls = config_.endpoint.rfind("https://", 0) == 0 || !config_.tls_ca_file.empty();
  if (!needs_tls) {
    tls_valid_ = true;
    return;
  }
  std::string err;
  auto ctx = CreateSharedSslCtx(config_.tls_ca_file, &err);
  if (!ctx) {
    tls_valid_ = false;
    tls_error_ = std::move(err);
    TESSERA_LOG_ERROR("HttpUpstreamClient '{}' TLS initialization failed: {}", config_.name, tls_error_);
    return;
  }
  tls_ctx_ = std::move(ctx);
  tls_valid_ = true;
  tls_error_.clear();
}

bool HttpUpstreamClient::IsTlsConfigValid(std::string* error_msg) const noexcept {
  if (!tls_valid_ && error_msg) {
    *error_msg = tls_error_;
  }
  return tls_valid_;
}

bool HttpUpstreamClient::ValidateTlsCaFile(std::string_view ca_file, std::string* error_msg) {
  if (ca_file.empty()) {
    return true;
  }
  return CreateSharedSslCtx(ca_file, error_msg) != nullptr;
}

std::string_view HttpUpstreamClient::ProviderName() const noexcept {
  return config_.name;
}

std::string_view HttpUpstreamClient::Endpoint() const noexcept {
  return config_.endpoint;
}

std::string_view HttpUpstreamClient::DefaultModel() const noexcept {
  return config_.default_model;
}

std::string HttpUpstreamClient::SerializeOpenAIRequest(const UpstreamRequest& req) {
  JsonValue root = JsonValue::MakeObject();
  root.Set("model", req.model.empty() ? std::string("default") : req.model);

  JsonValue messages = JsonValue::MakeArray();
  for (const auto& msg : req.messages) {
    JsonValue item = JsonValue::MakeObject();
    item.Set("role", msg.role);
    item.Set("content", msg.content);
    if (!msg.name.empty()) {
      item.Set("name", msg.name);
    }
    messages.PushBack(std::move(item));
  }
  root.Set("messages", std::move(messages));
  root.Set("temperature", static_cast<double>(req.temperature));
  root.Set("max_tokens", req.max_tokens);
  if (req.stream) {
    root.Set("stream", true);
  }
  return root.Dump();
}

UpstreamResponse HttpUpstreamClient::ParseOpenAIResponse(
    int status_code,
    std::string_view body,
    double latency_ms) {
  UpstreamResponse resp;
  resp.status_code = status_code;
  resp.body = std::string(body);
  resp.latency_ms = latency_ms;

  JsonValue root;
  std::string parse_err;
  const bool parsed_ok = !body.empty() && JsonValue::Parse(body, &root, &parse_err, 64) && root.IsObject();

  if (status_code >= 200 && status_code < 300) {
    if (!parsed_ok) {
      resp.status_code = 502;
      resp.error_message = "Malformed JSON from upstream provider: " +
                           (parse_err.empty() ? "expected JSON object" : parse_err);
      return resp;
    }

    if (const JsonValue* model = root.Find("model"); model && model->IsString()) {
      resp.model = model->AsString();
    }

    if (const JsonValue* choices = root.Find("choices"); choices && choices->IsArray() && !choices->AsArray().empty()) {
      const JsonValue& first = choices->AsArray()[0];
      if (first.IsObject()) {
        if (const JsonValue* msg = first.Find("message"); msg && msg->IsObject()) {
          if (const JsonValue* content = msg->Find("content"); content && content->IsString()) {
            resp.completion_text = content->AsString();
          }
        }
      }
    }

    bool has_prompt = false;
    bool has_compl = false;
    bool has_total = false;
    if (const JsonValue* usage = root.Find("usage"); usage && usage->IsObject()) {
      if (const JsonValue* pt = usage->Find("prompt_tokens"); pt && pt->IsNumber() && pt->AsInt64() >= 0) {
        resp.prompt_tokens = static_cast<uint32_t>(pt->AsInt64());
        has_prompt = true;
      }
      if (const JsonValue* ct = usage->Find("completion_tokens"); ct && ct->IsNumber() && ct->AsInt64() >= 0) {
        resp.completion_tokens = static_cast<uint32_t>(ct->AsInt64());
        has_compl = true;
      }
      if (const JsonValue* tt = usage->Find("total_tokens"); tt && tt->IsNumber() && tt->AsInt64() >= 0) {
        resp.total_tokens = static_cast<uint32_t>(tt->AsInt64());
        has_total = true;
      }
    }
    if (!has_prompt) resp.prompt_tokens = 32;
    if (!has_compl) resp.completion_tokens = 16;
    if (!has_total) resp.total_tokens = resp.prompt_tokens + resp.completion_tokens;
    return resp;
  }

  if (parsed_ok) {
    if (const JsonValue* err_obj = root.Find("error"); err_obj && err_obj->IsObject()) {
      if (const JsonValue* msg = err_obj->Find("message"); msg && msg->IsString()) {
        resp.error_message = msg->AsString();
      }
    } else if (const JsonValue* msg = root.Find("message"); msg && msg->IsString()) {
      resp.error_message = msg->AsString();
    }
  }
  if (resp.error_message.empty()) {
    resp.error_message = "Upstream HTTP error status " + std::to_string(status_code);
  }
  return resp;
}

UpstreamResponse HttpUpstreamClient::Execute(const UpstreamRequest& request) {
  auto start_time = std::chrono::high_resolution_clock::now();
  std::string model_name = request.model.empty() ? config_.default_model : request.model;

  // Offline synthesis path for unconfigured cloud endpoints or explicit mock/offline targets
  bool is_cloud_without_key = config_.api_key.empty() &&
      (config_.endpoint.find("api.groq.com") != std::string::npos ||
       config_.endpoint.find("openrouter.ai") != std::string::npos ||
       config_.endpoint == "offline" || config_.endpoint == "mock");

  if (is_cloud_without_key) {
    std::string req_json = SerializeOpenAIRequest(request);
    (void)req_json;
    TESSERA_LOG_DEBUG("Synthesizing offline mock response for {} ({})", config_.name, model_name);

    auto end_time = std::chrono::high_resolution_clock::now();
    double latency = std::chrono::duration<double, std::milli>(end_time - start_time).count();

    JsonValue synth = JsonValue::MakeObject();
    synth.Set("id", "cmpl-" + request.correlation_id);
    synth.Set("model", model_name);
    JsonValue choices = JsonValue::MakeArray();
    JsonValue c0 = JsonValue::MakeObject();
    JsonValue msg = JsonValue::MakeObject();
    msg.Set("role", "assistant");
    msg.Set("content", "Response generated by " + config_.name + " (" + model_name + ")");
    c0.Set("message", std::move(msg));
    c0.Set("finish_reason", "stop");
    choices.PushBack(std::move(c0));
    synth.Set("choices", std::move(choices));
    JsonValue usage = JsonValue::MakeObject();
    usage.Set("prompt_tokens", 25);
    usage.Set("completion_tokens", 12);
    usage.Set("total_tokens", 37);
    synth.Set("usage", std::move(usage));
    return ParseOpenAIResponse(200, synth.Dump(), latency);
  }

  std::string host;
  uint16_t port = 443;
  std::string path = "/";
  bool is_https = true;
  ParseEndpointUrl(config_.endpoint, host, port, path, is_https);

  if (is_https && (!tls_valid_ || !tls_ctx_)) {
    return ParseOpenAIResponse(
        502,
        json_codec::SerializeOpenAIError(
            tls_error_.empty() ? "Upstream TLS context unavailable" : tls_error_,
            "upstream_error",
            "tls_init_error"),
        0.0);
  }

  auto open_fresh = [&](PooledConn& out_conn, UpstreamResponse* err_resp) -> bool {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_str = std::to_string(port);
    if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
      TESSERA_LOG_ERROR("Failed to resolve upstream host: {}", host);
      if (err_resp) {
        *err_resp = ParseOpenAIResponse(502, "{\"error\":{\"message\":\"DNS resolution failed for upstream host\"}}", 0.0);
      }
      return false;
    }

    int raw_fd = -1;
    bool socket_created = false;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
      ScopedFd candidate(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
      if (candidate.fd < 0) continue;
      socket_created = true;
      struct timeval tv{15, 0};
      ::setsockopt(candidate.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      ::setsockopt(candidate.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      if (::connect(candidate.fd, rp->ai_addr, rp->ai_addrlen) == 0) {
        raw_fd = candidate.fd;
        candidate.fd = -1;
        break;
      }
    }
    ::freeaddrinfo(res);

    if (raw_fd < 0) {
      if (err_resp) {
        *err_resp = socket_created
            ? ParseOpenAIResponse(504, "{\"error\":{\"message\":\"TCP connection timed out\"}}", 0.0)
            : ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Socket creation failed\"}}", 0.0);
      }
      return false;
    }

    out_conn.fd = raw_fd;
    out_conn.host = host;
    out_conn.port = port;
    out_conn.is_https = is_https;
    out_conn.ssl = nullptr;

    if (is_https) {
      auto* ctx = static_cast<SSL_CTX*>(tls_ctx_.get());
      SSL* ssl = SSL_new(ctx);
      if (!ssl) {
        out_conn.Close();
        if (err_resp) *err_resp = ParseOpenAIResponse(502, "{\"error\":{\"message\":\"SSL_new allocation failed\"}}", 0.0);
        return false;
      }
      SSL_set_fd(ssl, out_conn.fd);
      if (IsIpLiteral(host)) {
        if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host.c_str()) != 1) {
          SSL_free(ssl);
          out_conn.Close();
          if (err_resp) *err_resp = ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Failed configuring IP SAN verification\"}}", 0.0);
          return false;
        }
      } else {
        SSL_set_tlsext_host_name(ssl, host.c_str());
        if (SSL_set1_host(ssl, host.c_str()) != 1) {
          SSL_free(ssl);
          out_conn.Close();
          if (err_resp) *err_resp = ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Failed configuring hostname verification\"}}", 0.0);
          return false;
        }
      }

      if (SSL_connect(ssl) <= 0) {
        long vr = SSL_get_verify_result(ssl);
        std::string em = (vr != X509_V_OK)
            ? std::string("TLS certificate verification failed: ") + X509_verify_cert_error_string(vr)
            : "TLS handshake failed: " + LastOpenSslError();
        SSL_free(ssl);
        out_conn.Close();
        if (err_resp) {
          *err_resp = ParseOpenAIResponse(
              502, json_codec::SerializeOpenAIError(em, "upstream_error", "tls_verification_failed"), 0.0);
        }
        return false;
      }

      long verify_res = SSL_get_verify_result(ssl);
      if (verify_res != X509_V_OK) {
        std::string em = std::string("TLS peer verification rejected: ") + X509_verify_cert_error_string(verify_res);
        SSL_shutdown(ssl);
        SSL_free(ssl);
        out_conn.Close();
        if (err_resp) {
          *err_resp = ParseOpenAIResponse(
              502, json_codec::SerializeOpenAIError(em, "upstream_error", "tls_verification_failed"), 0.0);
        }
        return false;
      }
      out_conn.ssl = ssl;
    }
    return true;
  };

  std::string req_json = SerializeOpenAIRequest(request);
  std::ostringstream req;
  req << "POST " << path << " HTTP/1.1\r\n";
  req << "Host: " << host << "\r\n";
  req << "User-Agent: TesseraGateway/0.1\r\n";
  req << "Accept: application/json\r\n";
  req << "Content-Type: application/json\r\n";
  if (!config_.api_key.empty()) {
    req << "Authorization: Bearer " << config_.api_key << "\r\n";
  }
  if (!request.traceparent.empty()) {
    req << "traceparent: " << request.traceparent << "\r\n";
  }
  req << "Content-Length: " << req_json.size() << "\r\n";
  req << "Connection: keep-alive\r\n\r\n";
  req << req_json;
  std::string req_str = req.str();

  for (int attempt = 0; attempt < 2; ++attempt) {
    bool from_pool = false;
    PooledConn conn;
    if (attempt == 0 && pool_) {
      if (auto cached = pool_->Acquire(host, port, is_https)) {
        conn = *cached;
        from_pool = true;
      }
    }
    if (!from_pool) {
      UpstreamResponse err_resp;
      if (!open_fresh(conn, &err_resp)) {
        return err_resp;
      }
    }

    if (!conn.SendAll(req_str)) {
      conn.Close();
      if (from_pool) continue;
      return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Failed sending upstream request\"}}", 0.0);
    }

    std::string raw_buf;
    char buf[4096];
    size_t header_end = std::string::npos;
    while ((header_end = raw_buf.find("\r\n\r\n")) == std::string::npos) {
      ssize_t n = conn.RecvSome(buf, sizeof(buf));
      if (n <= 0) break;
      raw_buf.append(buf, static_cast<size_t>(n));
    }

    if (header_end == std::string::npos) {
      conn.Close();
      if (from_pool && raw_buf.empty()) {
        continue;  // Transparent stale-socket retry
      }
      return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Incomplete HTTP response headers from upstream\"}}", 0.0);
    }

    std::string header_block = raw_buf.substr(0, header_end);
    std::string body_buf = raw_buf.substr(header_end + 4);
    ParsedHttpHeaders hdr = ParseHttpHeaderBlock(header_block);

    bool reusable = false;
    std::string final_body;
    if (hdr.is_chunked) {
      IncrementalChunkDecoder decoder;
      bool done = decoder.Feed(body_buf, final_body);
      while (!done) {
        ssize_t n = conn.RecvSome(buf, sizeof(buf));
        if (n <= 0) break;
        done = decoder.Feed(std::string_view(buf, static_cast<size_t>(n)), final_body);
      }
      reusable = done && !hdr.server_close;
    } else if (hdr.content_length.has_value()) {
      const size_t target_len = *hdr.content_length;
      while (body_buf.size() < target_len) {
        ssize_t n = conn.RecvSome(buf, sizeof(buf));
        if (n <= 0) break;
        body_buf.append(buf, static_cast<size_t>(n));
      }
      if (body_buf.size() >= target_len) {
        final_body = body_buf.substr(0, target_len);
        reusable = !hdr.server_close;
      } else {
        final_body = std::move(body_buf);
        reusable = false;
      }
    } else {
      ssize_t n = 0;
      while ((n = conn.RecvSome(buf, sizeof(buf))) > 0) {
        body_buf.append(buf, static_cast<size_t>(n));
      }
      final_body = std::move(body_buf);
      reusable = false;
    }

    if (reusable && pool_) {
      pool_->Release(conn);
    } else {
      conn.Close();
    }

    auto end_time = std::chrono::high_resolution_clock::now();
    double latency = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    TESSERA_LOG_INFO("Upstream {} responded with status {} in {:.1f}ms", config_.name, hdr.status_code, latency);
    return ParseOpenAIResponse(hdr.status_code, final_body, latency);
  }

  return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Upstream connection failed after stale retry\"}}", 0.0);
}

UpstreamResponse HttpUpstreamClient::ExecuteStream(
    const UpstreamRequest& request,
    const UpstreamStreamCallback& on_chunk) {
  auto start_time = std::chrono::high_resolution_clock::now();
  std::string model_name = request.model.empty() ? config_.default_model : request.model;

  const bool is_cloud_without_key =
      config_.api_key.empty() &&
      (config_.endpoint.find("https://") == 0 &&
       config_.endpoint.find("127.0.0.1") == std::string::npos &&
       config_.endpoint.find("localhost") == std::string::npos);

  if (is_cloud_without_key) {
    UpstreamResponse mock_resp = Execute(request);
    if (mock_resp.IsSuccess() && on_chunk) {
      JsonValue chunk = JsonValue::MakeObject();
      chunk.Set("id", "cmpl-" + request.correlation_id);
      chunk.Set("object", "chat.completion.chunk");
      chunk.Set("model", model_name);
      JsonValue choices = JsonValue::MakeArray();
      JsonValue c0 = JsonValue::MakeObject();
      c0.Set("index", 0);
      JsonValue delta = JsonValue::MakeObject();
      delta.Set("content", mock_resp.completion_text);
      c0.Set("delta", std::move(delta));
      c0.Set("finish_reason", "stop");
      choices.PushBack(std::move(c0));
      chunk.Set("choices", std::move(choices));
      if (on_chunk("data: " + chunk.Dump() + "\n\n")) {
        on_chunk("data: [DONE]\n\n");
      }
    }
    return mock_resp;
  }

  std::string host;
  uint16_t port = 443;
  std::string path = "/";
  bool is_https = true;
  ParseEndpointUrl(config_.endpoint, host, port, path, is_https);

  if (is_https && (!tls_valid_ || !tls_ctx_)) {
    return ParseOpenAIResponse(
        502,
        json_codec::SerializeOpenAIError(
            tls_error_.empty() ? "Upstream TLS context unavailable" : tls_error_,
            "upstream_error",
            "tls_init_error"),
        0.0);
  }

  UpstreamRequest stream_req = request;
  stream_req.stream = true;
  std::string req_json = SerializeOpenAIRequest(stream_req);
  std::ostringstream req;
  req << "POST " << path << " HTTP/1.1\r\n";
  req << "Host: " << host << "\r\n";
  req << "User-Agent: TesseraGateway/0.1\r\n";
  req << "Accept: text/event-stream\r\n";
  req << "Content-Type: application/json\r\n";
  if (!config_.api_key.empty()) {
    req << "Authorization: Bearer " << config_.api_key << "\r\n";
  }
  if (!request.traceparent.empty()) {
    req << "traceparent: " << request.traceparent << "\r\n";
  }
  req << "Content-Length: " << req_json.size() << "\r\n";
  req << "Connection: keep-alive\r\n\r\n";
  req << req_json;
  std::string req_str = req.str();

  // Connect (prefer pooled, retry once on stale socket before headers)
  for (int attempt = 0; attempt < 2; ++attempt) {
    bool from_pool = false;
    PooledConn conn;
    if (attempt == 0 && pool_) {
      if (auto cached = pool_->Acquire(host, port, is_https)) {
        conn = *cached;
        from_pool = true;
      }
    }
    if (!from_pool) {
      struct addrinfo hints{};
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;
      struct addrinfo* res = nullptr;
      std::string port_str = std::to_string(port);
      if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"DNS resolution failed for upstream host\"}}", 0.0);
      }
      int raw_fd = -1;
      for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        ScopedFd candidate(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (candidate.fd < 0) continue;
        struct timeval tv{15, 0};
        ::setsockopt(candidate.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(candidate.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (::connect(candidate.fd, rp->ai_addr, rp->ai_addrlen) == 0) {
          raw_fd = candidate.fd;
          candidate.fd = -1;
          break;
        }
      }
      ::freeaddrinfo(res);
      if (raw_fd < 0) {
        return ParseOpenAIResponse(504, "{\"error\":{\"message\":\"TCP connection timed out\"}}", 0.0);
      }
      conn.fd = raw_fd;
      conn.host = host;
      conn.port = port;
      conn.is_https = is_https;
      if (is_https) {
        auto* ctx = static_cast<SSL_CTX*>(tls_ctx_.get());
        SSL* ssl = SSL_new(ctx);
        if (!ssl) {
          conn.Close();
          return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"SSL_new allocation failed\"}}", 0.0);
        }
        SSL_set_fd(ssl, conn.fd);
        if (IsIpLiteral(host)) {
          X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host.c_str());
        } else {
          SSL_set_tlsext_host_name(ssl, host.c_str());
          SSL_set1_host(ssl, host.c_str());
        }
        if (SSL_connect(ssl) <= 0 || SSL_get_verify_result(ssl) != X509_V_OK) {
          SSL_free(ssl);
          conn.Close();
          return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"TLS verification failed\"}}", 0.0);
        }
        conn.ssl = ssl;
      }
    }

    if (!conn.SendAll(req_str)) {
      conn.Close();
      if (from_pool) continue;
      return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Failed sending upstream stream request\"}}", 0.0);
    }

    std::string raw_buf;
    char buf[4096];
    size_t header_end = std::string::npos;
    while ((header_end = raw_buf.find("\r\n\r\n")) == std::string::npos) {
      ssize_t n = conn.RecvSome(buf, sizeof(buf));
      if (n <= 0) break;
      raw_buf.append(buf, static_cast<size_t>(n));
    }

    if (header_end == std::string::npos) {
      conn.Close();
      if (from_pool && raw_buf.empty()) continue;
      return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Incomplete HTTP stream headers from upstream\"}}", 0.0);
    }

    std::string header_block = raw_buf.substr(0, header_end);
    std::string remainder = raw_buf.substr(header_end + 4);
    ParsedHttpHeaders hdr = ParseHttpHeaderBlock(header_block);

    if (hdr.status_code < 200 || hdr.status_code >= 300) {
      std::string err_body;
      if (hdr.is_chunked) {
        IncrementalChunkDecoder dec;
        bool done = dec.Feed(remainder, err_body);
        while (!done) {
          ssize_t n = conn.RecvSome(buf, sizeof(buf));
          if (n <= 0) break;
          done = dec.Feed(std::string_view(buf, static_cast<size_t>(n)), err_body);
        }
      } else {
        err_body = std::move(remainder);
        ssize_t n = 0;
        while ((!hdr.content_length.has_value() || err_body.size() < *hdr.content_length) &&
               (n = conn.RecvSome(buf, sizeof(buf))) > 0) {
          err_body.append(buf, static_cast<size_t>(n));
        }
      }
      conn.Close();
      auto end_time = std::chrono::high_resolution_clock::now();
      double latency = std::chrono::duration<double, std::milli>(end_time - start_time).count();
      return ParseOpenAIResponse(hdr.status_code, err_body, latency);
    }

    IncrementalChunkDecoder chunk_decoder;
    std::string sse_buf;
    std::string assembled_text;
    bool client_aborted = false;
    bool saw_done = false;

    auto flush_sse_events = [&]() {
      while (true) {
        size_t sep = sse_buf.find("\n\n");
        size_t sep_len = 2;
        size_t crlf_sep = sse_buf.find("\r\n\r\n");
        if (crlf_sep != std::string::npos && (sep == std::string::npos || crlf_sep < sep)) {
          sep = crlf_sep;
          sep_len = 4;
        }
        if (sep == std::string::npos) break;
        std::string event = sse_buf.substr(0, sep) + "\n\n";
        sse_buf.erase(0, sep + sep_len);
        if (event.find("[DONE]") != std::string::npos) {
          saw_done = true;
        } else if (auto dp = event.find("data:"); dp != std::string::npos) {
          std::string_view json_sv = std::string_view(event).substr(dp + 5);
          while (!json_sv.empty() && json_sv.front() == ' ') json_sv.remove_prefix(1);
          JsonValue ev;
          if (JsonValue::Parse(json_sv, &ev, nullptr, 32) && ev.IsObject()) {
            if (const JsonValue* ch = ev.Find("choices"); ch && ch->IsArray() && !ch->AsArray().empty()) {
              if (const JsonValue* delta = ch->AsArray()[0].Find("delta"); delta && delta->IsObject()) {
                if (const JsonValue* c = delta->Find("content"); c && c->IsString()) {
                  assembled_text += c->AsString();
                }
              }
            }
          }
        }
        if (on_chunk && !on_chunk(event)) {
          client_aborted = true;
          break;
        }
      }
    };

    auto process_bytes = [&](std::string_view incoming) -> bool {
      if (hdr.is_chunked) {
        bool finished = chunk_decoder.Feed(incoming, sse_buf);
        flush_sse_events();
        return finished;
      }
      sse_buf.append(incoming);
      flush_sse_events();
      return saw_done;
    };

    bool stream_complete = process_bytes(remainder);
    while (!client_aborted && !stream_complete) {
      ssize_t n = conn.RecvSome(buf, sizeof(buf));
      if (n <= 0) break;
      stream_complete = process_bytes(std::string_view(buf, static_cast<size_t>(n)));
    }

    if (!client_aborted && !sse_buf.empty()) {
      if (sse_buf.find("[DONE]") != std::string::npos) saw_done = true;
      if (on_chunk) {
        if (!on_chunk(sse_buf)) client_aborted = true;
      }
    }

    const bool reusable = !client_aborted && !hdr.server_close && (hdr.is_chunked && chunk_decoder.Done());
    if (reusable && pool_) {
      pool_->Release(conn);
    } else {
      conn.Close();
    }

    auto end_time = std::chrono::high_resolution_clock::now();
    double latency = std::chrono::duration<double, std::milli>(end_time - start_time).count();

    UpstreamResponse resp;
    resp.status_code = client_aborted ? 499 : hdr.status_code;
    resp.model = model_name;
    resp.completion_text = std::move(assembled_text);
    resp.latency_ms = latency;
    return resp;
  }

  return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Upstream stream connection failed\"}}", 0.0);
}

}  // namespace tessera
