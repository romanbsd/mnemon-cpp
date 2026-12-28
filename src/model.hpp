#pragma once

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mnemon {

using Clock = std::chrono::system_clock;
using TimePoint = Clock::time_point;

struct Insight {
  std::string id;
  std::string content;
  std::string category{"general"};
  int importance{3};
  std::vector<std::string> tags;
  std::vector<std::string> entities;
  std::string source{"user"};
  int access_count{0};
  TimePoint created_at{};
  TimePoint updated_at{};
  std::optional<TimePoint> deleted_at;
};

// supersedes records that the source insight replaces the target. Unlike the
// other types it is not a similarity signal but an authority claim: the target
// is kept for lineage and demoted in recall.
enum class EdgeType { temporal, semantic, causal, entity, supersedes };

// Valid type names for error text, sorted.
inline constexpr const char* kEdgeTypeNames = "causal, entity, semantic, supersedes, temporal";

// Similarity and co-occurrence are mutual, so they are recorded both ways.
// Supersession is not: the reverse edge would claim the correction is itself
// superseded and demote it alongside what it corrects.
inline bool is_directed(EdgeType t) { return t == EdgeType::supersedes; }

std::string edge_type_str(EdgeType t);
std::optional<EdgeType> parse_edge_type(std::string_view s);

struct Edge {
  std::string source_id;
  std::string target_id;
  EdgeType edge_type{};
  double weight{1.0};
  std::map<std::string, std::string> metadata;
  TimePoint created_at{};
};

struct EmbeddedRow {
  std::string id;
  std::vector<float> embedding;
};

struct ActiveEmbedding {
  std::optional<std::vector<float>> embedding; // empty when not embedded yet
  bool superseded{false};
};

struct RetentionCandidate {
  Insight insight;
  double effective_importance{0};
  double days_since_access{0};
  int edge_count{0};
  bool immune{false};
};

struct OplogEntry {
  int id{0};
  std::string operation;
  std::string insight_id;
  std::string detail;
  std::string created_at;
};

struct EntityStat {
  std::string entity;
  int count{0};
};

struct InsightStats {
  int total{0};
  int deleted_count{0};
  std::map<std::string, int> by_category;
  int edge_count{0};
  std::vector<EntityStat> top_entities;
  int oplog_count{0};
};

} // namespace mnemon
