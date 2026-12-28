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

// Upstream 06a1059b: the visit budget cuts a neighborhood off from the back, so
// the best transition for this query and intent has to come first.
TEST_CASE("transitions are ranked by intent and similarity, not raw edge weight") {
  const auto edge = [](const char* from, const char* to, EdgeType type, double weight) {
    Edge e;
    e.source_id = from;
    e.target_id = to;
    e.edge_type = type;
    e.weight = weight;
    return e;
  };
  std::vector<Edge> noise;
  for (const char* id : {"noise3", "noise1", "noise2"}) {
    noise.push_back(edge("root", id, EdgeType::entity, 1));
  }
  const auto best = [&](Edge gold, Intent intent, std::span<const float> query, const EmbeddingMap* vectors) {
    auto edges = noise;
    edges.push_back(std::move(gold));
    return rank_transitions("root", edges, query, get_weights(intent), vectors).front().id;
  };
  CHECK(best(edge("root", "gold", EdgeType::causal, 0.9), Intent::Why, {}, nullptr) == "gold");
  CHECK(best(edge("gold", "root", EdgeType::causal, 0.9), Intent::Why, {}, nullptr) == "gold");
  CHECK(best(edge("root", "gold", EdgeType::temporal, 0.9), Intent::When, {}, nullptr) == "gold");

  const std::vector<float> query{1, 0};
  const EmbeddingMap vectors{{"gold", {1, 0}}};
  CHECK(best(edge("root", "gold", EdgeType::entity, 0.9), Intent::General, query, &vectors) == "gold");

  // Equal scores fall back to the id.
  CHECK(rank_transitions("root", noise, {}, get_weights(Intent::General), nullptr).front().id == "noise1");
}

// Upstream 3065a70d: excluded insights must not take anchor or beam slots, nor
// bridge the graph, but one of them may still mark a result as superseded.
TEST_CASE("a recall filter confines graph traversal") {
  TempStore store;
  auto db = Database::open_readwrite(store.path.string());
  const auto old = time_util::parse_rfc3339("2020-01-01T00:00:00Z");
  const auto add = [&](const std::string& id, const std::string& content, const std::string& source, TimePoint at) {
    auto ins = make_insight(id, content);
    ins.source = source;
    ins.created_at = ins.updated_at = at;
    db->insert_insight(ins);
  };
  const auto link = [&](const std::string& from, const std::string& to, double weight,
                        EdgeType type = EdgeType::semantic) {
    db->insert_edge({from, to, type, weight, {}, old});
  };
  add("root", "auth entry point", "agent", old);
  add("near", "weakly linked note", "agent", old);
  add("far", "second hop note", "agent", old);
  add("outside", "another writer's note", "user", old);
  add("behind-outside", "linked only through that note", "agent", old);
  link("root", "near", 0.1);
  link("near", "far", 1);
  link("root", "outside", 1);
  link("outside", "behind-outside", 1);
  link("outside", "root", 1, EdgeType::supersedes);
  // Enough stronger excluded neighbors to push "near" out of the beam.
  for (int i = 0; i < 12; ++i) {
    add("crowd-" + std::to_string(i), "crowding note", "user", old);
    link("root", "crowd-" + std::to_string(i), 0.9);
  }
  // Too recent for the linked notes to be time anchors.
  for (int i = 0; i < 20; ++i) {
    add("filler-" + std::to_string(i), "unrelated inventory", "agent", old + std::chrono::hours(24 * (i + 1)));
  }
  const auto resp = intent_aware_recall(*db, "auth", {}, {}, 100, Intent::General, {.source = "agent"});
  std::unordered_map<std::string, bool> got;
  for (const auto& r : resp.results) {
    CHECK(r.insight.source == "agent");
    got[r.insight.id] = r.superseded;
  }
  CHECK(got.contains("far"));
  CHECK_FALSE(got.contains("behind-outside"));
  REQUIRE(got.contains("root"));
  CHECK(got["root"]);
}

// Upstream f1f3bc96: candidates come out of hash maps, so the ranking itself has
// to settle ties, for WHY queries without causal edges too.
TEST_CASE("equal recall scores keep one order") {
  TempStore store;
  auto db = Database::open_readwrite(store.path.string());
  const auto now = time_util::now_utc();
  const auto add = [&](const std::string& id, const std::string& content, int importance, TimePoint at) {
    auto ins = make_insight(id, content);
    ins.importance = importance;
    ins.created_at = ins.updated_at = at;
    db->insert_insight(ins);
  };
  add("hub", "harbour ferry timetable", 3, now);
  // These fill the time anchors, so the linked notes are reached through the hub alone.
  for (int i = 0; i < 30; ++i) {
    add("recent-" + std::to_string(i), "unrelated note", 3, now - std::chrono::minutes(i + 1));
  }
  for (const std::string id : {"h", "g", "f", "e", "d", "c", "b", "a", "important"}) {
    add(id, "quiet pier", id == "important" ? 5 : 3, now - std::chrono::hours(24));
    db->insert_edge({"hub", id, EdgeType::semantic, 0.5, {}, now});
  }
  for (const auto intent : {Intent::General, Intent::Why}) {
    std::vector<std::string> got;
    for (const auto& r : intent_aware_recall(*db, "harbour ferry timetable", {}, {}, 5, intent).results) {
      got.push_back(r.insight.id);
    }
    CHECK(got == std::vector<std::string>{"hub", "important", "a", "b", "c"});
  }
}
