#include <gtest/gtest.h>
#include "tessera/backend/mock_upstream_client.hpp"
#include "tessera/backend/upstream_client.hpp"
#include "tessera/cache/cached_backend.hpp"
#include "tessera/cache/exact_cache.hpp"
#include "tessera/cache/onnx_embedding.hpp"
#include "tessera/cache/redis_client.hpp"
#include "tessera/cache/redis_pool.hpp"
#include "tessera/cache/semantic_cache.hpp"
#include "tessera/cache/two_tier_cache.hpp"
#include "tessera/cache/vector_store.hpp"
#include "tessera/common/json.hpp"
#include "tessera/ratelimit/rate_limiter.hpp"
#include "tessera/routing/model_router.hpp"
#include "tessera/routing/provider_registry.hpp"
#include "tessera/server/gateway_server.hpp"
#include "tessera/server/rpc_client.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace tessera;

namespace {

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CertPtr = std::unique_ptr<X509, decltype(&X509_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;

KeyPtr GenerateRsaKey() {
  EVP_PKEY* pkey = EVP_RSA_gen(2048);
  return KeyPtr(pkey, &EVP_PKEY_free);
}

bool AddExt(X509* cert, X509* issuer, int nid, const char* value) {
  X509V3_CTX ctx;
  X509V3_set_ctx_nodb(&ctx);
  X509V3_set_ctx(&ctx, issuer ? issuer : cert, cert, nullptr, nullptr, 0);
  X509_EXTENSION* ex = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
  if (!ex) return false;
  int ok = X509_add_ext(cert, ex, -1);
  X509_EXTENSION_free(ex);
  return ok == 1;
}

CertPtr MakeCert(
    EVP_PKEY* subject_key,
    EVP_PKEY* issuer_key,
    X509* issuer_cert,
    const char* cn,
    const char* san_ext,
    long not_before_offset_sec,
    long not_after_offset_sec,
    bool is_ca,
    long serial_num) {
  CertPtr cert(X509_new(), &X509_free);
  if (!cert) return CertPtr(nullptr, &X509_free);

  X509_set_version(cert.get(), 2);
  ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial_num);
  X509_gmtime_adj(X509_getm_notBefore(cert.get()), not_before_offset_sec);
  X509_gmtime_adj(X509_getm_notAfter(cert.get()), not_after_offset_sec);
  X509_set_pubkey(cert.get(), subject_key);

  X509_NAME* name = X509_get_subject_name(cert.get());
  X509_NAME_add_entry_by_txt(
      name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
  X509_set_issuer_name(cert.get(), issuer_cert ? X509_get_subject_name(issuer_cert) : name);

  if (is_ca) {
    AddExt(cert.get(), issuer_cert, NID_basic_constraints, "critical,CA:TRUE");
    AddExt(cert.get(), issuer_cert, NID_key_usage, "critical,keyCertSign,cRLSign");
  } else {
    AddExt(cert.get(), issuer_cert, NID_basic_constraints, "CA:FALSE");
    AddExt(cert.get(), issuer_cert, NID_key_usage, "critical,digitalSignature,keyEncipherment");
    if (san_ext && *san_ext != '\0') {
      AddExt(cert.get(), issuer_cert, NID_subject_alt_name, san_ext);
    }
  }

  X509_sign(cert.get(), issuer_key, EVP_sha256());
  return cert;
}

std::string WriteTempCaPem(X509* ca_cert) {
  char tmpl[] = "/tmp/tessera_test_ca_XXXXXX.pem";
  int fd = ::mkstemps(tmpl, 4);
  if (fd < 0) return "";
  FILE* fp = ::fdopen(fd, "wb");
  if (!fp) {
    ::close(fd);
    return "";
  }
  PEM_write_X509(fp, ca_cert);
  ::fclose(fp);
  return std::string(tmpl);
}

class LoopbackTlsServer {
 public:
  LoopbackTlsServer(X509* cert, EVP_PKEY* key, bool use_tls = true)
      : use_tls_(use_tls) {
    if (use_tls_) {
      ctx_ = SSL_CTX_new(TLS_server_method());
      SSL_CTX_use_certificate(ctx_, cert);
      SSL_CTX_use_PrivateKey(ctx_, key);
    }
    ::pipe(wakeup_);
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    ::listen(listen_fd_, 8);
    socklen_t len = sizeof(addr);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);

    thread_ = std::thread([this]() { Run(); });
  }

  ~LoopbackTlsServer() {
    stop_.store(true);
    if (wakeup_[1] >= 0) {
      char b = 1;
      (void)::write(wakeup_[1], &b, 1);
    }
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    if (wakeup_[0] >= 0) ::close(wakeup_[0]);
    if (wakeup_[1] >= 0) ::close(wakeup_[1]);
    if (ctx_) SSL_CTX_free(ctx_);
  }

  [[nodiscard]] uint16_t Port() const noexcept { return port_; }
  [[nodiscard]] int HttpRequestsHandled() const noexcept { return handled_.load(); }

 private:
  void Run() {
    while (!stop_.load()) {
      pollfd fds[2]{};
      fds[0].fd = listen_fd_;
      fds[0].events = POLLIN;
      fds[1].fd = wakeup_[0];
      fds[1].events = POLLIN;
      int rc = ::poll(fds, 2, 100);
      if (rc <= 0) continue;
      if (fds[1].revents & POLLIN) break;
      if (!(fds[0].revents & POLLIN)) continue;

      int cfd = ::accept(listen_fd_, nullptr, nullptr);
      if (cfd < 0) continue;

      const std::string body =
          R"({"id":"tls-ok","model":"m1","choices":[{"message":{"role":"assistant","content":"TLS verified OK"}}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}})";
      const std::string http_resp =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;

      if (use_tls_) {
        SSL* ssl = SSL_new(ctx_);
        SSL_set_fd(ssl, cfd);
        if (SSL_accept(ssl) > 0) {
          char req_buf[2048];
          int r = SSL_read(ssl, req_buf, sizeof(req_buf));
          if (r > 0) {
            handled_.fetch_add(1);
            SSL_write(ssl, http_resp.data(), static_cast<int>(http_resp.size()));
          }
          SSL_shutdown(ssl);
        }
        SSL_free(ssl);
      } else {
        char req_buf[2048];
        ssize_t r = ::recv(cfd, req_buf, sizeof(req_buf), 0);
        if (r > 0) {
          handled_.fetch_add(1);
          ::send(cfd, http_resp.data(), http_resp.size(), MSG_NOSIGNAL);
        }
      }
      ::close(cfd);
    }
  }

  bool use_tls_{true};
  SSL_CTX* ctx_{nullptr};
  int listen_fd_{-1};
  int wakeup_[2]{-1, -1};
  uint16_t port_{0};
  std::atomic<bool> stop_{false};
  std::atomic<int> handled_{0};
  std::thread thread_;
};

}  // namespace

TEST(SecurityHardeningTest, EnforcesTlsPeerAndHostnameVerificationAndFailsClosed) {
  auto ca_key = GenerateRsaKey();
  ASSERT_NE(ca_key, nullptr);
  auto ca_cert = MakeCert(ca_key.get(), ca_key.get(), nullptr, "Tessera Test Root CA", "", -60, 86400, true, 1);
  ASSERT_NE(ca_cert, nullptr);

  std::string ca_path = WriteTempCaPem(ca_cert.get());
  ASSERT_FALSE(ca_path.empty());

  auto leaf_key = GenerateRsaKey();
  ASSERT_NE(leaf_key, nullptr);

  // 1. Valid CA-signed cert matching DNS:localhost and IP:127.0.0.1
  auto valid_cert = MakeCert(
      leaf_key.get(),
      ca_key.get(),
      ca_cert.get(),
      "localhost",
      "DNS:localhost,IP:127.0.0.1",
      -60,
      86400,
      false,
      2);
  LoopbackTlsServer valid_srv(valid_cert.get(), leaf_key.get(), true);

  UpstreamProviderConfig valid_cfg;
  valid_cfg.name = "tls-valid";
  valid_cfg.endpoint = "https://127.0.0.1:" + std::to_string(valid_srv.Port()) + "/v1/chat/completions";
  valid_cfg.api_key = "secret-upstream-key";
  valid_cfg.tls_ca_file = ca_path;
  HttpUpstreamClient valid_client(valid_cfg);
  ASSERT_TRUE(valid_client.IsTlsConfigValid());

  UpstreamRequest req;
  req.model = "m1";
  req.messages.push_back(ChatMessage{.role = "user", .content = "ping"});
  UpstreamResponse r_ip = valid_client.Execute(req);
  EXPECT_EQ(r_ip.status_code, 200);
  EXPECT_EQ(r_ip.completion_text, "TLS verified OK");

  // Also test DNS hostname match via localhost
  valid_cfg.endpoint = "https://localhost:" + std::to_string(valid_srv.Port()) + "/v1/chat/completions";
  HttpUpstreamClient dns_client(valid_cfg);
  UpstreamResponse r_dns = dns_client.Execute(req);
  EXPECT_EQ(r_dns.status_code, 200);
  EXPECT_EQ(valid_srv.HttpRequestsHandled(), 2);

  // 2. Untrusted self-signed cert fails closed before any HTTP request is transmitted
  auto rogue_key = GenerateRsaKey();
  auto self_signed = MakeCert(
      rogue_key.get(),
      rogue_key.get(),
      nullptr,
      "127.0.0.1",
      "DNS:localhost,IP:127.0.0.1",
      -60,
      86400,
      false,
      3);
  LoopbackTlsServer self_srv(self_signed.get(), rogue_key.get(), true);
  UpstreamProviderConfig self_cfg = valid_cfg;
  self_cfg.endpoint = "https://127.0.0.1:" + std::to_string(self_srv.Port()) + "/v1/chat/completions";
  HttpUpstreamClient self_client(self_cfg);
  UpstreamResponse r_self = self_client.Execute(req);
  EXPECT_EQ(r_self.status_code, 502);
  EXPECT_EQ(self_srv.HttpRequestsHandled(), 0);

  // 3. Expired CA-signed cert fails closed
  auto expired_cert = MakeCert(
      leaf_key.get(),
      ca_key.get(),
      ca_cert.get(),
      "127.0.0.1",
      "DNS:localhost,IP:127.0.0.1",
      -7200,
      -3600,
      false,
      4);
  LoopbackTlsServer exp_srv(expired_cert.get(), leaf_key.get(), true);
  UpstreamProviderConfig exp_cfg = valid_cfg;
  exp_cfg.endpoint = "https://127.0.0.1:" + std::to_string(exp_srv.Port()) + "/v1/chat/completions";
  HttpUpstreamClient exp_client(exp_cfg);
  EXPECT_EQ(exp_client.Execute(req).status_code, 502);
  EXPECT_EQ(exp_srv.HttpRequestsHandled(), 0);

  // 4. CA-signed cert for wrong hostname fails closed
  auto wrong_host_cert = MakeCert(
      leaf_key.get(),
      ca_key.get(),
      ca_cert.get(),
      "wrong.example.com",
      "DNS:wrong.example.com",
      -60,
      86400,
      false,
      5);
  LoopbackTlsServer wrong_srv(wrong_host_cert.get(), leaf_key.get(), true);
  UpstreamProviderConfig wrong_cfg = valid_cfg;
  wrong_cfg.endpoint = "https://127.0.0.1:" + std::to_string(wrong_srv.Port()) + "/v1/chat/completions";
  HttpUpstreamClient wrong_client(wrong_cfg);
  EXPECT_EQ(wrong_client.Execute(req).status_code, 502);
  EXPECT_EQ(wrong_srv.HttpRequestsHandled(), 0);

  // 5. Missing/unreadable custom CA file fails fast at init
  std::string ca_err;
  EXPECT_FALSE(HttpUpstreamClient::ValidateTlsCaFile("/tmp/nonexistent_tessera_ca_999.pem", &ca_err));
  EXPECT_FALSE(ca_err.empty());

  // 6. Plaintext http:// local endpoint continues operating normally
  LoopbackTlsServer plain_srv(nullptr, nullptr, false);
  UpstreamProviderConfig plain_cfg;
  plain_cfg.name = "local-plain";
  plain_cfg.endpoint = "http://127.0.0.1:" + std::to_string(plain_srv.Port()) + "/v1/chat/completions";
  HttpUpstreamClient plain_client(plain_cfg);
  EXPECT_EQ(plain_client.Execute(req).status_code, 200);
  EXPECT_EQ(plain_srv.HttpRequestsHandled(), 1);

  std::remove(ca_path.c_str());
}

namespace {

struct SecurityGatewayFixture {
  std::shared_ptr<MockRedisClient> mock_redis;
  std::shared_ptr<RedisConnectionPool> pool;
  std::shared_ptr<DistributedRateLimiter> limiter;
  std::shared_ptr<MockUpstreamClient> upstream;
  std::shared_ptr<ModelRouter> router;
  std::shared_ptr<CachedCompletionBackend> pipeline;

  SecurityGatewayFixture() {
    mock_redis = std::make_shared<MockRedisClient>();
    RedisPoolConfig pcfg;
    pcfg.min_connections = 2;
    pcfg.max_connections = 8;
    pool = std::make_shared<RedisConnectionPool>(pcfg, mock_redis);

    auto exact = std::make_shared<ExactCacheService>(pool, 3600);
    auto emb = std::make_shared<MockEmbeddingEngine>();
    auto vec = std::make_shared<MockVectorIndex>();
    auto sem = std::make_shared<SemanticCacheService>(emb, vec, 0.95f, 3600);
    auto cache = std::make_shared<TwoTierCacheService>(exact, sem);

    limiter = std::make_shared<DistributedRateLimiter>(pool);
    ProviderRegistry reg;
    reg.SetRateLimiter(limiter);
    reg.SetClientFactory([](const ProviderConfig& cfg) {
      auto c = std::make_shared<MockUpstreamClient>(cfg.name, cfg.default_model, cfg.endpoint);
      c->SetDefaultResponseText("Secured gateway reply");
      return c;
    });

    ProviderConfig p;
    p.name = "ollama";
    p.endpoint = "http://localhost:11434/v1/chat/completions";
    p.default_model = "llama3.2";
    p.supported_models = {"llama3.2"};
    reg.RegisterProvider(p);
    upstream = std::dynamic_pointer_cast<MockUpstreamClient>(reg.GetProviderClient("ollama"));
    router = ModelRouter::CreateFromRegistry(reg, limiter);
    pipeline = std::make_shared<CachedCompletionBackend>(router, cache);
  }
};

}  // namespace

TEST(SecurityHardeningTest, EnforcesBearerAuthCorsPreflightAndIsolatedPerClientQuotas) {
  SecurityGatewayFixture fx;

  ServerConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = 0;
  cfg.http_port = 0;
  cfg.metrics_port = 0;
  cfg.worker_threads = 4;
  cfg.api_keys_raw = "alpha-token:2,beta-token:10";
  cfg.cors_allow_origin = "https://app.example.com";

  GatewayServer server(cfg, fx.pipeline);
  server.SetClientRateLimiter(fx.limiter);
  server.SetModelListProvider([&]() {
    return std::vector<ModelInfo>{ModelInfo{.id = "llama3.2", .owned_by = "tessera", .created = 1}};
  });
  ASSERT_TRUE(server.Start());

  const uint16_t rpc_port = server.BoundPort();
  const uint16_t http_port = server.BoundHttpPort();
  const uint16_t metrics_port = server.BoundMetricsPort();

  // 1. Operational probes (/health, /metrics, RPC Check) succeed without API key
  HttpClientResponse hresp;
  ASSERT_TRUE(HttpRequestSync("127.0.0.1", http_port, "GET", "/health", "", {}, &hresp).ok());
  EXPECT_EQ(hresp.status_code, 200);

  HttpClientResponse mresp;
  ASSERT_TRUE(HttpRequestSync("127.0.0.1", metrics_port, "GET", "/metrics", "", {}, &mresp).ok());
  EXPECT_EQ(mresp.status_code, 200);

  RpcClient unauth_rpc("127.0.0.1", rpc_port, 2000);
  HealthStatus hs = HealthStatus::UNKNOWN;
  ASSERT_TRUE(unauth_rpc.CheckHealth(&hs).ok());
  EXPECT_EQ(hs, HealthStatus::SERVING);

  // 2. CORS OPTIONS preflight succeeds 204 without auth
  HttpClientResponse opt_resp;
  ASSERT_TRUE(HttpRequestSync("127.0.0.1", http_port, "OPTIONS", "/v1/chat/completions", "", {}, &opt_resp).ok());
  EXPECT_EQ(opt_resp.status_code, 204);
  EXPECT_EQ(opt_resp.Header("access-control-allow-origin"), "https://app.example.com");
  EXPECT_EQ(opt_resp.Header("vary"), "Origin");
  EXPECT_NE(opt_resp.Header("access-control-allow-headers").find("Authorization"), std::string::npos);

  // 3. Unauthorized HTTP & RPC calls rejected 401 / UNAUTHENTICATED before reaching upstream
  HttpClientResponse no_key_models;
  ASSERT_TRUE(HttpRequestSync("127.0.0.1", http_port, "GET", "/v1/models", "", {}, &no_key_models).ok());
  EXPECT_EQ(no_key_models.status_code, 401);
  EXPECT_NE(no_key_models.Header("www-authenticate").find("Bearer"), std::string::npos);
  EXPECT_EQ(no_key_models.Header("access-control-allow-origin"), "https://app.example.com");

  const std::string body = R"({"model":"llama3.2","messages":[{"role":"user","content":"Hello auth"}]})";
  HttpClientResponse bad_key_chat;
  ASSERT_TRUE(HttpRequestSync(
      "127.0.0.1",
      http_port,
      "POST",
      "/v1/chat/completions",
      body,
      {{"Content-Type", "application/json"}, {"Authorization", "Bearer alpha-toke"}},
      &bad_key_chat)
      .ok());
  EXPECT_EQ(bad_key_chat.status_code, 401);
  EXPECT_EQ(fx.upstream->CallCount(), 0u);

  ChatCompletionRequest rpc_req;
  rpc_req.model = "llama3.2";
  rpc_req.messages.push_back(ChatMessage{.role = "user", .content = "Hello rpc auth"});
  ChatCompletionResponse rpc_resp;
  EXPECT_EQ(unauth_rpc.Complete(rpc_req, &rpc_resp).code, StatusCode::UNAUTHENTICATED);

  // 4. Valid alpha-token succeeds up to quota=2 (HTTP + RPC), then gets 429 / RESOURCE_EXHAUSTED
  HttpClientResponse alpha_ok1;
  ASSERT_TRUE(HttpRequestSync(
      "127.0.0.1",
      http_port,
      "POST",
      "/v1/chat/completions",
      body,
      {{"Content-Type", "application/json"}, {"Authorization", "bearer alpha-token"}},
      &alpha_ok1)
      .ok());
  EXPECT_EQ(alpha_ok1.status_code, 200);
  EXPECT_EQ(alpha_ok1.Header("access-control-allow-origin"), "https://app.example.com");

  RpcClient alpha_rpc("127.0.0.1", rpc_port, 2000, "alpha-token");
  ASSERT_TRUE(alpha_rpc.Complete(rpc_req, &rpc_resp).ok());

  HttpClientResponse alpha_limited;
  ASSERT_TRUE(HttpRequestSync(
      "127.0.0.1",
      http_port,
      "POST",
      "/v1/chat/completions",
      body,
      {{"Content-Type", "application/json"}, {"Authorization", "Bearer alpha-token"}},
      &alpha_limited)
      .ok());
  EXPECT_EQ(alpha_limited.status_code, 429);
  EXPECT_FALSE(alpha_limited.Header("retry-after").empty());
  EXPECT_EQ(alpha_limited.Header("access-control-allow-origin"), "https://app.example.com");
  EXPECT_EQ(alpha_rpc.Complete(rpc_req, &rpc_resp).code, StatusCode::RESOURCE_EXHAUSTED);

  // 5. Distinct beta-token continues succeeding cleanly
  HttpClientResponse beta_ok;
  ASSERT_TRUE(HttpRequestSync(
      "127.0.0.1",
      http_port,
      "POST",
      "/v1/chat/completions",
      body,
      {{"Content-Type", "application/json"}, {"Authorization", "Bearer beta-token"}},
      &beta_ok)
      .ok());
  EXPECT_EQ(beta_ok.status_code, 200);

  server.Stop();
}

TEST(SecurityHardeningTest, SupportsCorsDisabledOpenIngressAndRejectsInvalidApiKeysConfig) {
  SecurityGatewayFixture fx;

  ServerConfig bad_cfg;
  bad_cfg.host = "127.0.0.1";
  bad_cfg.port = 0;
  bad_cfg.http_port = 0;
  bad_cfg.metrics_port = 0;
  bad_cfg.api_keys_raw = "broken:0";
  GatewayServer bad_srv(bad_cfg, fx.pipeline);
  EXPECT_FALSE(bad_srv.Start());
  EXPECT_FALSE(bad_srv.IsRunning());

  ServerConfig open_cfg;
  open_cfg.host = "127.0.0.1";
  open_cfg.port = 0;
  open_cfg.http_port = 0;
  open_cfg.metrics_port = 0;
  open_cfg.api_keys_raw = "";
  open_cfg.cors_allow_origin = "none";
  GatewayServer open_srv(open_cfg, fx.pipeline);
  ASSERT_TRUE(open_srv.Start());

  const uint16_t http_port = open_srv.BoundHttpPort();

  HttpClientResponse opt_disabled;
  ASSERT_TRUE(HttpRequestSync("127.0.0.1", http_port, "OPTIONS", "/v1/chat/completions", "", {}, &opt_disabled).ok());
  EXPECT_EQ(opt_disabled.status_code, 405);
  EXPECT_TRUE(opt_disabled.Header("access-control-allow-origin").empty());

  HttpClientResponse open_chat;
  ASSERT_TRUE(HttpRequestSync(
      "127.0.0.1",
      http_port,
      "POST",
      "/v1/chat/completions",
      R"({"model":"llama3.2","messages":[{"role":"user","content":"Open ingress"}]})",
      {{"Content-Type", "application/json"}},
      &open_chat)
      .ok());
  EXPECT_EQ(open_chat.status_code, 200);
  EXPECT_TRUE(open_chat.Header("access-control-allow-origin").empty());

  open_srv.Stop();
}

TEST(SecurityHardeningTest, ConcurrentMultiKeyAuthAndQuotaIsolationUnderLoad) {
  SecurityGatewayFixture fx;

  ServerConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = 0;
  cfg.http_port = 0;
  cfg.metrics_port = 0;
  cfg.worker_threads = 4;
  cfg.api_keys_raw = "noisy-tenant:5,healthy-tenant:50";

  GatewayServer server(cfg, fx.pipeline);
  server.SetClientRateLimiter(fx.limiter);
  ASSERT_TRUE(server.Start());

  const uint16_t http_port = server.BoundHttpPort();
  const std::string body = R"({"model":"llama3.2","messages":[{"role":"user","content":"Concurrent quota"}]})";

  std::atomic<int> noisy_200{0};
  std::atomic<int> noisy_429{0};
  std::atomic<int> healthy_200{0};
  std::atomic<int> invalid_401{0};

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 4; ++i) {
        HttpClientResponse r;
        if (HttpRequestSync(
                "127.0.0.1",
                http_port,
                "POST",
                "/v1/chat/completions",
                body,
                {{"Content-Type", "application/json"}, {"Authorization", "Bearer noisy-tenant"}},
                &r)
                .ok()) {
          if (r.status_code == 200) noisy_200.fetch_add(1);
          else if (r.status_code == 429) noisy_429.fetch_add(1);
        }
      }
    });
  }
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 4; ++i) {
        HttpClientResponse r;
        if (HttpRequestSync(
                "127.0.0.1",
                http_port,
                "POST",
                "/v1/chat/completions",
                body,
                {{"Content-Type", "application/json"}, {"Authorization", "Bearer healthy-tenant"}},
                &r)
                .ok()) {
          if (r.status_code == 200) healthy_200.fetch_add(1);
        }
      }
    });
  }
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 3; ++i) {
        HttpClientResponse r;
        if (HttpRequestSync(
                "127.0.0.1",
                http_port,
                "POST",
                "/v1/chat/completions",
                body,
                {{"Content-Type", "application/json"}, {"Authorization", "Bearer bad-key"}},
                &r)
                .ok()) {
          if (r.status_code == 401) invalid_401.fetch_add(1);
        }
      }
    });
  }

  for (auto& th : threads) th.join();
  server.Stop();

  EXPECT_EQ(noisy_200.load(), 5);
  EXPECT_EQ(noisy_429.load(), 11);
  EXPECT_EQ(healthy_200.load(), 16);
  EXPECT_EQ(invalid_401.load(), 6);
}
