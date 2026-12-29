#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mnemon {

class Database;

namespace search_engine {

// One task's explicit examples. A recall hit alone does not say whether it was used.
struct TriageOptions {
  std::vector<std::string> used, skipped;
  double min_similarity{0.85}, min_margin{0.05};
};

// The nearest example on one side; similarity is cosine, not a probability.
struct TriageMatch {
  std::string id;
  double similarity{0};
};

struct TriageResult {
  std::string id;
  std::string decision; // include | skip | abstain
  std::string reason;   // why it abstained
  std::optional<TriageMatch> used, skipped;
};

// Throws on a bad request; call it before opening or migrating a store.
void validate_triage(const std::vector<std::string>& candidates, const TriageOptions& opts);

// Compares each candidate with the nearest example on each side. All IDs must
// come from one embedding space; the store does not record model identity.
std::vector<TriageResult> triage(Database& db, const std::vector<std::string>& candidates, const TriageOptions& opts);

} // namespace search_engine
} // namespace mnemon
