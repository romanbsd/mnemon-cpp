// SQLite persistence: schema/migrations, MAGMA edges, oplog, embeddings, retention/GC.
// One connection per process; WAL for read-write. Read-only uses file URI immutable=1 (no -wal/-shm writes on RO mounts);
// application-level skips still apply for access log, EI refresh, oplog.
#include "db.hpp"

#include "model_json.hpp"
#include "time_util.hpp"
#include "vector_math.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <cctype>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;

namespace mnemon {

static constexpr int kTransactionBeginAttempts = 5;
static constexpr int kOplogTrimInterval = 100;
static constexpr int kEmbeddingFloat32UserVersion = 1;

static void update_active_insight(sqlite3* db, const char* sql, const std::string& id) {
  std::string now = time_util::rfc3339_utc(time_util::now_utc());
  Statement st(db, sql);
  st.bind_text(1, now);
  st.bind_text(2, now);
  st.bind_text(3, id);
  st.step();
  if (sqlite3_changes(db) == 0) {
    throw std::runtime_error("insight " + id + " not found or already deleted");
  }
}

// Attempts to decode `bytes` as a legacy little-endian float64 embedding blob,
// returning std::nullopt if the length isn't a multiple of 8 or any decoded
// value is implausible for an embedding (NaN, Inf, or magnitude over 1e6).
// The plausibility check matters because reinterpreting an already-migrated
// float32 blob's bits as float64 yields such values with overwhelming
// probability — a vector that "looks normal" is almost certainly genuine
// legacy data, and one that doesn't must be left untouched rather than
// silently re-encoded as garbage. Values are validated as float64 before the
// narrowing cast to float so an out-of-range magnitude (e.g. MaxFloat64)
// can't produce an undefined float32 conversion.
static std::optional<std::vector<float>> try_decode_legacy_embedding(const void* data, size_t bytes) {
  if (!data || bytes == 0 || bytes % sizeof(uint64_t) != 0) {
    return std::nullopt;
  }
  const size_t n = bytes / sizeof(uint64_t);
  std::vector<float> v(n);
  const char* cptr = static_cast<const char*>(data);
  for (size_t i = 0; i < n; ++i) {
    uint64_t bits;
    std::memcpy(&bits, cptr + i * sizeof(uint64_t), sizeof(uint64_t));
    if constexpr (std::endian::native == std::endian::big) {
      bits = std::byteswap(bits);
    }
    double d = std::bit_cast<double>(bits);
    if (!std::isfinite(d) || std::fabs(d) > 1e6) {
      return std::nullopt;
    }
    v[i] = static_cast<float>(d);
  }
  return v;
}

// Read-only mounts (e.g. chmod -R a-w): WAL mode would open/create -wal/-shm next to the DB; that requires
// write access. Open via URI with immutable=1 so SQLite uses only the main db file (parity with Go OpenReadOnly
// using journal_mode OFF). Recent data present only in an uncheckpointed WAL may not be visible.
static std::string pct_encode_uri_path(std::string_view s) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
        c == '_' || c == '~' || c == '/') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0xf];
    }
  }
  return out;
}

static std::string sqlite_readonly_uri(const fs::path& dbpath) {
  fs::path abs = fs::absolute(dbpath);
  std::string p = abs.generic_string();
#if defined(_WIN32)
  if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
    p.insert(p.begin(), '/');
  }
#endif
  if (p.empty() || p[0] != '/') {
    throw std::runtime_error("sqlite readonly uri: path must be absolute: " + abs.string());
  }
  return std::string("file://") + pct_encode_uri_path(p) + "?mode=ro&immutable=1";
}

static sqlite3* open_sqlite(const std::string& path, int flags, std::string_view error_context) {
  sqlite3* db = nullptr;
  int rc = sqlite3_open_v2(path.c_str(), &db, flags, nullptr);
  if (rc != SQLITE_OK) {
    std::string err = db ? sqlite3_errmsg(db) : "open";
    if (db) {
      sqlite3_close(db);
    }
    throw std::runtime_error(std::string(error_context) + ": " + err);
  }
  sqlite3_busy_timeout(db, 5000);
  return db;
}

// SQLITE_DONE/ROW are success for step(); everything else becomes an exception.
static void check_sqlite(int rc, sqlite3* db, const char* ctx) {
  if (rc == SQLITE_OK || rc == SQLITE_DONE || rc == SQLITE_ROW) {
    return;
  }
  const char* msg = db ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
  throw std::runtime_error(std::string(ctx) + ": " + (msg ? msg : "sqlite error"));
}

static std::vector<std::string> parse_string_array(const std::string& encoded) {
  std::vector<std::string> values;
  auto json = nlohmann::json::parse(encoded, nullptr, false);
  if (!json.is_array()) {
    return values;
  }
  values.reserve(json.size());
  for (const auto& value : json) {
    if (value.is_string()) {
      values.push_back(value.get<std::string>());
    }
  }
  return values;
}

Statement::Statement(sqlite3* db, const char* sql) {
  const char* tail = nullptr;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt_, &tail);
  check_sqlite(rc, db, "prepare");
}

Statement::~Statement() {
  if (stmt_) {
    sqlite3_finalize(stmt_);
  }
}

void Statement::bind_int(int idx, int v) {
  check_sqlite(sqlite3_bind_int(stmt_, idx, v), sqlite3_db_handle(stmt_), "bind_int");
}

void Statement::bind_int64(int idx, int64_t v) {
  check_sqlite(sqlite3_bind_int64(stmt_, idx, v), sqlite3_db_handle(stmt_), "bind_int64");
}

void Statement::bind_double(int idx, double v) {
  check_sqlite(sqlite3_bind_double(stmt_, idx, v), sqlite3_db_handle(stmt_), "bind_double");
}

void Statement::bind_text(int idx, const std::string& s) {
  check_sqlite(sqlite3_bind_text(stmt_, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT),
               sqlite3_db_handle(stmt_), "bind_text");
}

void Statement::bind_blob(int idx, const void* data, size_t len) {
  check_sqlite(sqlite3_bind_blob(stmt_, idx, data, static_cast<int>(len), SQLITE_TRANSIENT),
               sqlite3_db_handle(stmt_), "bind_blob");
}

void Statement::bind_null(int idx) {
  check_sqlite(sqlite3_bind_null(stmt_, idx), sqlite3_db_handle(stmt_), "bind_null");
}

bool Statement::step() {
  int rc = sqlite3_step(stmt_);
  if (rc == SQLITE_ROW) {
    return true;
  }
  if (rc == SQLITE_DONE) {
    return false;
  }
  check_sqlite(rc, sqlite3_db_handle(stmt_), "step");
  return false;
}

std::string Statement::column_text(int idx) {
  const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, idx));
  if (!t) {
    return {};
  }
  return std::string(t, static_cast<size_t>(sqlite3_column_bytes(stmt_, idx)));
}

int Statement::column_int(int idx) {
  return sqlite3_column_int(stmt_, idx);
}

int64_t Statement::column_int64(int idx) {
  return sqlite3_column_int64(stmt_, idx);
}

double Statement::column_double(int idx) {
  return sqlite3_column_double(stmt_, idx);
}

const void* Statement::column_blob(int idx) {
  return sqlite3_column_blob(stmt_, idx);
}

int Statement::column_bytes(int idx) {
  return sqlite3_column_bytes(stmt_, idx);
}

bool Statement::column_null(int idx) {
  return sqlite3_column_type(stmt_, idx) == SQLITE_NULL;
}

void Statement::reset() {
  sqlite3_reset(stmt_);
}

// --- Database ---

Database::Database(sqlite3* h, std::string path, bool readonly) : db_(h), path_(std::move(path)), readonly_(readonly) {}

Database::~Database() {
  if (db_) {
    sqlite3_close(db_);
  }
}

void Database::exec_sql(const char* sql) {
  char* err = nullptr;
  int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::string m = err ? err : "exec";
    sqlite3_free(err);
    throw std::runtime_error(m);
  }
}

static void exec_begin_immediate_with_retry(sqlite3* db, int attempts) {
  for (int attempt = 0; attempt < attempts; ++attempt) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, &err);
    if (rc == SQLITE_OK) {
      return;
    }
    std::string msg = err ? err : sqlite3_errmsg(db);
    sqlite3_free(err);
    if (rc != SQLITE_BUSY && rc != SQLITE_LOCKED) {
      throw std::runtime_error(msg);
    }
    if (attempt + 1 == attempts) {
      throw std::runtime_error("begin transaction: " + msg);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25 * (attempt + 1)));
  }
}

// Cold reads skip a syscall and a copy per page.
static constexpr const char* kMmapPragma = "PRAGMA mmap_size=268435456;";

std::unique_ptr<Database> Database::open_readwrite(const std::string& data_dir) {
  fs::create_directories(data_dir);
  std::string dbpath = (fs::path(data_dir) / "mnemon.db").string();
  sqlite3* h = open_sqlite(dbpath, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, "open database");
  auto db = std::unique_ptr<Database>(new Database(h, dbpath, false));
  db->exec_sql("PRAGMA journal_mode=WAL;");
  db->exec_sql("PRAGMA foreign_keys=ON;");
  db->exec_sql(kMmapPragma);
  db->migrate();
  return db;
}

std::unique_ptr<Database> Database::open_readonly(const std::string& data_dir) {
  fs::path dbpath = fs::path(data_dir) / "mnemon.db";
  if (!fs::exists(dbpath)) {
    throw std::runtime_error("database not found: " + dbpath.string());
  }
  std::string uri = sqlite_readonly_uri(dbpath);
  sqlite3* h = open_sqlite(uri, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, "open readonly database");
  auto db = std::unique_ptr<Database>(new Database(h, dbpath.string(), true));
  db->exec_sql("PRAGMA foreign_keys=ON;");
  db->exec_sql(kMmapPragma);
  return db;
}

static void add_column_ignore_dup(sqlite3* db, const char* stmt) {
  char* err = nullptr;
  int rc = sqlite3_exec(db, stmt, nullptr, nullptr, &err);
  if (rc == SQLITE_OK) {
    return;
  }
  std::string msg = err ? err : "";
  sqlite3_free(err);
  if (msg.find("duplicate column") != std::string::npos) {
    return;
  }
  throw std::runtime_error(msg);
}

// Reports whether the edges CHECK constraint accepts edge_type, by inserting a
// probe row that is always rolled back.
//
// Callers must have foreign keys disabled: the probe's endpoints don't exist, so
// with enforcement on the insert fails on the FK and never tests the CHECK.
// Random ids in a rolled-back transaction avoid a probe row colliding with
// caller-supplied ids or surviving a crash mid-migration.
bool Database::edges_admit_type(const char* edge_type) {
  exec_sql("BEGIN");
  const std::string sql = std::string("INSERT INTO edges VALUES ('__probe_'||hex(randomblob(8)),"
                                      "'__probe_'||hex(randomblob(8)),'") +
                          edge_type + "',0,'{}',datetime('now'))";
  const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr);
  const int extended = sqlite3_extended_errcode(db_);
  const std::string message = sqlite3_errmsg(db_);
  if (!sqlite3_get_autocommit(db_)) { // a failed statement may already have rolled back
    exec_sql("ROLLBACK");
  }
  if (rc == SQLITE_OK) {
    return true;
  }
  // Only a CHECK failure means an old constraint. A trigger, lock or I/O error
  // must not be taken as permission to rebuild the table.
  if (extended != SQLITE_CONSTRAINT_CHECK) {
    throw std::runtime_error(std::string("add supersedes edge type: probe ") + edge_type + " edge type: " + message);
  }
  return false;
}

// SQLite cannot alter a CHECK in place, so copy every row into a fresh table.
// Orphaned edges are copied verbatim rather than filtered out: dropping them
// would be a silent data deletion.
void Database::rebuild_edges_table() {
  exec_sql("ALTER TABLE edges RENAME TO edges_old");
  exec_sql(
      "CREATE TABLE edges ("
      "source_id   TEXT NOT NULL,"
      "target_id   TEXT NOT NULL,"
      "edge_type   TEXT NOT NULL CHECK(edge_type IN ('temporal','semantic','causal','entity','supersedes')),"
      "weight      REAL DEFAULT 1.0,"
      "metadata    TEXT DEFAULT '{}',"
      "created_at  TEXT NOT NULL,"
      "PRIMARY KEY (source_id, target_id, edge_type),"
      "FOREIGN KEY (source_id) REFERENCES insights(id) ON DELETE CASCADE,"
      "FOREIGN KEY (target_id) REFERENCES insights(id) ON DELETE CASCADE"
      ")");
  exec_sql("INSERT INTO edges SELECT * FROM edges_old");
  exec_sql("DROP TABLE edges_old");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_edges_type ON edges(edge_type)");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_edges_source_type ON edges(source_id, edge_type)");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_edges_target_type ON edges(target_id, edge_type)");
}

// Bring the edges CHECK up to date: drop the removed 'narrative' type and admit
// 'supersedes'. One rebuild covers both.
//
// Foreign keys are disabled around the probes and the rebuild (a dangling edge
// must not abort the copy). The PRAGMA is a no-op inside a transaction, so it is
// toggled outside one.
void Database::migrate_edge_types() {
  exec_sql("PRAGMA foreign_keys=OFF");
  try {
    const bool supersedes = edges_admit_type("supersedes");
    const bool narrative = edges_admit_type("narrative");
    if (narrative || !supersedes) {
      in_transaction([&] {
        if (narrative) {
          exec_sql("DELETE FROM edges WHERE edge_type = 'narrative'");
        }
        rebuild_edges_table();
      });
    }
  } catch (...) {
    exec_sql("PRAGMA foreign_keys=ON");
    throw;
  }
  exec_sql("PRAGMA foreign_keys=ON");
}

// One-time rewrite of legacy little-endian float64 embedding blobs (8 bytes/dim)
// to float32 (4 bytes/dim — half the storage, ample precision for cosine
// ranking). Gated by PRAGMA user_version so it runs exactly once per database;
// new and already-migrated databases write float32 directly via serialize_vector.
void Database::migrate_embeddings_to_float32() {
  Statement uv(db_, "PRAGMA user_version");
  uv.step();
  if (uv.column_int(0) >= kEmbeddingFloat32UserVersion) {
    return;
  }

  in_transaction([&] {
    struct MigratedEmbedding {
      std::string id;
      std::vector<uint8_t> blob;
    };
    std::vector<MigratedEmbedding> migrated;
    {
      Statement st(db_, "SELECT id, embedding FROM insights WHERE embedding IS NOT NULL");
      while (st.step()) {
        std::string id = st.column_text(0);
        const void* p = st.column_blob(1);
        int n = st.column_bytes(1);
        auto vec = try_decode_legacy_embedding(p, static_cast<size_t>(n));
        if (!vec) {
          // Not a parseable legacy float64 blob (empty, malformed, or already
          // float32) — leave it untouched. Aborting the whole migration over
          // one bad row would permanently block the database from opening,
          // and re-encoding non-legacy data here would silently corrupt it.
          std::cerr << "mnemon: skipping float32 migration for insight " << id
                    << ": embedding is not a legacy float64 vector (" << n << " bytes)\n";
          continue;
        }
        migrated.push_back({std::move(id), serialize_vector(*vec)});
      }
    }
    for (const auto& m : migrated) {
      Statement up(db_, "UPDATE insights SET embedding = ? WHERE id = ?");
      up.bind_blob(1, m.blob.data(), m.blob.size());
      up.bind_text(2, m.id);
      up.step();
    }
    exec_sql(("PRAGMA user_version = " + std::to_string(kEmbeddingFloat32UserVersion)).c_str());
  });
}

// Idempotent DDL: base tables + incremental ALTERs; narrative edge/category cleanup matches Go migrations.
void Database::migrate() {
  const char* schema = R"SQL(
CREATE TABLE IF NOT EXISTS insights (
    id          TEXT PRIMARY KEY,
    content     TEXT NOT NULL,
    category    TEXT DEFAULT 'general',
    importance  INTEGER DEFAULT 3,
    tags        TEXT DEFAULT '[]',
    entities    TEXT DEFAULT '[]',
    source      TEXT DEFAULT 'user',
    access_count INTEGER DEFAULT 0,
    stored_at   TEXT,
    created_at  TEXT NOT NULL,
    updated_at  TEXT NOT NULL,
    deleted_at  TEXT
);

CREATE TABLE IF NOT EXISTS edges (
    source_id   TEXT NOT NULL,
    target_id   TEXT NOT NULL,
    edge_type   TEXT NOT NULL CHECK(edge_type IN ('temporal','semantic','causal','entity','supersedes')),
    weight      REAL DEFAULT 1.0,
    metadata    TEXT DEFAULT '{}',
    created_at  TEXT NOT NULL,
    PRIMARY KEY (source_id, target_id, edge_type),
    FOREIGN KEY (source_id) REFERENCES insights(id) ON DELETE CASCADE,
    FOREIGN KEY (target_id) REFERENCES insights(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_insights_category    ON insights(category);
CREATE INDEX IF NOT EXISTS idx_insights_deleted     ON insights(deleted_at);
-- Match the active read paths so LIMIT does not sort every matching row. These
-- replace the single-column indexes; idx_insights_deleted still serves counts
-- that include deleted rows.
CREATE INDEX IF NOT EXISTS idx_insights_active_created ON insights(deleted_at, created_at DESC) WHERE deleted_at IS NULL;
CREATE INDEX IF NOT EXISTS idx_insights_active_source_created ON insights(source, created_at) WHERE deleted_at IS NULL;
CREATE INDEX IF NOT EXISTS idx_insights_active_ranked ON insights(deleted_at, importance DESC, created_at DESC) WHERE deleted_at IS NULL;
DROP INDEX IF EXISTS idx_insights_importance;
DROP INDEX IF EXISTS idx_insights_created;
DROP INDEX IF EXISTS idx_insights_source;
CREATE INDEX IF NOT EXISTS idx_edges_type           ON edges(edge_type);
CREATE INDEX IF NOT EXISTS idx_edges_source_type    ON edges(source_id, edge_type);
CREATE INDEX IF NOT EXISTS idx_edges_target_type    ON edges(target_id, edge_type);

CREATE TABLE IF NOT EXISTS oplog (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    operation   TEXT NOT NULL,
    insight_id  TEXT,
    detail      TEXT DEFAULT '',
    created_at  TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_oplog_created ON oplog(created_at);
)SQL";
  exec_sql(schema);

  add_column_ignore_dup(db_, "ALTER TABLE insights ADD COLUMN last_accessed_at      TEXT");
  add_column_ignore_dup(db_, "ALTER TABLE insights ADD COLUMN embedding             BLOB");
  add_column_ignore_dup(db_, "ALTER TABLE insights ADD COLUMN effective_importance  REAL DEFAULT 0.5");

  // Retention grace is based on when a row entered this store, not its historical
  // event time. Existing rows predate that distinction, so their created_at is
  // the least surprising backfill. The column stays nullable for compatibility
  // with external sync/import tools that write legacy rows.
  add_column_ignore_dup(db_, "ALTER TABLE insights ADD COLUMN stored_at TEXT");
  exec_sql("UPDATE insights SET stored_at = created_at WHERE stored_at IS NULL OR stored_at = ''");
  // Keep legacy/external writers safe when they omit the new column. SQLite
  // cannot add a column with a non-constant CURRENT_TIMESTAMP default during
  // migration, so a trigger supplies the physical insertion time instead.
  exec_sql(R"SQL(
CREATE TRIGGER IF NOT EXISTS set_insight_stored_at
AFTER INSERT ON insights
WHEN NEW.stored_at IS NULL OR NEW.stored_at = ''
BEGIN
    UPDATE insights
    SET stored_at = strftime('%Y-%m-%dT%H:%M:%SZ', 'now')
    WHERE id = NEW.id;
END)SQL");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_insights_stored ON insights(stored_at)");

  migrate_embeddings_to_float32();

  exec_sql("CREATE INDEX IF NOT EXISTS idx_insights_effective_imp ON insights(effective_importance)");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_prune_candidates ON insights(deleted_at, importance, access_count, effective_importance)");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_prune_age_candidates ON insights(deleted_at, importance, access_count, stored_at, effective_importance)");

  migrate_edge_types();

  // Recall reads every edge of each visited node. The covering indexes answer
  // that without touching the table and replace the single-column ones; the
  // partial index holds only supersedes edges for recall's staleness check.
  // Runs after migrate_edge_types because a table rebuild drops the indexes.
  exec_sql("CREATE INDEX IF NOT EXISTS idx_edges_source_cover ON edges(source_id, target_id, edge_type, weight)");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_edges_target_cover ON edges(target_id, source_id, edge_type, weight)");
  exec_sql("CREATE INDEX IF NOT EXISTS idx_edges_supersedes ON edges(target_id, source_id) "
           "WHERE edge_type = 'supersedes'");
  exec_sql("DROP INDEX IF EXISTS idx_edges_source");
  exec_sql("DROP INDEX IF EXISTS idx_edges_target");

  // Legacy content used category "narrative"; soft-delete those rows (no longer a valid category).
  Statement st(db_, "SELECT COUNT(*) FROM insights WHERE category = 'narrative' AND deleted_at IS NULL");
  st.step();
  int n = st.column_int(0);
  if (n > 0) {
    exec_sql("UPDATE insights SET deleted_at = datetime('now') WHERE category = 'narrative' AND deleted_at IS NULL");
  }
}

// Re-entrant depth counter: nested callers share one BEGIN/COMMIT pair.
void Database::in_transaction(std::function<void()> fn, int busy_attempts) {
  const bool outermost = tx_depth_ == 0;
  if (outermost) {
    exec_begin_immediate_with_retry(db_, busy_attempts > 0 ? busy_attempts : kTransactionBeginAttempts);
  }
  ++tx_depth_;
  bool depth_decremented = false;
  try {
    fn();
    --tx_depth_;
    depth_decremented = true;
    if (outermost) {
      exec_sql("COMMIT;");
    }
  } catch (...) {
    if (!depth_decremented) {
      --tx_depth_;
    }
    if (outermost) {
      try {
        exec_sql("ROLLBACK;");
      } catch (...) {
      }
    }
    throw;
  }
}

Insight Database::scan_insight_row(Statement& st) {
  Insight i;
  i.id = st.column_text(0);
  i.content = st.column_text(1);
  i.category = st.column_text(2);
  i.importance = st.column_int(3);
  std::string tags = st.column_text(4);
  std::string ents = st.column_text(5);
  i.source = st.column_text(6);
  i.access_count = st.column_int(7);
  i.created_at = time_util::parse_rfc3339(st.column_text(8));
  i.updated_at = time_util::parse_rfc3339(st.column_text(9));
  if (!st.column_null(10) && !st.column_text(10).empty()) {
    i.deleted_at = time_util::parse_rfc3339(st.column_text(10));
  }
  i.tags = parse_string_array(tags);
  i.entities = parse_string_array(ents);
  return i;
}

std::vector<Insight> Database::scan_insight_rows(Statement& st) {
  std::vector<Insight> rows;
  while (st.step()) {
    rows.push_back(scan_insight_row(st));
  }
  return rows;
}

Edge Database::scan_edge_row(Statement& st) {
  Edge e;
  e.source_id = st.column_text(0);
  e.target_id = st.column_text(1);
  auto et = parse_edge_type(st.column_text(2));
  if (!et) {
    throw std::runtime_error("bad edge type");
  }
  e.edge_type = *et;
  e.weight = st.column_double(3);
  parse_metadata(st.column_text(4), e.metadata);
  e.created_at = time_util::parse_rfc3339(st.column_text(5));
  return e;
}

std::vector<Edge> Database::scan_edge_rows(Statement& st) {
  std::vector<Edge> rows;
  while (st.step()) {
    rows.push_back(scan_edge_row(st));
  }
  return rows;
}

void Database::insert_insight(const Insight& i) {
  nlohmann::json tj = i.tags;
  nlohmann::json ej = i.entities;
  Statement st(db_,
               "INSERT INTO insights (id, content, category, importance, tags, entities, source, access_count, "
               "stored_at, created_at, updated_at) VALUES (?,?,?,?,?,?,?,?,?,?,?)");
  st.bind_text(1, i.id);
  st.bind_text(2, i.content);
  st.bind_text(3, i.category);
  st.bind_int(4, i.importance);
  st.bind_text(5, tj.dump());
  st.bind_text(6, ej.dump());
  st.bind_text(7, i.source);
  st.bind_int(8, i.access_count);
  st.bind_text(9, time_util::rfc3339_utc(time_util::now_utc()));
  st.bind_text(10, time_util::rfc3339_utc(i.created_at));
  st.bind_text(11, time_util::rfc3339_utc(i.updated_at));
  st.step();
}

std::optional<Insight> Database::get_insight_by_id(const std::string& id) {
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, "
               "updated_at, deleted_at FROM insights WHERE id = ? AND deleted_at IS NULL");
  st.bind_text(1, id);
  if (!st.step()) {
    return std::nullopt;
  }
  return scan_insight_row(st);
}

std::optional<Insight> Database::get_insight_by_id_include_deleted(const std::string& id) {
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, "
               "updated_at, deleted_at FROM insights WHERE id = ?");
  st.bind_text(1, id);
  if (!st.step()) {
    return std::nullopt;
  }
  return scan_insight_row(st);
}

std::vector<Insight> Database::query_insights(const QueryFilter& f) {
  std::string q = "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, "
                  "updated_at, deleted_at FROM insights WHERE deleted_at IS NULL";
  std::vector<std::string> binds;
  if (!f.keyword.empty()) {
    q += " AND content LIKE ?";
    binds.push_back("%" + f.keyword + "%");
  }
  if (!f.category.empty()) {
    q += " AND category = ?";
    binds.push_back(f.category);
  }
  if (!f.source.empty()) {
    q += " AND source = ?";
    binds.push_back(f.source);
  }
  q += " ORDER BY importance DESC, created_at DESC LIMIT ?";
  Statement st(db_, q.c_str());
  int idx = 1;
  for (const auto& b : binds) {
    st.bind_text(idx++, b);
  }
  int lim = f.limit > 0 ? f.limit : 20;
  st.bind_int(idx, lim);
  return scan_insight_rows(st);
}

void Database::soft_delete_insight(const std::string& id) {
  in_transaction([&] {
    update_active_insight(db_, "UPDATE insights SET deleted_at = ?, updated_at = ? "
                               "WHERE id = ? AND deleted_at IS NULL",
                          id);
    delete_edges_by_node(id);
  });
}

void Database::update_entities(const std::string& id, const std::vector<std::string>& entities) {
  nlohmann::json ej = entities;
  Statement st(db_, "UPDATE insights SET entities = ?, updated_at = ? WHERE id = ?");
  st.bind_text(1, ej.dump());
  st.bind_text(2, time_util::rfc3339_utc(time_util::now_utc()));
  st.bind_text(3, id);
  st.step();
}

// Recall side-effect: bump access_count for ranking/EI. Read-only opens skip (no writes to the file).
void Database::increment_access_count(const std::string& id) {
  if (readonly_) {
    return;
  }
  Statement st(db_, "UPDATE insights SET access_count = access_count + 1, last_accessed_at = ? WHERE id = ?");
  st.bind_text(1, time_util::rfc3339_utc(time_util::now_utc()));
  st.bind_text(2, id);
  st.step();
}

// Spec parity: access_factor = max(1, log(1+access_count)); edge cap 5; half-life decay on kHalfLifeDays.
double Database::compute_effective_importance(int importance, int access_count, double days_since_access,
                                              int edge_count) {
  double base = 0.15;
  switch (importance) {
  case 5:
    base = 1.0;
    break;
  case 4:
    base = 0.8;
    break;
  case 3:
    base = 0.5;
    break;
  case 2:
    base = 0.3;
    break;
  default:
    base = 0.15;
    break;
  }
  double access_factor = std::log1p(static_cast<double>(access_count));
  if (access_factor < 1.0) {
    access_factor = 1.0;
  }
  double decay = std::pow(0.5, days_since_access / kHalfLifeDays);
  int ec = edge_count;
  if (ec > 5) {
    ec = 5;
  }
  double edge_factor = 1.0 + 0.1 * static_cast<double>(ec);
  return base * access_factor * decay * edge_factor;
}

bool Database::is_immune(int importance, int access_count) {
  return importance >= 4 || access_count >= 3;
}

// Recompute EI from live importance, access, staleness, and undirected edge degree (source + target counts).
std::pair<double, bool> Database::refresh_effective_importance(const std::string& id) {
  Statement st(db_,
               "SELECT importance, access_count, created_at, last_accessed_at FROM insights WHERE id = ? AND "
               "deleted_at IS NULL");
  st.bind_text(1, id);
  if (!st.step()) {
    return {0.0, false};
  }
  int imp = st.column_int(0);
  int ac = st.column_int(1);
  auto created = time_util::parse_rfc3339(st.column_text(2));
  TimePoint last_access = created;
  if (!st.column_null(3)) {
    last_access = time_util::parse_rfc3339(st.column_text(3));
  }
  double days = std::chrono::duration<double>(time_util::now_utc() - last_access).count() / 86400.0;

  Statement ec(
      db_, "SELECT (SELECT COUNT(*) FROM edges WHERE source_id = ?) + (SELECT COUNT(*) FROM edges WHERE target_id = ?)");
  ec.bind_text(1, id);
  ec.bind_text(2, id);
  ec.step();
  int edge_c = ec.column_int(0);

  double ei = compute_effective_importance(imp, ac, days, edge_c);
  if (!readonly_) {
    Statement up(db_, "UPDATE insights SET effective_importance = ? WHERE id = ?");
    up.bind_double(1, ei);
    up.bind_text(2, id);
    up.step();
  }
  return {ei, true};
}

// GC preview: recompute EI for all live rows, persist updates in one transaction, return low-EI non-immune rows.
std::tuple<std::vector<RetentionCandidate>, int> Database::get_retention_candidates(double threshold, int limit) {
  std::map<std::string, int> edge_counts;
  {
    Statement st(db_, "SELECT id, SUM(cnt) FROM ("
                       "SELECT source_id AS id, COUNT(*) AS cnt FROM edges GROUP BY source_id "
                       "UNION ALL "
                       "SELECT target_id AS id, COUNT(*) AS cnt FROM edges GROUP BY target_id "
                       ") GROUP BY id");
    while (st.step()) {
      edge_counts[st.column_text(0)] = st.column_int(1);
    }
  }

  // Re-query with last_accessed — simpler second pass
  struct Row {
    Insight ins;
    TimePoint last_access;
  };
  std::vector<Row> rows;
  {
    Statement st(db_, "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, "
                     "updated_at, deleted_at, last_accessed_at FROM insights WHERE deleted_at IS NULL");
    while (st.step()) {
      Row r;
      r.ins.id = st.column_text(0);
      r.ins.content = st.column_text(1);
      r.ins.category = st.column_text(2);
      r.ins.importance = st.column_int(3);
      std::string tags = st.column_text(4);
      std::string ents = st.column_text(5);
      r.ins.source = st.column_text(6);
      r.ins.access_count = st.column_int(7);
      r.ins.created_at = time_util::parse_rfc3339(st.column_text(8));
      r.ins.updated_at = time_util::parse_rfc3339(st.column_text(9));
      r.ins.tags = parse_string_array(tags);
      r.ins.entities = parse_string_array(ents);
      r.last_access = r.ins.created_at;
      if (!st.column_null(11)) {
        r.last_access = time_util::parse_rfc3339(st.column_text(11));
      }
      rows.push_back(std::move(r));
    }
  }

  auto now = time_util::now_utc();
  std::vector<RetentionCandidate> candidates;
  std::vector<std::pair<std::string, double>> ei_updates;
  for (const auto& r : rows) {
    double days = std::chrono::duration<double>(now - r.last_access).count() / 86400.0;
    int ec = edge_counts[r.ins.id];
    double ei = compute_effective_importance(r.ins.importance, r.ins.access_count, days, ec);
    bool immune = is_immune(r.ins.importance, r.ins.access_count);
    ei_updates.push_back({r.ins.id, ei});
    if (ei < threshold && !immune) {
      RetentionCandidate c;
      c.insight = r.ins;
      c.effective_importance = ei;
      c.days_since_access = days;
      c.edge_count = ec;
      c.immune = immune;
      candidates.push_back(std::move(c));
    }
  }
  // Persist refreshed EI for every scanned row in one transaction; rollback on any statement failure.
  if (!ei_updates.empty() && !readonly_) {
    try {
      in_transaction([&] {
        for (const auto& u : ei_updates) {
          Statement up(db_, "UPDATE insights SET effective_importance = ? WHERE id = ?");
          up.bind_double(1, u.second);
          up.bind_text(2, u.first);
          up.step();
        }
      });
    } catch (const std::exception& ex) {
      std::cerr << "warning: batch EI update failed, rolled back: " << ex.what() << "\n";
    }
  }

  std::sort(candidates.begin(), candidates.end(),
            [](const RetentionCandidate& a, const RetentionCandidate& b) { return a.effective_importance < b.effective_importance; });
  int total = static_cast<int>(rows.size());
  if (limit > 0 && static_cast<int>(candidates.size()) > limit) {
    candidates.resize(static_cast<size_t>(limit));
  }
  return {candidates, total};
}

int max_insights_limit() {
  const char* raw = std::getenv("MNEMON_MAX_INSIGHTS");
  if (!raw) {
    return kMaxInsights;
  }
  std::string s(raw);
  // trim surrounding whitespace
  auto notspace = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), notspace));
  s.erase(std::find_if(s.rbegin(), s.rend(), notspace).base(), s.end());
  if (s.empty()) {
    return kMaxInsights;
  }
  size_t pos = 0;
  int n = 0;
  try {
    n = std::stoi(s, &pos);
  } catch (const std::exception&) {
    std::cerr << "warning: invalid MNEMON_MAX_INSIGHTS \"" << s << "\" (ignored)\n";
    return kMaxInsights;
  }
  if (pos != s.size()) {
    std::cerr << "warning: invalid MNEMON_MAX_INSIGHTS \"" << s << "\" (ignored)\n";
    return kMaxInsights;
  }
  if (n <= 0) {
    return kMaxInsightsUnlimited;
  }
  return n;
}

namespace {

// Formats a whole-second duration the way Go's time.Duration.String() does for
// the values we emit: "0s", "30s", "5m0s", "24h0m0s". Used only for oplog detail.
std::string format_go_duration(long seconds) {
  if (seconds == 0) {
    return "0s";
  }
  bool neg = seconds < 0;
  long s = neg ? -seconds : seconds;
  long h = s / 3600;
  long m = (s % 3600) / 60;
  long sec = s % 60;
  std::string out;
  if (h > 0) {
    out = std::to_string(h) + "h" + std::to_string(m) + "m" + std::to_string(sec) + "s";
  } else if (m > 0) {
    out = std::to_string(m) + "m" + std::to_string(sec) + "s";
  } else {
    out = std::to_string(sec) + "s";
  }
  return neg ? "-" + out : out;
}

// Parses MNEMON_AUTO_PRUNE_MIN_AGE: an integer day suffix ("7d") or a Go-style
// h/m/s duration ("24h", "30m", "1h30m", "0"). Returns false on invalid or
// negative input.
bool parse_auto_prune_min_age(const std::string& raw, long& out_seconds) {
  std::string s;
  for (char c : raw) {
    s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (s.empty()) {
    return false;
  }
  if (s.back() == 'd') {
    std::string num = s.substr(0, s.size() - 1);
    try {
      size_t pos = 0;
      long long days = std::stoll(num, &pos);
      if (pos != num.size() || days < 0) {
        return false;
      }
      if (days > (9223372036854775807LL / 86400)) {
        return false;
      }
      out_seconds = static_cast<long>(days * 86400);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }
  if (s == "0") {
    out_seconds = 0;
    return true;
  }
  // Go-style h/m/s: sequence of <integer><unit>. No sub-second units needed.
  long total = 0;
  size_t i = 0;
  bool any = false;
  while (i < s.size()) {
    if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
      return false;
    }
    long long num = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
      num = num * 10 + (s[i] - '0');
      ++i;
      if (num > 9223372036854775LL) {
        return false;
      }
    }
    if (i >= s.size()) {
      return false; // trailing number with no unit
    }
    char unit = s[i++];
    long mult = 0;
    if (unit == 'h') {
      mult = 3600;
    } else if (unit == 'm') {
      mult = 60;
    } else if (unit == 's') {
      mult = 1;
    } else {
      return false;
    }
    total += static_cast<long>(num) * mult;
    any = true;
  }
  if (!any) {
    return false;
  }
  out_seconds = total;
  return true;
}

} // namespace

long auto_prune_min_age_seconds() {
  const char* raw = std::getenv("MNEMON_AUTO_PRUNE_MIN_AGE");
  if (!raw) {
    return kDefaultAutoPruneMinAgeSeconds;
  }
  std::string s(raw);
  auto notspace = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), notspace));
  s.erase(std::find_if(s.rbegin(), s.rend(), notspace).base(), s.end());
  if (s.empty()) {
    return kDefaultAutoPruneMinAgeSeconds;
  }
  long parsed = 0;
  if (!parse_auto_prune_min_age(s, parsed)) {
    std::cerr << "warning: invalid MNEMON_AUTO_PRUNE_MIN_AGE \"" << s << "\" (using "
              << format_go_duration(kDefaultAutoPruneMinAgeSeconds) << ")\n";
    return kDefaultAutoPruneMinAgeSeconds;
  }
  return parsed;
}

int Database::auto_prune(int max_insights, const std::vector<std::string>& exclude_ids) {
  return static_cast<int>(auto_prune_with_result(max_insights, exclude_ids, "").size());
}

std::vector<std::string> Database::auto_prune_with_result(int max_insights,
                                                          const std::vector<std::string>& exclude_ids,
                                                          const std::string& trigger_insight_id) {
  const long min_age = auto_prune_min_age_seconds();
  const std::string min_age_str = format_go_duration(min_age);
  std::vector<std::string> pruned_ids;
  auto run = [&] {
    Statement ct(db_, "SELECT COUNT(*) FROM insights WHERE deleted_at IS NULL");
    ct.step();
    int total = ct.column_int(0);
    if (total <= max_insights) {
      return;
    }
    int excess = total - max_insights;
    if (excess > kPruneBatchSize) {
      excess = kPruneBatchSize;
    }
    std::string q = "SELECT id FROM insights WHERE deleted_at IS NULL AND importance < 4 AND access_count < 3 ";
    if (!exclude_ids.empty()) {
      q += "AND id NOT IN (";
      for (size_t i = 0; i < exclude_ids.size(); ++i) {
        if (i) {
          q += ",";
        }
        q += "?";
      }
      q += ") ";
    }
    // Protect newborn insights: only rows whose store-entry time is at or before
    // the grace cutoff are eligible. Deterministic tie-break for stable pruning.
    q += "AND julianday(COALESCE(stored_at, created_at)) <= julianday(?) ";
    q += "ORDER BY effective_importance ASC, created_at ASC, id ASC LIMIT ?";
    Statement st(db_, q.c_str());
    int bi = 1;
    for (const auto& e : exclude_ids) {
      st.bind_text(bi++, e);
    }
    // now - min_age, computed here so the just-inserted trigger row (stored now)
    // is excluded under the default grace but eligible when min_age is 0.
    std::string cutoff = time_util::rfc3339_utc(time_util::now_utc() - std::chrono::seconds(min_age));
    st.bind_text(bi++, cutoff);
    st.bind_int(bi, excess);
    std::vector<std::string> ids;
    while (st.step()) {
      ids.push_back(st.column_text(0));
    }
    std::string now = time_util::rfc3339_utc(time_util::now_utc());
    for (const auto& id : ids) {
      Statement u(db_, "UPDATE insights SET deleted_at = ?, updated_at = ? WHERE id = ? AND deleted_at IS NULL");
      u.bind_text(1, now);
      u.bind_text(2, now);
      u.bind_text(3, id);
      u.step();
      if (sqlite3_changes(db_) > 0) {
        delete_edges_by_node(id);
        // Auto-prune is the only destructive path that leaves no trace otherwise —
        // every other write the CLI makes (remember, forget, link, import, embed)
        // records an oplog entry. The audit must commit with the deletion, so use
        // the transactional record_op (throws to roll back on failure).
        std::string detail = "auto-prune: over capacity (active=" + std::to_string(total) +
                             ", max=" + std::to_string(max_insights) + ", min_age=" + min_age_str + ")";
        if (!trigger_insight_id.empty()) {
          detail += " trigger=" + trigger_insight_id;
        }
        record_op("prune", id, detail);
        pruned_ids.push_back(id);
      }
    }
  };
  if (tx_depth_ > 0) {
    run();
  } else {
    in_transaction(run);
  }
  return pruned_ids;
}

// Recall updates access counters on every hit, which scatters table pages across
// the file and makes a cold recall read at random-I/O speed. VACUUM restores
// table order; it needs an exclusive lock and briefly doubles disk usage.
std::pair<int64_t, int64_t> Database::compact() {
  if (readonly_) {
    throw std::runtime_error("compact: database is read-only");
  }
  // A blocked checkpoint is reported in the result row, not as an error.
  const auto checkpoint = [&] {
    Statement st(db_, "PRAGMA wal_checkpoint(TRUNCATE)");
    st.step();
    if (st.column_int(0) != 0) {
      throw std::runtime_error("database busy: checkpointed " + std::to_string(st.column_int(2)) + " of " +
                               std::to_string(st.column_int(1)) +
                               " WAL frames; retry after active transactions finish");
    }
  };
  const auto run = [](const char* what, const auto& step) {
    try {
      step();
    } catch (const std::exception& e) {
      throw std::runtime_error(std::string(what) + ": " + e.what());
    }
  };
  const auto size = [&] {
    std::error_code ec;
    const auto n = fs::file_size(sqlite3_db_filename(db_, "main"), ec);
    if (ec) {
      throw std::runtime_error("stat database: " + ec.message());
    }
    return static_cast<int64_t>(n);
  };
  run("checkpoint", checkpoint);
  const int64_t before = size();
  run("vacuum", [&] { exec_sql("VACUUM"); });
  run("vacuum completed but checkpoint failed", checkpoint);
  return {before, size()};
}

void Database::boost_retention(const std::string& id) {
  update_active_insight(db_,
                        "UPDATE insights SET access_count = access_count + 3, last_accessed_at = ?, updated_at = ? "
                        "WHERE id = ? AND deleted_at IS NULL",
                        id);
}

std::vector<Insight> Database::get_recent_insights_in_window(const std::string& exclude_id, double window_hours,
                                                             int limit) {
  auto cutoff = time_util::now_utc() - std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                            std::chrono::duration<double>(window_hours * 3600.0));
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, "
               "updated_at, deleted_at FROM insights WHERE id != ? AND deleted_at IS NULL AND created_at >= ? "
               "ORDER BY created_at DESC LIMIT ?");
  st.bind_text(1, exclude_id);
  st.bind_text(2, time_util::rfc3339_utc(cutoff));
  st.bind_int(3, limit);
  return scan_insight_rows(st);
}

std::optional<Insight> Database::get_latest_insight_by_source(const std::string& source, const std::string& exclude_id) {
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, updated_at, "
               "deleted_at FROM insights WHERE source = ? AND id != ? AND deleted_at IS NULL "
               "ORDER BY created_at DESC, rowid DESC LIMIT 1");
  st.bind_text(1, source);
  st.bind_text(2, exclude_id);
  if (!st.step()) {
    return std::nullopt;
  }
  return scan_insight_row(st);
}

std::vector<Insight> Database::get_recent_insights_by_source(const std::string& source, const std::string& exclude_id,
                                                             int limit) {
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, updated_at, "
               "deleted_at FROM insights WHERE source = ? AND id != ? AND deleted_at IS NULL "
               "ORDER BY created_at DESC LIMIT ?");
  st.bind_text(1, source);
  st.bind_text(2, exclude_id);
  st.bind_int(3, limit);
  return scan_insight_rows(st);
}

std::vector<Insight> Database::get_all_active_insights() {
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, updated_at, "
               "deleted_at FROM insights WHERE deleted_at IS NULL ORDER BY created_at DESC");
  return scan_insight_rows(st);
}

InsightStats Database::get_stats() {
  InsightStats s;
  Statement t(db_, "SELECT COUNT(*) FROM insights WHERE deleted_at IS NULL");
  t.step();
  s.total = t.column_int(0);
  Statement d(db_, "SELECT COUNT(*) FROM insights WHERE deleted_at IS NOT NULL");
  d.step();
  s.deleted_count = d.column_int(0);
  Statement c(db_, "SELECT category, COUNT(*) FROM insights WHERE deleted_at IS NULL GROUP BY category");
  while (c.step()) {
    s.by_category[c.column_text(0)] = c.column_int(1);
  }
  // Row count includes bidirectional pairs (e.g. entity/temporal often insert two directed edges per relation).
  Statement e(db_, "SELECT COUNT(*) FROM edges");
  e.step();
  s.edge_count = e.column_int(0);
  Statement o(db_, "SELECT COUNT(*) FROM oplog");
  o.step();
  s.oplog_count = o.column_int(0);
  Statement te(
      db_,
      "SELECT je.value, COUNT(DISTINCT i.id) as cnt FROM insights i, json_each(i.entities) je WHERE i.deleted_at IS "
      "NULL GROUP BY je.value ORDER BY cnt DESC LIMIT 20");
  while (te.step()) {
    EntityStat es;
    es.entity = te.column_text(0);
    es.count = te.column_int(1);
    s.top_entities.push_back(std::move(es));
  }
  return s;
}

void Database::update_embedding(const std::string& id, const std::vector<float>& v) {
  auto blob = mnemon::serialize_vector(v);
  Statement st(db_, "UPDATE insights SET embedding = ?, updated_at = ? WHERE id = ?");
  st.bind_blob(1, blob.data(), blob.size());
  st.bind_text(2, time_util::rfc3339_utc(time_util::now_utc()));
  st.bind_text(3, id);
  st.step();
}

std::vector<float> Database::get_embedding(const std::string& id) {
  Statement st(db_, "SELECT embedding FROM insights WHERE id = ? AND deleted_at IS NULL");
  st.bind_text(1, id);
  if (!st.step()) {
    throw std::runtime_error("no embedding");
  }
  if (st.column_null(0)) {
    return {};
  }
  const void* p = st.column_blob(0);
  int n = st.column_bytes(0);
  return mnemon::deserialize_vector(p, static_cast<size_t>(n));
}

std::unordered_map<std::string, ActiveEmbedding>
Database::get_active_embeddings(const std::vector<std::string>& ids) {
  std::unordered_map<std::string, ActiveEmbedding> out;
  if (ids.empty()) {
    return out;
  }
  Statement version(db_, "PRAGMA user_version");
  if (!version.step() || version.column_int(0) < kEmbeddingFloat32UserVersion) {
    throw std::runtime_error("legacy embeddings: migrate the store before reading float32 vectors");
  }
  std::string marks = "?";
  for (size_t i = 1; i < ids.size(); ++i) {
    marks += ",?";
  }
  Statement st(db_, ("SELECT id, embedding, EXISTS (SELECT 1 FROM edges WHERE target_id = insights.id AND "
                     "edge_type = 'supersedes' AND source_id != target_id) "
                     "FROM insights WHERE deleted_at IS NULL AND id IN (" + marks + ")").c_str());
  for (size_t i = 0; i < ids.size(); ++i) {
    st.bind_text(static_cast<int>(i) + 1, ids[i]);
  }
  while (st.step()) {
    auto& row = out[st.column_text(0)];
    if (!st.column_null(1)) {
      row.embedding = mnemon::deserialize_vector(st.column_blob(1), static_cast<size_t>(st.column_bytes(1)));
    }
    row.superseded = st.column_int(2) != 0;
  }
  return out;
}

std::vector<EmbeddedRow> Database::get_all_embeddings() {
  Statement st(db_, "SELECT id, embedding FROM insights WHERE deleted_at IS NULL AND embedding IS NOT NULL");
  std::vector<EmbeddedRow> out;
  while (st.step()) {
    EmbeddedRow r;
    r.id = st.column_text(0);
    if (!st.column_null(1)) {
      const void* p = st.column_blob(1);
      int n = st.column_bytes(1);
      r.embedding = mnemon::deserialize_vector(p, static_cast<size_t>(n));
    }
    if (!r.embedding.empty()) {
      out.push_back(std::move(r));
    }
  }
  return out;
}

std::tuple<int, int> Database::embedding_stats() {
  Statement t(db_, "SELECT COUNT(*) FROM insights WHERE deleted_at IS NULL");
  t.step();
  int total = t.column_int(0);
  Statement e(db_, "SELECT COUNT(*) FROM insights WHERE deleted_at IS NULL AND embedding IS NOT NULL");
  e.step();
  int emb = e.column_int(0);
  return {total, emb};
}

std::vector<Insight> Database::get_insights_without_embedding(int limit) {
  int lim = limit > 0 ? limit : 100;
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, updated_at, "
               "deleted_at FROM insights WHERE deleted_at IS NULL AND embedding IS NULL "
               "ORDER BY importance DESC, created_at DESC LIMIT ?");
  st.bind_int(1, lim);
  return scan_insight_rows(st);
}

void Database::insert_edge(const Edge& e) {
  if (e.edge_type == EdgeType::supersedes && e.source_id == e.target_id) {
    throw std::runtime_error("supersedes requires distinct insights");
  }
  nlohmann::json mj(e.metadata);
  Statement st(db_,
               "INSERT OR REPLACE INTO edges (source_id, target_id, edge_type, weight, metadata, created_at) "
               "VALUES (?,?,?,?,?,?)");
  st.bind_text(1, e.source_id);
  st.bind_text(2, e.target_id);
  st.bind_text(3, edge_type_str(e.edge_type));
  st.bind_double(4, e.weight);
  st.bind_text(5, mj.dump());
  st.bind_text(6, time_util::rfc3339_utc(e.created_at));
  st.step();
}

// Incident edges: union of outgoing and incoming (exclude duplicate row when source==target).
std::vector<Edge> Database::get_edges_by_node(const std::string& node_id) {
  Statement st(db_,
               "SELECT source_id, target_id, edge_type, weight, metadata, created_at FROM edges WHERE source_id = ? "
               "UNION ALL "
               "SELECT source_id, target_id, edge_type, weight, metadata, created_at FROM edges WHERE target_id = ? "
               "AND source_id != ?");
  st.bind_text(1, node_id);
  st.bind_text(2, node_id);
  st.bind_text(3, node_id);
  return scan_edge_rows(st);
}

std::vector<Edge> Database::get_neighbor_edges(const std::string& node_id) {
  Statement st(db_, "SELECT source_id, target_id, edge_type, weight FROM edges WHERE source_id = ? "
                    "UNION ALL "
                    "SELECT source_id, target_id, edge_type, weight FROM edges WHERE target_id = ? AND source_id != ? "
                    "ORDER BY weight DESC, source_id, target_id, edge_type");
  st.bind_text(1, node_id);
  st.bind_text(2, node_id);
  st.bind_text(3, node_id);
  std::vector<Edge> edges;
  while (st.step()) {
    const auto type = parse_edge_type(st.column_text(2));
    if (!type) {
      throw std::runtime_error("bad edge type");
    }
    Edge e;
    e.source_id = st.column_text(0);
    e.target_id = st.column_text(1);
    e.edge_type = *type;
    e.weight = st.column_double(3);
    edges.push_back(std::move(e));
  }
  return edges;
}

std::vector<Edge> Database::get_edges_by_node_and_type(const std::string& node_id, EdgeType t) {
  std::string ts = edge_type_str(t);
  Statement st(db_,
               "SELECT source_id, target_id, edge_type, weight, metadata, created_at FROM edges WHERE source_id = ? "
               "AND edge_type = ? "
               "UNION ALL "
               "SELECT source_id, target_id, edge_type, weight, metadata, created_at FROM edges WHERE target_id = ? "
               "AND edge_type = ? AND source_id != ?");
  st.bind_text(1, node_id);
  st.bind_text(2, ts);
  st.bind_text(3, node_id);
  st.bind_text(4, ts);
  st.bind_text(5, node_id);
  return scan_edge_rows(st);
}

std::vector<Edge> Database::get_edges_by_source_and_type(const std::string& source_id, EdgeType t) {
  Statement st(db_,
               "SELECT source_id, target_id, edge_type, weight, metadata, created_at FROM edges WHERE source_id = ? "
               "AND edge_type = ?");
  st.bind_text(1, source_id);
  st.bind_text(2, edge_type_str(t));
  return scan_edge_rows(st);
}

std::vector<std::string> Database::find_insights_with_entity(const std::string& entity, const std::string& exclude_id,
                                                             int limit) {
  Statement st(db_,
               "SELECT DISTINCT i.id FROM insights i, json_each(i.entities) je "
               "WHERE i.deleted_at IS NULL AND i.id != ? AND je.value = ? "
               "ORDER BY i.created_at DESC LIMIT ?");
  st.bind_text(1, exclude_id);
  st.bind_text(2, entity);
  st.bind_int(3, limit);
  std::vector<std::string> out;
  while (st.step()) {
    out.push_back(st.column_text(0));
  }
  return out;
}

// Entities on more than about 1% of a store carry little signal, and admitting
// them lets ordinary words ("make", "file") spread from write to write. The
// floor of 20 keeps useful vocabulary in small stores.
std::unordered_set<std::string> Database::load_known_entities() {
  std::unordered_set<std::string> known;
  Statement st(db_,
               "SELECT je.value FROM insights i, json_each(i.entities) je "
               "WHERE i.deleted_at IS NULL AND je.value IS NOT NULL "
               "GROUP BY je.value HAVING COUNT(DISTINCT i.id) <= "
               "MAX(20, 0.01 * (SELECT COUNT(*) FROM insights WHERE deleted_at IS NULL))");
  while (st.step()) {
    std::string v = st.column_text(0);
    if (!v.empty()) {
      known.insert(std::move(v));
    }
  }
  return known;
}

std::unordered_set<std::string> Database::get_superseded_ids() {
  Statement st(db_, "SELECT DISTINCT target_id FROM edges WHERE edge_type = 'supersedes' AND source_id != target_id");
  std::unordered_set<std::string> ids;
  while (st.step()) {
    ids.insert(st.column_text(0));
  }
  return ids;
}

std::vector<Edge> Database::get_all_edges() {
  Statement st(db_, "SELECT source_id, target_id, edge_type, weight, metadata, created_at FROM edges");
  return scan_edge_rows(st);
}

void Database::delete_edge(const std::string& source_id, const std::string& target_id,
                           EdgeType edge_type) {
  Statement st(db_, "DELETE FROM edges WHERE source_id = ? AND target_id = ? AND edge_type = ?");
  st.bind_text(1, source_id);
  st.bind_text(2, target_id);
  st.bind_text(3, edge_type_str(edge_type));
  st.step();
}

void Database::delete_edges_by_node(const std::string& node_id) {
  // Whatever superseded the node takes over what the node had superseded, so
  // dropping the middle of a chain does not bring the oldest version back.
  Statement bridge(db_, "INSERT INTO edges (source_id, target_id, edge_type, weight, metadata, created_at) "
                        "SELECT newer.source_id, older.target_id, 'supersedes', MIN(newer.weight, older.weight), "
                        "json_object('created_by', 'auto', 'via', newer.target_id), ? "
                        "FROM edges newer JOIN edges older ON older.source_id = newer.target_id "
                        "WHERE newer.target_id = ? AND newer.edge_type = 'supersedes' "
                        "AND older.edge_type = 'supersedes' AND newer.source_id != older.target_id "
                        "ON CONFLICT (source_id, target_id, edge_type) DO NOTHING");
  bridge.bind_text(1, time_util::rfc3339_utc(time_util::now_utc()));
  bridge.bind_text(2, node_id);
  bridge.step();
  Statement st(db_, "DELETE FROM edges WHERE source_id = ? OR target_id = ?");
  st.bind_text(1, node_id);
  st.bind_text(2, node_id);
  st.step();
}

std::vector<Insight> Database::get_active_insights_by_source_ordered(const std::string& source) {
  Statement st(db_,
               "SELECT id, content, category, importance, tags, entities, source, access_count, created_at, updated_at, "
               "deleted_at FROM insights WHERE source = ? AND deleted_at IS NULL "
               "ORDER BY created_at ASC, rowid ASC");
  st.bind_text(1, source);
  return scan_insight_rows(st);
}

// Audit trail; trimmed lazily to kMaxOplogEntries. Read-only and failures are best-effort (stderr only).
void Database::log_op(const std::string& operation, const std::string& insight_id, const std::string& detail) {
  if (readonly_) {
    return;
  }
  try {
    Statement st(db_, "INSERT INTO oplog (operation, insight_id, detail, created_at) VALUES (?,?,?,?)");
    st.bind_text(1, operation);
    if (insight_id.empty()) {
      st.bind_null(2);
    } else {
      st.bind_text(2, insight_id);
    }
    st.bind_text(3, detail);
    st.bind_text(4, time_util::rfc3339_utc(time_util::now_utc()));
    st.step();
    const auto inserted_id = sqlite3_last_insert_rowid(db_);
    if (inserted_id > kMaxOplogEntries && inserted_id % kOplogTrimInterval == 0) {
      Statement tr(db_, "DELETE FROM oplog WHERE id <= (SELECT MAX(id) FROM oplog) - ?");
      tr.bind_int(1, kMaxOplogEntries);
      tr.step();
    }
  } catch (const std::exception& ex) {
    std::cerr << "warning: oplog: " << ex.what() << "\n";
  }
}

void Database::log_read(const std::string& operation, const std::string& insight_id, const std::string& detail,
                        const std::vector<std::string>& ids) {
  if (readonly_) {
    return;
  }
  try {
    in_transaction(
        [&] {
          for (const auto& id : ids) {
            increment_access_count(id);
          }
          record_op(operation, insight_id, detail);
        },
        1);
  } catch (const std::exception& e) {
    std::cerr << "warning: read metadata: " << e.what() << "\n";
  }
}

void Database::record_op(const std::string& operation, const std::string& insight_id, const std::string& detail) {
  if (readonly_) {
    throw std::runtime_error("database is read-only");
  }
  Statement st(db_, "INSERT INTO oplog (operation, insight_id, detail, created_at) VALUES (?,?,?,?)");
  st.bind_text(1, operation);
  if (insight_id.empty()) {
    st.bind_null(2);
  } else {
    st.bind_text(2, insight_id);
  }
  st.bind_text(3, detail);
  st.bind_text(4, time_util::rfc3339_utc(time_util::now_utc()));
  st.step();
  const auto inserted_id = sqlite3_last_insert_rowid(db_);
  if (inserted_id > kMaxOplogEntries && inserted_id % kOplogTrimInterval == 0) {
    Statement tr(db_, "DELETE FROM oplog WHERE id <= (SELECT MAX(id) FROM oplog) - ?");
    tr.bind_int(1, kMaxOplogEntries);
    tr.step();
  }
}

std::vector<OplogEntry> Database::get_oplog(int limit) {
  int lim = limit > 0 ? limit : 20;
  Statement st(db_, "SELECT id, operation, insight_id, detail, created_at FROM oplog ORDER BY id DESC LIMIT ?");
  st.bind_int(1, lim);
  std::vector<OplogEntry> out;
  while (st.step()) {
    OplogEntry e;
    e.id = st.column_int(0);
    e.operation = st.column_text(1);
    if (!st.column_null(2)) {
      e.insight_id = st.column_text(2);
    }
    e.detail = st.column_text(3);
    e.created_at = st.column_text(4);
    out.push_back(std::move(e));
  }
  return out;
}

} // namespace mnemon
