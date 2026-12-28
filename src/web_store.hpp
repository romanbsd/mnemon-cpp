#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

struct sqlite3;

namespace mnemon {

// A failed browse request, with the HTTP status and the text shown for it.
struct WebError : std::runtime_error {
  WebError(int http_status, const std::string& message) : std::runtime_error(message), status(http_status) {}
  int status;
};
[[noreturn]] void web_query_error();

struct WebFilter {
  std::string query, category, entity, tag, source;
  int importance{0};         // minimum, 0 = any
  std::string since, until;  // RFC 3339, until is exclusive
  std::string sort, cursor;
  int limit{24};
};

// Stores that web may read: no symlinks below the data directory. Creates nothing.
std::vector<std::string> list_live_stores(const std::string& base);

// One request's consistent read of a store that other processes keep writing.
// Unlike --readonly it follows the WAL. It never migrates or records reads.
class WebSnapshot {
public:
  WebSnapshot(const std::string& base, const std::string& store);
  ~WebSnapshot();
  WebSnapshot(const WebSnapshot&) = delete;
  WebSnapshot& operator=(const WebSnapshot&) = delete;

  nlohmann::json overview();
  nlohmann::json memories(const WebFilter& f);
  nlohmann::json memory(const std::string& id);
  nlohmann::json graph(const WebFilter& f, const std::string& focus, const std::string& edge_type);
  nlohmann::json entities(const std::string& query, int limit, const std::string& cursor);
  nlohmann::json activity(int limit, const std::string& cursor);
  bool timed_out() const { return std::chrono::steady_clock::now() >= deadline_; }

private:
  using Args = std::vector<std::variant<std::string, int>>;
  template <typename Fn> void each(const std::string& sql, const Args& args, Fn&& fn);
  int count(const std::string& sql, const Args& args = {});
  nlohmann::json strings(const std::string& sql);
  nlohmann::json insights(const std::string& sql, const Args& args);
  std::pair<nlohmann::json, bool> edges(const std::string& sql, const Args& args);

  sqlite3* db_{nullptr};
  std::string store_;
  std::chrono::steady_clock::time_point deadline_;
};

} // namespace mnemon
