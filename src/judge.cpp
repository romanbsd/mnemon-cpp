#include "judge.hpp"

#include "model_http.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

namespace mnemon {

namespace {

// The largest question count every supported provider accepts in one request.
constexpr size_t kMaxQuestions = 16;

std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

// A base URL gets /v1/systemone; one that already ends in part of it does not
// get it twice.
std::string system_one_url(std::string endpoint) {
  while (endpoint.ends_with('/')) {
    endpoint.pop_back();
  }
  if (endpoint.ends_with("/v1/systemone")) {
    return endpoint;
  }
  return endpoint + (endpoint.ends_with("/v1") ? "/systemone" : "/v1/systemone");
}

// A probability in [0, 1]; the message says what was wrong, never the value.
double probability(const nlohmann::json& v, const char* problem) {
  if (!v.is_number() || !(v.get<double>() >= 0 && v.get<double>() <= 1)) {
    throw std::runtime_error(problem);
  }
  return v.get<double>();
}

JudgeClient::Choice parse_choice(const nlohmann::json& a, const std::map<std::string, std::string>& options) {
  if (!a.contains("choice") || !a["choice"].is_string()) {
    throw std::runtime_error("answer has no choice");
  }
  const auto choice = a["choice"].get<std::string>();
  if (!options.contains(choice)) {
    throw std::runtime_error("choice is not an offered option");
  }
  const auto& probabilities = a.contains("probabilities") ? a["probabilities"] : nlohmann::json();
  if (!probabilities.is_null() && !probabilities.is_object()) {
    throw std::runtime_error("option probability is out of range");
  }
  for (const auto& p : probabilities) {
    probability(p, "option probability is out of range");
  }
  if (probabilities.contains(choice)) {
    return {choice, probabilities[choice].get<double>()};
  }
  if (!a.contains("confidence") || a["confidence"].is_null()) {
    throw std::runtime_error("answer has no probability for the selected choice");
  }
  return {choice, probability(a["confidence"], "selected probability is out of range")};
}

} // namespace

std::optional<JudgeClient> JudgeClient::from_env() {
  JudgeClient c;
  c.model_ = env("MNEMON_JUDGE_MODEL");
  c.model_.erase(0, c.model_.find_first_not_of(" \t\r\n\v\f"));
  c.model_.erase(c.model_.find_last_not_of(" \t\r\n\v\f") + 1);
  if (c.model_.empty()) {
    return std::nullopt;
  }
  const auto endpoint = env("MNEMON_JUDGE_ENDPOINT");
  c.url_ = system_one_url(endpoint.empty() ? "http://localhost:11434" : endpoint);
  c.api_key_ = env("MNEMON_JUDGE_API_KEY");
  c.timeout_ = model_timeout_from_env("MNEMON_JUDGE_TIMEOUT");
  return c;
}

// Sends the questions in chunks that share the state and one deadline, and
// returns one checked answer object per question.
std::vector<nlohmann::json> JudgeClient::ask(const nlohmann::json& state, const std::vector<Question>& questions,
                                             const char* type,
                                             const std::map<std::string, std::string>& options) const {
  const auto deadline = std::chrono::steady_clock::now() + timeout_;
  std::vector<nlohmann::json> out;
  for (size_t start = 0; start < questions.size(); start += kMaxQuestions) {
    const size_t end = std::min(start + kMaxQuestions, questions.size());
    nlohmann::json request = {{"model", model_}, {"state", state}, {"questions", nlohmann::json::object()}};
    for (size_t i = start; i < end; ++i) {
      auto& q = request["questions"][questions[i].name] = {{"type", type}, {"instructions", questions[i].instructions}};
      if (!options.empty()) {
        q["criteria"] = options;
      }
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
      throw std::runtime_error("context deadline exceeded");
    }
    const auto reply = post_model_json(
        url_, api_key_, request.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), left, "judge");
    if (reply.status != 200) {
      // A provider may echo the query or memories in its error body.
      throw std::runtime_error("judge server returned status " + std::to_string(reply.status));
    }
    const auto j = nlohmann::json::parse(reply.body, nullptr, false);
    if (!j.is_object() || (j.contains("answers") && !j["answers"].is_object())) {
      throw std::runtime_error("cannot decode judge response");
    }
    for (size_t i = start; i < end; ++i) {
      const auto& name = questions[i].name;
      if (!j.contains("answers") || !j["answers"].contains(name)) {
        throw std::runtime_error("judge response is missing an answer for question \"" + name + "\"");
      }
      const auto& answer = j["answers"][name];
      if (!answer.is_object()) {
        throw std::runtime_error("cannot decode judge response");
      }
      if (answer.contains("type") && answer["type"] != "" && answer["type"] != type) {
        throw std::runtime_error("question \"" + name + "\": unexpected answer type, want \"" + type + "\"");
      }
      out.push_back(answer);
    }
  }
  return out;
}

std::vector<double> JudgeClient::yes_no(const nlohmann::json& state, const std::vector<Question>& questions) const {
  const auto answers = ask(state, questions, "noul", {});
  std::vector<double> out;
  for (size_t i = 0; i < answers.size(); ++i) {
    const std::string problem = "question \"" + questions[i].name + "\": missing or out-of-range noul value";
    out.push_back(probability(answers[i].value("noul", nlohmann::json()), problem.c_str()));
  }
  return out;
}

std::vector<JudgeClient::Choice> JudgeClient::choose(const nlohmann::json& state,
                                                     const std::vector<Question>& questions,
                                                     const std::map<std::string, std::string>& options) const {
  const auto answers = ask(state, questions, "choice", options);
  std::vector<Choice> out;
  for (size_t i = 0; i < answers.size(); ++i) {
    try {
      out.push_back(parse_choice(answers[i], options));
    } catch (const std::runtime_error& e) {
      throw std::runtime_error("question \"" + questions[i].name + "\": " + e.what());
    }
  }
  return out;
}

} // namespace mnemon
