#include "entity_model.hpp"

#include "graph_extract.hpp"
#include "model_http.hpp"
#include "tokenize.hpp"
#include "unicode_class.hpp"
#include "utf8.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace mnemon {

namespace {

constexpr size_t kMaxEntities = 50;
constexpr size_t kMaxEntityBytes = 200;
constexpr const char* kInstructions =
    "Every named thing this memory is about: people, organizations, projects, "
    "products, tools, models, services, files, paths and domains. Copy each name exactly as written. "
    "Skip dates, numbers, version numbers, quantities and ordinary words.";

std::string trimmed_env(const char* name) {
  const char* raw = std::getenv(name);
  std::string v = raw ? raw : "";
  v.erase(0, v.find_first_not_of(" \t\r\n\v\f"));
  v.erase(v.find_last_not_of(" \t\r\n\v\f") + 1);
  return v;
}

// First or last code point of s and its size; 0 when s is empty.
uint32_t first_rune(std::string_view s, size_t& size) {
  uint32_t cp = 0;
  size = 0;
  return search_engine::utf8_next(s, size, cp) ? cp : 0;
}

uint32_t last_rune(std::string_view s, size_t& size) {
  size_t i = s.empty() ? 0 : s.size() - 1;
  while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
    --i;
  }
  return first_rune(s.substr(i), size);
}

bool is_edge_noise(uint32_t cp) {
  static constexpr std::u32string_view kNoise = U"\"'“”‘’「」『』,;:，；：、。";
  return cp == ' ' || (cp >= '\t' && cp <= '\r') || cp == 0x85 || cp == 0xA0 || cp == 0x1680 ||
         (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
         cp == 0x3000 || kNoise.contains(static_cast<char32_t>(cp));
}

// Characters that extend a token. CJK scripts do not separate words, so any
// neighbor would look like one.
bool is_word_rune(uint32_t cp) {
  const bool kana = (cp >= 0x3041 && cp <= 0x3096) || (cp >= 0x309D && cp <= 0x309F) ||
                    (cp >= 0x30A1 && cp <= 0x30FA) || (cp >= 0x30FD && cp <= 0x30FF) ||
                    (cp >= 0x31F0 && cp <= 0x31FF) || (cp >= 0xFF66 && cp <= 0xFF6F) || (cp >= 0xFF71 && cp <= 0xFF9D);
  const bool hangul = (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3131 && cp <= 0x318E) ||
                      (cp >= 0xA960 && cp <= 0xA97C) || (cp >= 0xAC00 && cp <= 0xD7FB) || (cp >= 0xFFA0 && cp <= 0xFFDC);
  if (kana || hangul || search_engine::is_han(cp)) {
    return false;
  }
  const auto cls = unicode_class(cp);
  return cls == UnicodeClass::letter || cls == UnicodeClass::digit || cp == '_' || cp == '~';
}

// Whether the characters next to a match, moving away from it, carry its token
// on: directly ("TW" in "zh-TW") or across a joiner ("5.1" in "5.1.0").
bool continues(uint32_t next, uint32_t beyond) {
  return is_word_rune(next) || (next != 0 && std::u32string_view(U".-/\\:@").contains(static_cast<char32_t>(next)) &&
                                is_word_rune(beyond));
}

bool appears_as_token(std::string_view content, std::string_view name) {
  for (size_t i = content.find(name); i != std::string_view::npos; i = content.find(name, i + 1)) {
    const auto before = content.substr(0, i), after = content.substr(i + name.size());
    size_t n = 0, unused = 0;
    const uint32_t b1 = last_rune(before, n);
    const uint32_t b2 = last_rune(before.substr(0, before.size() - n), unused);
    const uint32_t a1 = first_rune(after, n);
    const uint32_t a2 = first_rune(after.substr(n), unused);
    if (!continues(b1, b2) && !continues(a1, a2)) {
      return true;
    }
  }
  return false;
}

bool has_letter(std::string_view s) {
  uint32_t cp = 0;
  for (size_t i = 0; search_engine::utf8_next(s, i, cp);) {
    if (unicode_class(cp) == UnicodeClass::letter) {
      return true;
    }
  }
  return false;
}

} // namespace

std::vector<std::string> grounded_entities(std::string_view content, const std::vector<std::string>& items) {
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;
  for (const auto& item : items) {
    std::string_view name = item;
    size_t n = 0;
    while (!name.empty() && is_edge_noise(first_rune(name, n))) {
      name.remove_prefix(n);
    }
    while (!name.empty() && is_edge_noise(last_rune(name, n))) {
      name.remove_suffix(n);
    }
    if (name.size() > kMaxEntityBytes || utf8_len(std::string(name)) < 2 || !has_letter(name) ||
        !appears_as_token(content, name) || !seen.emplace(name).second) {
      continue;
    }
    out.emplace_back(name);
    if (out.size() == kMaxEntities) {
      break;
    }
  }
  return out;
}

EntityExtractor::EntityExtractor() : model_(trimmed_env("MNEMON_EXTRACT_MODEL")) {
  if (model_.empty()) {
    return;
  }
  endpoint_ = trimmed_env("MNEMON_EXTRACT_ENDPOINT");
  if (endpoint_.empty()) {
    std::cerr << "warning: entity extraction disabled: MNEMON_EXTRACT_MODEL is set but MNEMON_EXTRACT_ENDPOINT is not\n";
    return;
  }
  if (const char* key = std::getenv("MNEMON_EXTRACT_API_KEY")) {
    api_key_ = key;
  }
  timeout_ = model_timeout_from_env("MNEMON_EXTRACT_TIMEOUT");
  enabled_ = true;
}

std::optional<std::vector<std::string>> EntityExtractor::entities(const std::string& content,
                                                                  const std::vector<std::string>& provided,
                                                                  const std::string& mode) {
  if (!enabled_ || !graph_eng::relies_on_extraction(mode, provided)) {
    return std::nullopt;
  }
  try {
    return ask(content);
  } catch (const std::exception& e) {
    std::cerr << "warning: entity extraction unavailable, using heuristic extraction: " << e.what() << "\n";
    enabled_ = false;
    return std::nullopt;
  }
}

// Error text never quotes the reply, which can echo the memory or credentials.
std::vector<std::string> EntityExtractor::ask(const std::string& content) const {
  const nlohmann::json request = {
      {"model", model_},
      {"state", content},
      {"fields", {{"entities", {{"type", "list"}, {"items", "text"}, {"instructions", kInstructions}}}}}};
  const auto reply = post_model_json(endpoint_, api_key_,
                                     request.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), timeout_,
                                     "extraction");
  if (reply.status != 200) {
    throw std::runtime_error("extraction server returned status " + std::to_string(reply.status));
  }
  const auto j = nlohmann::json::parse(reply.body, nullptr, false);
  if (!j.is_object()) {
    throw std::runtime_error("cannot decode extraction response");
  }
  if (j.contains("success") && j["success"] == false) {
    throw std::runtime_error("extraction server reported failure");
  }
  // A bare System One response, or the same inside a Workers AI envelope.
  const auto& body = j.contains("result") && j["result"].is_object() ? j["result"] : j;
  if (!body.contains("answers") || !body["answers"].is_object() || !body["answers"].contains("entities")) {
    throw std::runtime_error("extraction response has no \"entities\" answer");
  }
  const auto& answer = body["answers"]["entities"];
  if (!answer.is_object() || !answer.contains("type") || answer["type"] != "list") {
    throw std::runtime_error("extraction answer \"entities\" must be a list");
  }
  std::vector<std::string> items;
  if (answer.contains("value") && !answer["value"].is_null()) {
    try {
      items = answer["value"].get<std::vector<std::string>>();
    } catch (const nlohmann::json::exception&) {
      throw std::runtime_error("cannot decode extraction list");
    }
  }
  return grounded_entities(content, items);
}

} // namespace mnemon
