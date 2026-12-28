#include <catch2/catch_test_macros.hpp>

#include "../src/db.hpp"
#include "../src/model.hpp"
#include "../src/time_util.hpp"

#include <sqlite3.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <random>
#include <string>

using namespace mnemon;
namespace fs = std::filesystem;

namespace {

// Regression coverage for upstream commits a4faa7249af7 (auto-prune must log
// an oplog entry) and b1ca65942390 (narrative-edge migration masked by FK
// enforcement, aborted by orphaned edges).

// Self-cleaning temp directory. std::filesystem (not POSIX mkdtemp) keeps
// this test target portable to MSVC, where cpp_tests also builds.
struct TempDir {
  fs::path path;

  TempDir() {
    auto base = fs::temp_directory_path();
    std::random_device rd;
    std::mt19937_64 gen(rd());
    for (int attempt = 0; attempt < 100; ++attempt) {
      auto candidate = base / ("mnemon_db_test_" + std::to_string(gen()));
      std::error_code ec;
      if (fs::create_directory(candidate, ec)) {
        path = candidate;
        return;
      }
    }
    FAIL("could not create a unique temp directory under " << base);
  }

  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  std::string string() const { return path.string(); }
};

Insight make_insight(const std::string& id) {
  Insight ins;
  ins.id = id;
  ins.content = "content";
  ins.created_at = time_util::now_utc();
  ins.updated_at = ins.created_at;
  return ins;
}

void exec_or_fail(sqlite3* db, const char* sql) {
  char* err = nullptr;
  int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  std::string msg = err ? err : "";
  sqlite3_free(err);
  REQUIRE(rc == SQLITE_OK);
  (void)msg;
}

int count_rows(sqlite3* db, const char* sql) {
  sqlite3_stmt* st = nullptr;
  REQUIRE(sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(st) == SQLITE_ROW);
  int n = sqlite3_column_int(st, 0);
  sqlite3_finalize(st);
  return n;
}

} // namespace

TEST_CASE("auto_prune records an oplog entry for every pruned insight") {
  TempDir dir;
  auto db = Database::open_readwrite(dir.string());

  for (int i = 0; i < 5; ++i) {
    db->insert_insight(make_insight("audit-" + std::to_string(i)));
  }

  // Disable the newborn grace period so the just-inserted rows are eligible;
  // this test exercises the audit-logging path, not the age protection.
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "0", 1);
  int pruned = db->auto_prune(3, {});
  unsetenv("MNEMON_AUTO_PRUNE_MIN_AGE");
  REQUIRE(pruned == 2);

  auto entries = db->get_oplog(50);
  int logged = 0;
  for (const auto& e : entries) {
    if (e.operation == "prune") {
      ++logged;
      REQUIRE_FALSE(e.detail.empty());
    }
  }
  REQUIRE(logged == pruned);
}

TEST_CASE("auto_prune_min_age_seconds parses durations, day suffixes, and rejects junk") {
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "0", 1);
  CHECK(auto_prune_min_age_seconds() == 0);
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "24h", 1);
  CHECK(auto_prune_min_age_seconds() == 24L * 3600);
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "7d", 1);
  CHECK(auto_prune_min_age_seconds() == 7L * 24 * 3600);
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "30m", 1);
  CHECK(auto_prune_min_age_seconds() == 1800);
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "1h30m", 1);
  CHECK(auto_prune_min_age_seconds() == 5400);
  // invalid and negative fall back to the 24h default
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "bogus", 1);
  CHECK(auto_prune_min_age_seconds() == kDefaultAutoPruneMinAgeSeconds);
  setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "-5h", 1);
  CHECK(auto_prune_min_age_seconds() == kDefaultAutoPruneMinAgeSeconds);
  unsetenv("MNEMON_AUTO_PRUNE_MIN_AGE");
  CHECK(auto_prune_min_age_seconds() == kDefaultAutoPruneMinAgeSeconds);
}

TEST_CASE("narrative-edge migration survives orphaned edges and actually runs under FK enforcement") {
  TempDir dir;
  std::string dbpath = dir.string() + "/mnemon.db";

  // Seed a legacy database on disk: edges CHECK constraint still admits the
  // removed 'narrative' type, plus a legacy narrative edge itself, plus an
  // edge whose target row does not exist (the kind of damage a `.recover` or
  // a write made with FK enforcement off leaves behind).
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  exec_or_fail(raw, "PRAGMA foreign_keys=OFF");
  exec_or_fail(raw, R"SQL(
CREATE TABLE insights (
    id          TEXT PRIMARY KEY,
    content     TEXT NOT NULL,
    category    TEXT DEFAULT 'general',
    importance  INTEGER DEFAULT 3,
    tags        TEXT DEFAULT '[]',
    entities    TEXT DEFAULT '[]',
    source      TEXT DEFAULT 'user',
    access_count INTEGER DEFAULT 0,
    created_at  TEXT NOT NULL,
    updated_at  TEXT NOT NULL,
    deleted_at  TEXT
)
)SQL");
  exec_or_fail(raw, R"SQL(
CREATE TABLE edges (
    source_id   TEXT NOT NULL,
    target_id   TEXT NOT NULL,
    edge_type   TEXT NOT NULL CHECK(edge_type IN ('temporal','semantic','causal','entity','narrative')),
    weight      REAL DEFAULT 1.0,
    metadata    TEXT DEFAULT '{}',
    created_at  TEXT NOT NULL,
    PRIMARY KEY (source_id, target_id, edge_type),
    FOREIGN KEY (source_id) REFERENCES insights(id) ON DELETE CASCADE,
    FOREIGN KEY (target_id) REFERENCES insights(id) ON DELETE CASCADE
)
)SQL");
  exec_or_fail(raw, R"SQL(
CREATE TABLE oplog (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    operation   TEXT NOT NULL,
    insight_id  TEXT,
    detail      TEXT DEFAULT '',
    created_at  TEXT NOT NULL
)
)SQL");
  exec_or_fail(raw,
               "INSERT INTO insights VALUES ('narr-src','content','general',3,'[]','[]','user',0,"
               "datetime('now'),datetime('now'),NULL)");
  exec_or_fail(raw,
               "INSERT INTO edges VALUES ('narr-src','narr-src','narrative',1,'{}','2026-01-01T00:00:00Z')");
  exec_or_fail(raw,
               "INSERT INTO edges VALUES ('narr-src','vanished','semantic',0.5,'{}','2026-01-01T00:00:00Z')");
  sqlite3_close(raw);

  // Reopening through Database runs migrate(); it must not be blocked by the
  // orphaned edge, and the FK-masked probe must no longer skip the rebuild.
  auto db = Database::open_readwrite(dir.string());
  db.reset(); // release the connection before inspecting the file directly

  sqlite3* verify = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &verify) == SQLITE_OK);

  // The legacy narrative edge must have been dropped by the migration.
  REQUIRE(count_rows(verify, "SELECT COUNT(*) FROM edges WHERE edge_type='narrative'") == 0);

  // And the CHECK constraint must now reject the type outright.
  int rc = sqlite3_exec(
      verify, "INSERT INTO edges VALUES ('narr-src','narr-src','narrative',1,'{}','2026-01-01T00:00:00Z')", nullptr,
      nullptr, nullptr);
  REQUIRE(rc != SQLITE_OK); // narrative edge type must be rejected after migration

  // The orphaned edge survived the rebuild verbatim.
  REQUIRE(count_rows(verify, "SELECT COUNT(*) FROM edges WHERE target_id='vanished'") == 1);

  sqlite3_close(verify);
}

// Upstream c64ae1ea: the edges CHECK is widened to admit 'supersedes', once.
TEST_CASE("supersedes migration widens a four-type edges CHECK exactly once") {
  TempDir dir;
  std::string dbpath = dir.string() + "/mnemon.db";
  Database::open_readwrite(dir.string()).reset();

  // Put the table back to the pre-supersedes shape, with a dangling edge.
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  exec_or_fail(raw, "PRAGMA foreign_keys=OFF");
  exec_or_fail(raw, "DROP TABLE edges");
  exec_or_fail(raw, R"SQL(
CREATE TABLE edges (
    source_id   TEXT NOT NULL,
    target_id   TEXT NOT NULL,
    edge_type   TEXT NOT NULL CHECK(edge_type IN ('temporal','semantic','causal','entity')),
    weight      REAL DEFAULT 1.0,
    metadata    TEXT DEFAULT '{}',
    created_at  TEXT NOT NULL,
    PRIMARY KEY (source_id, target_id, edge_type),
    FOREIGN KEY (source_id) REFERENCES insights(id) ON DELETE CASCADE,
    FOREIGN KEY (target_id) REFERENCES insights(id) ON DELETE CASCADE
)
)SQL");
  exec_or_fail(raw, "INSERT INTO edges VALUES ('gone-a','gone-b','semantic',0.5,'{}','2026-01-01T00:00:00Z')");
  sqlite3_close(raw);

  Database::open_readwrite(dir.string()).reset();

  sqlite3* verify = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &verify) == SQLITE_OK);
  CHECK(count_rows(verify, "SELECT COUNT(*) FROM edges") == 1); // copied verbatim, no probe left behind
  CHECK(count_rows(verify, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND tbl_name='edges' "
                           "AND name LIKE 'idx_edges_%'") == 6);
  CHECK(sqlite3_exec(verify, "INSERT INTO edges VALUES ('x','y','supersedes',1,'{}','2026-01-01T00:00:00Z')", nullptr,
                     nullptr, nullptr) == SQLITE_OK);
  const int rootpage = count_rows(verify, "SELECT rootpage FROM sqlite_master WHERE name='edges'");
  sqlite3_close(verify);

  // A second open must skip the rebuild: a rebuilt table moves to a new root page.
  Database::open_readwrite(dir.string()).reset();
  REQUIRE(sqlite3_open(dbpath.c_str(), &verify) == SQLITE_OK);
  CHECK(count_rows(verify, "SELECT rootpage FROM sqlite_master WHERE name='edges'") == rootpage);
  CHECK(count_rows(verify, "SELECT COUNT(*) FROM edges WHERE source_id LIKE '__probe_%'") == 0);
  sqlite3_close(verify);
}

// Upstream df61cf48: only a CHECK failure means "old schema". Anything else
// must surface, not trigger a rebuild that would drop the user's trigger.
TEST_CASE("supersedes probe failures other than CHECK do not rebuild the edges table") {
  TempDir dir;
  const std::string dbpath = dir.string() + "/mnemon.db";
  Database::open_readwrite(dir.string()).reset();
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  exec_or_fail(raw, "CREATE TRIGGER guard BEFORE INSERT ON edges BEGIN SELECT RAISE(ABORT, 'guarded'); END");
  sqlite3_close(raw);

  std::string message;
  try {
    Database::open_readwrite(dir.string());
  } catch (const std::exception& e) {
    message = e.what();
  }
  CHECK(message == "add supersedes edge type: probe supersedes edge type: guarded");

  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  CHECK(count_rows(raw, "SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND name='guard'") == 1);
  sqlite3_close(raw);
}

TEST_CASE("compact drops free pages") {
  TempDir dir;
  const std::string dbpath = dir.string() + "/mnemon.db";
  auto db = Database::open_readwrite(dir.string());
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  exec_or_fail(raw, "CREATE TABLE filler (b BLOB);"
                    "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200)"
                    " INSERT INTO filler SELECT zeroblob(8192) FROM n;"
                    "DELETE FROM filler");
  const auto [before, after] = db->compact();
  CHECK(after < before);
  CHECK(count_rows(raw, "PRAGMA freelist_count") == 0);
  sqlite3_close(raw);
}

// Upstream 1648e886.
TEST_CASE("covering edge indexes replace the single-column ones") {
  TempDir dir;
  const std::string dbpath = dir.string() + "/mnemon.db";
  Database::open_readwrite(dir.string()).reset();
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  exec_or_fail(raw, "CREATE INDEX IF NOT EXISTS idx_edges_source ON edges(source_id);"
                    "CREATE INDEX IF NOT EXISTS idx_edges_target ON edges(target_id)"); // an older store
  Database::open_readwrite(dir.string()).reset();
  CHECK(count_rows(raw, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' "
                        "AND name IN ('idx_edges_source','idx_edges_target')") == 0);
  CHECK(count_rows(raw, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                        "('idx_edges_source_cover','idx_edges_target_cover','idx_edges_supersedes')") == 3);
  sqlite3_close(raw);
}

TEST_CASE("neighbor edges come from both directions, heaviest first") {
  TempDir dir;
  auto db = Database::open_readwrite(dir.string());
  for (const char* id : {"a", "b", "c", "d"}) {
    db->insert_insight(make_insight(id));
  }
  const auto link = [&](const char* from, const char* to, EdgeType type, double weight) {
    Edge e;
    e.source_id = from;
    e.target_id = to;
    e.edge_type = type;
    e.weight = weight;
    e.created_at = time_util::now_utc();
    db->insert_edge(e);
  };
  link("a", "b", EdgeType::semantic, 0.2);
  link("c", "a", EdgeType::causal, 0.9);
  link("a", "d", EdgeType::entity, 0.5);
  link("a", "a", EdgeType::entity, 0.1);
  std::string got;
  for (const auto& e : db->get_neighbor_edges("a")) {
    got += e.source_id + ">" + e.target_id + " ";
  }
  CHECK(got == "c>a a>d a>b a>a ");
}

// Upstream 16bfe05f.
TEST_CASE("active insight indexes replace the single-column ones") {
  TempDir dir;
  const std::string dbpath = dir.string() + "/mnemon.db";
  Database::open_readwrite(dir.string()).reset();
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &raw) == SQLITE_OK);
  exec_or_fail(raw, "CREATE INDEX IF NOT EXISTS idx_insights_importance ON insights(importance);"
                    "CREATE INDEX IF NOT EXISTS idx_insights_created ON insights(created_at);"
                    "CREATE INDEX IF NOT EXISTS idx_insights_source ON insights(source)"); // an older store
  Database::open_readwrite(dir.string()).reset();
  CHECK(count_rows(raw, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                        "('idx_insights_importance','idx_insights_created','idx_insights_source')") == 0);
  for (const char* query : {"SELECT content FROM insights WHERE deleted_at IS NULL ORDER BY created_at DESC",
                            "SELECT content FROM insights WHERE deleted_at IS NULL "
                            "ORDER BY importance DESC, created_at DESC LIMIT 10",
                            "SELECT content FROM insights WHERE source = 's' AND deleted_at IS NULL "
                            "ORDER BY created_at DESC, rowid DESC LIMIT 1"}) {
    INFO(query);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, (std::string("EXPLAIN QUERY PLAN ") + query).c_str(), -1, &st, nullptr) == SQLITE_OK);
    std::string plan;
    while (sqlite3_step(st) == SQLITE_ROW) {
      plan += reinterpret_cast<const char*>(sqlite3_column_text(st, 3));
    }
    sqlite3_finalize(st);
    CHECK(plan.find("TEMP B-TREE") == std::string::npos); // no full sort
  }
  sqlite3_close(raw);
}

// Upstream 431b81b1: a reader pinning the WAL must not be reported as success.
TEST_CASE("compact reports a busy checkpoint and works once readers finish") {
  TempDir dir;
  const std::string dbpath = dir.string() + "/mnemon.db";
  auto db = Database::open_readwrite(dir.string());
  sqlite3* reader = nullptr;
  REQUIRE(sqlite3_open(dbpath.c_str(), &reader) == SQLITE_OK);
  exec_or_fail(reader, "BEGIN");
  count_rows(reader, "SELECT COUNT(*) FROM insights");
  db->insert_insight(make_insight("a"));
  std::string message;
  try {
    db->compact();
  } catch (const std::exception& e) {
    message = e.what();
  }
  CHECK(message.starts_with("checkpoint: database busy: checkpointed "));
  exec_or_fail(reader, "ROLLBACK");
  sqlite3_close(reader);
  db->compact();
  CHECK(db->get_insight_by_id("a").has_value());
  db.reset();
  CHECK_THROWS(Database::open_readonly(dir.string())->compact());
}

// Upstream d041c692: entities on more than max(20, 1%) of active insights are
// ordinary words, not vocabulary worth admitting by index.
TEST_CASE("known entities leave out words found on too many insights") {
  struct Case {
    const char* name;
    int active, occurrences, deleted;
    bool want_word;
  };
  for (const Case& c : {Case{"small store floor", 20, 20, 0, true}, Case{"above floor", 30, 21, 0, false},
                        Case{"share boundary", 3000, 30, 0, true}, Case{"above share", 3000, 31, 0, false},
                        Case{"fractional share", 2050, 21, 0, false}, Case{"deleted occurrences", 20, 20, 2, true},
                        Case{"deleted denominator", 30, 21, 3000, false}}) {
    INFO(c.name);
    TempDir dir;
    auto db = Database::open_readwrite(dir.string());
    db->in_transaction([&] {
      for (int n = 0; n < c.active + c.deleted; ++n) {
        auto ins = make_insight("seed-" + std::to_string(n));
        if (n < c.occurrences || n >= c.active) {
          ins.entities = {"make", "make", ""};
        }
        if (n < 2) {
          ins.entities.push_back("zebra");
        }
        db->insert_insight(ins);
        if (n >= c.active) {
          db->soft_delete_insight(ins.id);
        }
      }
    });
    const auto known = db->load_known_entities();
    CHECK(known.contains("make") == c.want_word);
    CHECK(known.contains("zebra"));
    CHECK(known.size() == (c.want_word ? 2 : 1));
  }
}

// Upstream fe2cb4aa: a read's access counts and log entry commit together, and a
// busy writer costs the read one timeout rather than one per result.
TEST_CASE("read metadata is recorded together or not at all") {
  TempDir dir;
  auto db = Database::open_readwrite(dir.string());
  for (const char* id : {"a", "b", "c"}) {
    db->insert_insight(make_insight(id));
  }
  const auto count = [&](const char* id) { return db->get_insight_by_id(id)->access_count; };
  db->log_read("recall", "", "q=x hits=2", {"a", "b"});
  CHECK((count("a") == 1 && count("b") == 1 && count("c") == 0));
  CHECK(db->get_oplog(10).size() == 1);

  sqlite3* other = nullptr;
  REQUIRE(sqlite3_open((dir.path / "mnemon.db").string().c_str(), &other) == SQLITE_OK);
  REQUIRE(sqlite3_exec(other,
                       "CREATE TRIGGER reject_log BEFORE INSERT ON oplog BEGIN SELECT RAISE(ABORT, 'log failure'); END",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
  db->log_read("recall", "", "q=x hits=2", {"a", "b"});
  CHECK((count("a") == 1 && count("b") == 1));

  REQUIRE(sqlite3_exec(other, "DROP TRIGGER reject_log; BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
  const auto start = std::chrono::steady_clock::now();
  db->log_read("recall", "", "q=x hits=3", {"a", "b", "c"});
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(9)); // the busy timeout is 5s
  CHECK(count("a") == 1);
  sqlite3_close(other);
}

static void supersede(Database& db, const char* newer, const char* older, const char* reason) {
  db.insert_edge({newer, older, EdgeType::supersedes, 1, {{"reason", reason}}, time_util::now_utc()});
}

// Upstream 69a25f6f.
TEST_CASE("removing the middle of a supersession chain keeps the oldest superseded") {
  for (const bool prune : {false, true}) {
    INFO((prune ? "auto-prune" : "forget"));
    TempDir dir;
    auto db = Database::open_readwrite(dir.string());
    for (const auto& [id, importance] : std::map<std::string, int>{{"oldest", 4}, {"middle", 1}, {"newest", 4}}) {
      auto ins = make_insight(id);
      ins.importance = importance;
      db->insert_insight(ins);
    }
    supersede(*db, "middle", "oldest", "first");
    supersede(*db, "newest", "middle", "second");
    if (prune) {
      setenv("MNEMON_AUTO_PRUNE_MIN_AGE", "0", 1);
      CHECK(db->auto_prune(2, {}) == 1);
      unsetenv("MNEMON_AUTO_PRUNE_MIN_AGE");
    } else {
      db->soft_delete_insight("middle");
    }
    CHECK_FALSE(db->get_insight_by_id("middle"));
    CHECK(db->get_superseded_ids() == std::unordered_set<std::string>{"oldest"});
  }
}

TEST_CASE("rewiring a chain keeps an explicit link and adds no self edge") {
  TempDir dir;
  auto db = Database::open_readwrite(dir.string());
  for (const char* id : {"oldest", "middle", "newest"}) {
    db->insert_insight(make_insight(id));
  }
  supersede(*db, "middle", "oldest", "first");
  supersede(*db, "oldest", "middle", "contradiction");
  supersede(*db, "newest", "middle", "second");
  supersede(*db, "newest", "oldest", "explicit");
  db->soft_delete_insight("middle");
  const auto edges = db->get_all_edges();
  REQUIRE(edges.size() == 1);
  CHECK((edges[0].source_id == "newest" && edges[0].target_id == "oldest"));
  CHECK(edges[0].metadata.at("reason") == "explicit");
}

// Upstream 6a7f6da4.
TEST_CASE("forget rolls back when rewiring a chain fails") {
  for (const std::string event : {"INSERT", "DELETE"}) {
    INFO(event);
    TempDir dir;
    auto db = Database::open_readwrite(dir.string());
    for (const char* id : {"oldest", "middle", "newest"}) {
      db->insert_insight(make_insight(id));
    }
    supersede(*db, "middle", "oldest", "first");
    supersede(*db, "newest", "middle", "second");
    sqlite3* other = nullptr;
    REQUIRE(sqlite3_open((dir.path / "mnemon.db").string().c_str(), &other) == SQLITE_OK);
    const auto exec = [&](const std::string& sql) {
      REQUIRE(sqlite3_exec(other, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    exec("CREATE TRIGGER reject_edge BEFORE " + event + " ON edges BEGIN SELECT RAISE(ABORT, 'edge failure'); END");
    CHECK_THROWS(db->soft_delete_insight("middle"));
    CHECK(db->get_insight_by_id("middle"));
    CHECK(db->get_all_edges().size() == 2);
    exec("DROP TRIGGER reject_edge");
    sqlite3_close(other);
    db->in_transaction([&] { db->soft_delete_insight("middle"); });
    CHECK(db->get_all_edges().size() == 1);
    CHECK(db->get_superseded_ids().contains("oldest"));
  }
}
