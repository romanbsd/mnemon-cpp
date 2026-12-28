#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "vector_math.hpp"

#include "../src/diff.hpp"
#include "../src/keyword.hpp"
#include "../src/model.hpp"
#include "../src/tokenize.hpp"

using namespace mnemon;
using namespace mnemon::search_engine;

// --- cosine threshold ---

TEST_CASE("diff: cosine 0.75 does not override token sim (same-domain different-fact)") {
  // Regression: cosine ~0.75 for same-domain different-fact pairs must not trigger UPDATE.
  // Old threshold was 0.70; 0.75 > 0.70 triggered cosine override → false UPDATE.
  Insight base;
  base.id      = "kinabalu";
  base.content = "Dichorragia nesimachus singleton at Kinabalu Park, Sabah.";

  // Two unit vectors with cosine similarity ≈ 0.75
  std::vector<float> new_vec  = {1.0f, 0.0f};
  std::vector<float> old_vec  = {0.75f, 0.6614f}; // cos(new, old) ≈ 0.75

  DiffOptions opts;
  opts.limit        = 5;
  opts.new_embedding = new_vec;
  opts.existing_embed.push_back({"kinabalu", old_vec});

  auto res = diff_insights(
      {base},
      "Dichorragia nesimachus first record in Bentong, Pahang.",
      opts);

  REQUIRE(res.suggestion == DiffSuggestion::Add);
}

// --- Jaccard similarity ---

TEST_CASE("jaccard: identical strings score 1.0") {
  REQUIRE(jaccard_similarity("Go uses SQLite", "Go uses SQLite") == Catch::Approx(1.0));
}

TEST_CASE("jaccard: disjoint strings score 0.0") {
  REQUIRE(jaccard_similarity("apple banana", "dog elephant") == Catch::Approx(0.0));
}

TEST_CASE("jaccard: same-domain different-fact pair scores low") {
  // Shared tokens: species name + survey jargon; distinct tokens: location names
  double sim = jaccard_similarity(
      "Dichorragia nesimachus singleton at Kinabalu Park, Sabah.",
      "Dichorragia nesimachus first record in Bentong, Pahang.");
  REQUIRE(sim < 0.5);
}

TEST_CASE("diff: jaccard used in dedup — same-domain different-fact produces ADD") {
  Insight base;
  base.id      = "kinabalu";
  base.content = "Dichorragia nesimachus singleton at Kinabalu Park, Sabah.";

  auto res = diff_insights(
      {base},
      "Dichorragia nesimachus first record in Bentong, Pahang.",
      DiffOptions{});

  REQUIRE(res.suggestion == DiffSuggestion::Add);
}

// --- negation words / conflict gate ---

TEST_CASE("diff: 'not' in scientific text does not trigger CONFLICT") {
  // Regression: bare "not" removed from negation list — it appears constantly in scientific text.
  Insight base;
  base.id      = "prev";
  base.content = "Species not previously recorded in this region";

  auto res = diff_insights(
      {base},
      "Species not previously recorded in Pahang.",
      DiffOptions{});

  // Must be ADD or UPDATE, not CONFLICT
  REQUIRE(res.suggestion != DiffSuggestion::Conflict);
}

TEST_CASE("diff: 'no longer' still triggers CONFLICT at high similarity") {
  Insight base;
  base.id      = "prev";
  base.content = "Uses Redis for caching";

  auto res = diff_insights(
      {base},
      "No longer uses Redis for caching",
      DiffOptions{});

  // "no longer" is a genuine state-change signal at high Jaccard similarity
  REQUIRE(res.suggestion == DiffSuggestion::Conflict);
}

// --- token-verbatim duplicate beats negation scan ---

TEST_CASE("diff: near-verbatim restatement with negation word is DUPLICATE not CONFLICT") {
  // A text can no longer "conflict" with a copy of itself: token similarity > 0.9
  // (measured before the negation scan) means DUPLICATE regardless of vocabulary.
  Insight base;
  base.id      = "prev";
  base.content = "Redis is no longer used for the caching layer in production";

  auto res = diff_insights(
      {base},
      "Redis is no longer used for the caching layer in production",
      DiffOptions{});

  REQUIRE(res.suggestion == DiffSuggestion::Duplicate);
}

// --- extension never DUPLICATE (would silently drop new content) ---

TEST_CASE("diff: cosine-hoisted superset extension is not DUPLICATE") {
  // New text >25% longer than the match carries additional information; a
  // DUPLICATE classification would skip it and silently drop that content,
  // even when embeddings cluster the two above 0.9 cosine.
  Insight base;
  base.id      = "cache";
  base.content = "redis caching layer";

  std::vector<float> new_vec = {1.0f, 0.0f};
  std::vector<float> old_vec = {0.95f, 0.3122f}; // cos(new, old) ≈ 0.95

  DiffOptions opts;
  opts.limit         = 5;
  opts.new_embedding = new_vec;
  opts.existing_embed.push_back({"cache", old_vec});

  auto res = diff_insights(
      {base},
      "redis caching layer plus an appended clarification about eviction "
      "policies, ttl configuration, and cluster failover behaviour",
      opts);

  REQUIRE(res.suggestion != DiffSuggestion::Duplicate);
  REQUIRE(res.suggestion == DiffSuggestion::Update);
}

// --- sort matches by similarity ---

TEST_CASE("diff: sort by similarity — UPDATE not masked by lower-Jaccard ADD candidate") {
  // insA: high importance so keyword_search returns it first.
  //   keyword_score = 3/3 = 1.0 (all query tokens present),
  //   but 5 extra tokens → Jaccard = 3/8 = 0.375 → ADD.
  // insB: lower importance (keyword_search returns second),
  //   Jaccard(query, insB) = 3/4 = 0.75 → UPDATE.
  // Without sort: matches[0] = insA (ADD) → overall = ADD (wrong).
  // With sort by similarity: matches[0] = insB (UPDATE, sim=0.75) → overall = UPDATE.
  Insight insA;
  insA.id         = "a";
  insA.content    = "Redis caching performance reliability scalability durability availability consistency";
  insA.importance = 5;

  Insight insB;
  insB.id         = "b";
  insB.content    = "Redis caching performance solution";
  insB.importance = 1;

  auto res = diff_insights(
      {insA, insB},
      "Redis caching performance",
      DiffOptions{});

  REQUIRE(res.suggestion == DiffSuggestion::Update);
}

TEST_CASE("tokenize preserves non-BMP UTF-8 tokens") {
  // Regression: 4-byte code points decoded successfully, but the word builder
  // only re-encoded up to 3-byte UTF-8 sequences.
  const auto tokens = tokenize("script \xF0\x90\x90\xB7 marker");
  REQUIRE(tokens.count("\xF0\x90\x90\xB7") == 1);
  REQUIRE(tokens.count("script") == 1);
  REQUIRE(tokens.count("marker") == 1);
}

// placeholder to keep the binary alive before any other tests are added
TEST_CASE("placeholder") { REQUIRE(true); }

TEST_CASE("float runtime vectors serialize as float32 blobs") {
  std::vector<float> runtime{3.0f, 4.0f};
  mnemon::normalize_vector(runtime);

  const auto blob = mnemon::serialize_vector(runtime);
  REQUIRE(blob.size() == runtime.size() * sizeof(uint32_t));

  const auto restored = mnemon::deserialize_vector(blob);
  REQUIRE(restored.size() == runtime.size());
  REQUIRE(restored[0] == Catch::Approx(runtime[0]));
  REQUIRE(restored[1] == Catch::Approx(runtime[1]));
}

TEST_CASE("deserialize_vector rejects blobs whose length isn't a multiple of 4") {
  REQUIRE(mnemon::deserialize_vector(std::vector<uint8_t>(7, 0)).empty());
}

TEST_CASE("cosine_similarity_many matches single cosine behavior") {
  const std::vector<float> q{1.0f, 2.0f, 3.0f};
  const std::vector<float> a{1.0f, 2.0f, 3.0f};
  const std::vector<float> b{3.0f, 2.0f, 1.0f};
  const std::vector<float> z{0.0f, 0.0f, 0.0f};
  const std::vector<float> bad{1.0f, 2.0f};
  const std::vector<std::span<const float>> many{a, b, z, bad};

  const auto sims = mnemon::cosine_similarity_many(q, many);
  REQUIRE(sims.size() == many.size());
  REQUIRE(sims[0] == Catch::Approx(mnemon::cosine_similarity(q, a)));
  REQUIRE(sims[1] == Catch::Approx(mnemon::cosine_similarity(q, b)));
  REQUIRE(sims[2] == Catch::Approx(0.0f));
  REQUIRE(sims[3] == Catch::Approx(0.0f));
}

// --- negated re-statement (upstream 4c31eb89) ---

static DiffSuggestion suggest(const char* existing, const char* incoming) {
  Insight base;
  base.id = "prev";
  base.content = existing;
  return diff_insights({base}, incoming, DiffOptions{}).suggestion;
}

TEST_CASE("diff: a negated re-statement is a conflict, not a duplicate") {
  // "not"/"no" are stopwords, so these pairs tokenize identically.
  CHECK(suggest("Friday production deploys are allowed", "Friday production deploys are not allowed") ==
        DiffSuggestion::Conflict);
  CHECK(suggest("Friday production deploys are NOT allowed", "Friday production deploys are allowed") ==
        DiffSuggestion::Conflict);
  CHECK(suggest("Friday production deploys are not allowed", "Friday production deploys are not allowed") ==
        DiffSuggestion::Duplicate);
  CHECK(suggest("Friday production deploys are allowed", "Friday production deploys are allowed") ==
        DiffSuggestion::Duplicate);
}

TEST_CASE("tokenize: non-ASCII punctuation separates words") {
  CHECK(tokenize("isn’t “Qdrant”，fast") == TokenSet{"isn", "t", "qdrant", "fast"});
}

// Upstream 0c4ec533: markers are whole words or contractions.
TEST_CASE("diff: negation markers respect word boundaries") {
  const std::string suffix =
      " for the regional production cluster following security review and automated compliance checks across all "
      "services while ensuring observability resilience capacity backups restoration health readiness throughout "
      "primary secondary environments";
  const std::string zh = "，值班团队完成上线审核流程并记录服务状态以及所有关键指标，监控系统会持续观察业务运行情况和生产资源使用情况";
  struct Case {
    const char* name;
    std::string existing, incoming;
    DiffSuggestion want;
  };
  const Case cases[] = {
      {"straight contraction", "Production deployment is allowed" + suffix,
       "Production deployment isn't allowed" + suffix, DiffSuggestion::Conflict},
      {"curly contraction", "Production deployment is allowed" + suffix,
       "Production deployment isn’t allowed" + suffix, DiffSuggestion::Conflict},
      {"equivalent apostrophes", "Production deployment isn't allowed" + suffix,
       "Production deployment isn’t allowed" + suffix, DiffSuggestion::Duplicate},
      {"unicode word boundary", "Production deployment is allowed" + suffix,
       "Production deployment is allowed with Noté" + suffix, DiffSuggestion::Duplicate},
      {"decomposed accent", "Production deployment is allowed" + suffix,
       "Production deployment is allowed with Not\u0301" + suffix, DiffSuggestion::Duplicate},
      {"noteworthy", "Production deployment is allowed" + suffix,
       "Production deployment is noteworthy and allowed" + suffix, DiffSuggestion::Duplicate},
      {"chinese intensifier", "生产部署状态稳定" + zh, "生产部署状态非常稳定" + zh, DiffSuggestion::Duplicate},
      {"chinese future word", "生产部署计划已经确认" + zh, "未来生产部署计划已经确认" + zh, DiffSuggestion::Duplicate},
  };
  for (const auto& c : cases) {
    INFO(c.name);
    REQUIRE(jaccard_similarity(c.incoming, c.existing) > 0.9);
    CHECK(suggest(c.existing.c_str(), c.incoming.c_str()) == c.want);
  }
}

TEST_CASE("diff: negation is read in the embedding near-duplicate branch") {
  Insight base;
  base.id = "existing";
  base.content = "Production deployment is allowed";
  const std::vector<float> a{1.0F, 0.0F}, b{0.95F, 0.31225F};
  DiffOptions opts;
  opts.new_embedding = a;
  opts.existing_embed.push_back({"existing", b});
  CHECK(diff_insights({base}, "Production rollout is not allowed", opts).suggestion == DiffSuggestion::Conflict);
}

// Upstream fe842a1f.
TEST_CASE("tokenize: combining marks continue a word, variation selectors do not") {
  using mnemon::search_engine::TokenSet;
  using mnemon::search_engine::tokenize;
  CHECK(tokenize("बिल्ली") == TokenSet{"बिल्ली"});
  CHECK(tokenize("বাংলা ভাষা") == TokenSet{"বাংলা", "ভাষা"});
  CHECK(tokenize("cafe\u0301") == TokenSet{"cafe\u0301"});
  // Upstream 927e187d: a Bengali conjunct written with a zero-width joiner.
  CHECK(tokenize("র\u200d্যালি") == TokenSet{"র\u200d্যালি"});
  CHECK(tokenize("\U0001f468\u200d\U0001f469").empty());
  CHECK(tokenize("ok \u2764\ufe0f \u26a0\ufe0f 1\ufe0f\u20e3") == TokenSet{"ok", "1"});
}
