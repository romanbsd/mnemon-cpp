#pragma once

#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mnemon {

// Client for the System One decision-model API (POST {endpoint}/v1/systemone).
// Opt-in, and advisory: callers treat a thrown error as "no judgment".
class JudgeClient {
public:
  struct Question {
    std::string name; // unique within one call
    std::string instructions;
  };
  struct Choice {
    std::string choice;
    double probability{0};
  };

  // nullopt when MNEMON_JUDGE_MODEL is not set.
  static std::optional<JudgeClient> from_env();

  // P(yes) per question, in order.
  std::vector<double> yes_no(const nlohmann::json& state, const std::vector<Question>& questions) const;
  // One of the options per question, in order. Options map to descriptions.
  std::vector<Choice> choose(const nlohmann::json& state, const std::vector<Question>& questions,
                             const std::map<std::string, std::string>& options) const;

private:
  std::vector<nlohmann::json> ask(const nlohmann::json& state, const std::vector<Question>& questions,
                                  const char* type, const std::map<std::string, std::string>& options) const;

  std::string url_, model_, api_key_;
  std::chrono::milliseconds timeout_{};
};

} // namespace mnemon
