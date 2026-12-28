// Smart recall: RRF anchor fusion (keyword / vector / recency) → weighted beam expansion → multi-signal rerank.
// Intent tweaks traversal width/depth and edge weights; "why" reorders by causal DAG (Kahn + score tie-break).
#include "recall.hpp"

#include "db.hpp"
#include "intent.hpp"
#include "keyword.hpp"
#include "tokenize.hpp"
#include "vector_math.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <cmath>
#include <queue>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace mnemon::search_engine {

namespace {

// Appendix B / Go parity: RRF k, anchor pool size, beam lambdas, rerank weights (with vs without embeddings).
constexpr int kAnchorTopK = 20;
constexpr double kLambda1 = 1.0;
constexpr double kLambda2 = 0.4;
constexpr int kRrfK = 60;

constexpr double kRerankKwE = 0.30;
constexpr double kRerankEntE = 0.15;
constexpr double kRerankSimE = 0.35;
constexpr double kRerankGrE = 0.20;
constexpr double kRerankKwN = 0.45;
constexpr double kRerankEntN = 0.25;
constexpr double kRerankGrN = 0.30;

// Demotion for insights another insight claims to supersede. Not a filter: the
// row stays reachable but stops outranking the content that replaced it.
constexpr double kSupersededScoreFactor = 0.25;

struct Trav {
  int beam{10};
  int depth{4};
  int visited{500};
};

// Wider/deeper graph walk for "why"/"when" queries where explanation chains matter more.
Trav trav_for(Intent i) {
  switch (i) {
  case Intent::Why:
    return {15, 5, 500};
  case Intent::When:
    return {10, 5, 400};
  case Intent::Entity:
    return {10, 4, 400};
  case Intent::General:
    return {10, 4, 500};
  }
  return {10, 4, 500};
}

struct VecHit {
  std::string id;
  double similarity;
};

struct BeamItem {
  std::string id;
  double score{0};
  int depth{0};
};

struct Anchor {
  Insight insight;
  double score{0};
  std::string via;
};

static bool fuse_existing_anchor(std::unordered_map<std::string, Anchor>& anchors, const std::string& id,
                                 double score) {
  auto it = anchors.find(id);
  if (it == anchors.end()) {
    return false;
  }
  it->second.score += score;
  if (it->second.via == "keyword" || it->second.via == "vector") {
    it->second.via = "hybrid";
  }
  return true;
}

std::vector<VecHit> vector_search_from_cache(const std::unordered_map<std::string, std::vector<float>>& cache,
                                             std::span<const float> query_vec, int limit) {
  if (query_vec.empty() || limit <= 0) {
    return {};
  }
  std::vector<VecHit> hits;
  std::vector<std::string> ids;
  std::vector<std::span<const float>> vec_refs;
  ids.reserve(cache.size());
  vec_refs.reserve(cache.size());
  for (const auto& [id, vec] : cache) {
    ids.push_back(id);
    vec_refs.push_back(vec);
  }

  auto sims = mnemon::cosine_similarity_many(query_vec, vec_refs);
  for (size_t i = 0; i < ids.size(); ++i) {
    double sim = sims[i];
    if (sim <= 0.1) { // same cutoff as semantic edge builder noise floor
      continue;
    }
    hits.push_back({ids[i], sim});
  }
  std::sort(hits.begin(), hits.end(), [](const VecHit& a, const VecHit& b) {
    return a.similarity != b.similarity ? a.similarity > b.similarity : a.id < b.id;
  });
  if (static_cast<int>(hits.size()) > limit) {
    hits.resize(static_cast<size_t>(limit));
  }
  return hits;
}

using ActiveInsights = std::unordered_map<std::string, const Insight*>;
using TransitionCache = std::unordered_map<std::string, std::vector<Transition>>;

// Layered beam: expand neighbors by structural edge weight + optional cosine to query; keep top `beam` per depth.
// Anchors' neighborhoods overlap, so transition_cache holds each node's ranked edges for the whole recall. A neighbor missing from
// `active` is soft-deleted or filtered out and never enters insight_map; a
// `confined` search does not walk through it either.
void beam_search_from_anchor(Database& db, const std::string& start_id, double start_score,
                             std::span<const float> query_vec, const IntentWeights& weights, const Trav& params,
                             std::unordered_map<std::string, double>& score_map,
                             std::unordered_map<std::string, std::string>& via_map,
                             std::unordered_map<std::string, Insight>& insight_map,
                             const std::unordered_map<std::string, std::vector<float>>* embed_cache,
                             const ActiveInsights& active, bool confined, TransitionCache& transition_cache) {
  std::unordered_set<std::string> visited;
  visited.insert(start_id);
  int total_visited = 1;

  auto cmp = [](const BeamItem& a, const BeamItem& b) { return a.score < b.score; };
  std::priority_queue<BeamItem, std::vector<BeamItem>, decltype(cmp)> current(cmp);
  current.push({start_id, start_score, 0});

  for (int depth = 0; depth < params.depth; ++depth) {
    if (current.empty() || total_visited >= params.visited) {
      break;
    }
    std::priority_queue<BeamItem, std::vector<BeamItem>, decltype(cmp)> next(cmp);
    while (!current.empty() && total_visited < params.visited) {
      BeamItem cur = current.top();
      current.pop();
      if (cur.depth != depth) {
        current.push(cur);
        break;
      }
      auto cached = transition_cache.find(cur.id);
      if (cached == transition_cache.end()) {
        cached = transition_cache
                     .emplace(cur.id, rank_transitions(cur.id, db.get_neighbor_edges(cur.id), query_vec, weights,
                                                       embed_cache))
                     .first;
        if (confined) {
          std::erase_if(cached->second, [&](const Transition& t) { return !active.contains(t.id); });
        }
      }
      for (const auto& t : cached->second) {
        if (total_visited >= params.visited) {
          break;
        }
        const std::string& neighbor = t.id;
        const double neighbor_score = cur.score + t.delta;
        auto sit = score_map.find(neighbor);
        if (sit == score_map.end() || neighbor_score > sit->second) {
          score_map[neighbor] = neighbor_score;
          via_map[neighbor] = edge_type_str(t.edge_type);
          if (!insight_map.count(neighbor)) {
            if (auto ins = active.find(neighbor); ins != active.end()) {
              insight_map[neighbor] = *ins->second;
            }
          }
        }
        if (!visited.count(neighbor)) {
          visited.insert(neighbor);
          total_visited++;
          next.push({neighbor, neighbor_score, depth + 1});
        }
      }
    }
    std::priority_queue<BeamItem, std::vector<BeamItem>, decltype(cmp)> pruned(cmp);
    int kept = 0;
    while (!next.empty() && kept < params.beam) {
      pruned.push(next.top());
      next.pop();
      kept++;
    }
    current = std::move(pruned);
  }
}

// Order results along causal edges among the candidate set; otherwise they keep their place in the ranking.
std::vector<RecallResult> causal_topological_sort(Database& db, const std::vector<RecallResult>& results) {
  if (results.size() <= 1) {
    return results;
  }
  std::unordered_map<std::string, size_t> place;
  for (size_t i = 0; i < results.size(); ++i) {
    place[results[i].insight.id] = i;
  }
  std::unordered_map<std::string, std::vector<std::string>> adj;
  std::unordered_map<std::string, int> indeg;
  for (const auto& r : results) {
    indeg[r.insight.id] = 0;
  }
  for (const auto& r : results) {
    auto edges = db.get_edges_by_source_and_type(r.insight.id, EdgeType::causal);
    for (const auto& e : edges) {
      if (place.contains(e.target_id)) {
        adj[e.source_id].push_back(e.target_id);
        indeg[e.target_id]++;
      }
    }
  }
  std::priority_queue<size_t, std::vector<size_t>, std::greater<>> pq;
  for (size_t i = 0; i < results.size(); ++i) {
    if (indeg[results[i].insight.id] == 0) {
      pq.push(i);
    }
  }
  std::vector<RecallResult> ordered;
  while (!pq.empty()) {
    const auto& next = results[pq.top()];
    pq.pop();
    ordered.push_back(next);
    for (const auto& tgt : adj[next.insight.id]) {
      indeg[tgt]--;
      if (indeg[tgt] == 0) {
        pq.push(place[tgt]);
      }
    }
  }
  if (ordered.size() < results.size()) {
    std::unordered_set<std::string> covered;
    for (const auto& r : ordered) {
      covered.insert(r.insight.id);
    }
    for (const auto& r : results) {
      if (!covered.count(r.insight.id)) {
        ordered.push_back(r);
      }
    }
  }
  return ordered;
}

} // namespace

std::vector<Transition> rank_transitions(const std::string& node_id, const std::vector<Edge>& edges,
                                         std::span<const float> query_vec, const IntentWeights& weights,
                                         const EmbeddingMap* embeddings) {
  std::vector<Transition> out;
  out.reserve(edges.size());
  for (const auto& e : edges) {
    Transition t{e.target_id == node_id ? e.source_id : e.target_id, e.edge_type, 0};
    if (const auto w = weights.find(e.edge_type); w != weights.end()) {
      t.delta = kLambda1 * w->second * e.weight;
    }
    if (!query_vec.empty() && embeddings) {
      if (const auto v = embeddings->find(t.id); v != embeddings->end()) {
        t.delta += kLambda2 * std::max(0.0, static_cast<double>(mnemon::cosine_similarity(query_vec, v->second)));
      }
    }
    out.push_back(std::move(t));
  }
  std::sort(out.begin(), out.end(), [](const Transition& a, const Transition& b) {
    if (a.delta != b.delta) {
      return a.delta > b.delta;
    }
    return a.id != b.id ? a.id < b.id : edge_type_str(a.edge_type) < edge_type_str(b.edge_type);
  });
  return out;
}

// Fused anchors (RRF + L2-normalize) seed the graph; each anchor runs beam_search. Rerank mixes kw/entity/sim/graph.
RecallResponse intent_aware_recall(Database& db, std::string_view query, const std::vector<float>& query_vec,
                                 const std::vector<std::string>& query_entities, int limit,
                                 std::optional<Intent> intent_override, const RecallFilter& filter) {
  Intent intent = Intent::General;
  std::string intent_source = "auto";
  if (intent_override) {
    intent = *intent_override;
    intent_source = "override";
  } else {
    intent = detect_intent(query);
  }
  IntentWeights weights = get_weights(intent);
  Trav params = trav_for(intent);

  auto all = db.get_all_active_insights();
  const bool confined = !filter.category.empty() || !filter.source.empty();
  if (confined) {
    std::erase_if(all, [&](const Insight& ins) {
      return (!filter.category.empty() && ins.category != filter.category) ||
             (!filter.source.empty() && ins.source != filter.source);
    });
  }
  ActiveInsights active;
  for (const auto& ins : all) {
    active[ins.id] = &ins;
  }
  std::unordered_map<std::string, std::vector<float>> embed_cache;
  bool has_embeddings = false;
  if (!query_vec.empty()) {
    for (auto& row : db.get_all_embeddings()) {
      if (!row.embedding.empty() && (!confined || active.contains(row.id))) {
        mnemon::normalize_vector(row.embedding);
        embed_cache[row.id] = std::move(row.embedding);
      }
    }
    has_embeddings = !embed_cache.empty();
  }

  std::unordered_map<std::string, Anchor> anchor_map;
  std::unordered_map<std::string, TokenSet> token_cache;

  auto kw_anchors = keyword_search_cached(all, query, kAnchorTopK, &token_cache);
  for (size_t rank = 0; rank < kw_anchors.size(); ++rank) {
    const auto& a = kw_anchors[rank];
    anchor_map[a.insight.id] = Anchor{a.insight, 1.0 / (kRrfK + static_cast<int>(rank) + 1), "keyword"};
  }

  if (has_embeddings) {
    auto vec_hits = vector_search_from_cache(embed_cache, query_vec, kAnchorTopK);
    for (size_t rank = 0; rank < vec_hits.size(); ++rank) {
      double rrf = 1.0 / (kRrfK + static_cast<int>(rank) + 1);
      if (!fuse_existing_anchor(anchor_map, vec_hits[rank].id, rrf)) {
        if (auto ins = active.find(vec_hits[rank].id); ins != active.end()) {
          anchor_map[vec_hits[rank].id] = Anchor{*ins->second, rrf, "vector"};
        }
      }
    }
  }

  std::vector<Insight> time_sorted = all;
  std::sort(time_sorted.begin(), time_sorted.end(), [](const Insight& a, const Insight& b) {
    return a.created_at > b.created_at;
  });
  int time_limit = std::min(kAnchorTopK, static_cast<int>(time_sorted.size()));
  for (int rank = 0; rank < time_limit; ++rank) {
    const auto& ins = time_sorted[static_cast<size_t>(rank)];
    double rrf = 1.0 / (kRrfK + rank + 1);
    if (!fuse_existing_anchor(anchor_map, ins.id, rrf)) {
      anchor_map[ins.id] = Anchor{ins, rrf, "time"};
    }
  }

  double max_anchor = 0;
  for (const auto& [_, a] : anchor_map) {
    max_anchor = std::max(max_anchor, a.score);
  }
  if (max_anchor > 0) {
    for (auto& [_, a] : anchor_map) {
      a.score /= max_anchor;
    }
  }
  int anchor_count = static_cast<int>(anchor_map.size());

  std::unordered_map<std::string, double> score_map;
  std::unordered_map<std::string, std::string> via_map;
  std::unordered_map<std::string, Insight> insight_map;
  for (const auto& [id, a] : anchor_map) {
    score_map[id] = a.score;
    via_map[id] = a.via;
    insight_map[id] = a.insight;
  }

  const std::unordered_map<std::string, std::vector<float>>* ec_ptr =
      has_embeddings ? &embed_cache : nullptr;
  TransitionCache transition_cache;
  // Of two equally good paths to an insight, the first one found names its edge type.
  const std::map<std::string, Anchor> ordered_anchors(anchor_map.begin(), anchor_map.end());
  for (const auto& [id, a] : ordered_anchors) {
    beam_search_from_anchor(db, id, a.score, query_vec, weights, params, score_map, via_map, insight_map, ec_ptr, active,
                            confined, transition_cache);
  }

  int traversed_count = static_cast<int>(score_map.size());

  TokenSet query_tokens = tokenize(query);
  std::unordered_set<std::string> query_entity_lower;
  for (const auto& e : query_entities) {
    std::string el = e;
    for (auto& c : el) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    query_entity_lower.insert(std::move(el));
  }

  struct Cand {
    std::string id;
    Insight ins;
    std::string via;
    double graph_raw{0};
    double kw{0};
    double ent{0};
    double sim{0};
    double graph_n{0};
  };
  std::vector<Cand> cands;
  double graph_min = 0, graph_max = 0;
  bool first = true;
  for (const auto& [id, g] : score_map) {
    auto it = insight_map.find(id);
    if (it == insight_map.end()) {
      continue;
    }
    if (first) {
      graph_min = graph_max = g;
      first = false;
    } else {
      graph_min = std::min(graph_min, g);
      graph_max = std::max(graph_max, g);
    }
    cands.push_back(Cand{id, it->second, via_map[id], g, 0, 0, 0, 0});
  }
  double graph_range = graph_max - graph_min;
  if (graph_range == 0) {
    graph_range = 1.0;
  }

  for (auto& c : cands) {
    if (!query_tokens.empty()) {
      TokenSet owned_tokens;
      const TokenSet* content_tokens = nullptr;
      auto tit = token_cache.find(c.id);
      if (tit != token_cache.end()) {
        content_tokens = &tit->second;
      } else {
        owned_tokens = insight_tokens(c.ins);
        content_tokens = &owned_tokens;
      }
      int inter = 0;
      for (const auto& t : query_tokens) {
        if (content_tokens->count(t)) {
          inter++;
        }
      }
      c.kw = static_cast<double>(inter) / static_cast<double>(query_tokens.size());
    }
    if (!query_entity_lower.empty()) {
      int matched = 0;
      for (const auto& ent : c.ins.entities) {
        std::string el = ent;
        for (auto& ch : el) {
          ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (query_entity_lower.count(el)) {
          matched++;
        }
      }
      c.ent = static_cast<double>(matched) / static_cast<double>(std::max<size_t>(query_entity_lower.size(), 1));
    }
    if (has_embeddings) {
      auto vit = embed_cache.find(c.id);
      if (vit != embed_cache.end()) {
        double sim = mnemon::cosine_similarity(query_vec, vit->second);
        if (sim > 0) {
          c.sim = sim;
        }
      }
    }
    c.graph_n = (c.graph_raw - graph_min) / graph_range;
  }

  // Without Ollama vectors, redistribute weight to keyword/entity/graph (Go behavior).
  double w_kw = kRerankKwE, w_ent = kRerankEntE, w_sim = kRerankSimE, w_gr = kRerankGrE;
  if (!has_embeddings) {
    w_kw = kRerankKwN;
    w_ent = kRerankEntN;
    w_sim = 0;
    w_gr = kRerankGrN;
  }

  // A failed lookup must not serve corrected content without its marker.
  std::unordered_set<std::string> superseded;
  try {
    superseded = db.get_superseded_ids();
  } catch (const std::exception& e) {
    throw std::runtime_error(std::string("lookup superseded insights: ") + e.what());
  }

  std::vector<RecallResult> results;
  for (const auto& c : cands) {
    double final_score = w_kw * c.kw + w_ent * c.ent + w_sim * c.sim + w_gr * c.graph_n;
    RecallResult rr;
    rr.insight = c.ins;
    rr.superseded = superseded.count(c.id) > 0;
    rr.score = rr.superseded ? final_score * kSupersededScoreFactor : final_score;
    rr.intent = intent;
    rr.via = c.via;
    rr.signals.keyword = c.kw;
    rr.signals.entity = c.ent;
    rr.signals.similarity = c.sim;
    rr.signals.graph = c.graph_n;
    results.push_back(std::move(rr));
  }
  std::sort(results.begin(), results.end(), [](const RecallResult& a, const RecallResult& b) {
    if (a.score != b.score) {
      return a.score > b.score;
    }
    if (a.insight.importance != b.insight.importance) {
      return a.insight.importance > b.insight.importance;
    }
    return a.insight.id < b.insight.id; // candidates come out of a hash map
  });
  if (limit > 0 && static_cast<int>(results.size()) > limit) {
    results.resize(static_cast<size_t>(limit));
  }

  if (intent == Intent::Why) {
    results = causal_topological_sort(db, results);
  }

  std::string hint;
  if (results.empty() || (limit > 0 && static_cast<int>(results.size()) < limit / 2)) {
    hint = "sparse_results";
  }

  RecallMeta meta;
  meta.intent = intent;
  meta.intent_source = intent_source;
  meta.anchor_count = anchor_count;
  meta.traversed = traversed_count;
  meta.hint = hint;
  return RecallResponse{std::move(results), std::move(meta)};
}

} // namespace mnemon::search_engine
