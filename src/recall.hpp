#pragma once

// Public recall types + intent_aware_recall entry (graph/keyword/vector pipeline in recall.cpp).
#include "intent.hpp"
#include "model.hpp"

#include <unordered_map>
#include <span>
#include <optional>
#include <string>
#include <vector>

namespace mnemon {

class Database;

namespace search_engine {

struct SignalScores {
  double keyword{0};
  double entity{0};
  double similarity{0};
  double graph{0};
};

struct RecallResult {
  Insight insight;
  double score{0};
  Intent intent{Intent::General};
  std::string via;
  SignalScores signals;
  bool superseded{false}; // another insight claims to replace this one
  std::optional<double> relevance; // set only when a judge scored this result
};

struct RecallMeta {
  Intent intent{Intent::General};
  std::string intent_source{"auto"};
  int anchor_count{0};
  int traversed{0};
  std::string hint;
};

struct RecallResponse {
  std::vector<RecallResult> results;
  RecallMeta meta;
};

// Limits recall to insights with this exact category and source; empty matches any.
struct RecallFilter {
  std::string category{};
  std::string source{};
};

// The filter applies before every cutoff, and traversal stays among matching
// insights. Any active insight can still mark a result superseded.
RecallResponse intent_aware_recall(Database& db, std::string_view query, const std::vector<float>& query_vec,
                                   const std::vector<std::string>& query_entities, int limit,
                                   std::optional<Intent> intent_override, const RecallFilter& filter = {});

using EmbeddingMap = std::unordered_map<std::string, std::vector<float>>;

// A step from one node to a neighbor; delta is what it adds to the path score.
struct Transition {
  std::string id;
  EdgeType edge_type;
  double delta{0};
};

// Best first by the same intent and similarity terms beam search scores with.
std::vector<Transition> rank_transitions(const std::string& node_id, const std::vector<Edge>& edges,
                                         std::span<const float> query_vec, const IntentWeights& weights,
                                         const EmbeddingMap* embeddings);

} // namespace search_engine
} // namespace mnemon
