#include <catch2/catch_test_macros.hpp>

#include "../src/entity_model.hpp"
#include "../src/model_http.hpp"

#include <cstdlib>
#include <string>
#include <vector>

using namespace mnemon;
using Names = std::vector<std::string>;

// Upstream 5c385389: the model may find names, never invent or truncate one.
TEST_CASE("model entities must appear in the memory as whole tokens") {
  CHECK(grounded_entities("Jane Rivera leads Acme", {"Jane Rivera", "Acme", "Invented Inc", "Acme"}) ==
        Names{"Jane Rivera", "Acme"});
  CHECK(grounded_entities("uses zh-TW, v5.1.0a and ~/w/demo", {"TW", "v5.1", "w/demo", "demo", "zh-TW", "~/w/demo"}) ==
        Names{"zh-TW", "~/w/demo"});
  CHECK(grounded_entities("ask \"Acme\", then stop.", {" \"Acme\", ", "“Acme”", "stop"}) == Names{"Acme", "stop"});
  CHECK(grounded_entities("使用臺灣大學的Acme系統", {"臺灣大學", "Acme"}) == Names{"臺灣大學", "Acme"});
  CHECK(grounded_entities("on 2026 X 12", {"2026", "X", "12", ""}).empty());
  CHECK(grounded_entities("Acmes then Acme", {"Acme"}) == Names{"Acme"});
  CHECK(grounded_entities(std::string(201, 'a'), {std::string(201, 'a')}).empty());
  std::string content;
  Names many;
  for (int i = 0; i < 60; ++i) {
    many.push_back("name" + std::to_string(i));
    content += many.back() + " ";
  }
  CHECK(grounded_entities(content, many).size() == 50);
}

TEST_CASE("model timeouts use Go durations") {
  const auto parse = [](const char* v) {
    ::setenv("MNEMON_TEST_TIMEOUT", v, 1);
    return model_timeout_from_env("MNEMON_TEST_TIMEOUT").count();
  };
  CHECK(parse("500ms") == 500);
  CHECK(parse("1m30s") == 90000);
  CHECK(parse("1.5s") == 1500);
  for (const char* bad : {"", "5", "0s", "-1s", "abc", "1s2"}) {
    INFO(bad);
    CHECK(parse(bad) == 15000);
  }
  ::unsetenv("MNEMON_TEST_TIMEOUT");
}
