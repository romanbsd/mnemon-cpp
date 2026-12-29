#include "web_store.hpp"

#include "db.hpp"
#include "model.hpp"
#include "model_json.hpp"
#include "paths.hpp"
#include "time_util.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <unordered_set>

namespace mnemon {

namespace {

namespace fs = std::filesystem;

constexpr int kPageCap = 100000;
constexpr int kEdgeCap = 800;
constexpr int kSearchCandidateCap = 5000; // relevance ranks the newest matches only
constexpr const char* kInsightColumns = "i.id,i.content,i.category,i.importance,i.tags,i.entities,i.source,"
                                        "i.access_count,i.created_at,i.updated_at";
constexpr const char* kEdgeColumns = "e.source_id,e.target_id,e.edge_type,e.weight,e.metadata,e.created_at";
constexpr const char* kSchemaMessage =
    "incompatible memory schema; open this store with a normal Mnemon command to migrate it";

// The database of an existing store. A symlink anywhere below the data
// directory could lead out of it, so none is followed.
fs::path live_store_path(const std::string& base, const std::string& name) {
  if (!paths::valid_store_name(name) || name.size() > 128) {
    throw WebError(503, "memory store unavailable");
  }
  std::error_code ec;
  fs::path current = fs::canonical(base, ec);
  if (ec) {
    throw WebError(404, "store or memory not found");
  }
  for (const auto& part : {std::string("data"), name, std::string("mnemon.db")}) {
    current /= part;
    const auto type = fs::symlink_status(current, ec).type();
    if (type == fs::file_type::not_found) {
      throw WebError(404, "store or memory not found");
    }
    if (type != (part == "mnemon.db" ? fs::file_type::regular : fs::file_type::directory)) {
      throw WebError(503, "memory store unavailable");
    }
  }
  for (const char* suffix : {"-wal", "-shm", "-journal"}) {
    const auto type = fs::symlink_status(current.string() + suffix, ec).type();
    if (type != fs::file_type::not_found && type != fs::file_type::regular) {
      throw WebError(503, "memory store unavailable");
    }
  }
  return current;
}

// Cursors are "<offset>.<hash of the query they continue>", so one cannot be
// replayed against other filters. ponytail: FNV-1a catches mistakes, not
// tampering; a forged cursor only skips rows the caller may read anyway.
std::string cursor_key(const nlohmann::json& query) {
  uint64_t h = 14695981039346656037ULL;
  for (const unsigned char c : query.dump()) {
    h = (h ^ c) * 1099511628211ULL;
  }
  char buf[17];
  const auto end = std::to_chars(buf, buf + sizeof buf, h, 16).ptr;
  return std::string(buf, end);
}

int read_cursor(const std::string& raw, const std::string& key) {
  if (raw.empty()) {
    return 0;
  }
  int offset = 0;
  const char* end = raw.data() + raw.size();
  const auto [next, ec] = std::from_chars(raw.data(), end, offset);
  if (ec != std::errc() || offset < 1 || offset >= kPageCap || std::string(next, end) != "." + key) {
    web_query_error();
  }
  return offset;
}

std::string next_cursor(const std::string& key, int offset, int total) {
  return offset >= total || offset >= kPageCap ? "" : std::to_string(offset) + "." + key;
}

std::string literal_pattern(const std::string& q) {
  std::string out = "%";
  for (const char c : q) {
    if (c == '\\' || c == '%' || c == '_') {
      out += '\\';
    }
    out += c;
  }
  return out + "%";
}

std::string placeholders(size_t n) {
  std::string out;
  for (size_t i = 0; i < n; ++i) {
    out += i ? ",?" : "?";
  }
  return out;
}

void validate(const WebFilter& f) {
  static const std::unordered_set<std::string> kCategories = {"", "preference", "decision", "fact",
                                                              "insight", "context", "general"};
  static const std::unordered_set<std::string> kSorts = {"", "newest", "updated", "importance", "relevance"};
  if (f.query.size() > 1024 || f.entity.size() > 256 || f.tag.size() > 256 || f.source.size() > 256 ||
      !kCategories.contains(f.category) || !kSorts.contains(f.sort) ||
      (!f.since.empty() && !f.until.empty() && f.since >= f.until)) {
    web_query_error();
  }
}

void check_id(const std::string& id) {
  if (id.empty() || id.size() > 256 || id.find_first_of(std::string("/\\\0", 3)) != std::string::npos) {
    web_query_error();
  }
}

template <typename Args> std::string where(const WebFilter& f, Args& args) {
  std::string sql = "i.deleted_at IS NULL";
  const auto add = [&](const std::string& clause, const auto& value) {
    sql += " AND " + clause;
    args.emplace_back(value);
  };
  if (!f.query.empty()) {
    add("i.content LIKE ? ESCAPE '\\'", literal_pattern(f.query));
  }
  if (!f.category.empty()) {
    add("i.category = ?", f.category);
  }
  if (!f.source.empty()) {
    add("i.source = ?", f.source);
  }
  if (!f.entity.empty()) {
    add("EXISTS (SELECT 1 FROM json_each(i.entities) j WHERE j.type='text' AND j.value=?)", f.entity);
  }
  if (!f.tag.empty()) {
    add("EXISTS (SELECT 1 FROM json_each(i.tags) j WHERE j.type='text' AND j.value=?)", f.tag);
  }
  if (f.importance > 0) {
    add("i.importance >= ?", f.importance);
  }
  if (!f.since.empty()) {
    add("i.created_at >= ?", f.since);
  }
  if (!f.until.empty()) {
    add("i.created_at < ?", f.until);
  }
  return sql;
}

bool by_relevance(const WebFilter& f) { return f.sort == "relevance" && !f.query.empty(); }

template <typename Args> std::string order_by(const WebFilter& f, Args& args) {
  if (by_relevance(f)) {
    args.emplace_back(f.query);
    return "instr(lower(i.content),lower(?)) ASC,length(i.content) ASC,i.importance DESC,i.id DESC";
  }
  if (f.sort == "updated") {
    return "i.updated_at DESC,i.id DESC";
  }
  if (f.sort == "importance") {
    return "i.importance DESC,i.created_at DESC,i.id DESC";
  }
  return "i.created_at DESC,i.id DESC";
}

std::vector<std::string> string_list(const std::string& text) {
  const auto j = nlohmann::json::parse(text, nullptr, false);
  try {
    return j.is_array() ? j.get<std::vector<std::string>>() : std::vector<std::string>{};
  } catch (const nlohmann::json::exception&) {
    return {};
  }
}

std::string now() { return time_util::rfc3339_utc(time_util::now_utc()); }

} // namespace

void web_query_error() { throw WebError(400, "invalid query or cursor; restart from the first page"); }

std::vector<std::string> list_live_stores(const std::string& base) {
  std::vector<std::string> names;
  std::error_code ec;
  const fs::path data = fs::path(base) / "data";
  if (!fs::exists(data, ec)) {
    return names;
  }
  for (const auto& entry : fs::directory_iterator(data)) {
    const auto name = entry.path().filename().string();
    try {
      live_store_path(base, name);
      names.push_back(name);
    } catch (const WebError&) {
      // not a store web may read
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

WebSnapshot::WebSnapshot(const std::string& base, const std::string& store)
    : store_(store), deadline_(std::chrono::steady_clock::now() + std::chrono::seconds(5)) {
  const auto path = live_store_path(base, store);
  const auto fail = [&](int status, const char* message) {
    sqlite3_close(db_);
    throw WebError(status, message);
  };
  if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK ||
      sqlite3_exec(db_, "PRAGMA query_only = 1; PRAGMA busy_timeout = 250; BEGIN", nullptr, nullptr, nullptr) !=
          SQLITE_OK) {
    fail(503, "memory store unavailable");
  }
  sqlite3_progress_handler(
      db_, 10000, [](void* self) { return static_cast<int>(static_cast<WebSnapshot*>(self)->timed_out()); }, this);
  bool compatible = false;
  try {
    for (const char* sql : {"SELECT id,content,category,importance,tags,entities,source,access_count,created_at,"
                            "updated_at,deleted_at FROM insights LIMIT 0",
                            "SELECT source_id,target_id,edge_type,weight,metadata,created_at FROM edges LIMIT 0",
                            "SELECT id,operation,insight_id,created_at FROM oplog LIMIT 0"}) {
      Statement(db_, sql).step();
    }
    compatible = count("SELECT count(*) FROM sqlite_master WHERE type='table' AND name='edges' "
                       "AND instr(sql,'''supersedes''') > 0") == 1;
  } catch (const std::exception&) {
    // reported below
  }
  if (!compatible) {
    fail(409, kSchemaMessage);
  }
}

WebSnapshot::~WebSnapshot() { sqlite3_close(db_); }

template <typename Fn> void WebSnapshot::each(const std::string& sql, const Args& args, Fn&& fn) {
  Statement st(db_, sql.c_str());
  for (size_t i = 0; i < args.size(); ++i) {
    const int idx = static_cast<int>(i) + 1;
    if (const auto* text = std::get_if<std::string>(&args[i])) {
      st.bind_text(idx, *text);
    } else {
      st.bind_int(idx, std::get<int>(args[i]));
    }
  }
  while (st.step()) {
    fn(st);
  }
}

int WebSnapshot::count(const std::string& sql, const Args& args) {
  int n = 0;
  each(sql, args, [&](Statement& st) { n = st.column_int(0); });
  return n;
}

nlohmann::json WebSnapshot::strings(const std::string& sql) {
  auto out = nlohmann::json::array();
  each(sql, {}, [&](Statement& st) { out.push_back(st.column_text(0)); });
  return out;
}

nlohmann::json WebSnapshot::insights(const std::string& sql, const Args& args) {
  auto out = nlohmann::json::array();
  each(sql, args, [&](Statement& st) {
    Insight i;
    i.id = st.column_text(0);
    i.content = st.column_text(1);
    i.category = st.column_text(2);
    i.importance = st.column_int(3);
    i.tags = string_list(st.column_text(4));
    i.entities = string_list(st.column_text(5));
    i.source = st.column_text(6);
    i.access_count = st.column_int(7);
    i.created_at = time_util::parse_rfc3339(st.column_text(8));
    i.updated_at = time_util::parse_rfc3339(st.column_text(9));
    out.push_back(insight_to_json(i));
  });
  return out;
}

// The query asks for one edge more than the cap, to tell whether any were cut.
std::pair<nlohmann::json, bool> WebSnapshot::edges(const std::string& sql, const Args& args) {
  auto out = nlohmann::json::array();
  each(sql + " LIMIT " + std::to_string(kEdgeCap + 1), args, [&](Statement& st) {
    std::map<std::string, std::string> metadata;
    parse_metadata(st.column_text(4), metadata);
    out.push_back({{"source_id", st.column_text(0)},
                   {"target_id", st.column_text(1)},
                   {"edge_type", st.column_text(2)},
                   {"weight", st.column_double(3)},
                   {"metadata", edge_metadata_json(metadata)},
                   {"created_at", time_util::rfc3339_utc(time_util::parse_rfc3339(st.column_text(5)))}});
  });
  const bool truncated = out.size() > static_cast<size_t>(kEdgeCap);
  if (truncated) {
    out.erase(out.end() - 1);
  }
  return {std::move(out), truncated};
}

nlohmann::json WebSnapshot::overview() {
  nlohmann::json r;
  r["by_category"] = nlohmann::json::object();
  each("SELECT category,count(*) FROM insights WHERE deleted_at IS NULL GROUP BY category", {},
       [&](Statement& st) { r["by_category"][st.column_text(0)] = st.column_int(1); });
  r["total"] = count("SELECT count(*) FROM insights WHERE deleted_at IS NULL");
  r["edge_count"] = count("SELECT count(*) FROM edges e JOIN insights a ON a.id=e.source_id "
                          "JOIN insights b ON b.id=e.target_id WHERE a.deleted_at IS NULL AND b.deleted_at IS NULL");
  r["entities"] = entities("", 200, "")["items"];
  r["sources"] = strings("SELECT DISTINCT source FROM insights WHERE deleted_at IS NULL AND source<>'' "
                         "ORDER BY source LIMIT 200");
  r["tags"] = strings("SELECT DISTINCT j.value FROM insights i,json_each(i.tags) j WHERE i.deleted_at IS NULL "
                      "AND j.type='text' AND j.value<>'' ORDER BY j.value LIMIT 200");
  r["recent"] = insights(std::string("SELECT ") + kInsightColumns +
                             " FROM insights i WHERE i.deleted_at IS NULL ORDER BY i.created_at DESC,i.id DESC LIMIT 12",
                         {});
  r["updated_at"] = now();
  return r;
}

nlohmann::json WebSnapshot::memories(const WebFilter& f) {
  validate(f);
  const auto key = cursor_key({"memories", store_, f.query, f.category, f.entity, f.tag, f.source, f.importance,
                               f.since, f.until, f.sort, f.limit});
  const int offset = read_cursor(f.cursor, key);
  Args args;
  const auto conditions = where(f, args);
  const int total = count("SELECT count(*) FROM insights i WHERE " + conditions, args);
  std::string from = " FROM insights i WHERE " + conditions;
  int available = std::min(total, kPageCap);
  if (by_relevance(f)) {
    from = std::string(" FROM (SELECT ") + kInsightColumns + from + " ORDER BY i.created_at DESC,i.id DESC LIMIT ?) i";
    args.emplace_back(kSearchCandidateCap);
    available = std::min(total, kSearchCandidateCap);
  }
  const auto order = order_by(f, args);
  args.emplace_back(std::min(f.limit, std::max(0, available - offset)));
  args.emplace_back(offset);
  auto items = insights(std::string("SELECT ") + kInsightColumns + from + " ORDER BY " + order + " LIMIT ? OFFSET ?", args);
  const int end = offset + static_cast<int>(items.size());
  return {{"items", std::move(items)},
          {"total", total},
          {"next_cursor", next_cursor(key, end, available)},
          {"truncated", total > available},
          {"updated_at", now()}};
}

nlohmann::json WebSnapshot::entities(const std::string& query, int limit, const std::string& cursor) {
  if (query.size() > 1024) {
    web_query_error();
  }
  const auto key = cursor_key({"entities", store_, query, limit});
  const int offset = read_cursor(cursor, key);
  const std::string from = " FROM insights i,json_each(i.entities) j WHERE i.deleted_at IS NULL AND j.type='text' "
                           "AND j.value<>'' AND j.value LIKE ? ESCAPE '\\'";
  const auto pattern = literal_pattern(query);
  const int total = count("SELECT count(DISTINCT j.value)" + from, {pattern});
  auto items = nlohmann::json::array();
  each("SELECT j.value,count(DISTINCT i.id)" + from +
           " GROUP BY j.value ORDER BY count(DISTINCT i.id) DESC,j.value ASC LIMIT ? OFFSET ?",
       {pattern, std::min(limit, kPageCap - offset), offset},
       [&](Statement& st) { items.push_back({{"name", st.column_text(0)}, {"count", st.column_int(1)}}); });
  const int end = offset + static_cast<int>(items.size());
  return {{"items", std::move(items)}, {"total", total}, {"next_cursor", next_cursor(key, end, total)}, {"updated_at", now()}};
}

// At most 200 nodes and 800 edges. focus keeps one memory, first, and its
// direct neighbors; every edge joins two returned nodes.
nlohmann::json WebSnapshot::graph(const WebFilter& f, const std::string& focus, const std::string& edge_type) {
  validate(f);
  if (!edge_type.empty() && !parse_edge_type(edge_type)) {
    web_query_error();
  }
  Args args;
  auto conditions = where(f, args);
  if (!focus.empty()) {
    check_id(focus);
    if (count("SELECT count(*) FROM insights WHERE id=? AND deleted_at IS NULL", {focus}) == 0) {
      throw WebError(404, "store or memory not found");
    }
    conditions += " AND (i.id=? OR EXISTS (SELECT 1 FROM edges e WHERE ((e.source_id=? AND e.target_id=i.id) "
                  "OR (e.target_id=? AND e.source_id=i.id))";
    args.insert(args.end(), {focus, focus, focus});
    if (!edge_type.empty()) {
      conditions += " AND e.edge_type=?";
      args.emplace_back(edge_type);
    }
    conditions += "))";
  }
  const int total = count("SELECT count(*) FROM insights i WHERE " + conditions, args);
  const std::string focus_first = focus.empty() ? "" : "(i.id=?) DESC,";
  std::string from = " FROM insights i WHERE " + conditions;
  if (by_relevance(f)) {
    from = std::string(" FROM (SELECT ") + kInsightColumns + from + " ORDER BY " + focus_first +
           "i.created_at DESC,i.id DESC LIMIT ?) i";
    if (!focus.empty()) {
      args.emplace_back(focus);
    }
    args.emplace_back(kSearchCandidateCap);
  }
  if (!focus.empty()) {
    args.emplace_back(focus);
  }
  const auto order = focus_first + order_by(f, args);
  args.emplace_back(f.limit);
  auto nodes = insights(std::string("SELECT ") + kInsightColumns + from + " ORDER BY " + order + " LIMIT ?", args);

  std::pair<nlohmann::json, bool> links{nlohmann::json::array(), false};
  if (!nodes.empty()) {
    Args ids;
    for (int side = 0; side < 2; ++side) {
      for (const auto& n : nodes) {
        ids.emplace_back(n["id"].get<std::string>());
      }
    }
    const auto marks = placeholders(nodes.size());
    std::string sql = std::string("SELECT ") + kEdgeColumns + " FROM edges e WHERE e.source_id IN (" + marks +
                      ") AND e.target_id IN (" + marks + ")";
    if (!edge_type.empty()) {
      sql += " AND e.edge_type=?";
      ids.emplace_back(edge_type);
    }
    links = edges(sql + " ORDER BY e.source_id,e.target_id,e.edge_type", ids);
  }
  const bool truncated = links.second || total > static_cast<int>(nodes.size());
  return {{"nodes", std::move(nodes)},
          {"edges", std::move(links.first)},
          {"total", total},
          {"truncated", truncated},
          {"updated_at", now()}};
}

nlohmann::json WebSnapshot::memory(const std::string& id) {
  check_id(id);
  auto found = insights(std::string("SELECT ") + kInsightColumns +
                            " FROM insights i WHERE i.id=? AND i.deleted_at IS NULL",
                        {id});
  if (found.empty()) {
    throw WebError(404, "store or memory not found");
  }
  auto [links, truncated] =
      edges(std::string("SELECT ") + kEdgeColumns +
                " FROM edges e JOIN insights a ON a.id=e.source_id JOIN insights b ON b.id=e.target_id "
                "WHERE (e.source_id=? OR e.target_id=?) AND a.deleted_at IS NULL AND b.deleted_at IS NULL "
                "ORDER BY (e.edge_type='supersedes') DESC,e.source_id,e.target_id,e.edge_type",
            {id, id});
  auto superseded_by = nlohmann::json::array(), replaces = nlohmann::json::array(), related = nlohmann::json::array();
  std::unordered_set<std::string> seen{id};
  Args others;
  for (const auto& e : links) {
    const bool outgoing = e["source_id"] == id;
    const auto other = e[outgoing ? "target_id" : "source_id"].get<std::string>();
    if (seen.insert(other).second) {
      others.emplace_back(other);
    }
    if (e["edge_type"] == "supersedes") {
      (outgoing ? replaces : superseded_by).push_back(other);
    }
  }
  if (others.size() > 200) {
    truncated = true;
    others.resize(200);
  }
  if (!others.empty()) {
    related = insights(std::string("SELECT ") + kInsightColumns + " FROM insights i WHERE i.deleted_at IS NULL AND i.id IN (" +
                           placeholders(others.size()) + ") ORDER BY i.created_at DESC,i.id DESC",
                       others);
  }
  return {{"memory", found[0]},
          {"related", std::move(related)},
          {"edges", std::move(links)},
          {"superseded_by", std::move(superseded_by)},
          {"replaces", std::move(replaces)},
          {"truncated", truncated},
          {"updated_at", now()}};
}

// The operation log without its detail text, which can hold deleted content.
nlohmann::json WebSnapshot::activity(int limit, const std::string& cursor) {
  const auto key = cursor_key({"activity", store_, limit});
  const int offset = read_cursor(cursor, key);
  auto items = nlohmann::json::array();
  each("SELECT o.id,o.operation,coalesce(o.insight_id,''),EXISTS(SELECT 1 FROM insights i WHERE i.id=o.insight_id "
       "AND i.deleted_at IS NULL),o.created_at FROM oplog o ORDER BY o.id DESC LIMIT ? OFFSET ?",
       {std::min(limit, kPageCap - offset) + 1, offset}, [&](Statement& st) {
         items.push_back({{"id", st.column_int(0)},
                          {"operation", st.column_text(1)},
                          {"insight_id", st.column_text(2)},
                          {"available", st.column_int(3) != 0},
                          {"created_at", st.column_text(4)}});
       });
  std::string next;
  if (items.size() > static_cast<size_t>(limit)) {
    items.erase(items.end() - 1);
    next = next_cursor(key, offset + limit, offset + limit + 1);
  }
  return {{"items", std::move(items)}, {"next_cursor", next}, {"updated_at", now()}};
}

} // namespace mnemon
