#include "web.hpp"

#include "paths.hpp"
#include "web_assets.hpp"
#include "web_store.hpp"

#include <arpa/inet.h>
#include <httplib.h>

#include <charconv>
#include <chrono>
#include <csignal>
#include <iostream>
#include <map>
#include <thread>
#include <unistd.h>

namespace mnemon {

namespace {

using Params = std::map<std::string, std::string>;

bool parse_int(std::string_view s, int& out) {
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc() && end == s.data() + s.size();
}

// Requests that name any other host are refused, so a web page cannot reach
// this server through a domain that it points at 127.0.0.1.
bool loopback_host(const std::string& authority) {
  std::string host = authority;
  if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
    int port = 0;
    if (!parse_int(std::string_view(authority).substr(colon + 1), port) || port < 1 || port > 65535) {
      return false;
    }
    host = authority.substr(0, colon);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') {
      in6_addr v6{};
      return inet_pton(AF_INET6, host.substr(1, host.size() - 2).c_str(), &v6) == 1 && IN6_IS_ADDR_LOOPBACK(&v6);
    }
  }
  in_addr v4{};
  return strcasecmp(host.c_str(), "localhost") == 0 ||
         (inet_pton(AF_INET, host.c_str(), &v4) == 1 && (ntohl(v4.s_addr) >> 24) == 127);
}

bool safe_request(const httplib::Request& req) {
  const auto host = req.get_header_value("Host");
  if (req.get_header_value_count("Host") != 1 || !loopback_host(host)) {
    return false;
  }
  const auto site = req.get_header_value("Sec-Fetch-Site");
  if (!site.empty() && site != "same-origin" && site != "none") {
    return false;
  }
  const auto origins = req.get_header_value_count("Origin");
  return origins == 0 ||
         (origins == 1 && strcasecmp(req.get_header_value("Origin").c_str(), ("http://" + host).c_str()) == 0);
}

std::string decode_component(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%') {
      unsigned char byte = 0;
      const auto hex = s.substr(i + 1, 2);
      if (hex.size() != 2 || std::from_chars(hex.data(), hex.data() + 2, byte, 16).ptr != hex.data() + 2) {
        web_query_error();
      }
      out += static_cast<char>(byte);
      i += 2;
    } else {
      out += s[i] == '+' ? ' ' : s[i];
    }
  }
  return out;
}

// The server library's own parser forgives bad escapes and repeated keys.
Params parse_query(const std::string& target, std::string_view allowed) {
  Params out;
  const auto mark = target.find('?');
  std::string_view rest = mark == std::string::npos ? "" : std::string_view(target).substr(mark + 1);
  while (!rest.empty()) {
    const auto pair = rest.substr(0, rest.find('&'));
    rest.remove_prefix(std::min(rest.size(), pair.size() + 1));
    if (pair.empty()) {
      continue;
    }
    const auto eq = std::min(pair.find('='), pair.size());
    const auto key = decode_component(pair.substr(0, eq));
    const auto value = decode_component(pair.substr(std::min(pair.size(), eq + 1)));
    const bool known = !key.empty() && key.find(' ') == std::string::npos &&
                       (" " + std::string(allowed) + " ").find(" " + key + " ") != std::string::npos;
    if (!known || pair.find(';') != std::string_view::npos || !out.emplace(key, value).second) {
      web_query_error();
    }
    try {
      (void)nlohmann::json(value).dump(); // throws on invalid UTF-8
    } catch (const nlohmann::json::exception&) {
      web_query_error();
    }
  }
  return out;
}

int int_param(Params& q, const char* key, int fallback, int max) {
  int n = fallback;
  if (!q[key].empty() && (!parse_int(q[key], n) || n < 1 || n > max)) {
    web_query_error();
  }
  return n;
}

// "2026-10-18" as midnight UTC, or the midnight after it.
std::string day_param(const std::string& raw, int add_days) {
  if (raw.empty()) {
    return "";
  }
  int y = 0, m = 0, d = 0;
  const std::string_view s = raw;
  if (s.size() != 10 || s[4] != '-' || s[7] != '-' || !parse_int(s.substr(0, 4), y) || !parse_int(s.substr(5, 2), m) ||
      !parse_int(s.substr(8, 2), d) || y < 0 || m < 1 || d < 1) {
    web_query_error();
  }
  const std::chrono::year_month_day day{std::chrono::year(y), std::chrono::month(static_cast<unsigned>(m)),
                                        std::chrono::day(static_cast<unsigned>(d))};
  if (!day.ok()) {
    web_query_error();
  }
  const std::chrono::year_month_day shifted{std::chrono::sys_days(day) + std::chrono::days(add_days)};
  char buf[48];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT00:00:00Z", static_cast<int>(shifted.year()),
                static_cast<unsigned>(shifted.month()), static_cast<unsigned>(shifted.day()));
  return buf;
}

WebFilter filter_from(Params& q, int default_limit, int max_limit) {
  WebFilter f;
  f.query = q["q"];
  f.category = q["category"];
  f.entity = q["entity"];
  f.tag = q["tag"];
  f.source = q["source"];
  f.sort = q["sort"].empty() ? "newest" : q["sort"];
  f.cursor = q["cursor"];
  f.limit = int_param(q, "limit", default_limit, max_limit);
  f.importance = int_param(q, "importance", 0, 5);
  f.since = day_param(q["since"], 0);
  f.until = day_param(q["until"], 1);
  return f;
}

nlohmann::json read_store(const std::string& data_dir, const std::vector<std::string>& parts, const std::string& target) {
  const std::string& endpoint = parts[3];
  const bool one_memory = parts.size() == 5;
  static const std::map<std::string, std::string> kParams = {
      {"overview", ""},
      {"memories", "q category entity tag source importance since until sort limit cursor"},
      {"graph", "q category entity tag source importance since until sort limit focus edge_type"},
      {"entities", "q limit cursor"},
      {"activity", "limit cursor"},
  };
  if (!kParams.contains(endpoint) || (one_memory && endpoint != "memories")) {
    throw WebError(404, "endpoint not found");
  }
  if (!paths::valid_store_name(parts[2]) || parts[2].size() > 128) {
    throw WebError(400, "invalid store name");
  }
  WebSnapshot snapshot(data_dir, parts[2]);
  try {
    auto q = parse_query(target, one_memory ? "" : kParams.at(endpoint));
    if (one_memory) {
      return snapshot.memory(parts[4]);
    }
    if (endpoint == "memories") {
      return snapshot.memories(filter_from(q, 24, 100));
    }
    if (endpoint == "graph") {
      return snapshot.graph(filter_from(q, 200, 200), q["focus"], q["edge_type"]);
    }
    if (endpoint == "entities") {
      return snapshot.entities(q["q"], int_param(q, "limit", 50, 200), q["cursor"]);
    }
    if (endpoint == "activity") {
      return snapshot.activity(int_param(q, "limit", 50, 200), q["cursor"]);
    }
    return snapshot.overview();
  } catch (const WebError&) {
    throw;
  } catch (const std::exception&) {
    throw WebError(503, snapshot.timed_out() ? "read canceled or timed out" : "memory store unavailable");
  }
}

std::vector<std::string> split_path(const std::string& path) {
  std::vector<std::string> parts;
  for (size_t start = 1; start <= path.size();) {
    const auto end = std::min(path.find('/', start), path.size());
    parts.push_back(path.substr(start, end - start));
    start = end + 1;
  }
  return parts;
}

const char* content_type(std::string_view name) {
  for (const auto& [ext, type] : {std::pair{".html", "text/html; charset=utf-8"},
                                  {".js", "text/javascript; charset=utf-8"},
                                  {".css", "text/css; charset=utf-8"},
                                  {".svg", "image/svg+xml"},
                                  {".txt", "text/plain; charset=utf-8"},
                                  {".woff2", "font/woff2"}}) {
    if (name.ends_with(ext)) {
      return type;
    }
  }
  return "application/octet-stream";
}

void serve_asset(const std::string& path, httplib::Response& res) {
  std::string name = path == "/" ? "index.html" : path.substr(1);
  auto content = embedded::web_asset(name);
  if (!content) {
    // Pages are routed in the browser, so an address without a file extension
    // gets the application itself.
    const auto parts = split_path(path);
    const bool clean = std::none_of(parts.begin(), parts.end(),
                                    [](const auto& p) { return p.empty() || p == "." || p == ".."; });
    if (!clean || name.find_first_of(std::string("\\\0", 2)) != std::string::npos ||
        parts.back().find('.') != std::string::npos) {
      throw WebError(404, "asset not found");
    }
    name = "index.html";
    content = embedded::web_asset(name);
  }
  res.set_content(content->data(), content->size(), content_type(name));
}

} // namespace

void serve_web(const std::string& data_dir, const std::string& initial_store, const std::string& version, int port) {
  httplib::Server server;
  server.set_read_timeout(10);
  server.set_write_timeout(30);
  // The library's default also shares the port with other listeners.
  server.set_socket_options([](socket_t sock) {
    const int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  });
  server.set_default_headers(
      {{"Cache-Control", "no-store"},
       {"X-Content-Type-Options", "nosniff"},
       {"Referrer-Policy", "no-referrer"},
       {"Content-Security-Policy",
        "default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; "
        "font-src 'self'; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'; "
        "object-src 'none'"}});
  server.set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
    const auto send_json = [&](int status, const nlohmann::json& body) {
      res.status = status;
      res.set_content(body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n",
                      "application/json; charset=utf-8");
    };
    try {
      if (!safe_request(req)) {
        throw WebError(403, "request must use a loopback host and the same origin");
      }
      const auto parts = split_path(req.path);
      const bool api = !parts.empty() && parts[0] == "api";
      if (req.method != "GET" && (api || req.method != "HEAD")) {
        res.set_header("Allow", api ? "GET" : "GET, HEAD");
        throw WebError(405, "method not allowed");
      }
      res.status = 200;
      if (!api) {
        serve_asset(req.path, res);
      } else if (req.path == "/api/meta") {
        send_json(200, {{"version", version},
                        {"initial_store", initial_store},
                        {"categories", {"context", "decision", "fact", "general", "insight", "preference"}},
                        {"edge_types", {"causal", "entity", "semantic", "supersedes", "temporal"}}});
      } else if (req.path == "/api/stores") {
        send_json(200, {{"stores", list_live_stores(data_dir)}});
      } else if (parts.size() < 4 || parts.size() > 5 || parts[1] != "stores") {
        throw WebError(404, "endpoint not found");
      } else {
        send_json(200, read_store(data_dir, parts, req.target));
      }
    } catch (const WebError& e) {
      send_json(e.status, {{"error", e.what()}});
    } catch (const std::exception&) {
      send_json(503, {{"error", "memory store unavailable"}});
    }
    return httplib::Server::HandlerResponse::Handled;
  });

  // Signals are taken by sigwait below, so block them before any thread starts.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);

  const std::string host = "127.0.0.1";
  if (port == 0) {
    port = server.bind_to_any_port(host);
  } else if (!server.bind_to_port(host, port)) {
    throw std::runtime_error("listen for web workspace: cannot use " + host + ":" + std::to_string(port) +
                             "; the port may be in use");
  }
  if (port <= 0) {
    throw std::runtime_error("listen for web workspace: no port available on " + host);
  }
  std::cout << "Mnemon Web: http://" << host << ":" << port << "\nRead-only workspace · press Ctrl+C to stop"
            << std::endl;
  bool served = false;
  std::thread listener([&] {
    served = server.listen_after_bind();
    kill(getpid(), SIGTERM); // wakes sigwait if the listener failed by itself
  });
  int signal = 0;
  sigwait(&signals, &signal);
  server.stop();
  listener.join();
  if (!served) {
    throw std::runtime_error("serve web workspace: listener failed");
  }
}

} // namespace mnemon
