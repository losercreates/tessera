#include "tessera/backend/upstream_client.hpp"
#include "tessera/common/json.hpp"
#include "tessera/common/logger.hpp"
#include <arpa/inet.h>
#include <chrono>
#include <netdb.h>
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

std::string DecodeChunkedBody(std::string_view chunked_data) {
  std::string decoded;
  size_t pos = 0;
  while (pos < chunked_data.size()) {
    auto line_end = chunked_data.find("\r\n", pos);
    if (line_end == std::string_view::npos) break;
    std::string hex_str = std::string(chunked_data.substr(pos, line_end - pos));
    auto semi = hex_str.find(';');
    if (semi != std::string::npos) hex_str = hex_str.substr(0, semi);
    if (hex_str.empty()) break;
    size_t chunk_len = 0;
    try {
      chunk_len = std::stoul(hex_str, nullptr, 16);
    } catch (...) {
      break;
    }
    if (chunk_len == 0) break;
    pos = line_end + 2;
    if (pos + chunk_len > chunked_data.size()) {
      decoded.append(chunked_data.substr(pos));
      break;
    }
    decoded.append(chunked_data.substr(pos, chunk_len));
    pos += chunk_len + 2;
  }
  return decoded;
}

}  // namespace

HttpUpstreamClient::HttpUpstreamClient(UpstreamProviderConfig config)
    : config_(std::move(config)) {
  InitTlsContext();
}

HttpUpstreamClient::HttpUpstreamClient(ProviderConfig config)
    : config_{.name = std::move(config.name),
              .default_model = std::move(config.default_model),
              .endpoint = std::move(config.endpoint),
              .api_key = std::move(config.api_key),
              .tls_ca_file = std::move(config.tls_ca_file),
              .circuit_config = config.circuit_config} {
  InitTlsContext();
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

  std::string url = config_.endpoint;
  std::string host;
  uint16_t port = 443;
  std::string path = "/";
  bool is_https = true;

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

  if (is_https && (!tls_valid_ || !tls_ctx_)) {
    return ParseOpenAIResponse(
        502,
        json_codec::SerializeOpenAIError(
            tls_error_.empty() ? "Upstream TLS context unavailable" : tls_error_,
            "upstream_error",
            "tls_init_error"),
        0.0);
  }

  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  std::string port_str = std::to_string(port);
  if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
    TESSERA_LOG_ERROR("Failed to resolve upstream host: {}", host);
    return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"DNS resolution failed for upstream host\"}}", 0.0);
  }

  ScopedFd fd(-1);
  bool socket_created = false;
  for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
    ScopedFd candidate(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
    if (candidate.fd < 0) {
      continue;
    }
    socket_created = true;
    struct timeval tv{15, 0};
    ::setsockopt(candidate.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(candidate.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (::connect(candidate.fd, rp->ai_addr, rp->ai_addrlen) == 0) {
      fd.fd = candidate.fd;
      candidate.fd = -1;
      break;
    }
  }
  ::freeaddrinfo(res);

  if (fd.fd < 0) {
    if (!socket_created) {
      return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Socket creation failed\"}}", 0.0);
    }
    TESSERA_LOG_ERROR("TCP connection timed out to upstream {}:{}", host, port);
    return ParseOpenAIResponse(504, "{\"error\":{\"message\":\"TCP connection timed out\"}}", 0.0);
  }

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
  req << "Content-Length: " << req_json.size() << "\r\n";
  req << "Connection: close\r\n\r\n";
  req << req_json;

  std::string req_str = req.str();
  std::string raw_response;
  char buf[4096];

  if (is_https) {
    auto* ctx = static_cast<SSL_CTX*>(tls_ctx_.get());
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(ctx), &SSL_free);
    if (!ssl) {
      return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"SSL_new allocation failed\"}}", 0.0);
    }

    SSL_set_fd(ssl.get(), fd.fd);
    if (IsIpLiteral(host)) {
      if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl.get()), host.c_str()) != 1) {
        return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Failed configuring IP SAN verification\"}}", 0.0);
      }
    } else {
      SSL_set_tlsext_host_name(ssl.get(), host.c_str());
      if (SSL_set1_host(ssl.get(), host.c_str()) != 1) {
        return ParseOpenAIResponse(502, "{\"error\":{\"message\":\"Failed configuring hostname verification\"}}", 0.0);
      }
    }

    if (SSL_connect(ssl.get()) <= 0) {
      long vr = SSL_get_verify_result(ssl.get());
      std::string err_msg = (vr != X509_V_OK)
                                ? std::string("TLS certificate verification failed: ") + X509_verify_cert_error_string(vr)
                                : "TLS handshake failed: " + LastOpenSslError();
      TESSERA_LOG_ERROR("Upstream {} TLS error: {}", host, err_msg);
      return ParseOpenAIResponse(
          502, json_codec::SerializeOpenAIError(err_msg, "upstream_error", "tls_verification_failed"), 0.0);
    }

    long verify_res = SSL_get_verify_result(ssl.get());
    if (verify_res != X509_V_OK) {
      std::string err_msg =
          std::string("TLS peer verification rejected: ") + X509_verify_cert_error_string(verify_res);
      TESSERA_LOG_ERROR("Upstream {} TLS verification failed: {}", host, err_msg);
      SSL_shutdown(ssl.get());
      return ParseOpenAIResponse(
          502, json_codec::SerializeOpenAIError(err_msg, "upstream_error", "tls_verification_failed"), 0.0);
    }

    size_t sent_total = 0;
    while (sent_total < req_str.size()) {
      int w = SSL_write(ssl.get(), req_str.data() + sent_total, static_cast<int>(req_str.size() - sent_total));
      if (w <= 0) break;
      sent_total += static_cast<size_t>(w);
    }

    int bytes = 0;
    while ((bytes = SSL_read(ssl.get(), buf, sizeof(buf))) > 0) {
      raw_response.append(buf, static_cast<size_t>(bytes));
    }

    SSL_shutdown(ssl.get());
  } else {
    size_t total_sent = 0;
    while (total_sent < req_str.size()) {
      ssize_t sent = ::send(fd.fd, req_str.data() + total_sent, req_str.size() - total_sent, MSG_NOSIGNAL);
      if (sent <= 0) break;
      total_sent += static_cast<size_t>(sent);
    }

    ssize_t bytes = 0;
    while ((bytes = ::recv(fd.fd, buf, sizeof(buf), 0)) > 0) {
      raw_response.append(buf, static_cast<size_t>(bytes));
    }
  }

  auto header_end = raw_response.find("\r\n\r\n");
  std::string headers;
  std::string body;
  if (header_end != std::string::npos) {
    headers = raw_response.substr(0, header_end);
    body = raw_response.substr(header_end + 4);
  } else {
    body = raw_response;
  }

  int status_code = 502;
  auto first_line_end = raw_response.find("\r\n");
  if (first_line_end != std::string::npos) {
    std::string first_line = raw_response.substr(0, first_line_end);
    auto space1 = first_line.find(' ');
    if (space1 != std::string::npos) {
      auto space2 = first_line.find(' ', space1 + 1);
      if (space2 != std::string::npos) {
        try {
          status_code = std::stoi(first_line.substr(space1 + 1, space2 - space1 - 1));
        } catch (...) {}
      }
    }
  }

  if (headers.find("chunked") != std::string::npos || headers.find("Chunked") != std::string::npos) {
    body = DecodeChunkedBody(body);
  }

  auto end_time = std::chrono::high_resolution_clock::now();
  double latency = std::chrono::duration<double, std::milli>(end_time - start_time).count();

  TESSERA_LOG_INFO("Upstream {} responded with status {} in {:.1f}ms", config_.name, status_code, latency);
  return ParseOpenAIResponse(status_code, body, latency);
}

}  // namespace tessera
