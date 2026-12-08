#include <gtest/gtest.h>
#include "tessera/cache/redis_client.hpp"
#include "tessera/cache/redis_pool.hpp"
#include "tessera/cache/vector_store.hpp"
#include "tessera/cache/embedding_engine.hpp"
#include "tessera/cache/onnx_embedding.hpp"
#include "tessera/cache/two_tier_cache.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace tessera;

namespace {

class LoopbackRespServer {
 public:
  using Handler = std::function<std::string(const std::vector<std::string>&)>;

  explicit LoopbackRespServer(Handler handler) : handler_(std::move(handler)) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return;

    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(listen_fd_, 16) < 0) {
      close(listen_fd_);
      listen_fd_ = -1;
      return;
    }

    socklen_t len = sizeof(addr);
    if (getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
      port_ = ntohs(addr.sin_port);
    }

    running_ = true;
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~LoopbackRespServer() { Stop(); }

  void Stop() {
    bool expected = true;
    if (running_.compare_exchange_strong(expected, false)) {
      if (listen_fd_ >= 0) {
        shutdown(listen_fd_, SHUT_RDWR);
        close(listen_fd_);
        listen_fd_ = -1;
      }
    }
    if (accept_thread_.joinable()) {
      accept_thread_.join();
    }
    std::lock_guard<std::mutex> lock(workers_mu_);
    for (auto& t : worker_threads_) {
      if (t.joinable()) t.join();
    }
    worker_threads_.clear();
  }

  [[nodiscard]] uint16_t port() const { return port_; }

 private:
  void AcceptLoop() {
    while (running_) {
      int client_fd = accept(listen_fd_, nullptr, nullptr);
      if (client_fd < 0) {
        break;
      }
      std::lock_guard<std::mutex> lock(workers_mu_);
      worker_threads_.emplace_back([this, client_fd]() { HandleClient(client_fd); });
    }
  }

  static bool ReadCommand(int fd, std::string& buf, std::vector<std::string>& args) {
    auto ensure = [&](size_t n) -> bool {
      char tmp[4096];
      while (buf.size() < n) {
        ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
        if (r <= 0) return false;
        buf.append(tmp, static_cast<size_t>(r));
      }
      return true;
    };

    auto read_line = [&]() -> std::optional<std::string> {
      char tmp[4096];
      while (true) {
        size_t pos = buf.find("\r\n");
        if (pos != std::string::npos) {
          std::string line = buf.substr(0, pos);
          buf.erase(0, pos + 2);
          return line;
        }
        ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
        if (r <= 0) return std::nullopt;
        buf.append(tmp, static_cast<size_t>(r));
      }
    };

    auto hdr = read_line();
    if (!hdr || hdr->empty() || (*hdr)[0] != '*') return false;
    int argc = std::stoi(hdr->substr(1));
    args.clear();
    args.reserve(static_cast<size_t>(argc));

    for (int i = 0; i < argc; ++i) {
      auto bline = read_line();
      if (!bline || bline->empty() || (*bline)[0] != '$') return false;
      int len = std::stoi(bline->substr(1));
      if (!ensure(static_cast<size_t>(len) + 2)) return false;
      args.push_back(buf.substr(0, static_cast<size_t>(len)));
      buf.erase(0, static_cast<size_t>(len) + 2);
    }
    return true;
  }

  void HandleClient(int fd) {
    std::string buf;
    std::vector<std::string> args;
    while (running_ && ReadCommand(fd, buf, args)) {
      std::string reply = handler_(args);
      size_t sent = 0;
      while (sent < reply.size()) {
        ssize_t n = send(fd, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
      }
    }
    close(fd);
  }

  Handler handler_;
  int listen_fd_{-1};
  uint16_t port_{0};
  std::atomic<bool> running_{false};
  std::thread accept_thread_;
  std::mutex workers_mu_;
  std::vector<std::thread> worker_threads_;
};

std::string RespBulk(const std::string& s) {
  return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
}

}  // namespace

TEST(SemanticDataPlaneTest, SocketRedisAuthEvalshaAndBinaryVectorRoundtrip) {
  std::mutex state_mu;
  std::unordered_map<std::string, std::string> kv;
  std::unordered_map<std::string, std::string> scripts;
  int auth_count = 0;
  int evalsha_count = 0;
  int eval_count = 0;

  LoopbackRespServer server([&](const std::vector<std::string>& args) -> std::string {
    std::lock_guard<std::mutex> lock(state_mu);
    if (args.empty()) return "-ERR empty\r\n";
    const std::string& cmd = args[0];

    if (cmd == "AUTH") {
      auth_count++;
      if (args.size() >= 2 && args[1] == "secret123") {
        return "+OK\r\n";
      }
      return "-ERR invalid password\r\n";
    }
    if (cmd == "PING") {
      return "+PONG\r\n";
    }
    if (cmd == "SET" && args.size() >= 3) {
      kv[args[1]] = args[2];
      return "+OK\r\n";
    }
    if (cmd == "GET" && args.size() >= 2) {
      auto it = kv.find(args[1]);
      if (it == kv.end()) return "$-1\r\n";
      return RespBulk(it->second);
    }
    if (cmd == "EVALSHA" && args.size() >= 2) {
      evalsha_count++;
      if (scripts.find(args[1]) == scripts.end()) {
        return "-NOSCRIPT No matching script. Please use EVAL.\r\n";
      }
      return "*3\r\n:1\r\n:29\r\n:0\r\n";
    }
    if (cmd == "EVAL" && args.size() >= 2) {
      eval_count++;
      std::string sha = SocketRedisClient::ComputeSha1Hex(args[1]);
      scripts[sha] = args[1];
      return "*3\r\n:1\r\n:29\r\n:0\r\n";
    }
    return "-ERR unknown command\r\n";
  });

  ASSERT_NE(server.port(), 0);

  // Wrong password must fail Connect()
  SocketRedisClient bad_client("127.0.0.1", server.port(), std::chrono::milliseconds(1000), "wrongpass");
  EXPECT_FALSE(bad_client.Connect());
  EXPECT_FALSE(bad_client.IsConnected());

  // Valid password authenticates cleanly
  SocketRedisClient client("127.0.0.1", server.port(), std::chrono::milliseconds(1000), "secret123");
  ASSERT_TRUE(client.Connect());
  EXPECT_TRUE(client.Ping());

  // Reconnect must re-authenticate
  client.Disconnect();
  ASSERT_TRUE(client.Ping());
  EXPECT_GE(auth_count, 3);  // 1 failed + 2 successful

  // EVALSHA -> NOSCRIPT -> EVAL -> cached EVALSHA
  auto rl1 = client.EvalRateLimitLua("rl:user1", 1.0, 30.0, 1.0, 60);
  EXPECT_EQ(rl1.size(), 3u);
  EXPECT_EQ(rl1[0], 1);
  EXPECT_EQ(evalsha_count, 1);
  EXPECT_EQ(eval_count, 1);

  auto rl2 = client.EvalRateLimitLua("rl:user1", 1.0, 30.0, 1.0, 60);
  EXPECT_EQ(rl2.size(), 3u);
  EXPECT_EQ(rl2[0], 1);
  EXPECT_EQ(evalsha_count, 2);
  EXPECT_EQ(eval_count, 1);  // No second EVAL needed

  // Binary 384-d float32 vector (1,536 bytes) containing embedded \0 and \r\n bytes
  PromptEmbedding vec;
  vec.values[0] = 0.0f;  // 4 zero bytes
  vec.values[1] = 0.5f;
  auto raw_blob = vec.ToBinaryBlob();
  std::string bin_blob(reinterpret_cast<const char*>(raw_blob.data()), raw_blob.size());
  bin_blob[4] = '\r';
  bin_blob[5] = '\n';
  ASSERT_EQ(bin_blob.size(), PromptEmbedding::kDimension * sizeof(float));

  ASSERT_TRUE(client.Set("vec:test", bin_blob));
  auto got = client.Get("vec:test");
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(got->size(), bin_blob.size());
  EXPECT_EQ(*got, bin_blob);
}

TEST(SemanticDataPlaneTest, RediSearchVectorStoreHnswLifecycleAndFailOpen) {
  struct StoredHash {
    std::string prompt;
    std::string model;
    std::string response;
    PromptEmbedding vec;
    uint32_t ttl{0};
  };

  std::mutex mu;
  bool index_created = false;
  bool redi_search_enabled = true;
  std::unordered_map<std::string, StoredHash> hashes;

  LoopbackRespServer server([&](const std::vector<std::string>& args) -> std::string {
    std::lock_guard<std::mutex> lock(mu);
    if (args.empty()) return "-ERR empty\r\n";
    const std::string& cmd = args[0];

    if (cmd == "PING") return "+PONG\r\n";

    if (cmd == "FT.CREATE") {
      if (!redi_search_enabled) {
        return "-ERR unknown command 'FT.CREATE'\r\n";
      }
      if (index_created) {
        return "-Index already exists\r\n";
      }
      index_created = true;
      return "+OK\r\n";
    }

    if (cmd == "HSET" && args.size() >= 3) {
      StoredHash item;
      const std::string& key = args[1];
      for (size_t i = 2; i + 1 < args.size(); i += 2) {
        if (args[i] == "prompt") item.prompt = args[i + 1];
        else if (args[i] == "model") item.model = args[i + 1];
        else if (args[i] == "response") item.response = args[i + 1];
        else if (args[i] == "vector") {
          std::span<const uint8_t> sp(
              reinterpret_cast<const uint8_t*>(args[i + 1].data()), args[i + 1].size());
          item.vec = PromptEmbedding::FromBinaryBlob(sp);
        }
      }
      hashes[key] = std::move(item);
      return ":1\r\n";
    }

    if (cmd == "EXPIRE" && args.size() >= 3) {
      auto it = hashes.find(args[1]);
      if (it == hashes.end()) return ":0\r\n";
      it->second.ttl = static_cast<uint32_t>(std::stoul(args[2]));
      return ":1\r\n";
    }

    if (cmd == "FT.SEARCH") {
      if (!redi_search_enabled) {
        return "-ERR unknown command 'FT.SEARCH'\r\n";
      }
      if (hashes.empty()) {
        return "*1\r\n:0\r\n";
      }
      // Extract $vec parameter after "vec"
      std::optional<PromptEmbedding> query_vec;
      for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "vec") {
          std::span<const uint8_t> sp(
              reinterpret_cast<const uint8_t*>(args[i + 1].data()), args[i + 1].size());
          query_vec = PromptEmbedding::FromBinaryBlob(sp);
          break;
        }
      }
      if (!query_vec) return "*1\r\n:0\r\n";

      std::string best_key;
      const StoredHash* best = nullptr;
      float best_dist = 2.0f;
      for (const auto& [k, v] : hashes) {
        float dist = PromptEmbedding::CosineDistance(*query_vec, v.vec);
        if (dist < best_dist) {
          best_dist = dist;
          best_key = k;
          best = &v;
        }
      }
      if (!best) return "*1\r\n:0\r\n";

      std::string dist_str = std::to_string(best_dist);
      return "*3\r\n:1\r\n" + RespBulk(best_key) +
             "*8\r\n" +
             RespBulk("score") + RespBulk(dist_str) +
             RespBulk("prompt") + RespBulk(best->prompt) +
             RespBulk("model") + RespBulk(best->model) +
             RespBulk("response") + RespBulk(best->response);
    }

    if (cmd == "SCAN") {
      std::string keys_resp = "*" + std::to_string(hashes.size()) + "\r\n";
      for (const auto& [k, _] : hashes) {
        keys_resp += RespBulk(k);
      }
      return "*2\r\n" + RespBulk("0") + keys_resp;
    }

    if (cmd == "DEL") {
      int deleted = 0;
      for (size_t i = 1; i < args.size(); ++i) {
        deleted += static_cast<int>(hashes.erase(args[i]));
      }
      return ":" + std::to_string(deleted) + "\r\n";
    }

    return "-ERR unknown\r\n";
  });

  ASSERT_NE(server.port(), 0);
  RedisPoolConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = server.port();
  cfg.min_connections = 1;
  cfg.max_connections = 2;

  auto pool = std::make_shared<RedisConnectionPool>(cfg);
  RediSearchVectorStore store(pool, "idx:semantic_cache", "cache:semantic:");

  // 1. Idempotent FT.CREATE
  EXPECT_TRUE(store.InitializeSchema());
  EXPECT_TRUE(store.InitializeSchema());

  // 2. Store + TTL
  PromptEmbedding emb;
  emb.values[0] = 1.0f;
  emb.Normalize();

  SemanticCacheRecord rec;
  rec.id = "item-1";
  rec.prompt = "What is semantic caching?";
  rec.model = "llama-3.3-70b";
  rec.embedding = emb;
  rec.ttl_seconds = 120;
  rec.response.id = "chatcmpl-rs-1";
  rec.response.model = "llama-3.3-70b";
  rec.response.choices.push_back(Choice{
      .index = 0,
      .message = ChatMessage{.role = "assistant", .content = "Caching by vector similarity."}
  });
  ASSERT_TRUE(store.Store(rec));
  {
    std::lock_guard<std::mutex> lock(mu);
    EXPECT_EQ(hashes["cache:semantic:item-1"].ttl, 120u);
  }

  // 3. Cosine similarity hit and threshold miss
  auto hit = store.Search(emb, 0.95f);
  EXPECT_TRUE(hit.hit);
  EXPECT_NEAR(hit.similarity, 1.0f, 1e-4f);
  EXPECT_EQ(hit.response.id, "chatcmpl-rs-1");

  PromptEmbedding ortho;
  ortho.values[1] = 1.0f;
  ortho.Normalize();
  auto miss = store.Search(ortho, 0.95f);
  EXPECT_FALSE(miss.hit);

  // 4. Clear via SCAN + DEL
  store.Clear();
  EXPECT_TRUE(hashes.empty());
  EXPECT_FALSE(store.Search(emb, 0.95f).hit);

  // 5. Fail-open when RediSearch module is absent
  {
    std::lock_guard<std::mutex> lock(mu);
    redi_search_enabled = false;
  }
  EXPECT_FALSE(store.InitializeSchema());
  EXPECT_FALSE(store.Search(emb, 0.95f).hit);
}

TEST(SemanticDataPlaneTest, TwoTierCacheWithOnnxAndRediSearchEndToEnd) {
  auto engine = std::make_shared<OnnxEmbeddingEngine>("", "");
  ASSERT_TRUE(engine->Initialize());

  auto mock_redis = std::make_shared<MockRedisClient>();
  RedisPoolConfig cfg;
  cfg.min_connections = 1;
  cfg.max_connections = 2;
  auto pool = std::make_shared<RedisConnectionPool>(cfg, mock_redis);

  auto exact = std::make_shared<ExactCacheService>(pool, 300);
  auto vec_store = std::make_shared<MockVectorIndex>();
  auto semantic = std::make_shared<SemanticCacheService>(engine, vec_store, 0.95f, 300);
  TwoTierCacheService cache(exact, semantic);

  ChatCompletionRequest req;
  req.model = "llama-3.3-70b";
  req.messages.push_back(ChatMessage{.role = "user", .content = "Explain Raft consensus briefly."});

  ChatCompletionResponse resp;
  resp.id = "chatcmpl-dp-1";
  resp.model = "llama-3.3-70b";
  resp.choices.push_back(Choice{
      .index = 0,
      .message = ChatMessage{.role = "assistant", .content = "Raft elects a leader via term voting."}
  });

  cache.Store(req, resp);

  auto hit = cache.Lookup(req);
  EXPECT_TRUE(hit.hit);
  EXPECT_EQ(hit.cache_tier, "exact");
  EXPECT_EQ(hit.response.id, "chatcmpl-dp-1");
}
