#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "../src/db.hpp"
#include "../src/time_util.hpp"
#include "../src/triage.hpp"

#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <random>

using namespace mnemon;
using namespace mnemon::search_engine;
namespace fs = std::filesystem;

// Upstream dd65e84b and 7f3c38b3.
TEST_CASE("triage compares candidates with labeled examples") {
  const auto dir = fs::temp_directory_path() / ("mnemon-triage-" + std::to_string(std::random_device{}()));
  fs::create_directories(dir);
  const float nan = std::numeric_limits<float>::quiet_NaN();
  {
    auto db = Database::open_readwrite(dir.string());
    for (const auto& [id, v] : std::map<std::string, std::vector<float>>{
             {"used", {1, 0, 0}},     {"skipped", {3, 4, 0}},  {"extra", {0, 0, 1}},  {"a", {10, 1, 0}},
             {"b", {7, 9, 0}},        {"far", {0, 0, 1}},      {"tie", {2, 1, 0}},    {"close", {2, 0.9f, 0}},
             {"wrong", {1, 0}},       {"stale", {1, 0, 0}},    {"deleted", {1, 0, 0}}, {"empty", {}},
             {"parallel", {1, 1, 0}}, {"scaled", {3, 3, 0}},   {"copy", {1, 1, 0}},   {"opposite", {-1, -1, 0}},
             {"zero", {0, 0, 0}},     {"nan", {nan, 0, 0}}}) {
      Insight ins;
      ins.id = id;
      ins.content = "body";
      ins.created_at = ins.updated_at = time_util::now_utc();
      db->insert_insight(ins);
      if (!v.empty()) {
        db->update_embedding(id, v);
      }
    }
    db->soft_delete_insight("deleted");
    db->insert_edge({"a", "stale", EdgeType::supersedes, 1, {}, time_util::now_utc()});
  }
  auto db = Database::open_readonly(dir.string());
  const auto run = [&](std::vector<std::string> used, std::vector<std::string> skipped, std::vector<std::string> ids,
                       double sim = 0.85, double margin = 0.05) { return triage(*db, ids, {used, skipped, sim, margin}); };

  auto got = run({"used"}, {"skipped"}, {"b", "a"});
  REQUIRE(got.size() == 2);
  CHECK((got[0].id == "b" && got[0].decision == "skip"));
  CHECK((got[1].id == "a" && got[1].decision == "include"));
  CHECK(got[1].used->similarity == Catch::Approx(10 / std::sqrt(101.0)));
  CHECK(got[1].skipped->similarity == Catch::Approx(34 / (5 * std::sqrt(101.0))));
  CHECK(run({"skipped"}, {"used"}, {"b"})[0].decision == "include");
  CHECK(run({"used", "extra"}, {"skipped"}, {"far"})[0].used->id == "extra");
  CHECK(run({"parallel"}, {"scaled"}, {"copy"}, 0.85, 0)[0].reason == "ambiguous");
  got = run({"parallel"}, {"opposite"}, {"copy"}, 1, 2);
  CHECK((got[0].decision == "include" && got[0].used->similarity == 1 && got[0].skipped->similarity == -1));

  for (const auto& [id, reason] : std::map<std::string, std::string>{{"far", "no_support"},
                                                                     {"tie", "ambiguous"},
                                                                     {"close", "ambiguous"},
                                                                     {"wrong", "dimension_mismatch"},
                                                                     {"stale", "superseded"},
                                                                     {"deleted", "unavailable"},
                                                                     {"absent", "unavailable"},
                                                                     {"empty", "no_embedding"},
                                                                     {"zero", "invalid_embedding"},
                                                                     {"nan", "invalid_embedding"}}) {
    INFO(id);
    const auto r = run({"used"}, {"skipped"}, {id})[0];
    CHECK((r.decision == "abstain" && r.reason == reason));
  }
  for (const char* id : {"deleted", "stale", "empty", "wrong", "nan"}) {
    INFO(id);
    CHECK_THROWS(run({"used"}, {id}, {"a"}));
  }
  CHECK_THROWS(run({"used"}, {}, {"a"}));
  CHECK_THROWS(run({"used"}, {"used"}, {"b"}));
  CHECK_THROWS(run({"used"}, {"skipped"}, {"a", "used"}));
  CHECK_THROWS(run({"used"}, {"skipped"}, {"b"}, std::nan("")));
  CHECK_THROWS(run({"used"}, {"skipped"}, {"b"}, 0.85, -1));
  db.reset();
  fs::remove_all(dir);
}
