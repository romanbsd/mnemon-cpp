#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "../src/db.hpp"
#include "../src/recall.hpp"
#include "../src/time_util.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <random>
#include <string>

using namespace mnemon;
using namespace mnemon::search_engine;
namespace fs = std::filesystem;

namespace {

struct TempStore {
  fs::path path = fs::temp_directory_path() / ("mnemon-recall-" + std::to_string(std::random_device{}()));
  TempStore() { fs::create_directories(path); }
  ~TempStore() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  void raw(const char* sql) const {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open((path / "mnemon.db").string().c_str(), &db) == SQLITE_OK);
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    INFO((err ? err : ""));
    CHECK(rc == SQLITE_OK);
    sqlite3_free(err);
    sqlite3_close(db);
  }
};

Insight make_insight(const std::string& id, const std::string& content) {
  Insight i;
  i.id = id;
  i.content = content;
  i.created_at = i.updated_at = time_util::now_utc();
  return i;
}

} // namespace

// Upstream 142eeb93: stale facts must not be served at full score, unmarked,
// because the supersession lookup failed.
TEST_CASE("recall reports a failed supersession lookup") {
  TempStore store;
  Database::open_readwrite(store.path.string())->insert_insight(make_insight("a", "gateway port"));
  // A row unrelated to any insight raises an error only when a query reads its
  // edge_type, so graph traversal works and the supersession lookup does not.
  store.raw("PRAGMA foreign_keys=OFF; ALTER TABLE edges RENAME TO edges_t;"
            "INSERT INTO edges_t VALUES ('x','y','supersedes',1,'{}','2026-01-01T00:00:00Z');"
            "CREATE VIEW edges AS SELECT source_id, target_id, "
            "CASE source_id WHEN 'x' THEN abs(-9223372036854775807 - 1) ELSE edge_type END AS edge_type, "
            "weight, metadata, created_at FROM edges_t;"
            "PRAGMA wal_checkpoint(TRUNCATE);");
  auto db = Database::open_readonly(store.path.string());
  REQUIRE_THROWS_WITH(intent_aware_recall(*db, "gateway port", {}, {}, 10, std::nullopt),
                      Catch::Matchers::StartsWith("lookup superseded insights: "));
}

TEST_CASE("an existing self supersedes edge does not demote its insight") {
  TempStore store;
  Database::open_readwrite(store.path.string())->insert_insight(make_insight("a", "gateway port"));
  store.raw("INSERT INTO edges VALUES ('a','a','supersedes',1,'{}','2026-01-01T00:00:00Z')");
  auto db = Database::open_readwrite(store.path.string());
  const auto resp = intent_aware_recall(*db, "gateway port", {}, {}, 10, std::nullopt);
  REQUIRE(resp.results.size() == 1);
  CHECK_FALSE(resp.results[0].superseded);
}
