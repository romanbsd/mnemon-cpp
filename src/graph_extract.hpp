#pragma once

#include "model.hpp"

#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace mnemon::graph_eng {

bool valid_entity_mode(const std::string& mode);

// guess_acronyms admits all-caps words; it is the one pattern that guesses.
std::vector<std::string> extract_entities(std::string_view text, bool guess_acronyms = true);
std::vector<std::string> merge_entities(const std::vector<std::string>& provided,
                                        const std::vector<std::string>& extracted);

// Resolve final entity list based on mode: "merge" (default), "provided", or "auto".
std::vector<std::string> resolve_entities(std::string_view content,
                                          const std::vector<std::string>& provided,
                                          const std::string& mode);

// Index-aware variants: knownEntities acts as a filter for the fourth extraction
// path (wide-cast capitalized tokens + tokenized words). Passing an empty set is
// equivalent to calling the non-indexed variants.
std::vector<std::string> extract_entities_indexed(std::string_view text,
                                                   const std::unordered_set<std::string>& known_entities,
                                                   bool guess_acronyms = true);
std::vector<std::string> resolve_entities_indexed(std::string_view content,
                                                   const std::vector<std::string>& provided,
                                                   const std::string& mode,
                                                   const std::unordered_set<std::string>& known_entities);

// Whether entities would come from automatic extraction alone. Only then is an
// extraction model worth asking.
inline bool relies_on_extraction(const std::string& mode, const std::vector<std::string>& provided) {
  return mode == "auto" || (mode == "merge" && provided.empty());
}

// Model entities replace the acronym guess; exact patterns and known entities
// still apply. nullopt means no model ran.
std::vector<std::string> resolve_entities_with_model(std::string_view content,
                                                     const std::vector<std::string>& provided,
                                                     const std::string& mode,
                                                     const std::unordered_set<std::string>& known_entities,
                                                     const std::optional<std::vector<std::string>>& model_entities);

} // namespace mnemon::graph_eng
