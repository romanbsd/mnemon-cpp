// Cobra/CLI11 wiring: global flags, JSON output parity with Go mnemon, command handlers.
#include "commands.hpp"

#include "db.hpp"
#include "entity_model.hpp"
#include "diff.hpp"
#include "graph_bfs.hpp"
#include "graph_causal.hpp"
#include "graph_engine.hpp"
#include "graph_extract.hpp"
#include "graph_semantic.hpp"
#include "intent.hpp"
#include "judge.hpp"
#include "keyword.hpp"
#include "model_json.hpp"
#include "ollama.hpp"
#include "paths.hpp"
#include "recall.hpp"
#include "setup.hpp"
#include "time_util.hpp"
#include "triage.hpp"
#include "utf8.hpp"
#include "uuid.hpp"
#include "vector_math.hpp"
#include "viz.hpp"
#include "web.hpp"

#include <algorithm>
#include <CLI/CLI.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

static std::string g_data_dir;
static std::string g_store_flag;
static bool g_readonly = false;
static std::string g_embed_model;

#ifndef MNEMON_VERSION_STR
#define MNEMON_VERSION_STR "dev"
#endif
static const char* kVersion = MNEMON_VERSION_STR;

static std::string resolve_embed_model() { return g_embed_model; }

static void print_json(const nlohmann::json& j) { std::cout << j.dump(2) << '\n'; }

// SHA-256 implementation (RFC 6234) — used by the receipt command for privacy-safe hashing.
static std::string sha256_hex(const std::string& input) {
  static const uint32_t K[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  std::vector<uint8_t> msg(input.begin(), input.end());
  uint64_t bitlen = static_cast<uint64_t>(msg.size()) * 8;
  msg.push_back(0x80);
  while (msg.size() % 64 != 56) msg.push_back(0);
  for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bitlen >> (i * 8)) & 0xff));
  for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(msg[chunk + i * 4]) << 24) |
              (static_cast<uint32_t>(msg[chunk + i * 4 + 1]) << 16) |
              (static_cast<uint32_t>(msg[chunk + i * 4 + 2]) << 8) |
              static_cast<uint32_t>(msg[chunk + i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t temp1 = hh + S1 + ch + K[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t temp2 = S0 + maj;
      hh = g; g = f; f = e; e = d + temp1; d = c; c = b; b = a; a = temp1 + temp2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  std::ostringstream oss;
  for (int i = 0; i < 8; ++i)
    oss << std::hex << std::setfill('0') << std::setw(8) << h[i];
  return oss.str();
}

static std::string resolve_store() {
  if (!g_store_flag.empty()) {
    return g_store_flag;
  }
  if (const char* e = std::getenv("MNEMON_STORE"); e && *e) {
    return e;
  }
  return mnemon::paths::read_active(g_data_dir);
}

// --- harness event seam ---

static const std::regex kEventTopicPattern{R"(^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)+$)"};

static std::string event_log_path(const std::string& root) {
  if (const char* ov = std::getenv("MNEMON_HARNESS_EVENTLOG"); ov && *ov) {
    std::string s = ov;
    if (s.size() >= 6 && s.rfind(".jsonl") == s.size() - 6) {
      return fs::path(s).lexically_normal().string();
    }
    return (fs::path(s) / "events.jsonl").string();
  }
  fs::path r = root.empty() ? fs::path(".") : fs::path(root);
  return (r.lexically_normal() / ".mnemon" / "events.jsonl").string();
}

struct HarnessEventOpts {
  std::string root;
  std::string topic;
  nlohmann::json payload = nlohmann::json::object();
  std::string correlation_id;
  std::string loop;
  std::string host;
  std::string actor;
  std::string source;
  std::string store;
};

static std::pair<std::string, std::string> emit_harness_event(const HarnessEventOpts& opts) {
  if (!std::regex_match(opts.topic, kEventTopicPattern)) {
    throw std::runtime_error("event topic must be lower-case dot-separated");
  }
  auto now = std::chrono::system_clock::now();
  auto secs = std::chrono::time_point_cast<std::chrono::seconds>(now);
  auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs).count();
  std::time_t t = std::chrono::system_clock::to_time_t(secs);
  std::tm tm_buf = {};
#ifdef _WIN32
  gmtime_s(&tm_buf, &t);
#else
  gmtime_r(&t, &tm_buf);
#endif
  char date_buf[32], rfc_buf[32];
  std::strftime(date_buf, sizeof(date_buf), "%Y%m%dT%H%M%S", &tm_buf);
  std::strftime(rfc_buf, sizeof(rfc_buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
  std::string topic_snake = opts.topic;
  for (auto& c : topic_snake) if (c == '.') c = '_';
  std::ostringstream id_oss;
  id_oss << "evt_" << topic_snake << "_" << date_buf
         << "." << std::setfill('0') << std::setw(9) << ns;
  std::string event_id = id_oss.str();
  std::string corr_id = opts.correlation_id.empty() ? ("event:" + mnemon::new_uuid_v4()) : opts.correlation_id;
  static const std::array<const char*, 8> kAllowedActors{
      "user", "host-agent", "mnemon-manual", "mnemon-daemon",
      "host-runner", "reconciler", "projector", "validator"};
  std::string actor = opts.actor.empty() ? "mnemon-manual" : opts.actor;
  bool actor_ok = false;
  for (const char* a : kAllowedActors)
    if (actor == a) { actor_ok = true; break; }
  if (!actor_ok) throw std::runtime_error("actor \"" + actor + "\" is not allowed");
  std::string source = opts.source.empty() ? "mnemon.event_emit" : opts.source;
  nlohmann::json event;
  event["schema_version"] = 1;
  event["id"] = event_id;
  event["ts"] = std::string(rfc_buf);
  event["type"] = opts.topic;
  event["loop"] = opts.loop.empty() ? nlohmann::json(nullptr) : nlohmann::json(opts.loop);
  event["host"] = opts.host.empty() ? nlohmann::json(nullptr) : nlohmann::json(opts.host);
  event["actor"] = actor;
  event["source"] = source;
  event["correlation_id"] = corr_id;
  event["caused_by"] = nullptr;
  event["payload"] = opts.payload.is_null() ? nlohmann::json::object() : opts.payload;
  if (!opts.store.empty()) event["store"] = opts.store;
  std::string path = event_log_path(opts.root);
  fs::create_directories(fs::path(path).parent_path());
  std::ofstream f(path, std::ios::binary | std::ios::app);
  if (!f) throw std::runtime_error("open event log: " + path);
  f << event.dump() << '\n';
  return {event_id, path};
}

static void emit_remember_event(const std::string& insight_id, const std::string& category,
                                int importance, const std::string& action,
                                const std::string& store_name) {
  const char* flag = std::getenv("MNEMON_HARNESS_EVENT_EMIT");
  if (!flag || std::string(flag) != "1") return;
  HarnessEventOpts opts;
  opts.root = ".";
  opts.topic = "memory.hot_write_observed";
  opts.correlation_id = "memory:" + insight_id;
  opts.loop = "memory";
  opts.host = "mnemon";
  opts.actor = "mnemon-manual";
  opts.source = "mnemon.remember";
  opts.store = store_name;
  opts.payload = {{"insight_id", insight_id}, {"category", category},
                  {"importance", importance}, {"action", action}};
  try { emit_harness_event(opts); } catch (...) {}
}

// Reject mutating command paths early when --readonly is active, with a stable,
// actionable error before any command work begins. The store layer still opens
// SQLite mode=ro as defense in depth.
static void require_writable_mode(const std::string& action) {
  if (g_readonly) {
    throw std::runtime_error(action + " is unavailable with --readonly: database writes are disabled");
  }
}

static std::unique_ptr<mnemon::Database> open_db() {
  std::string name = resolve_store();
  if (!mnemon::paths::valid_store_name(name)) {
    throw std::runtime_error("invalid store name \"" + name + "\"");
  }
  std::string dir = mnemon::paths::store_dir(g_data_dir, name);
  if (g_readonly) {
    return mnemon::Database::open_readonly(dir);
  }
  if (!mnemon::paths::migrate_if_needed(g_data_dir, false)) {
    throw std::runtime_error("migrate failed");
  }
  return mnemon::Database::open_readwrite(dir);
}

static void require_positive_limit(const char* flag, int value) {
  if (value < 1) {
    throw std::runtime_error(std::string(flag) + " must be at least 1, got " + std::to_string(value));
  }
}

static void require_non_negative_float(const char* flag, double value) {
  if (value < 0.0) {
    std::ostringstream oss;
    oss << flag << " must be non-negative, got " << value;
    throw std::runtime_error(oss.str());
  }
}

static bool valid_category(const std::string& c) {
  static const char* ok[] = {"preference", "decision", "fact", "insight", "context", "general"};
  for (const char* x : ok) {
    if (c == x) {
      return true;
    }
  }
  return false;
}

static void append_trimmed(std::vector<std::string>& out, std::string& value) {
  while (!value.empty() && value.front() == ' ') {
    value.erase(value.begin());
  }
  while (!value.empty() && value.back() == ' ') {
    value.pop_back();
  }
  if (!value.empty()) {
    out.push_back(value);
  }
  value.clear();
}

static std::vector<std::string> split_comma(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char ch : s) {
    if (ch == ',') {
      append_trimmed(out, cur);
    } else {
      cur.push_back(ch);
    }
  }
  append_trimmed(out, cur);
  return out;
}

static mnemon::search_engine::DiffOptions
make_diff_options(const mnemon::graph_eng::EmbedCache& embed_cache, const std::vector<float>& new_embedding) {
  std::vector<mnemon::search_engine::EmbeddedItem> items;
  items.reserve(embed_cache.size());
  for (const auto& [id, vec] : embed_cache) {
    items.push_back({id, vec});
  }
  mnemon::search_engine::DiffOptions options;
  options.limit = 5;
  options.new_embedding = new_embedding;
  options.existing_embed = std::move(items);
  return options;
}

// Similarity cannot establish that two facts share a subject, value or
// relationship, so only byte-identical content permits skipping a write.
static std::string find_exact_duplicate_id(const std::vector<mnemon::Insight>& insights, std::string_view content) {
  const auto it = std::ranges::find(insights, content, &mnemon::Insight::content);
  return it == insights.end() ? std::string{} : it->id;
}

static nlohmann::json recall_result_json(const mnemon::search_engine::RecallResult& r) {
  nlohmann::json j;
  j["insight"] = mnemon::insight_to_json(r.insight);
  j["score"] = r.score;
  j["intent"] = mnemon::search_engine::intent_str(r.intent);
  if (!r.via.empty()) {
    j["via"] = r.via;
  }
  j["signals"] = {{"keyword", r.signals.keyword},
                  {"entity", r.signals.entity},
                  {"similarity", r.signals.similarity},
                  {"graph", r.signals.graph}};
  if (r.superseded) {
    j["superseded"] = true;
  }
  if (r.relevance) {
    j["relevance"] = *r.relevance;
  }
  return j;
}

static double round_score(double s) {
  return std::round(s * 1000.0) / 1000.0;
}

static std::string confidence_label(double score) {
  if (score < 0.25) return "low";
  if (score < 0.6) return "medium";
  return "high";
}

// --- token-friendly "brief" discovery projection (recall/search) ---

static constexpr int kDefaultBriefExcerptChars = 240;

static void print_json_compact(const nlohmann::json& j) { std::cout << j.dump() << '\n'; }

using mnemon::utf8_len;
using mnemon::utf8_prefix;

// Flatten runs of whitespace to single spaces so one memory cannot turn a
// discovery row into a large multi-line block (mirrors strings.Fields join).
static std::string flatten_whitespace(const std::string& s) {
  std::istringstream iss(s);
  std::string word, out;
  bool first = true;
  while (iss >> word) {
    if (!first) {
      out += ' ';
    }
    out += word;
    first = false;
  }
  return out;
}

static std::string make_brief_excerpt(const std::string& content_in, int max_chars) {
  std::string content = flatten_whitespace(content_in);
  if (static_cast<int>(utf8_len(content)) <= max_chars) {
    return content;
  }
  if (max_chars == 1) {
    return "\xE2\x80\xA6"; // U+2026 …
  }
  std::string prefix = utf8_prefix(content, static_cast<size_t>(max_chars - 1));
  while (!prefix.empty() && std::isspace(static_cast<unsigned char>(prefix.back()))) {
    prefix.pop_back();
  }
  return prefix + "\xE2\x80\xA6";
}

static void validate_brief_excerpt_chars(bool enabled, int limit) {
  if (enabled && limit <= 0) {
    throw CLI::ValidationError("--excerpt-chars must be greater than 0");
  }
}

static nlohmann::json make_brief_response(const nlohmann::json& results, const std::string& hint) {
  nlohmann::json resp;
  resp["results"] = results.is_array() ? results : nlohmann::json::array();
  if (!hint.empty()) {
    resp["hint"] = hint;
  }
  if (!resp["results"].empty()) {
    resp["detail_command"] = "mnemon show <id>";
  }
  return resp;
}

static nlohmann::json compact_recall_result_json(const mnemon::search_engine::RecallResult& r) {
  double rounded = round_score(r.score);
  nlohmann::json j;
  j["id"] = r.insight.id;
  j["content"] = r.insight.content;
  if (!r.insight.category.empty()) {
    j["category"] = r.insight.category;
  }
  if (r.insight.importance != 0) {
    j["importance"] = r.insight.importance;
  }
  j["intent"] = mnemon::search_engine::intent_str(r.intent);
  if (!r.via.empty()) {
    j["matched_via"] = r.via;
  }
  j["confidence"] = confidence_label(rounded);
  j["score"] = rounded;
  if (r.superseded) {
    j["superseded"] = true;
  }
  if (r.relevance) {
    j["relevance"] = *r.relevance;
  }
  return j;
}

// Keeps one judged memory small enough for a local server's request limit.
static constexpr size_t kJudgeContentChars = 1200;

// The judge never fails a command.
static void warn_judge(const std::string& message) {
  std::cerr << "warning: " << flatten_whitespace(message) << "\n";
}

// Scores every result against the query and drops those below min. Leaves resp
// untouched when the judge is missing or fails.
static void judge_recall(const std::string& query, double min, mnemon::search_engine::RecallResponse& resp) {
  const auto judge = mnemon::JudgeClient::from_env();
  if (!judge) {
    warn_judge("--judge ignored: MNEMON_JUDGE_MODEL is not set");
    return;
  }
  if (resp.results.empty()) {
    return;
  }
  nlohmann::json memories;
  std::vector<mnemon::JudgeClient::Question> questions;
  for (size_t i = 0; i < resp.results.size(); ++i) {
    const std::string name = "m" + std::to_string(i);
    memories[name] = utf8_prefix(resp.results[i].insight.content, kJudgeContentChars);
    questions.push_back({name, "Is memory `" + name + "` about the same subject as `query`, so it could help answer it?"});
  }
  std::vector<double> scores;
  try {
    scores = judge->yes_no({{"query", query}, {"memories", memories}}, questions);
  } catch (const std::exception& e) {
    warn_judge(std::string("judge unavailable, returning unjudged results: ") + e.what());
    return;
  }
  std::vector<mnemon::search_engine::RecallResult> kept;
  for (size_t i = 0; i < scores.size(); ++i) {
    if (scores[i] >= min) {
      kept.push_back(std::move(resp.results[i]));
      kept.back().relevance = round_score(scores[i]);
    }
  }
  resp.results = std::move(kept);
}

// How the new memory relates to each candidate, auto-linked ones included: a
// near-identical one is the likeliest duplicate. Empty when nothing was judged.
static std::vector<mnemon::JudgeClient::Choice>
judge_candidates(const std::string& content, const std::vector<mnemon::graph_eng::SemanticCandidate>& candidates) {
  static const std::map<std::string, std::string> kRelations = {
      {"duplicate", "the new memory says the same thing as the existing one"},
      {"supersedes", "the new memory updates or replaces the existing one"},
      {"contradicts", "the new memory conflicts with the existing one without clearly replacing it"},
      {"related", "same subject, different facts"},
      {"unrelated", "different subjects"},
  };
  const auto judge = mnemon::JudgeClient::from_env();
  if (!judge) {
    warn_judge("--judge ignored: MNEMON_JUDGE_MODEL is not set");
    return {};
  }
  if (candidates.empty()) {
    return {};
  }
  nlohmann::json existing;
  std::vector<mnemon::JudgeClient::Question> questions;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const std::string name = "c" + std::to_string(i);
    existing[name] = utf8_prefix(candidates[i].content, kJudgeContentChars);
    questions.push_back({name, "How does `new_memory` relate to existing memory `" + name + "`?"});
  }
  try {
    return judge->choose({{"new_memory", utf8_prefix(content, kJudgeContentChars)}, {"existing_memories", existing}},
                         questions, kRelations);
  } catch (const std::exception& e) {
    warn_judge(std::string("judge unavailable, leaving candidates unjudged: ") + e.what());
    return {};
  }
}

int run_mnemon(int argc, char** argv) {
  CLI::App app{"Mnemon is a standalone memory daemon based on MAGMA's four-graph architecture."};
  app.set_help_flag("-h,--help", "Print this help message and exit");
  app.fallthrough(); // global flags may follow the command
  app.add_flag_function("-v,--version", [](int) {
    std::cout << kVersion << "\n";
    std::exit(0);
  });

  g_data_dir = mnemon::paths::default_data_dir();
  app.add_option("--data-dir", g_data_dir, "base data directory (env: MNEMON_DATA_DIR)");
  app.add_option("--store", g_store_flag, "named memory store (overrides MNEMON_STORE and active file)");
  app.add_flag("--readonly", g_readonly, "open an immutable database snapshot (reject writes; create no WAL files)");
  app.add_option("--embed-model", g_embed_model, "embedding model (env: MNEMON_EMBED_MODEL; default: nomic-embed-text)");

  auto trunc8 = [](const std::string& id) { return id.size() > 8 ? id.substr(0, 8) : id; };

  // --- remember ---
  auto* remember = app.add_subcommand("remember", "Store a new insight");
  std::vector<std::string> rem_parts;
  std::string rem_cat = "general";
  int rem_imp = 3;
  std::string rem_tags;
  std::string rem_source = "user";
  std::string rem_entities;
  std::string rem_entity_mode = "merge";
  bool rem_no_diff = false;
  remember->add_option("content", rem_parts, "insight text")->required()->expected(-1);
  remember->add_option("--cat", rem_cat, "category");
  remember->add_option("--imp", rem_imp, "importance 1-5");
  remember->add_option("--tags", rem_tags, "comma-separated tags");
  remember->add_option("--source", rem_source, "source");
  remember->add_option("--entities", rem_entities, "comma-separated entities");
  remember->add_option("--entity-mode", rem_entity_mode, "entity extraction mode: merge, provided, auto");
  remember->add_flag("--no-diff", rem_no_diff);
  bool rem_judge = false;
  remember->add_flag("--judge", rem_judge,
                     "classify semantic candidates with the decision-model judge (env: MNEMON_JUDGE_MODEL)");
  remember->callback([&] {
    require_writable_mode("remember");
    std::string rem_content;
    for (size_t i = 0; i < rem_parts.size(); ++i) {
      if (i) {
        rem_content += ' ';
      }
      rem_content += rem_parts[i];
    }
    if (rem_content.size() > 8000) {
      throw CLI::ValidationError(
          "content too long (" + std::to_string(rem_content.size()) +
          " chars, max 8000); consider chunking into multiple remember calls");
    }
    if (!valid_category(rem_cat)) {
      throw CLI::ValidationError("invalid category \"" + rem_cat +
                               "\"; valid: preference, decision, fact, insight, context, general");
    }
    if (rem_imp < 1 || rem_imp > 5) {
      throw CLI::ValidationError("importance must be 1-5, got " + std::to_string(rem_imp));
    }
    auto tags = split_comma(rem_tags);
    if (tags.size() > 20) {
      throw CLI::ValidationError("too many tags (" + std::to_string(tags.size()) + ", max 20)");
    }
    for (const auto& t : tags) {
      if (t.size() > 100) {
        throw CLI::ValidationError("tag too long (" + std::to_string(t.size()) + " chars, max 100): " +
                                   utf8_prefix(t, 50));
      }
    }
    auto ent_in = split_comma(rem_entities);
    if (ent_in.size() > 50) {
      throw CLI::ValidationError("too many entities (" + std::to_string(ent_in.size()) + ", max 50)");
    }
    for (const auto& e : ent_in) {
      if (e.size() > 200) {
        throw CLI::ValidationError("entity too long (" + std::to_string(e.size()) + " chars, max 200): " +
                                   utf8_prefix(e, 50));
      }
    }
    if (!mnemon::graph_eng::valid_entity_mode(rem_entity_mode)) {
      throw std::runtime_error("invalid entity mode \"" + rem_entity_mode + "\"; valid: merge, provided, auto");
    }

    auto db = open_db();
    mnemon::OllamaClient oc = mnemon::OllamaClient::from_env_with_model(resolve_embed_model());
    const bool embedding_available = oc.available();
    std::vector<float> embed_vec;
    if (embedding_available) {
      try {
        embed_vec = oc.embed(rem_content);
        mnemon::normalize_vector(embed_vec);
      } catch (...) {
        embed_vec.clear();
      }
    }

    mnemon::graph_eng::EmbedCache embed_cache;
    if (embedding_available) {
      embed_cache = mnemon::graph_eng::build_embed_cache(*db);
    }

    mnemon::search_engine::DiffSuggestion diff_sug = mnemon::search_engine::DiffSuggestion::Add;
    std::string diff_action = "added";
    std::string duplicate_id;
    if (!rem_no_diff) {
      const auto all_insights = db->get_all_active_insights();
      // The suggestion is advisory; the caller merges or forgets deliberately.
      diff_sug =
          mnemon::search_engine::diff_insights(all_insights, rem_content, make_diff_options(embed_cache, embed_vec))
              .suggestion;
      duplicate_id = find_exact_duplicate_id(all_insights, rem_content);
      if (!duplicate_id.empty()) {
        diff_action = "skipped";
        diff_sug = mnemon::search_engine::DiffSuggestion::Duplicate;
      }
    }

    mnemon::Insight insight;
    insight.id = mnemon::new_uuid_v4();
    insight.content = rem_content;
    insight.category = rem_cat;
    insight.importance = rem_imp;
    insight.tags = tags;
    insight.entities = ent_in;
    insight.source = rem_source;
    auto now = mnemon::time_util::now_utc();
    insight.created_at = now;
    insight.updated_at = now;

    if (diff_action == "skipped") {
      db->log_op("diff-skip", insight.id, "duplicate of " + duplicate_id);
      nlohmann::json o;
      o["id"] = insight.id;
      o["content"] = rem_content;
      o["action"] = "skipped";
      o["diff_suggestion"] = mnemon::search_engine::diff_suggestion_str(diff_sug);
      o["replaced_id"] = duplicate_id;
      print_json(o);
      return;
    }

    mnemon::graph_eng::EmbedCache* ec_ptr = embedding_available ? &embed_cache : nullptr;
    if (embedding_available && !embed_vec.empty()) {
      ec_ptr = &embed_cache;
    }

    // Like the embedding, ask the extraction model before the transaction.
    const auto model_entities = mnemon::EntityExtractor().entities(rem_content, ent_in, rem_entity_mode);

    mnemon::graph_eng::EdgeStats estats;
    double ei = 0;
    std::vector<std::string> pruned_ids;
    bool embedded = false;

    try {
      db->in_transaction([&] {
        db->insert_insight(insight);
        if (!embed_vec.empty()) {
          db->update_embedding(insight.id, embed_vec);
          embedded = true;
          embed_cache[insight.id] = std::move(embed_vec);
        }
        estats = mnemon::graph_eng::on_insight_created(*db, insight, ec_ptr, rem_entity_mode, false, model_entities);
        if (!insight.entities.empty()) {
          db->update_entities(insight.id, insight.entities);
        }
        auto p = db->refresh_effective_importance(insight.id);
        ei = p.first;
        pruned_ids = db->auto_prune_with_result(mnemon::max_insights_limit(), {insight.id}, insight.id);
        db->log_op("remember", insight.id, insight.content);
      });
    } catch (...) {
      throw;
    }

    auto sem = mnemon::graph_eng::find_semantic_candidates(*db, insight, ec_ptr);
    auto cau = mnemon::graph_eng::find_causal_candidates(*db, insight);
    nlohmann::json o;
    o["id"] = insight.id;
    o["content"] = insight.content;
    o["category"] = insight.category;
    o["importance"] = insight.importance;
    o["tags"] = insight.tags;
    o["entities"] = insight.entities;
    o["action"] = diff_action;
    o["diff_suggestion"] = mnemon::search_engine::diff_suggestion_str(diff_sug);
    o["created_at"] = mnemon::time_util::rfc3339_utc(insight.created_at);
    o["edges_created"] = {{"temporal", estats.temporal},
                          {"entity", estats.entity},
                          {"causal", estats.causal},
                          {"semantic", estats.semantic}};
    std::vector<mnemon::JudgeClient::Choice> judgments;
    if (rem_judge) {
      judgments = judge_candidates(insight.content, sem);
    }
    nlohmann::json sj = nlohmann::json::array();
    for (const auto& s : sem) {
      sj.push_back({{"id", s.id},
                    {"content", s.content},
                    {"category", s.category},
                    {"similarity", s.similarity},
                    {"auto_linked", s.auto_linked}});
      if (!judgments.empty()) {
        const auto& j = judgments[sj.size() - 1];
        sj.back()["judgment"] = {{"relation", j.choice}, {"probability", round_score(j.probability)}};
      }
    }
    o["semantic_candidates"] = sj;
    nlohmann::json cj = nlohmann::json::array();
    for (const auto& c : cau) {
      cj.push_back({{"id", c.id},
                    {"content", c.content},
                    {"category", c.category},
                    {"hop", c.hop},
                    {"via_edge", c.via_edge},
                    {"causal_signal", c.causal_signal},
                    {"suggested_sub_type", c.suggested_sub_type}});
    }
    o["causal_candidates"] = cj;
    o["embedded"] = embedded;
    o["effective_importance"] = ei;
    o["auto_pruned"] = static_cast<int>(pruned_ids.size());
    o["auto_pruned_ids"] = pruned_ids;
    emit_remember_event(insight.id, insight.category, insight.importance, diff_action, resolve_store());
    print_json(o);
  });

  // --- recall ---
  auto* recall = app.add_subcommand("recall", "Retrieve insights");
  std::vector<std::string> rec_parts;
  std::string rec_cat;
  std::string rec_source;
  int rec_limit = 10;
  bool rec_basic = false;
  bool rec_smart = false;
  bool rec_verbose = false;
  bool rec_brief = false;
  int rec_excerpt = kDefaultBriefExcerptChars;
  std::string rec_intent;
  recall->add_option("query", rec_parts)->required()->expected(-1);
  recall->add_option("--cat", rec_cat);
  recall->add_option("--source", rec_source);
  recall->add_option("--limit", rec_limit);
  recall->add_flag("--basic", rec_basic);
  recall->add_flag("--smart", rec_smart)->group("");
  recall->add_option("--intent", rec_intent);
  recall->add_flag("--verbose", rec_verbose, "output full recall response (signals, meta, timestamps)");
  recall->add_flag("--brief", rec_brief,
                   "output short excerpts for discovery; use 'mnemon show <id>' for full content");
  recall->add_option("--excerpt-chars", rec_excerpt, "maximum characters per --brief excerpt");
  bool rec_judge = false;
  double rec_judge_min = 0.5;
  recall->add_flag("--judge", rec_judge,
                   "score results with the decision-model judge and drop irrelevant ones (env: MNEMON_JUDGE_MODEL)");
  recall->add_option("--judge-min", rec_judge_min,
                     "minimum judge relevance (0-1) a result needs to be kept with --judge (default 0.5)");
  recall->callback([&] {
    require_positive_limit("--limit", rec_limit);
    validate_brief_excerpt_chars(rec_brief, rec_excerpt);
    if (rec_brief && rec_verbose) {
      throw CLI::ValidationError("--brief and --verbose cannot be used together");
    }
    if (rec_judge && !(rec_judge_min >= 0 && rec_judge_min <= 1)) {
      std::ostringstream message;
      message << "--judge-min must be between 0 and 1, got " << rec_judge_min;
      throw CLI::ValidationError(message.str());
    }
    std::string rec_query;
    for (size_t i = 0; i < rec_parts.size(); ++i) {
      if (i) {
        rec_query += ' ';
      }
      rec_query += rec_parts[i];
    }
    auto db = open_db();
    if (rec_basic) {
      if (rec_judge) {
        warn_judge("--judge is ignored with --basic");
      }
      mnemon::QueryFilter qf;
      qf.keyword = rec_query;
      qf.category = rec_cat;
      qf.source = rec_source;
      qf.limit = rec_limit;
      auto results = db->query_insights(qf);
      std::vector<std::string> ids;
      for (const auto& r : results) {
        ids.push_back(r.id);
      }
      db->log_read("recall:basic", "", "q=" + rec_query + " hits=" + std::to_string(results.size()), ids);
      if (rec_brief) {
        nlohmann::json brief = nlohmann::json::array();
        for (const auto& i : results) {
          nlohmann::json item;
          item["id"] = i.id;
          item["excerpt"] = make_brief_excerpt(i.content, rec_excerpt);
          if (!i.category.empty()) {
            item["category"] = i.category;
          }
          brief.push_back(item);
        }
        print_json_compact(make_brief_response(brief, ""));
        return;
      }
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& i : results) {
        arr.push_back(mnemon::insight_to_json(i));
      }
      print_json(arr);
      return;
    }
    std::optional<mnemon::search_engine::Intent> ov;
    if (!rec_intent.empty()) {
      auto p = mnemon::search_engine::intent_from_string(rec_intent);
      if (!p) {
        throw CLI::ValidationError("unknown intent \"" + rec_intent + "\"; valid: WHY, WHEN, ENTITY, GENERAL");
      }
      ov = *p;
    }
    std::vector<float> qvec;
    mnemon::OllamaClient oc = mnemon::OllamaClient::from_env_with_model(resolve_embed_model());
    const bool embedding_available = oc.available();
    if (embedding_available) {
      try {
        qvec = oc.embed(rec_query, mnemon::EmbedTask::Query);
        mnemon::normalize_vector(qvec);
      } catch (...) {
        qvec.clear();
      }
      if (qvec.empty()) {
        std::cerr << "warning: query embedding failed for model " << nlohmann::json(oc.model).dump()
                  << "; continuing without vector similarity (check --embed-model or MNEMON_EMBED_MODEL and run "
                     "'mnemon embed --status')\n";
      }
    }
    auto known_ents = db->load_known_entities();
    auto qents = mnemon::graph_eng::extract_entities_indexed(rec_query, known_ents);
    auto resp =
        mnemon::search_engine::intent_aware_recall(*db, rec_query, qvec, qents, rec_limit, ov,
                                                   {.category = rec_cat, .source = rec_source});
    if (rec_judge) {
      judge_recall(rec_query, rec_judge_min, resp);
    }
    std::vector<std::string> ids;
    for (const auto& r : resp.results) {
      ids.push_back(r.insight.id);
    }
    db->log_read("recall", "", "q=" + rec_query + " hits=" + std::to_string(resp.results.size()), ids);
    if (rec_verbose) {
      nlohmann::json out;
      nlohmann::json rj = nlohmann::json::array();
      for (const auto& r : resp.results) {
        rj.push_back(recall_result_json(r));
      }
      out["results"] = rj;
      nlohmann::json meta;
      meta["intent"] = mnemon::search_engine::intent_str(resp.meta.intent);
      meta["intent_source"] = resp.meta.intent_source;
      meta["anchor_count"] = resp.meta.anchor_count;
      meta["traversed"] = resp.meta.traversed;
      if (!resp.meta.hint.empty()) {
        meta["hint"] = resp.meta.hint;
      }
      out["meta"] = meta;
      print_json(out);
    } else if (rec_brief) {
      nlohmann::json brief = nlohmann::json::array();
      for (const auto& r : resp.results) {
        double score = round_score(r.score);
        nlohmann::json item;
        item["id"] = r.insight.id;
        item["excerpt"] = make_brief_excerpt(r.insight.content, rec_excerpt);
        if (!r.insight.category.empty()) {
          item["category"] = r.insight.category;
        }
        item["score"] = score;
        item["confidence"] = confidence_label(score);
        if (r.superseded) {
          item["superseded"] = true;
        }
        if (r.relevance) {
          item["relevance"] = *r.relevance;
        }
        brief.push_back(item);
      }
      print_json_compact(make_brief_response(brief, resp.meta.hint));
    } else {
      nlohmann::json out;
      nlohmann::json rj = nlohmann::json::array();
      for (const auto& r : resp.results) {
        rj.push_back(compact_recall_result_json(r));
      }
      out["results"] = rj;
      if (!resp.meta.hint.empty()) {
        out["hint"] = resp.meta.hint;
      }
      print_json(out);
    }
  });

  // --- search ---
  auto* search = app.add_subcommand("search", "Token search");
  std::vector<std::string> sea_parts;
  int sea_limit = 10;
  bool sea_brief = false;
  int sea_excerpt = kDefaultBriefExcerptChars;
  search->add_option("query", sea_parts)->required()->expected(-1);
  search->add_option("--limit", sea_limit);
  search->add_flag("--brief", sea_brief,
                   "output short excerpts for discovery; use 'mnemon show <id>' for full content");
  search->add_option("--excerpt-chars", sea_excerpt, "maximum characters per --brief excerpt");
  search->callback([&] {
    require_positive_limit("--limit", sea_limit);
    validate_brief_excerpt_chars(sea_brief, sea_excerpt);
    std::string sea_q;
    for (size_t i = 0; i < sea_parts.size(); ++i) {
      if (i) {
        sea_q += ' ';
      }
      sea_q += sea_parts[i];
    }
    auto db = open_db();
    auto all = db->get_all_active_insights();
    auto scored = mnemon::search_engine::keyword_search(all, sea_q, sea_limit);
    std::vector<std::string> ids;
    for (const auto& r : scored) {
      ids.push_back(r.insight.id);
    }
    db->log_read("search", "", "q=" + sea_q + " hits=" + std::to_string(scored.size()), ids);
    if (sea_brief) {
      nlohmann::json brief = nlohmann::json::array();
      for (const auto& s : scored) {
        nlohmann::json item;
        item["id"] = s.insight.id;
        item["excerpt"] = make_brief_excerpt(s.insight.content, sea_excerpt);
        if (!s.insight.category.empty()) {
          item["category"] = s.insight.category;
        }
        item["score"] = round_score(s.score);
        brief.push_back(item);
      }
      print_json_compact(make_brief_response(brief, ""));
      return;
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& s : scored) {
      arr.push_back({{"id", s.insight.id},
                     {"content", s.insight.content},
                     {"category", s.insight.category},
                     {"importance", s.insight.importance},
                     {"tags", s.insight.tags},
                     {"score", s.score}});
    }
    print_json(arr);
  });

  // --- show ---
  auto* show = app.add_subcommand("show", "Show one full insight by ID");
  std::string show_id;
  show->add_option("id", show_id)->required();
  show->callback([&] {
    auto db = open_db();
    auto ins = db->get_insight_by_id(show_id);
    if (!ins) {
      throw std::runtime_error("insight " + show_id + " not found");
    }
    db->log_read("show", ins->id, "full insight", {ins->id});
    print_json(mnemon::insight_to_json(*ins));
  });

  // --- link ---
  auto* link = app.add_subcommand("link", "Link insights");
  std::string l_src, l_tgt;
  std::string l_type = "semantic";
  double l_weight = 0.5;
  std::string l_meta;
  link->add_option("source", l_src)->required();
  link->add_option("target", l_tgt)->required();
  link->add_option("--type", l_type);
  link->add_option("--weight", l_weight);
  link->add_option("--meta", l_meta);
  link->callback([&] {
    require_writable_mode("link");
    auto et = mnemon::parse_edge_type(l_type);
    if (!et) {
      throw CLI::ValidationError("invalid edge type \"" + l_type + "\"; valid: " + mnemon::kEdgeTypeNames);
    }
    if (l_weight < 0 || l_weight > 1.0) {
      std::ostringstream os;
      os.setf(std::ios::fixed);
      os.precision(2);
      os << "weight must be between 0.0 and 1.0, got " << l_weight;
      throw CLI::ValidationError(os.str());
    }
    auto db = open_db();
    if (!db->get_insight_by_id(l_src)) {
      throw std::runtime_error("source insight " + l_src + " not found");
    }
    if (!db->get_insight_by_id(l_tgt)) {
      throw std::runtime_error("target insight " + l_tgt + " not found");
    }
    std::map<std::string, std::string> metadata = {{"created_by", "claude"}};
    if (!l_meta.empty()) {
      auto mj = nlohmann::json::parse(l_meta, nullptr, false);
      if (!mj.is_object()) {
        throw CLI::ValidationError("invalid metadata JSON");
      }
      for (auto it = mj.begin(); it != mj.end(); ++it) {
        if (!it.value().is_string()) {
          throw CLI::ValidationError("--meta values must be JSON strings (match Go map[string]string)");
        }
        metadata[it.key()] = it.value().get<std::string>();
      }
      metadata["created_by"] = "claude";
    }
    auto now = mnemon::time_util::now_utc();
    mnemon::Edge e1{l_src, l_tgt, *et, l_weight, metadata, now};
    mnemon::Edge e2{l_tgt, l_src, *et, l_weight, metadata, now};
    const auto insert = [&](const mnemon::Edge& e) {
      try {
        db->insert_edge(e);
      } catch (const std::exception& ex) {
        throw std::runtime_error("create edge " + e.source_id + "→" + e.target_id + ": " + ex.what());
      }
    };
    insert(e1);
    if (!mnemon::is_directed(*et)) {
      insert(e2);
    }
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(2);
    os << trunc8(l_src) << "→" << trunc8(l_tgt) << " type=" << l_type << " weight=" << l_weight;
    db->log_op("link", l_src, os.str());
    nlohmann::json o;
    o["status"] = "linked";
    o["source_id"] = l_src;
    o["target_id"] = l_tgt;
    o["edge_type"] = l_type;
    o["weight"] = l_weight;
    o["metadata"] = metadata;
    print_json(o);
  });

  // --- triage ---
  auto* triage = app.add_subcommand("triage", "Suggest which recalled insights to include from labeled examples");
  std::vector<std::string> tri_ids;
  mnemon::search_engine::TriageOptions tri_opts;
  triage->add_option("id", tri_ids, "candidate insight IDs")->required()->expected(-1);
  triage->add_option("--used", tri_opts.used, "ID of a useful example (repeatable)")->allow_extra_args(false);
  triage->add_option("--skipped", tri_opts.skipped, "ID of a rejected example (repeatable)")->allow_extra_args(false);
  triage->add_option("--min-similarity", tri_opts.min_similarity,
                     "minimum cosine similarity to the winning example (default 0.85)");
  triage->add_option("--min-margin", tri_opts.min_margin,
                     "minimum gap between the two similarities (default 0.05; ties always abstain)");
  triage->callback([&] {
    mnemon::search_engine::validate_triage(tri_ids, tri_opts);
    auto db = open_db();
    nlohmann::json rows = nlohmann::json::array();
    const auto match_json = [](const mnemon::search_engine::TriageMatch& m) {
      return nlohmann::json{{"id", m.id}, {"similarity", m.similarity}};
    };
    for (const auto& r : mnemon::search_engine::triage(*db, tri_ids, tri_opts)) {
      nlohmann::json row{{"id", r.id}, {"decision", r.decision}};
      if (!r.reason.empty()) {
        row["reason"] = r.reason;
      }
      if (r.used) {
        row["used"] = match_json(*r.used);
        row["skipped"] = match_json(*r.skipped);
      }
      rows.push_back(std::move(row));
    }
    print_json_compact({{"results", std::move(rows)}});
  });

  // --- related ---
  auto* related = app.add_subcommand("related", "Related insights");
  std::string rel_id;
  std::string rel_edge;
  int rel_depth = 2;
  related->add_option("id", rel_id)->required();
  related->add_option("--edge", rel_edge);
  related->add_option("--depth", rel_depth);
  related->callback([&] {
    auto db = open_db();
    if (!db->get_insight_by_id(rel_id)) {
      throw std::runtime_error("insight not found");
    }
    std::optional<mnemon::EdgeType> ef;
    if (!rel_edge.empty()) {
      auto p = mnemon::parse_edge_type(rel_edge);
      if (!p) {
        throw CLI::ValidationError("invalid edge type \"" + rel_edge + "\"; valid: " + mnemon::kEdgeTypeNames);
      }
      ef = *p;
    }
    auto nodes = mnemon::graph_eng::bfs(*db, rel_id, {rel_depth, 0, ef});
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& n : nodes) {
      nlohmann::json item;
      item["id"] = n.insight.id;
      item["content"] = n.insight.content;
      item["category"] = n.insight.category;
      item["importance"] = n.insight.importance;
      item["depth"] = n.hop;
      item["via_edge_type"] = mnemon::edge_type_str(n.via_edge.edge_type);
      arr.push_back(std::move(item));
    }
    print_json(arr);
  });

  // --- forget ---
  auto* forget = app.add_subcommand("forget", "Soft-delete");
  std::string forg_id;
  forget->add_option("id", forg_id)->required();
  forget->callback([&] {
    require_writable_mode("forget");
    auto db = open_db();
    db->soft_delete_insight(forg_id);
    db->log_op("forget", forg_id, "");
    print_json(nlohmann::json{{"id", forg_id}, {"status", "deleted"}, {"message", "Insight soft-deleted successfully"}});
  });

  // --- gc ---
  auto* gc = app.add_subcommand("gc", "Retention GC");
  double gc_thr = 0.5;
  int gc_lim = 20;
  std::string gc_keep;
  gc->add_option("--threshold", gc_thr);
  gc->add_option("--limit", gc_lim);
  gc->add_option("--keep", gc_keep);
  bool gc_compact = false;
  gc->add_flag("--compact", gc_compact, "rewrite the database with VACUUM to speed up cold recalls");
  gc->callback([&] {
    require_positive_limit("--limit", gc_lim);
    require_non_negative_float("--threshold", gc_thr);
    auto db = open_db();
    if (gc_compact) {
      require_writable_mode("gc --compact");
      const auto [before, after] = db->compact();
      db->log_op("gc_compact", "", "bytes " + std::to_string(before) + " -> " + std::to_string(after));
      print_json(nlohmann::json{{"status", "compacted"}, {"bytes_before", before}, {"bytes_after", after}});
      return;
    }
    if (!gc_keep.empty()) {
      require_writable_mode("gc --keep");
      auto ins = db->get_insight_by_id(gc_keep);
      if (!ins) {
        throw std::runtime_error("insight " + gc_keep + " not found");
      }
      db->boost_retention(gc_keep);
      double ei = db->refresh_effective_importance(gc_keep).first;
      db->log_op("gc_keep", gc_keep, ins->content);
      int na = ins->access_count + 3;
      print_json(nlohmann::json{{"status", "retained"},
                                {"id", gc_keep},
                                {"content", ins->content},
                                {"new_access", na},
                                {"effective_importance", ei},
                                {"immune", db->is_immune(ins->importance, na)}});
      return;
    }
    auto [cands, total] = db->get_retention_candidates(gc_thr, gc_lim);
    std::ostringstream ld;
    ld << "threshold=" << std::fixed << std::setprecision(2) << gc_thr << " found=" << cands.size()
       << " total=" << total;
    db->log_op("gc", "", ld.str());
    nlohmann::json cj = nlohmann::json::array();
    for (const auto& c : cands) {
      cj.push_back({{"insight", mnemon::insight_to_json(c.insight)},
                    {"effective_importance", c.effective_importance},
                    {"days_since_access", c.days_since_access},
                    {"edge_count", c.edge_count},
                    {"immune", c.immune}});
    }
    // Report the ceiling the way it is configured rather than the sentinel
    // auto_prune consumes: 0 is how MNEMON_MAX_INSIGHTS spells "no cap".
    int max_insights_report = mnemon::max_insights_limit();
    if (max_insights_report == mnemon::kMaxInsightsUnlimited) {
      max_insights_report = 0;
    }
    print_json(nlohmann::json{{"total_insights", total},
                              {"threshold", gc_thr},
                              {"candidates_found", static_cast<int>(cands.size())},
                              {"candidates", cj},
                              {"max_insights", max_insights_report},
                              {"actions",
                               {{"purge", "mnemon forget <id>"}, {"keep", "mnemon gc --keep <id>"}}}});
  });

  // --- embed ---
  auto* embed = app.add_subcommand("embed", "Embeddings");
  std::string emb_id;
  bool emb_all = false;
  bool emb_status = false;
  embed->add_option("id", emb_id);
  embed->add_flag("--all", emb_all);
  embed->add_flag("--status", emb_status);
  embed->callback([&] {
    auto db = open_db();
    mnemon::OllamaClient oc = mnemon::OllamaClient::from_env_with_model(resolve_embed_model());
    const bool embedding_available = oc.available();
    if (emb_status) {
      // Discovery can succeed while the configured model is missing or cannot
      // embed. Only this command pays for the extra probe.
      bool model_works = false;
      if (embedding_available) {
        try {
          model_works = !oc.embed("availability probe").empty();
        } catch (const std::exception&) {
        }
      }
      auto [tot, emb] = db->embedding_stats();
      int pct = tot > 0 ? static_cast<int>(std::lround(100.0 * static_cast<double>(emb) / static_cast<double>(tot))) : 0;
      print_json(nlohmann::json{{"total_insights", tot},
                                 {"embedded", emb},
                                 {"coverage", std::to_string(pct) + "%"},
                                 {"embedding_available", model_works},
                                 {"ollama_available", embedding_available}, // Provider reachability only.
                                 {"protocol", oc.protocol_string()},
                                 {"model", oc.model}});
      return;
    }
    require_writable_mode("embed");
    if (!embedding_available) {
      if (oc.protocol_string() == "ollama") {
        throw std::runtime_error("Ollama embedding provider not available at " + oc.endpoint +
                                 " — install with: brew install ollama && ollama pull " + oc.model);
      }
      throw std::runtime_error("OpenAI-compatible embedding provider not available at " + oc.endpoint);
    }
    if (!emb_id.empty()) {
      auto ins = db->get_insight_by_id(emb_id);
      if (!ins) {
        throw std::runtime_error("insight " + emb_id + " not found");
      }
      auto vec = oc.embed(ins->content);
      mnemon::normalize_vector(vec);
      db->update_embedding(emb_id, vec);
      db->log_op("embed", emb_id, "dim=" + std::to_string(vec.size()) + " model=" + oc.model);
      print_json(
          nlohmann::json{{"status", "embedded"}, {"id", emb_id}, {"dimension", vec.size()}, {"model", oc.model}});
      return;
    }
    if (!emb_all) {
      throw CLI::ValidationError("specify --all to backfill, --status to check coverage, or provide an insight ID");
    }
    auto missing = db->get_insights_without_embedding(0);
    if (missing.empty()) {
      print_json(nlohmann::json{{"status", "complete"}, {"message", "all insights already have embeddings"}});
      return;
    }
    int ok = 0, bad = 0;
    for (const auto& ins : missing) {
      try {
        auto vec = oc.embed(ins.content);
        mnemon::normalize_vector(vec);
        db->update_embedding(ins.id, vec);
        ok++;
      } catch (...) {
        bad++;
      }
    }
    db->log_op("embed:backfill", "", "succeeded=" + std::to_string(ok) + " failed=" + std::to_string(bad) + " model=" + oc.model);
    print_json(nlohmann::json{
        {"status", "backfill_complete"}, {"succeeded", ok}, {"failed", bad}, {"model", oc.model}});
  });

  // --- status ---
  auto* status = app.add_subcommand("status", "Statistics");
  status->callback([&] {
    auto db = open_db();
    auto st = db->get_stats();
    nlohmann::json by;
    for (const auto& [k, v] : st.by_category) {
      by[k] = v;
    }
    nlohmann::json te = nlohmann::json::array();
    for (const auto& e : st.top_entities) {
      te.push_back({{"entity", e.entity}, {"count", e.count}});
    }
    int64_t sz = 0;
    if (fs::exists(db->path())) {
      std::error_code ec;
      sz = static_cast<int64_t>(fs::file_size(db->path(), ec));
    }
    print_json(nlohmann::json{{"total_insights", st.total},
                              {"deleted_insights", st.deleted_count},
                              {"by_category", by},
                              {"edge_count", st.edge_count},
                              {"top_entities", te},
                              {"oplog_count", st.oplog_count},
                              {"db_path", fs::absolute(db->path()).string()},
                              {"db_size_bytes", sz}});
  });

  // --- log ---
  auto* logc = app.add_subcommand("log", "Operation log");
  int log_limit = 20;
  logc->add_option("--limit", log_limit);
  logc->callback([&] {
    require_positive_limit("--limit", log_limit);
    auto db = open_db();
    auto entries = db->get_oplog(log_limit);
    if (entries.empty()) {
      std::cout << "No operations recorded yet.\n";
      return;
    }
    std::cout << "TIME                  OP        INSIGHT   DETAIL\n";
    std::cout << "----                  --        -------   ------\n";
    for (const auto& e : entries) {
      std::string ins = e.insight_id;
      if (ins.size() > 8) {
        ins.resize(8);
      }
      std::string det = e.detail;
      if (utf8_len(det) > 60) {
        det = utf8_prefix(det, 57) + "...";
      }
      std::cout << e.created_at << "  " << std::left << std::setw(8) << e.operation << "  " << std::setw(8) << ins
                << "  " << det << "\n";
    }
  });

  // --- receipt ---
  auto* receipt = app.add_subcommand("receipt", "Export a privacy-safe memory operation receipt");
  int receipt_limit = 20;
  receipt->add_option("--limit", receipt_limit);
  receipt->callback([&] {
    require_positive_limit("--limit", receipt_limit);
    auto db = open_db();
    auto entries = db->get_oplog(receipt_limit);

    auto hash_if_present = [](const std::string& v) -> std::string {
      if (v.empty()) return "";
      return sha256_hex(v);
    };

    nlohmann::json events = nlohmann::json::array();
    for (const auto& e : entries) {
      nlohmann::json ev;
      ev["event_name"] = "mnemon.memory.operation.observed";
      ev["operation"] = e.operation;
      ev["created_at"] = e.created_at;
      std::string id_hash = hash_if_present(e.insight_id);
      if (!id_hash.empty()) ev["insight_id_hash"] = id_hash;
      std::string detail_hash = hash_if_present(e.detail);
      if (!detail_hash.empty()) ev["detail_hash"] = detail_hash;
      ev["detail_present"] = !e.detail.empty();
      events.push_back(ev);
    }

    nlohmann::json doc;
    doc["schema"] = "mnemon.memory.receipt.v1";
    doc["generated_at"] = mnemon::time_util::rfc3339_utc(mnemon::time_util::now_utc());
    doc["store"] = resolve_store();
    doc["limit"] = receipt_limit;
    doc["count"] = static_cast<int>(events.size());
    doc["privacy"] = {
        {"raw_detail_included", false},
        {"hash_algorithm", "sha256"},
        {"note", "Raw memory contents, recall queries, paths, and operation details are omitted; only hashes and operation metadata are emitted."},
    };
    doc["events"] = events;
    print_json(doc);
  });

  // --- store ---
  auto* store = app.add_subcommand("store", "Store management");
  auto* st_list = store->add_subcommand("list", "List stores");
  st_list->callback([&] {
    auto names = mnemon::paths::list_stores(g_data_dir);
    if (names.empty()) {
      std::cout << "  (no stores yet — run 'mnemon store create <name>' or any command to create default)\n";
      return;
    }
    std::string active = resolve_store();
    for (const auto& n : names) {
      std::string marker = (n == active) ? "* " : "  ";
      std::cout << marker << n << "\n";
    }
  });
  auto* st_create = store->add_subcommand("create", "Create store");
  std::string st_name;
  st_create->add_option("name", st_name)->required();
  st_create->callback([&] {
    require_writable_mode("store create");
    if (!mnemon::paths::valid_store_name(st_name)) {
      throw CLI::ValidationError("invalid store name \"" + st_name + "\": must match [a-zA-Z0-9][a-zA-Z0-9_-]*");
    }
    if (mnemon::paths::store_exists(g_data_dir, st_name)) {
      throw CLI::ValidationError("store \"" + st_name + "\" already exists");
    }
    std::string dir = mnemon::paths::store_dir(g_data_dir, st_name);
    auto db = mnemon::Database::open_readwrite(dir);
    db.reset();
    std::cout << "Created store \"" << st_name << "\"\n";
  });
  auto* st_set = store->add_subcommand("set", "Set active store");
  std::string st_setname;
  st_set->add_option("name", st_setname)->required();
  st_set->callback([&] {
    require_writable_mode("store set");
    if (!mnemon::paths::valid_store_name(st_setname)) {
      throw CLI::ValidationError("invalid store name \"" + st_setname + "\": must match [a-zA-Z0-9][a-zA-Z0-9_-]*");
    }
    if (!mnemon::paths::store_exists(g_data_dir, st_setname)) {
      throw std::runtime_error("store \"" + st_setname + "\" does not exist (use 'mnemon store create " + st_setname +
                              "' first)");
    }
    if (!mnemon::paths::write_active(g_data_dir, st_setname)) {
      throw std::runtime_error("write active file");
    }
    std::cout << "Active store set to \"" << st_setname << "\"\n";
  });
  auto* st_rem = store->add_subcommand("remove", "Remove store");
  std::string st_remname;
  st_rem->add_option("name", st_remname)->required();
  st_rem->callback([&] {
    require_writable_mode("store remove");
    if (!mnemon::paths::valid_store_name(st_remname)) {
      throw CLI::ValidationError("invalid store name \"" + st_remname + "\": must match [a-zA-Z0-9][a-zA-Z0-9_-]*");
    }
    if (!mnemon::paths::store_exists(g_data_dir, st_remname)) {
      throw std::runtime_error("store \"" + st_remname + "\" does not exist");
    }
    if (st_remname == resolve_store()) {
      throw std::runtime_error("cannot remove the active store \"" + st_remname +
                              "\" (switch first with 'mnemon store set <other>')");
    }
    fs::remove_all(mnemon::paths::store_dir(g_data_dir, st_remname));
    std::cout << "Removed store \"" << st_remname << "\"\n";
  });

  // --- event ---
  auto* event_cmd = app.add_subcommand("event", "Emit Mnemon harness lifecycle events");
  auto* event_emit_cmd = event_cmd->add_subcommand("emit", "Append one lifecycle event to the harness eventlog");
  std::string ev_topic;
  std::string ev_root = ".";
  std::string ev_payload_str = "{}";
  std::string ev_correlation_id;
  std::string ev_loop;
  std::string ev_host;
  event_emit_cmd->add_option("topic", ev_topic)->required();
  event_emit_cmd->add_option("--root", ev_root, "project root whose .mnemon/events.jsonl should receive the event");
  event_emit_cmd->add_option("--payload", ev_payload_str, "event payload JSON object");
  event_emit_cmd->add_option("--correlation-id", ev_correlation_id, "correlation id; generated when unset");
  event_emit_cmd->add_option("--loop", ev_loop, "loop id associated with the event");
  event_emit_cmd->add_option("--host", ev_host, "host id associated with the event");
  event_emit_cmd->callback([&] {
    nlohmann::json payload = nlohmann::json::object();
    if (!ev_payload_str.empty() && ev_payload_str != "{}") {
      try {
        payload = nlohmann::json::parse(ev_payload_str);
      } catch (...) {
        throw std::runtime_error("decode payload: invalid JSON");
      }
    }
    HarnessEventOpts opts;
    opts.root = ev_root;
    opts.topic = ev_topic;
    opts.payload = payload;
    opts.correlation_id = ev_correlation_id;
    opts.loop = ev_loop;
    opts.host = ev_host;
    auto [event_id, path] = emit_harness_event(opts);
    std::cout << "emitted " << event_id << "\n";
    std::cout << "path: " << path << "\n";
  });

  // --- setup ---
  auto* setup = app.add_subcommand("setup", "Deploy mnemon into LLM CLI environments");
  std::string setup_target;
  bool setup_eject = false;
  bool setup_yes = false;
  bool setup_global = false;
  setup->add_option("--target", setup_target)->description("claude-code | codex | cursor | zcode | minimax-code | trae | qoder | qoderwork | codebuddy | workbuddy | kimi | opencode | openclaw | nanobot | pi | hermes | alma");
  setup->add_flag("--eject", setup_eject);
  setup->add_flag("--yes", setup_yes);
  setup->add_flag("--global", setup_global);
  setup->callback([&] {
    mnemon::setup::RunOptions ro;
    ro.data_dir = g_data_dir;
    ro.version = kVersion;
    ro.target = setup_target;
    ro.eject = setup_eject;
    ro.yes = setup_yes;
    ro.global = setup_global;
    mnemon::setup::run(ro);
  });

  // --- import ---
  auto* import_cmd = app.add_subcommand("import", "Import a memory draft file");
  std::string import_file;
  bool import_no_diff = false;
  bool import_dry_run = false;
  import_cmd->add_option("file", import_file, "memory draft JSON file (schema_version: \"1\")")->required();
  import_cmd->add_flag("--no-diff", import_no_diff, "skip deduplication; insert all insights as new");
  import_cmd->add_flag("--dry-run", import_dry_run, "validate the draft file without writing to the database");
  import_cmd->callback([&] {
    require_writable_mode("import");
    // --- parse and validate draft ---
    std::ifstream f(import_file, std::ios::binary);
    if (!f) {
      throw std::runtime_error("read file: " + import_file + ": No such file or directory");
    }
    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    nlohmann::json draft_j;
    try {
      draft_j = nlohmann::json::parse(raw);
    } catch (const std::exception& ex) {
      throw std::runtime_error(std::string("parse JSON: ") + ex.what());
    }

    std::string schema_version = draft_j.value("schema_version", "");
    if (schema_version != "1") {
      throw std::runtime_error("invalid draft: unsupported schema_version \"" + schema_version + "\" (expected \"1\")");
    }
    if (!draft_j.contains("insights") || !draft_j["insights"].is_array()) {
      throw std::runtime_error("invalid draft: insights array is empty; nothing to import");
    }
    auto& j_insights = draft_j["insights"];
    if (j_insights.empty()) {
      throw std::runtime_error("invalid draft: insights array is empty; nothing to import");
    }

    std::string draft_source = draft_j.value("source", "");

    struct DraftInsight {
      std::string content;
      std::string category;
      int importance{3};
      std::vector<std::string> tags;
      std::vector<std::string> entities;
      std::string source;
      std::string created_at;
    };
    struct DraftEdge {
      int source_index{0};
      int target_index{0};
      std::string edge_type;
      double weight{0.5};
      std::string reason;
    };

    std::vector<DraftInsight> draft_insights;
    for (size_t i = 0; i < j_insights.size(); ++i) {
      const auto& ji = j_insights[i];
      DraftInsight di;
      di.content = ji.value("content", "");
      if (di.content.empty()) {
        throw std::runtime_error("invalid draft: insights[" + std::to_string(i) + "]: content is required");
      }
      if (di.content.size() > 8000) {
        throw std::runtime_error("invalid draft: insights[" + std::to_string(i) + "]: content too long (" +
                                 std::to_string(di.content.size()) + " chars, max 8000)");
      }
      di.category = ji.value("category", "general");
      if (di.category.empty()) di.category = "general";
      if (!valid_category(di.category)) {
        throw std::runtime_error("invalid draft: insights[" + std::to_string(i) + "]: invalid category \"" +
                                 di.category + "\"");
      }
      di.importance = ji.value("importance", 0);
      if (di.importance == 0) di.importance = 3;
      if (di.importance < 1 || di.importance > 5) {
        throw std::runtime_error("invalid draft: insights[" + std::to_string(i) + "]: importance must be 1-5, got " +
                                 std::to_string(di.importance));
      }
      if (ji.contains("tags") && ji["tags"].is_array()) {
        for (const auto& t : ji["tags"]) {
          di.tags.push_back(t.get<std::string>());
        }
      }
      if (di.tags.size() > 20) {
        throw std::runtime_error("invalid draft: insights[" + std::to_string(i) + "]: too many tags (" +
                                 std::to_string(di.tags.size()) + ", max 20)");
      }
      if (ji.contains("entities") && ji["entities"].is_array()) {
        for (const auto& e : ji["entities"]) {
          di.entities.push_back(e.get<std::string>());
        }
      }
      if (di.entities.size() > 50) {
        throw std::runtime_error("invalid draft: insights[" + std::to_string(i) + "]: too many entities (" +
                                 std::to_string(di.entities.size()) + ", max 50)");
      }
      di.source = ji.value("source", "");
      di.created_at = ji.value("created_at", "");
      if (!di.created_at.empty()) {
        try {
          mnemon::time_util::parse_rfc3339(di.created_at);
        } catch (...) {
          throw std::runtime_error("invalid draft: insights[" + std::to_string(i) +
                                   "]: created_at \"" + di.created_at +
                                   "\" is not RFC 3339 (e.g. 2024-01-15T09:30:00Z)");
        }
      }
      draft_insights.push_back(std::move(di));
    }

    std::vector<DraftEdge> draft_edges;
    if (draft_j.contains("edges") && draft_j["edges"].is_array()) {
      int n = static_cast<int>(draft_insights.size());
      for (size_t i = 0; i < draft_j["edges"].size(); ++i) {
        const auto& je = draft_j["edges"][i];
        DraftEdge de;
        de.source_index = je.value("source_index", -1);
        de.target_index = je.value("target_index", -1);
        if (de.source_index < 0 || de.source_index >= n) {
          throw std::runtime_error("invalid draft: edges[" + std::to_string(i) + "]: source_index " +
                                   std::to_string(de.source_index) + " out of range [0," + std::to_string(n) + ")");
        }
        if (de.target_index < 0 || de.target_index >= n) {
          throw std::runtime_error("invalid draft: edges[" + std::to_string(i) + "]: target_index " +
                                   std::to_string(de.target_index) + " out of range [0," + std::to_string(n) + ")");
        }
        if (de.source_index == de.target_index) {
          throw std::runtime_error("invalid draft: edges[" + std::to_string(i) +
                                   "]: source_index and target_index must differ");
        }
        de.edge_type = je.value("edge_type", "");
        auto et = mnemon::parse_edge_type(de.edge_type);
        if (!et) {
          throw std::runtime_error("invalid draft: edges[" + std::to_string(i) + "]: invalid edge_type \"" +
                                   de.edge_type + "\" (valid: " + mnemon::kEdgeTypeNames + ")");
        }
        de.weight = je.value("weight", 0.0);
        if (de.weight == 0.0) de.weight = 0.5;
        if (de.weight < 0.0 || de.weight > 1.0) {
          throw std::runtime_error("invalid draft: edges[" + std::to_string(i) + "]: weight " +
                                   std::to_string(de.weight) + " out of range [0.0, 1.0]");
        }
        de.reason = je.value("reason", "");
        draft_edges.push_back(std::move(de));
      }
    }

    if (import_dry_run) {
      std::cout << "Dry run: " << draft_insights.size() << " insights, " << draft_edges.size()
                << " explicit edges — validation passed.\n";
      return;
    }

    // --- write path ---
    auto db = open_db();
    mnemon::OllamaClient oc = mnemon::OllamaClient::from_env_with_model(resolve_embed_model());
    const bool embedding_available = oc.available();

    mnemon::graph_eng::EmbedCache embed_cache;
    if (embedding_available) {
      embed_cache = mnemon::graph_eng::build_embed_cache(*db);
    }

    // resolve source helper
    auto resolved_source = [&](int idx) -> std::string {
      if (!draft_insights[idx].source.empty()) return draft_insights[idx].source;
      if (!draft_source.empty()) return draft_source;
      return "import";
    };

    struct ImportResult {
      int index{0};
      std::string id;
      std::string content;
      std::string action;
      std::string error;
    };

    std::map<int, std::string> imported;  // draft index → assigned insight ID
    std::map<std::string, bool> imported_ids;
    std::map<std::string, bool> imported_sources;
    std::map<std::string, bool> refresh_ids;
    std::vector<ImportResult> results;
    mnemon::EntityExtractor extractor;

    for (int idx = 0; idx < static_cast<int>(draft_insights.size()); ++idx) {
      const auto& di = draft_insights[idx];

      mnemon::Insight insight;
      insight.id = mnemon::new_uuid_v4();
      insight.content = di.content;
      insight.category = di.category;
      insight.importance = di.importance;
      insight.tags = di.tags;
      insight.entities = di.entities;
      insight.source = resolved_source(idx);

      if (!di.created_at.empty()) {
        insight.created_at = mnemon::time_util::parse_rfc3339(di.created_at);
        insight.updated_at = insight.created_at;
      } else {
        auto now = mnemon::time_util::now_utc();
        insight.created_at = now;
        insight.updated_at = now;
      }

      // compute embedding before DB lock
      std::vector<float> embed_vec;
      if (embedding_available) {
        try {
          embed_vec = oc.embed(insight.content);
          mnemon::normalize_vector(embed_vec);
        } catch (...) {
          embed_vec.clear();
        }
      }

      if (!import_no_diff) {
        const auto duplicate_id = find_exact_duplicate_id(db->get_all_active_insights(), insight.content);
        if (!duplicate_id.empty()) {
          db->log_op("import-skip", insight.id, "duplicate of " + duplicate_id);
          imported[idx] = duplicate_id;
          results.push_back({idx, duplicate_id, insight.content, "skipped", ""});
          continue;
        }
      }

      std::string write_err;
      const auto model_entities = extractor.entities(insight.content, insight.entities, "merge");
      try {
        db->in_transaction([&] {
          db->insert_insight(insight);
          if (!embed_vec.empty()) {
            db->update_embedding(insight.id, embed_vec);
            embed_cache[insight.id] = embed_vec;
          }
          mnemon::graph_eng::on_insight_created(*db, insight, embedding_available ? &embed_cache : nullptr,
                                                "merge", true, model_entities);
          if (!insight.entities.empty()) {
            db->update_entities(insight.id, insight.entities);
          }
          db->refresh_effective_importance(insight.id);
          db->log_op("import", insight.id, insight.content);
        });
      } catch (const std::exception& ex) {
        write_err = ex.what();
        embed_cache.clear();
      }

      if (!write_err.empty()) {
        results.push_back({idx, insight.id, insight.content, "", write_err});
        continue;
      }

      imported[idx] = insight.id;
      imported_ids[insight.id] = true;
      imported_sources[insight.source] = true;
      refresh_ids[insight.id] = true;
      results.push_back({idx, insight.id, insight.content, "added", ""});
    }

    int edges_inserted = 0;
    std::vector<std::string> pruned_ids;
    try {
      db->in_transaction([&] {
        // insert explicit edges
        for (const auto& de : draft_edges) {
          auto si = imported.find(de.source_index);
          auto ti = imported.find(de.target_index);
          if (si == imported.end() || ti == imported.end()) continue;
          const std::string& src_id = si->second;
          const std::string& tgt_id = ti->second;
          double w = de.weight;
          if (w == 0.0) w = 0.5;
          auto et = mnemon::parse_edge_type(de.edge_type);
          if (!et) continue;
          mnemon::Edge edge;
          edge.source_id = src_id;
          edge.target_id = tgt_id;
          edge.edge_type = *et;
          edge.weight = w;
          if (!de.reason.empty()) edge.metadata["reason"] = de.reason;
          edge.created_at = mnemon::time_util::now_utc();
          try {
            db->insert_edge(edge);
          } catch (const std::exception& ex) {
            std::cerr << "warning: insert explicit edge " << de.source_index << "→" << de.target_index << ": "
                      << ex.what() << "\n";
            continue;
          }
          ++edges_inserted;
          refresh_ids[src_id] = true;
          refresh_ids[tgt_id] = true;
        }

        // repair temporal edges for backdated imports
        for (const auto& [source, _] : imported_sources) {
          auto timeline = db->get_active_insights_by_source_ordered(source);
          if (timeline.empty()) continue;

          // find imported nodes in timeline and stitch temporal backbone
          for (size_t i = 0; i < timeline.size(); ++i) {
            if (!imported_ids.count(timeline[i].id)) continue;
            // find nearest non-imported before and after
            const mnemon::Insight* prev_existing = nullptr;
            for (int j = static_cast<int>(i) - 1; j >= 0; --j) {
              if (!imported_ids.count(timeline[j].id)) {
                prev_existing = &timeline[j];
                break;
              }
            }
            const mnemon::Insight* next_existing = nullptr;
            for (size_t j = i + 1; j < timeline.size(); ++j) {
              if (!imported_ids.count(timeline[j].id)) {
                next_existing = &timeline[j];
                break;
              }
            }
            if (prev_existing && next_existing) {
              db->delete_edge(prev_existing->id, next_existing->id, mnemon::EdgeType::temporal);
              db->delete_edge(next_existing->id, prev_existing->id, mnemon::EdgeType::temporal);
              refresh_ids[prev_existing->id] = true;
              refresh_ids[next_existing->id] = true;
            }
          }

          // rebuild temporal backbone for the full timeline
          auto now = mnemon::time_util::now_utc();
          for (size_t i = 0; i + 1 < timeline.size(); ++i) {
            const auto& prev = timeline[i];
            const auto& next = timeline[i + 1];
            if (!imported_ids.count(prev.id) && !imported_ids.count(next.id)) continue;
            mnemon::Edge fwd;
            fwd.source_id = prev.id;
            fwd.target_id = next.id;
            fwd.edge_type = mnemon::EdgeType::temporal;
            fwd.weight = 1.0;
            fwd.metadata = {{"sub_type", "backbone"}, {"direction", "precedes"}};
            fwd.created_at = now;
            db->insert_edge(fwd);
            mnemon::Edge bwd;
            bwd.source_id = next.id;
            bwd.target_id = prev.id;
            bwd.edge_type = mnemon::EdgeType::temporal;
            bwd.weight = 1.0;
            bwd.metadata = {{"sub_type", "backbone"}, {"direction", "succeeds"}};
            bwd.created_at = now;
            db->insert_edge(bwd);
            refresh_ids[prev.id] = true;
            refresh_ids[next.id] = true;
          }
        }

        // refresh EI for all touched nodes
        for (const auto& [id, _] : refresh_ids) {
          db->refresh_effective_importance(id);
        }

        pruned_ids = db->auto_prune_with_result(mnemon::max_insights_limit(), {}, "");
      });
    } catch (const std::exception& ex) {
      throw std::runtime_error(std::string("finalize import graph: ") + ex.what());
    }

    int count_added = 0, count_updated = 0, count_skipped = 0, count_errors = 0;
    for (const auto& r : results) {
      if (r.action == "added") ++count_added;
      else if (r.action == "updated") ++count_updated;
      else if (r.action == "skipped") ++count_skipped;
      if (!r.error.empty()) ++count_errors;
    }

    nlohmann::json summary;
    summary["imported"] = count_added;
    summary["updated"] = count_updated;
    summary["skipped"] = count_skipped;
    summary["errors"] = count_errors;
    summary["edges_inserted"] = edges_inserted;
    summary["auto_pruned"] = static_cast<int>(pruned_ids.size());
    summary["auto_pruned_ids"] = pruned_ids;
    nlohmann::json res_arr = nlohmann::json::array();
    for (const auto& r : results) {
      nlohmann::json rj;
      rj["index"] = r.index;
      rj["id"] = r.id;
      rj["content"] = r.content;
      if (!r.action.empty()) rj["action"] = r.action;
      if (!r.error.empty()) rj["error"] = r.error;
      res_arr.push_back(rj);
    }
    summary["results"] = res_arr;
    print_json(summary);
  });

  // --- update ---
  // npm-managed installs handle this in their launcher; reaching the binary
  // means the install is not npm-managed.
  app.add_subcommand("update", "Update the npm-managed Mnemon CLI")->callback([] {
    throw std::runtime_error("this Mnemon installation is not managed by npm; "
                             "migrate once with: npm install --global @mnemon-dev/mnemon@latest");
  });

  // --- web ---
  auto* web = app.add_subcommand("web", "Browse agent memories in a local knowledge workspace");
  int web_port = 8484;
  web->add_option("--port", web_port, "loopback HTTP port (0 chooses an available port)");
  web->callback([&] {
    if (g_readonly) {
      throw std::runtime_error("web uses live read-only access; --readonly selects an immutable CLI snapshot and "
                               "cannot be used with web");
    }
    const auto store = resolve_store();
    if (!mnemon::paths::valid_store_name(store)) {
      throw std::runtime_error("invalid store name \"" + store + "\"");
    }
    if (web_port < 0 || web_port > 65535) {
      throw std::runtime_error("--port must be between 0 and 65535");
    }
    mnemon::serve_web(g_data_dir, store, kVersion, web_port);
  });

  // --- viz ---
  auto* viz = app.add_subcommand("viz", "Export knowledge graph for visualization");
  std::string viz_format = "dot";
  std::string viz_output = "-";
  viz->add_option("--format", viz_format)->description("dot | html");
  viz->add_option("-o,--output", viz_output)->description("file (- for stdout)");
  viz->callback([&] {
    auto db = open_db();
    auto insights = db->get_all_active_insights();
    auto edges = db->get_all_edges();
    std::string out;
    if (viz_format == "dot") {
      out = mnemon::viz::render_dot(insights, edges);
    } else if (viz_format == "html") {
      out = mnemon::viz::render_html(insights, edges);
    } else {
      throw CLI::ValidationError("--format", "unsupported format (use dot or html)");
    }
    if (viz_output.empty() || viz_output == "-") {
      std::cout << out;
    } else {
      std::ofstream f(viz_output, std::ios::binary | std::ios::trunc);
      if (!f) {
        throw std::runtime_error("write viz output: " + viz_output);
      }
      f << out;
      std::cerr << "written to " << viz_output << "\n";
    }
  });

  // Words after a command are its arguments, even when they name another command.
  for (CLI::App* command : app.get_subcommands({})) {
    command->subcommand_fallthrough(false);
    for (CLI::App* nested : command->get_subcommands({})) {
      nested->subcommand_fallthrough(false);
    }
  }

  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& e) {
    return app.exit(e);
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
  return 0;
}
