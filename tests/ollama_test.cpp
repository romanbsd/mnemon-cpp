#include "ollama.hpp"

#include <catch2/catch_test_macros.hpp>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

class ScopedEnvironment {
 public:
  explicit ScopedEnvironment(const char* name) : name_(name) {
    if (const char* value = std::getenv(name); value != nullptr) {
      original_ = value;
    }
  }

  ~ScopedEnvironment() {
    if (original_) {
      setenv(name_.c_str(), original_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> original_;
};

} // namespace

TEST_CASE("Ollama remains the default embedding API") {
  ScopedEnvironment api_env("MNEMON_EMBED_API");
  unsetenv("MNEMON_EMBED_API");
  ScopedEnvironment keep_alive_env("MNEMON_EMBED_KEEP_ALIVE");
  unsetenv("MNEMON_EMBED_KEEP_ALIVE");

  const auto client = mnemon::OllamaClient::from_env_with_model("test-model");

  REQUIRE(client.api == mnemon::EmbedApi::Ollama);
  REQUIRE(client.availability_path() == "/api/tags");
  REQUIRE(client.embedding_path() == "/api/embed");

  const auto request = nlohmann::json::parse(client.embedding_request_json("some text"));
  REQUIRE(request == nlohmann::json{{"model", "test-model"}, {"input", "some text"}, {"keep_alive", "30m"}});

  setenv("MNEMON_EMBED_KEEP_ALIVE", "2h", 1);
  auto overridden = mnemon::OllamaClient::from_env_with_model("test-model");
  CHECK(nlohmann::json::parse(overridden.embedding_request_json("x")).value("keep_alive", "") == "2h");
  overridden.api = mnemon::EmbedApi::OpenAI;
  CHECK_FALSE(nlohmann::json::parse(overridden.embedding_request_json("x")).contains("keep_alive"));
}

TEST_CASE("llama.cpp API uses OpenAI-compatible endpoints and Nomic task prefixes") {
  mnemon::OllamaClient client;
  client.api = mnemon::EmbedApi::LlamaCpp;
  client.model = "nomic-embed-text";
  client.dimensions = 3;

  REQUIRE(client.availability_path() == "/health");
  REQUIRE(client.embedding_path() == "/v1/embeddings");

  const auto document =
      nlohmann::json::parse(client.embedding_request_json("stored fact", mnemon::EmbedTask::Document));
  REQUIRE(document["model"] == "nomic-embed-text");
  REQUIRE(document["input"] == "search_document: stored fact");
  REQUIRE(document["encoding_format"] == "float");
  REQUIRE(document["dimensions"] == 3);

  const auto query = nlohmann::json::parse(client.embedding_request_json("what happened?", mnemon::EmbedTask::Query));
  REQUIRE(query["input"] == "search_query: what happened?");
}

TEST_CASE("embedding responses are parsed for both APIs") {
  mnemon::OllamaClient ollama;
  REQUIRE(ollama.parse_embedding_response(R"({"embeddings":[[0.25,-0.5]]})") ==
          std::vector<float>{0.25F, -0.5F});

  mnemon::OllamaClient llama;
  llama.api = mnemon::EmbedApi::LlamaCpp;
  REQUIRE(llama.parse_embedding_response(R"({"data":[{"embedding":[0.75,0.125],"index":0}]})") ==
          std::vector<float>{0.75F, 0.125F});
}

TEST_CASE("MNEMON_EMBED_API selects llama.cpp and rejects unknown values") {
  ScopedEnvironment api_env("MNEMON_EMBED_API");

  setenv("MNEMON_EMBED_API", "llama.cpp", 1);
  REQUIRE(mnemon::OllamaClient::from_env().api == mnemon::EmbedApi::LlamaCpp);

  setenv("MNEMON_EMBED_API", "other", 1);
  REQUIRE_THROWS(mnemon::OllamaClient::from_env());
}

TEST_CASE("MNEMON_EMBED_DIMENSIONS requires a positive integer") {
  ScopedEnvironment api_env("MNEMON_EMBED_API");
  ScopedEnvironment dimensions_env("MNEMON_EMBED_DIMENSIONS");
  unsetenv("MNEMON_EMBED_API");

  setenv("MNEMON_EMBED_DIMENSIONS", "384", 1);
  REQUIRE(mnemon::OllamaClient::from_env().dimensions == 384);

  for (const char* invalid : {"0", "-1", "abc", "12x", "999999999999999999999"}) {
    setenv("MNEMON_EMBED_DIMENSIONS", invalid, 1);
    REQUIRE_THROWS(mnemon::OllamaClient::from_env());
  }
}

TEST_CASE("OpenAI protocol uses /models and /embeddings without task prefixes") {
  mnemon::OllamaClient client;
  client.api = mnemon::EmbedApi::OpenAI;
  client.model = "BAAI/bge-m3";
  client.dimensions = 1024;

  REQUIRE(client.protocol_string() == "openai");
  REQUIRE(client.availability_path() == "/models");
  REQUIRE(client.embedding_path() == "/embeddings");

  const auto body = nlohmann::json::parse(client.embedding_request_json("跨会话记忆测试", mnemon::EmbedTask::Query));
  REQUIRE(body["model"] == "BAAI/bge-m3");
  REQUIRE(body["input"] == "跨会话记忆测试"); // no search_query prefix
  REQUIRE(body["dimensions"] == 1024);
  REQUIRE_FALSE(body.contains("encoding_format"));

  REQUIRE(client.parse_embedding_response(R"({"data":[{"embedding":[0.1,0.2]}]})") ==
          std::vector<float>{0.1F, 0.2F});
}

TEST_CASE("Ollama protocol reports protocol string ollama") {
  mnemon::OllamaClient client;
  REQUIRE(client.protocol_string() == "ollama");
}

TEST_CASE("MNEMON_EMBED_PROTOCOL and /v1 auto-detect select the OpenAI protocol") {
  ScopedEnvironment api_env("MNEMON_EMBED_API");
  ScopedEnvironment proto_env("MNEMON_EMBED_PROTOCOL");
  ScopedEnvironment endpoint_env("MNEMON_EMBED_ENDPOINT");
  ScopedEnvironment key_env("MNEMON_EMBED_API_KEY");
  unsetenv("MNEMON_EMBED_API");

  // Explicit protocol wins.
  setenv("MNEMON_EMBED_PROTOCOL", "openai", 1);
  unsetenv("MNEMON_EMBED_ENDPOINT");
  REQUIRE(mnemon::OllamaClient::from_env().api == mnemon::EmbedApi::OpenAI);

  // Invalid protocol falls back to auto-detect (no /v1 → ollama).
  setenv("MNEMON_EMBED_PROTOCOL", "bogus", 1);
  REQUIRE(mnemon::OllamaClient::from_env().api == mnemon::EmbedApi::Ollama);

  // Auto-detect: endpoint path ending in /v1 → OpenAI.
  unsetenv("MNEMON_EMBED_PROTOCOL");
  setenv("MNEMON_EMBED_ENDPOINT", "http://localhost:8080/v1", 1);
  REQUIRE(mnemon::OllamaClient::from_env().api == mnemon::EmbedApi::OpenAI);

  // MNEMON_EMBED_API (legacy) takes precedence over auto-detect.
  setenv("MNEMON_EMBED_API", "ollama", 1);
  REQUIRE(mnemon::OllamaClient::from_env().api == mnemon::EmbedApi::Ollama);
  unsetenv("MNEMON_EMBED_API");

  // API key is read from the environment.
  setenv("MNEMON_EMBED_API_KEY", "sk-test", 1);
  REQUIRE(mnemon::OllamaClient::from_env().api_key == "sk-test");
}

TEST_CASE("configured embedding dimensions are validated") {
  mnemon::OllamaClient client;
  client.api = mnemon::EmbedApi::LlamaCpp;
  client.dimensions = 3;

  REQUIRE(client.parse_embedding_response(R"({"data":[{"embedding":[1,2,3,4,5]}]})") ==
          std::vector<float>{1.0F, 2.0F, 3.0F});
  REQUIRE_THROWS(client.parse_embedding_response(R"({"data":[{"embedding":[1,2]}]})"));
}

namespace {

// Loopback server answering GET /v1/models with a fixed status and serving
// real embeddings, to exercise the availability probe end to end.
struct EmbedServer {
  httplib::Server server;
  std::thread thread;
  int port{0};
  std::atomic<int> embed_calls{0};

  EmbedServer(int models_status, int embed_status) {
    server.Get("/v1/models", [=](const httplib::Request&, httplib::Response& res) { res.status = models_status; });
    server.Post("/v1/embeddings", [this, embed_status](const httplib::Request&, httplib::Response& res) {
      ++embed_calls;
      res.status = embed_status;
      res.set_content(R"({"data":[{"embedding":[0.5,0.25]}]})", "application/json");
    });
    port = server.bind_to_any_port("127.0.0.1");
    thread = std::thread([this] { server.listen_after_bind(); });
    server.wait_until_ready();
  }
  ~EmbedServer() {
    server.stop();
    thread.join();
  }
  mnemon::OllamaClient client() const {
    mnemon::OllamaClient c;
    c.api = mnemon::EmbedApi::OpenAI;
    c.model = "test-model";
    c.endpoint = "http://127.0.0.1:" + std::to_string(port) + "/v1";
    return c;
  }
};

} // namespace

TEST_CASE("OpenAI availability falls back to an embedding when the models route is missing") {
  for (int status : {404, 405, 501}) {
    EmbedServer s(status, 200);
    CHECK(s.client().available());
    CHECK(s.embed_calls == 1);
  }
  EmbedServer broken(404, 401);
  CHECK_FALSE(broken.client().available());
}

TEST_CASE("OpenAI availability does not hide auth, quota or server errors behind the fallback") {
  for (int status : {401, 429, 500}) {
    EmbedServer s(status, 200);
    CHECK_FALSE(s.client().available());
    CHECK(s.embed_calls == 0);
  }
  EmbedServer ok(200, 500);
  CHECK(ok.client().available());
  CHECK(ok.embed_calls == 0);
}

TEST_CASE("remote embedding endpoints honor proxy env while loopback bypasses it") {
  std::vector<std::unique_ptr<ScopedEnvironment>> saved;
  for (const char* name : {"HTTP_PROXY", "http_proxy", "HTTPS_PROXY", "https_proxy", "NO_PROXY", "no_proxy"}) {
    saved.push_back(std::make_unique<ScopedEnvironment>(name));
    unsetenv(name);
  }
  httplib::Server proxy;
  std::atomic<int> proxied{0};
  std::string auth;
  proxy.set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
    ++proxied;
    auth = req.get_header_value("Proxy-Authorization");
    res.status = 200;
    return httplib::Server::HandlerResponse::Handled;
  });
  const int port = proxy.bind_to_any_port("127.0.0.1");
  std::thread thread([&] { proxy.listen_after_bind(); });
  proxy.wait_until_ready();

  mnemon::OllamaClient remote;
  remote.api = mnemon::EmbedApi::OpenAI;
  remote.endpoint = "http://embed.invalid/v1";
  CHECK_FALSE(remote.available());

  setenv("HTTP_PROXY", ("http://us%40er:pw@127.0.0.1:" + std::to_string(port)).c_str(), 1);
  CHECK(remote.available());
  CHECK(proxied == 1);
  CHECK(auth == "Basic dXNAZXI6cHc="); // us@er:pw

  setenv("NO_PROXY", "other.example, embed.invalid", 1);
  CHECK_FALSE(remote.available());
  CHECK(proxied == 1);
  unsetenv("NO_PROXY");

  EmbedServer local(200, 200);
  for (const char* host : {"127.0.0.1", "localhost"}) {
    auto client = local.client();
    client.endpoint = "http://" + std::string(host) + ":" + std::to_string(local.port) + "/v1";
    CHECK(client.available());
  }
  CHECK(proxied == 1);

  // Other spellings of loopback. Whether anything answers there is irrelevant.
  for (const char* host : {"[::1]", "[0:0:0:0:0:0:0:1]", "[::ffff:127.0.0.1]"}) {
    remote.endpoint = "http://" + std::string(host) + ":1/v1";
    CHECK_FALSE(remote.available());
  }
  CHECK(proxied == 1);
  remote.endpoint = "http://127.example.invalid/v1";
  CHECK(remote.available());
  CHECK(proxied == 2);

  // Proxies we cannot use: never downgrade to plain HTTP, never throw.
  remote.endpoint = "http://embed.invalid/v1";
  for (const std::string bad : {"https://u:pw@127.0.0.1:" + std::to_string(port),
                                "socks5://127.0.0.1:" + std::to_string(port), std::string("http://proxy:abc")}) {
    setenv("HTTP_PROXY", bad.c_str(), 1);
    CHECK_FALSE(remote.available());
    CHECK_THROWS(remote.embed("x", mnemon::EmbedTask::Document));
  }
  CHECK(proxied == 2);

  proxy.stop();
  thread.join();
}
