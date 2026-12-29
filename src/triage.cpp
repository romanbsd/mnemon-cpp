#include "triage.hpp"

#include "db.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace mnemon::search_engine {

namespace {

// Ignore roundoff for ties and inclusive thresholds, even at --min-margin 0 or
// --min-similarity 1.
constexpr double kEpsilon = 1e-12;

// In double precision: the tie rules are finer than float cosine can resolve.
double cosine(const std::vector<float>& a, const std::vector<float>& b) {
  double dot = 0, na = 0, nb = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const double x = a[i], y = b[i];
    dot += x * y;
    na += x * x;
    nb += y * y;
  }
  const double sim = dot / (std::sqrt(na) * std::sqrt(nb));
  return std::abs(sim) >= 1 - kEpsilon ? std::copysign(1.0, sim) : sim;
}

std::vector<std::string> all_ids(const std::vector<std::string>& candidates, const TriageOptions& opts) {
  auto ids = opts.used;
  ids.insert(ids.end(), opts.skipped.begin(), opts.skipped.end());
  ids.insert(ids.end(), candidates.begin(), candidates.end());
  return ids;
}

} // namespace

void validate_triage(const std::vector<std::string>& candidates, const TriageOptions& opts) {
  // Bounds both the SQLite parameter count and the pairwise comparisons.
  if (candidates.empty() || candidates.size() > 128) {
    throw std::runtime_error("triage requires 1 to 128 candidates");
  }
  if (opts.used.empty() || opts.skipped.empty() || opts.used.size() + opts.skipped.size() > 128) {
    throw std::runtime_error("provide both --used and --skipped examples (128 total at most)");
  }
  // Written so that NaN fails.
  if (!(opts.min_similarity > 0 && opts.min_similarity <= 1)) {
    throw std::runtime_error("--min-similarity must be in (0, 1]");
  }
  if (!(opts.min_margin >= 0 && opts.min_margin <= 2)) {
    throw std::runtime_error("--min-margin must be in [0, 2]");
  }
  std::unordered_set<std::string> seen;
  for (const auto& id : all_ids(candidates, opts)) {
    if (id.find_first_not_of(" \t\r\n\v\f") == std::string::npos || !seen.insert(id).second) {
      throw std::runtime_error("examples and candidates must have nonempty, distinct IDs");
    }
  }
}

std::vector<TriageResult> triage(Database& db, const std::vector<std::string>& candidates, const TriageOptions& opts) {
  validate_triage(candidates, opts);
  std::unordered_map<std::string, ActiveEmbedding> rows;
  try {
    rows = db.get_active_embeddings(all_ids(candidates, opts));
  } catch (const std::exception& e) {
    throw std::runtime_error(std::string("read triage snapshot: ") + e.what());
  }

  size_t dimensions = 0;
  // Why an insight cannot be compared, or "".
  const auto problem = [&](const std::string& id) -> std::string {
    const auto row = rows.find(id);
    if (row == rows.end()) {
      return "unavailable";
    }
    if (row->second.superseded) {
      return "superseded";
    }
    if (!row->second.embedding) {
      return "no_embedding";
    }
    double norm = 0;
    for (const double x : *row->second.embedding) {
      norm += x * x;
    }
    if (norm == 0 || !std::isfinite(norm)) {
      return "invalid_embedding";
    }
    return dimensions != 0 && row->second.embedding->size() != dimensions ? "dimension_mismatch" : "";
  };

  // Never drop a bad example silently: losing one side biases every result.
  for (const auto* group : {&opts.used, &opts.skipped}) {
    for (const auto& id : *group) {
      if (const auto reason = problem(id); !reason.empty()) {
        throw std::runtime_error("invalid triage example \"" + id + "\": " + reason);
      }
      dimensions = rows.at(id).embedding->size();
    }
  }

  std::vector<TriageResult> results;
  for (const auto& id : candidates) {
    auto& r = results.emplace_back(TriageResult{id, "abstain", problem(id), {}, {}});
    if (!r.reason.empty()) {
      continue;
    }
    const auto nearest = [&](const std::vector<std::string>& group) {
      TriageMatch best;
      for (const auto& example : group) {
        const double sim = cosine(*rows.at(id).embedding, *rows.at(example).embedding);
        if (best.id.empty() || sim > best.similarity) {
          best = {example, sim};
        }
      }
      return best;
    };
    r.used = nearest(opts.used);
    r.skipped = nearest(opts.skipped);
    const double used = r.used->similarity, skipped = r.skipped->similarity;
    const double gap = std::abs(used - skipped);
    if (std::max(used, skipped) < opts.min_similarity * (1 - kEpsilon)) {
      r.reason = "no_support";
    } else if (gap <= kEpsilon || gap + kEpsilon < opts.min_margin) {
      r.reason = "ambiguous";
    } else {
      r.decision = used > skipped ? "include" : "skip";
    }
  }
  return results;
}

} // namespace mnemon::search_engine
