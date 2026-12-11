#include <gtest/gtest.h>
#include "tessera/backend/mock_backend.hpp"
#include "tessera/backend/upstream_client.hpp"
#include "tessera/cache/cached_backend.hpp"
#include "tessera/cache/exact_cache.hpp"
#include "tessera/cache/onnx_embedding.hpp"
#include "tessera/cache/redis_client.hpp"
#include "tessera/cache/redis_pool.hpp"
#include "tessera/cache/semantic_cache.hpp"
#include "tessera/cache/two_tier_cache.hpp"
#include "tessera/cache/vector_store.hpp"
#include "tessera/common/correlation.hpp"
#include "tessera/routing/cascade_router.hpp"
#include "tessera/routing/model_router.hpp"
#include "tessera/server/gateway_server.hpp"
#include "tessera/server/rpc_client.hpp"
#include "tessera/telemetry/telemetry_registry.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace tessera;

namespace {

class LoopbackHttpUpstream {
 public:
  using Handler = std::function<void(int client_fd, const std::string& raw_req, int conn_idx)>;

  explicit LoopbackHttpUpstream(Handler handler) : handler_(std::move(handler)) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    ::listen(listen_fd_, 16);

    socklen_t len = sizeof(addr);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);

    running_ = true;
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~LoopbackHttpUpstream() { Stop(); }

  void Stop() {
    if (running_.exchange(false)) {
      if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
      }
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& t : workers_) {
      if (t.joinable()) t.join();
    }
    workers_.clear();
  }

  [[nodiscard]] uint16_t port() const noexcept { return port_; }
  [[nodiscard]] int connections_accepted() const noexcept { return conn_count_.load(); }
  [[nodiscard]] int requests_handled() const noexcept { return req_count_.load(); }

 private:
  void AcceptLoop() {
    while (running_) {
      int cfd = ::accept(listen_fd_, nullptr, nullptr);
      if (cfd < 0) break;
      int idx = conn_count_.fetch_add(1) + 1;
      std::lock_guard<std::mutex> lock(mu_);
      workers_.emplace_back([this, cfd, idx]() {
        std::string buf;
        char tmp[4096];
        while (running_) {
          size_t hdr_end = std::string::npos;
          while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
            ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
              ::close(cfd);
              return;
            }
            buf.append(tmp, static_cast<size_t>(n));
          }
          std::string hdrs = buf.substr(0, hdr_end);
          size_t cl = 0;
          auto cl_pos = hdrs.find("Content-Length:");
          if (cl_pos != std::string::npos) {
            cl = static_cast<size_t>(std::stoul(hdrs.substr(cl_pos + 15)));
          }
          while (buf.size() < hdr_end + 4 + cl) {
            ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
              ::close(cfd);
              return;
            }
            buf.append(tmp, static_cast<size_t>(n));
          }
          std::string full_req = buf.substr(0, hdr_end + 4 + cl);
          buf.erase(0, hdr_end + 4 + cl);
          req_count_.fetch_add(1);
          handler_(cfd, full_req, idx);
        }
        ::close(cfd);
      });
    }
  }

  Handler handler_;
  int listen_fd_{-1};
  uint16_t port_{0};
  std::atomic<bool> running_{false};
  std::atomic<int> conn_count_{0};
  std::atomic<int> req_count_{0};
  std::thread accept_thread_;
  std::mutex mu_;
  std::vector<std::thread> workers_;
};

bool SendStr(int fd, std::string_view s) {
  size_t off = 0;
  while (off < s.size()) {
    ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

}  // namespace

TEST(StreamingPoolObservabilityTest, KeepAliveReuseAndStaleSocketRetry) {
  std::atomic<bool> close_first_after_reply{false};
  std::string captured_traceparent;
  std::mutex tp_mu;

  LoopbackHttpUpstream server([&](int cfd, const std::string& raw_req, int conn_idx) {
    auto tp_pos = raw_req.find("traceparent:");
    if (tp_pos != std::string::npos) {
      auto eol = raw_req.find("\r\n", tp_pos);
      std::lock_guard<std::mutex> lock(tp_mu);
      captured_traceparent = raw_req.substr(tp_pos + 12, eol - (tp_pos + 12));
    }

    const std::string body =
        R"({"id":"cmpl-1","model":"llama-3.2","choices":[{"message":{"role":"assistant","content":"ok"}}],"usage":{"prompt_tokens":5,"completion_tokens":2,"total_tokens":7}})";
    std::string resp =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\nConnection: keep-alive\r\n\r\n" + body;
    SendStr(cfd, resp);

    if (close_first_after_reply.load() && conn_idx == 1) {
      // Simulate server closing an idle keep-alive socket before next request
      ::shutdown(cfd, SHUT_RDWR);
      ::close(cfd);
    }
  });

  UpstreamProviderConfig cfg;
  cfg.name = "loopback-pool";
  cfg.endpoint = "http://127.0.0.1:" + std::to_string(server.port()) + "/v1/chat/completions";
  cfg.default_model = "llama-3.2";

  HttpUpstreamClient client(cfg);
  UpstreamRequest req;
  req.model = "llama-3.2";
  req.messages.push_back(ChatMessage{.role = "user", .content = "hi"});
  req.traceparent = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";

  // 1. Sequential calls reuse the same TCP connection
  for (int i = 0; i < 4; ++i) {
    UpstreamResponse r = client.Execute(req);
    ASSERT_TRUE(r.IsSuccess());
    EXPECT_EQ(r.completion_text, "ok");
  }
  EXPECT_EQ(server.requests_handled(), 4);
  EXPECT_EQ(server.connections_accepted(), 1);
  EXPECT_GE(client.PoolReuseCount(), 3u);
  EXPECT_EQ(client.IdleConnectionCount(), 1u);
  {
    std::lock_guard<std::mutex> lock(tp_mu);
    EXPECT_NE(captured_traceparent.find("4bf92f3577b34da6a3ce929d0e0e4736"), std::string::npos);
  }

  // 2. Stale pooled socket closed remotely -> transparent single retry succeeds
  close_first_after_reply.store(true);
  // Force a fresh conn1 by clearing idle via short TTL
  client.SetPoolConfig(8, std::chrono::seconds(0));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  client.SetPoolConfig(8, std::chrono::seconds(30));

  UpstreamResponse r_setup = client.Execute(req);
  ASSERT_TRUE(r_setup.IsSuccess());
  // Allow server thread to close conn after sending
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  close_first_after_reply.store(false);
  UpstreamResponse r_retry = client.Execute(req);
  ASSERT_TRUE(r_retry.IsSuccess());
  EXPECT_EQ(r_retry.completion_text, "ok");
}

TEST(StreamingPoolObservabilityTest, IncrementalUpstreamSseStreamingDeliversFirstChunkBeforeCompletion) {
  std::atomic<long long> first_chunk_sent_ms{0};
  std::atomic<long long> second_chunk_sent_ms{0};

  LoopbackHttpUpstream server([&](int cfd, const std::string&, int) {
    std::string hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n";
    SendStr(cfd, hdr);

    auto emit_chunk = [&](std::string_view sse) {
      std::ostringstream oss;
      oss << std::hex << sse.size() << "\r\n" << sse << "\r\n";
      SendStr(cfd, oss.str());
    };

    first_chunk_sent_ms.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    emit_chunk("data: {\"id\":\"1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello\"}}]}\n\n");

    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    second_chunk_sent_ms.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    emit_chunk("data: {\"id\":\"1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\" world\"}}]}\n\n");
    emit_chunk("data: [DONE]\n\n");
    SendStr(cfd, "0\r\n\r\n");
  });

  UpstreamProviderConfig cfg;
  cfg.name = "loopback-stream";
  cfg.endpoint = "http://127.0.0.1:" + std::to_string(server.port()) + "/v1/chat/completions";
  cfg.default_model = "llama-3.2";

  HttpUpstreamClient client(cfg);
  UpstreamRequest req;
  req.model = "llama-3.2";
  req.stream = true;
  req.messages.push_back(ChatMessage{.role = "user", .content = "stream"});

  std::vector<long long> chunk_arrival_ms;
  std::vector<std::string> chunks;
  UpstreamResponse resp = client.ExecuteStream(req, [&](std::string_view sse) -> bool {
    chunk_arrival_ms.push_back(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    chunks.emplace_back(sse);
    return true;
  });

  ASSERT_TRUE(resp.IsSuccess());
  ASSERT_GE(chunks.size(), 3u);
  EXPECT_EQ(resp.completion_text, "Hello world");
  // First chunk MUST arrive before the server even sends the second delayed chunk
  EXPECT_LT(chunk_arrival_ms[0], second_chunk_sent_ms.load());
}

TEST(StreamingPoolObservabilityTest, LiveRedisStackModelFilteredKnnAndCleanup) {
  const char* live_host = std::getenv("TESSERA_LIVE_REDIS_HOST");
  if (!live_host || *live_host == '\0') {
    return;  // Skipped cleanly when no live Redis Stack instance is configured
  }

  uint16_t live_port = 6379;
  if (const char* p = std::getenv("TESSERA_LIVE_REDIS_PORT")) {
    live_port = static_cast<uint16_t>(std::stoi(p));
  }

  RedisPoolConfig cfg;
  cfg.host = live_host;
  cfg.port = live_port;
  cfg.min_connections = 1;
  cfg.max_connections = 4;
  if (const char* pw = std::getenv("REDIS_PASSWORD")) {
    cfg.password = pw;
  }

  auto pool = std::make_shared<RedisConnectionPool>(cfg);
  ASSERT_TRUE(pool->IsHealthy());

  RediSearchVectorStore store(pool, "idx:tessera_ci_test", "cache:ci_test:");
  store.Clear();
  ASSERT_TRUE(store.InitializeSchema());

  PromptEmbedding emb;
  emb.values[0] = 1.0f;
  emb.Normalize();

  SemanticCacheRecord rec;
  rec.id = "ci-1";
  rec.prompt = "Explain Raft consensus";
  rec.model = "google/gemma-2-9b-it";
  rec.embedding = emb;
  rec.ttl_seconds = 60;
  rec.response.id = "chatcmpl-live-redis-1";
  rec.response.model = rec.model;
  rec.response.choices.push_back(Choice{
      .index = 0,
      .message = ChatMessage{.role = "assistant", .content = "Live Redis Stack hit"}
  });
  ASSERT_TRUE(store.Store(rec));

  // Matching model tag hits
  auto hit = store.Search(emb, 0.95f, "google/gemma-2-9b-it");
  EXPECT_TRUE(hit.hit);
  EXPECT_EQ(hit.response.id, "chatcmpl-live-redis-1");

  // Different model tag misses (0% cross-model false hits)
  auto miss = store.Search(emb, 0.95f, "llama-3.3-70b");
  EXPECT_FALSE(miss.hit);

  store.Clear();
  EXPECT_FALSE(store.Search(emb, 0.95f, "google/gemma-2-9b-it").hit);
}

TEST(StreamingPoolObservabilityTest, TraceparentAndTenantPrometheusObservability) {
  TelemetryRegistry::Instance().Reset();

  auto mock_redis = std::make_shared<MockRedisClient>();
  RedisPoolConfig pcfg;
  pcfg.min_connections = 1;
  pcfg.max_connections = 2;
  auto pool = std::make_shared<RedisConnectionPool>(pcfg, mock_redis);
  auto exact = std::make_shared<ExactCacheService>(pool, 300);
  auto cache = std::make_shared<TwoTierCacheService>(exact, nullptr);

  auto echo = std::make_shared<MockEchoBackend>();
  auto cached = std::make_shared<CachedCompletionBackend>(echo, cache);

  ServerConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = 0;
  cfg.http_port = 0;
  cfg.metrics_port = 0;
  cfg.worker_threads = 2;
  cfg.api_keys_raw = "tenant-secret-key:60";

  GatewayServer server(cfg, cached);
  ASSERT_TRUE(server.Start());

  const uint16_t http_port = server.BoundHttpPort();
  const uint16_t metrics_port = server.BoundMetricsPort();
  const std::string incoming_tp = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";

  HttpClientResponse resp;
  ASSERT_TRUE(HttpRequestSync(
      "127.0.0.1",
      http_port,
      "POST",
      "/v1/chat/completions",
      R"({"model":"llama-3.2","messages":[{"role":"user","content":"Hello trace"}]})",
      {{"Content-Type", "application/json"},
       {"Authorization", "Bearer tenant-secret-key"},
       {"traceparent", incoming_tp}},
      &resp)
      .ok());
  EXPECT_EQ(resp.status_code, 200);
  EXPECT_EQ(resp.Header("traceparent"), incoming_tp);

  HttpClientResponse metrics;
  ASSERT_TRUE(HttpRequestSync("127.0.0.1", metrics_port, "GET", "/metrics", "", {}, &metrics).ok());
  EXPECT_EQ(metrics.status_code, 200);
  EXPECT_NE(metrics.body.find("gateway_tenant_requests_total{model=\"llama-3.2\""), std::string::npos);
  EXPECT_NE(metrics.body.find("gateway_tenant_cache_hits_total{tier=\"miss\",model=\"llama-3.2\""), std::string::npos);
  EXPECT_NE(metrics.body.find("gateway_model_latency_ms_count{model=\"llama-3.2\""), std::string::npos);
  // Raw secret key MUST never appear in Prometheus output
  EXPECT_EQ(metrics.body.find("tenant-secret-key"), std::string::npos);

  server.Stop();
}
