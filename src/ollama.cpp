#include "ollama.hpp"

#include "model_http.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mnemon {

namespace {

// Mirrors Go: http.Client Post(c.endpoint+"/api/embed", …) — any path prefix after host:port is preserved.
// HTTPS requires cpp-httplib built with OpenSSL (CPPHTTPLIB_OPENSSL_SUPPORT); otherwise we fail fast below.
struct EndpointParts {
  std::string host_with_scheme;
  std::string path_prefix;
};

static EndpointParts split_endpoint(std::string ep) {
  while (!ep.empty() && ep.back() == '/') {
    ep.pop_back();
  }
  if (ep.find("://") == std::string::npos) {
    ep = "http://" + ep;
  }
  const size_t scheme_sep = ep.find("://");
  if (scheme_sep == std::string::npos) {
    throw std::runtime_error("invalid MNEMON_EMBED_ENDPOINT");
  }
  const std::string scheme = ep.substr(0, scheme_sep);
  const size_t after_scheme = scheme_sep + 3;
  const size_t path_sep = ep.find('/', after_scheme);
  std::string authority;
  std::string path_prefix;
  if (path_sep == std::string::npos) {
    authority = ep.substr(after_scheme);
  } else {
    authority = ep.substr(after_scheme, path_sep - after_scheme);
    path_prefix = ep.substr(path_sep);
    while (!path_prefix.empty() && path_prefix.back() == '/') {
      path_prefix.pop_back();
    }
  }
  EndpointParts p;
  p.host_with_scheme = scheme + "://" + authority;
  p.path_prefix = path_prefix;
  return p;
}

static std::string api_path(const EndpointParts& p, const std::string& suffix) {
  return p.path_prefix + suffix;
}

static std::string env_either(const char* upper, const char* lower) {
  for (const char* name : {upper, lower}) {
    if (const char* v = std::getenv(name); v && *v) {
      return v;
    }
  }
  return "";
}

// Remote endpoints follow HTTPS_PROXY/HTTP_PROXY/NO_PROXY, since credential
// gateways inject auth at the proxy. Loopback servers never use a proxy.
// ponytail: plain-HTTP proxies only (cpp-httplib has no TLS-to-proxy or SOCKS).
// Other schemes are refused: falling back would send credentials unencrypted.
static bool is_loopback(const std::string& host) {
  in_addr v4{};
  if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
    return reinterpret_cast<const unsigned char*>(&v4)[0] == 127;
  }
  in6_addr v6{};
  return host == "localhost" ||
         (inet_pton(AF_INET6, host.c_str(), &v6) == 1 &&
          (IN6_IS_ADDR_LOOPBACK(&v6) || (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127)));
}

static void apply_proxy_env(httplib::Client& cli, const std::string& host_with_scheme) {
  const size_t sep = host_with_scheme.find("://");
  std::string host = host_with_scheme.substr(sep + 3);
  if (const size_t at = host.rfind('@'); at != std::string::npos) {
    host.erase(0, at + 1);
  }
  host = host.front() == '[' ? host.substr(1, host.find(']') - 1) : host.substr(0, host.find(':'));
  if (is_loopback(host)) {
    return;
  }
  std::string proxy = host_with_scheme.compare(0, sep, "https") == 0 ? env_either("HTTPS_PROXY", "https_proxy")
                                                                     : env_either("HTTP_PROXY", "http_proxy");
  if (proxy.empty()) {
    return;
  }
  if (const size_t s = proxy.find("://"); s != std::string::npos) {
    if (proxy.compare(0, s, "http") != 0) {
      throw std::runtime_error("unsupported proxy scheme in HTTP_PROXY/HTTPS_PROXY: only http:// is supported");
    }
    proxy.erase(0, s + 3);
  }
  proxy = proxy.substr(0, proxy.find('/'));
  if (const size_t at = proxy.rfind('@'); at != std::string::npos) {
    const std::string cred = proxy.substr(0, at);
    const size_t colon = cred.find(':');
    cli.set_proxy_basic_auth(httplib::decode_uri_component(cred.substr(0, colon)),
                             colon == std::string::npos ? "" : httplib::decode_uri_component(cred.substr(colon + 1)));
    proxy.erase(0, at + 1);
  }
  int port = 80;
  if (const size_t colon = proxy.rfind(':'); colon != std::string::npos && proxy.back() != ']') {
    const char* end = proxy.data() + proxy.size();
    if (std::from_chars(proxy.data() + colon + 1, end, port).ptr != end) {
      throw std::runtime_error("invalid proxy port in HTTP_PROXY/HTTPS_PROXY");
    }
    proxy.erase(colon);
  }
  std::vector<std::string> bypass;
  std::istringstream list(env_either("NO_PROXY", "no_proxy"));
  for (std::string entry; std::getline(list, entry, ',');) {
    bypass.push_back(entry);
  }
  cli.set_no_proxy(bypass);
  cli.set_proxy(proxy, port);
}

static void configure_client(httplib::Client& cli) {
  cli.set_connection_timeout(2, 0);
  cli.set_read_timeout(2, 0);
  cli.set_write_timeout(2, 0);
}

// The availability fallback runs a real embedding, which can outlast discovery.
static void configure_client_probe(httplib::Client& cli) {
  cli.set_connection_timeout(10, 0);
  cli.set_read_timeout(10, 0);
  cli.set_write_timeout(10, 0);
}

static void configure_client_embed(httplib::Client& cli) {
  cli.set_connection_timeout(5, 0);
  cli.set_read_timeout(30, 0);
  cli.set_write_timeout(30, 0);
}

// Ollama needs no auth; OpenAI-compatible servers take a Bearer token.
static httplib::Headers auth_headers(const OllamaClient& c) {
  httplib::Headers headers;
  if ((c.api == EmbedApi::OpenAI || c.api == EmbedApi::LlamaCpp) && !c.api_key.empty()) {
    headers.emplace("Authorization", "Bearer " + c.api_key);
  }
  return headers;
}

} // namespace

OllamaClient OllamaClient::from_env_with_model(const std::string& model_override) {
  OllamaClient c;
  if (const char* e = std::getenv("MNEMON_EMBED_ENDPOINT"); e && *e) {
    c.endpoint = e;
  } else {
    c.endpoint = "http://localhost:11434";
  }
  if (!model_override.empty()) {
    c.model = model_override;
  } else if (const char* m = std::getenv("MNEMON_EMBED_MODEL"); m && *m) {
    c.model = m;
  } else {
    c.model = "nomic-embed-text";
  }
  if (const char* d = std::getenv("MNEMON_EMBED_DIMENSIONS"); d && *d) {
    const std::string_view value{d};
    int dimensions = 0;
    const auto [ptr, ec] =
        std::from_chars(value.data(), value.data() + value.size(), dimensions);
    if (ec != std::errc{} || ptr != value.data() + value.size() || dimensions <= 0) {
      throw std::runtime_error("MNEMON_EMBED_DIMENSIONS must be a positive integer");
    }
    c.dimensions = dimensions;
  }
  // Protocol resolution (superset of upstream + the C++-local llama.cpp path):
  //   1. MNEMON_EMBED_API (legacy C++ override): "ollama" | "llama.cpp".
  //   2. else MNEMON_EMBED_PROTOCOL (upstream): "ollama" | "openai".
  //   3. else auto-detect: an endpoint whose URL path ends in /v1 is assumed
  //      to be an OpenAI-compatible server.
  bool api_explicit = false;
  if (const char* api = std::getenv("MNEMON_EMBED_API"); api && *api) {
    std::string value = api;
    if (value == "llama.cpp") {
      c.api = EmbedApi::LlamaCpp;
      api_explicit = true;
    } else if (value == "ollama") {
      c.api = EmbedApi::Ollama;
      api_explicit = true;
    } else {
      throw std::runtime_error("MNEMON_EMBED_API must be \"ollama\" or \"llama.cpp\"");
    }
  }
  if (!api_explicit) {
    bool protocol_explicit = false;
    if (const char* p = std::getenv("MNEMON_EMBED_PROTOCOL"); p && *p) {
      std::string value = p;
      for (char& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      }
      if (value == "openai") {
        c.api = EmbedApi::OpenAI;
        protocol_explicit = true;
      } else if (value == "ollama") {
        c.api = EmbedApi::Ollama;
        protocol_explicit = true;
      } else {
        std::cerr << "warning: invalid MNEMON_EMBED_PROTOCOL \"" << p << "\", falling back to auto-detect\n";
      }
    }
    if (!protocol_explicit) {
      const auto parts = split_endpoint(c.endpoint);
      const std::string& path = parts.path_prefix; // trailing slashes already trimmed
      if (path.size() >= 3 && path.compare(path.size() - 3, 3, "/v1") == 0) {
        c.api = EmbedApi::OpenAI;
      }
    }
  }
  if (const char* v = std::getenv("MNEMON_EMBED_KEEP_ALIVE"); v && *v) {
    c.keep_alive = v;
  }
  if (const char* key = std::getenv("MNEMON_EMBED_API_KEY"); key && *key) {
    c.api_key = key;
  }
  return c;
}

std::string OllamaClient::protocol_string() const {
  return api == EmbedApi::Ollama ? "ollama" : "openai";
}

OllamaClient OllamaClient::from_env() {
  return from_env_with_model("");
}

std::string OllamaClient::availability_path() const {
  switch (api) {
    case EmbedApi::LlamaCpp:
      return "/health";
    case EmbedApi::OpenAI:
      return "/models";
    default:
      return "/api/tags";
  }
}

std::string OllamaClient::embedding_path() const {
  switch (api) {
    case EmbedApi::LlamaCpp:
      return "/v1/embeddings";
    case EmbedApi::OpenAI:
      return "/embeddings";
    default:
      return "/api/embed";
  }
}

std::string OllamaClient::embedding_request_json(const std::string& text, EmbedTask task) const {
  nlohmann::json body;
  body["model"] = model;
  if (api == EmbedApi::LlamaCpp) {
    const char* prefix = task == EmbedTask::Query ? "search_query: " : "search_document: ";
    body["input"] = std::string(prefix) + text;
    body["encoding_format"] = "float";
  } else {
    // Ollama and generic OpenAI-compatible servers take the raw text.
    body["input"] = text;
  }
  if (dimensions > 0) {
    body["dimensions"] = dimensions;
  }
  if (api == EmbedApi::Ollama && !keep_alive.empty()) {
    body["keep_alive"] = keep_alive;
  }
  return body.dump();
}

std::vector<float> OllamaClient::parse_embedding_response(const std::string& body) const {
  auto json = nlohmann::json::parse(body, nullptr, false);
  const nlohmann::json* embedding = nullptr;
  const bool openai_shape = api == EmbedApi::LlamaCpp || api == EmbedApi::OpenAI;
  if (openai_shape) {
    if (json.is_object() && json.contains("data") && json["data"].is_array() && !json["data"].empty() &&
        json["data"][0].is_object() && json["data"][0].contains("embedding")) {
      embedding = &json["data"][0]["embedding"];
    }
  } else if (json.is_object() && json.contains("embeddings") && json["embeddings"].is_array() &&
             !json["embeddings"].empty()) {
    embedding = &json["embeddings"][0];
  }
  if (embedding == nullptr || !embedding->is_array() || embedding->empty()) {
    const char* which = api == EmbedApi::LlamaCpp ? "llama.cpp" : (api == EmbedApi::OpenAI ? "openai" : "ollama");
    throw std::runtime_error(std::string(which) + " empty embedding");
  }
  std::vector<float> result;
  result.reserve(embedding->size());
  for (const auto& value : *embedding) {
    result.push_back(value.get<float>());
  }
  // Generic OpenAI-compatible servers treat `dimensions` as a hint and may
  // return the model's native vector; mirror upstream and accept it as-is.
  if (api != EmbedApi::OpenAI && dimensions > 0 && static_cast<int>(result.size()) != dimensions) {
    if (api == EmbedApi::LlamaCpp && static_cast<int>(result.size()) > dimensions) {
      // Current llama-server accepts the OpenAI `dimensions` field but may
      // still return the model's native vector. Nomic v1.5 is Matryoshka
      // trained, so keeping the leading dimensions is the intended reduction;
      // command callers normalize the shortened vector before use.
      result.resize(static_cast<size_t>(dimensions));
    } else {
      throw std::runtime_error("embedding dimension mismatch: requested " + std::to_string(dimensions) +
                               ", received " + std::to_string(result.size()));
    }
  }
  return result;
}

// Shared by embed() and the availability fallback so the probe and the real call
// cannot drift apart; only the timeouts differ.
static std::vector<float> request_embedding(const OllamaClient& c, const std::string& text, EmbedTask task,
                                            void (*configure)(httplib::Client&)) {
  const auto parts = split_endpoint(c.endpoint);
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
  if (parts.host_with_scheme.rfind("https://", 0) == 0) {
    throw std::runtime_error(
        "MNEMON_EMBED_ENDPOINT is https: rebuild mnemon with OpenSSL (CPPHTTPLIB_OPENSSL_SUPPORT) for HTTPS");
  }
#endif
  httplib::Client cli(parts.host_with_scheme);
  apply_proxy_env(cli, parts.host_with_scheme);
  configure(cli);
  const std::string suffix = c.embedding_path();
  const std::string path = api_path(parts, suffix);
  auto res = cli.Post(path, auth_headers(c), c.embedding_request_json(text, task), "application/json");
  if (!res || res->status != 200) {
    const char* which = c.api == EmbedApi::LlamaCpp ? "llama.cpp" : (c.api == EmbedApi::OpenAI ? "openai" : "ollama");
    throw std::runtime_error(std::string(which) + " embed failed");
  }
  return c.parse_embedding_response(res->body);
}

bool OllamaClient::available() const {
  const auto parts = split_endpoint(endpoint);
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
  if (parts.host_with_scheme.rfind("https://", 0) == 0) {
    return false;
  }
#endif
  httplib::Client cli(parts.host_with_scheme);
  try {
    apply_proxy_env(cli, parts.host_with_scheme);
  } catch (const std::exception&) {
    return false;
  }
  configure_client(cli);
  const std::string suffix = availability_path();
  const std::string path = api_path(parts, suffix);
  auto res = cli.Get(path, auth_headers(*this));
  if (!res) {
    return false;
  }
  // Some OpenAI-compatible providers (e.g. Voyage AI) serve embeddings but no
  // models route. Only a missing route falls back; auth, quota and server
  // errors still mean unavailable.
  if (api == EmbedApi::OpenAI && (res->status == 404 || res->status == 405 || res->status == 501)) {
    try {
      return !request_embedding(*this, "availability probe", EmbedTask::Document, configure_client_probe).empty();
    } catch (const std::exception&) {
      return false;
    }
  }
  return res->status == 200;
}

std::vector<float> OllamaClient::embed(const std::string& text, EmbedTask task) const {
  return request_embedding(*this, text, task, configure_client_embed);
}

HttpReply post_model_json(const std::string& url, const std::string& api_key, const std::string& body,
                          std::chrono::milliseconds timeout, const std::string& what) {
  const auto start = std::chrono::steady_clock::now();
  const auto parts = split_endpoint(url);
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
  if (parts.host_with_scheme.rfind("https://", 0) == 0) {
    throw std::runtime_error("this build has no HTTPS support; rebuild mnemon with OpenSSL (CPPHTTPLIB_OPENSSL_SUPPORT)");
  }
#endif
  httplib::Client cli(parts.host_with_scheme);
  apply_proxy_env(cli, parts.host_with_scheme);
  cli.set_connection_timeout(std::min<std::chrono::milliseconds>(timeout, std::chrono::seconds(5)));
  cli.set_read_timeout(timeout);
  cli.set_write_timeout(timeout);
  cli.set_max_timeout(timeout);
  cli.set_payload_max_length(1 << 20);
  httplib::Headers headers;
  if (!api_key.empty()) {
    headers.emplace("Authorization", "Bearer " + api_key);
  }
  // Unlike a base URL, this one is complete, so a trailing slash is part of it.
  const std::string path = parts.path_prefix + (parts.path_prefix.empty() || url.ends_with('/') ? "/" : "");
  const auto res = cli.Post(path, headers, body, "application/json");
  if (!res) {
    const bool timed_out = std::chrono::steady_clock::now() - start >= timeout;
    throw std::runtime_error(timed_out ? "context deadline exceeded" : what + " request failed");
  }
  return {res->status, res->body};
}

std::chrono::milliseconds model_timeout_from_env(const char* name) {
  constexpr std::chrono::milliseconds kDefault = std::chrono::seconds(15);
  const char* raw = std::getenv(name);
  if (!raw || !*raw) {
    return kDefault;
  }
  double total = 0;
  for (std::string_view rest = raw; !rest.empty();) {
    const size_t digits = std::min(rest.find_first_not_of("0123456789."), rest.size());
    const size_t end = std::min(rest.find_first_of("0123456789.", digits), rest.size());
    const auto unit = rest.substr(digits, end - digits);
    double scale = 0;
    for (const auto& [suffix, ms] : {std::pair<std::string_view, double>{"ns", 1e-6}, {"us", 1e-3}, {"µs", 1e-3},
                                     {"ms", 1}, {"s", 1e3}, {"m", 6e4}, {"h", 3.6e6}}) {
      if (unit == suffix) {
        scale = ms;
      }
    }
    char* parsed = nullptr;
    const std::string number(rest.substr(0, digits));
    total += std::strtod(number.c_str(), &parsed) * scale;
    if (number.empty() || *parsed != '\0' || scale == 0) {
      total = 0;
      break;
    }
    rest.remove_prefix(end);
  }
  if (!(total > 0) || total > 1e12) {
    std::cerr << "warning: invalid " << name << ", using 15s\n";
    return kDefault;
  }
  return std::max(std::chrono::milliseconds(1), std::chrono::milliseconds(static_cast<int64_t>(total)));
}

} // namespace mnemon
