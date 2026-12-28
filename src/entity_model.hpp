#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnemon {

// Opt-in entity extraction with a System One model (MNEMON_EXTRACT_MODEL and
// MNEMON_EXTRACT_ENDPOINT). Call it before the write transaction. It fails open:
// after the first failure it warns once and stops asking, so an import does not
// wait out the timeout for every insight.
class EntityExtractor {
public:
  EntityExtractor();

  // The model's entities, or nullopt when no model ran: not configured, not
  // needed for this mode and these entities, or failed.
  std::optional<std::vector<std::string>> entities(const std::string& content,
                                                   const std::vector<std::string>& provided,
                                                   const std::string& mode);

private:
  std::vector<std::string> ask(const std::string& content) const;

  bool enabled_{false};
  std::string endpoint_, model_, api_key_;
  std::chrono::milliseconds timeout_{};
};

// Keeps items that name something in content: whole tokens, at least two
// characters with a letter, at most 200 bytes, 50 in all.
std::vector<std::string> grounded_entities(std::string_view content, const std::vector<std::string>& items);

} // namespace mnemon
