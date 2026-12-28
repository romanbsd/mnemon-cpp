#include "diff.hpp"

#include "keyword.hpp"
#include "tokenize.hpp"
#include "unicode_class.hpp"
#include "vector_math.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace mnemon::search_engine {

// Clear state-change signals. Single common words like "not" are excluded —
// they appear constantly in scientific/research text and cause false CONFLICT.
static const char* kNeg[] = {
    "no longer", "don't", "doesn't", "never", "switched from",
    "instead of", "rather than", "replaced", "deprecated",
    "\xe4\xb8\x8d\xe5\x86\x8d",  // 不再
    "\xe6\x94\xbe\xe5\xbc\x83",  // 放弃
    "\xe6\x9b\xbf\xe6\x8d\xa2",  // 替换
    "\xe5\x8f\x96\xe6\xb6\x88",  // 取消
};

// Reports an explicit English negation marker in raw text. Stopword filtering
// drops "not"/"no", so polarity must be read from the original. Used only to
// tell a near-identical re-statement from its negation, never in the >= 0.7
// conflict scan: bare "not" in scientific prose must not force CONFLICT.
//
// Markers are whole words by Unicode boundaries ("Noté" is not one), and both
// common apostrophes form the contraction. Single CJK characters cannot
// establish negation: 非常 and 未来, for example, are not negative.
static bool has_negation(std::string_view text) {
  std::string word;
  bool after_n_apostrophe = false; // the previous word ended in n' or n’
  const auto is_marker = [&] {
    return word == "not" || word == "no" || word == "never" || word == "cannot" || word == "without" ||
           word == "none" || (after_n_apostrophe && word == "t");
  };
  for (size_t i = 0; i < text.size();) {
    const size_t start = i;
    uint32_t cp = 0;
    utf8_next(text, i, cp);
    if (cp == '_' || unicode_class(cp) != UnicodeClass::other) {
      if (cp < 128) {
        word.push_back(static_cast<char>(std::tolower(static_cast<int>(cp))));
      } else {
        word.append(text.substr(start, i - start));
      }
      continue;
    }
    if (is_marker()) {
      return true;
    }
    after_n_apostrophe = (cp == '\'' || cp == 0x2019) && !word.empty() && word.back() == 'n';
    word.clear();
  }
  return is_marker();
}

// Thresholds: low sim → ADD; negation → CONFLICT; very high → DUPLICATE; else UPDATE.
static DiffSuggestion classify_suggestion(double token_sim, double similarity, std::string_view new_text,
                                          std::string_view old_text) {
  if (similarity < 0.5) {
    return DiffSuggestion::Add;
  }

  // isExtension: the new text is meaningfully longer than the existing one,
  // i.e. it carries additional information. An extension must never be
  // classified DUPLICATE — a skip would silently drop the new content.
  bool is_extension = new_text.size() > old_text.size() + old_text.size() / 4;

  // "X is allowed" and "X is not allowed" tokenize identically. A polarity
  // mismatch on a near-verbatim re-statement is a contradiction to surface
  // (CONFLICT keeps both), never a duplicate to skip.
  const auto restatement = [&] {
    return has_negation(new_text) != has_negation(old_text) ? DiffSuggestion::Conflict : DiffSuggestion::Duplicate;
  };

  // Near-verbatim re-statement measured by TOKENS (not just embeddings) is a
  // duplicate no matter what vocabulary it contains. Checked before the
  // negation scan so a text can never "conflict" with a copy of itself.
  if (token_sim > 0.9 && !is_extension) {
    return restatement();
  }

  // Only check conflict signals when texts are substantially similar.
  // At borderline similarity (0.5–0.7) texts may share domain vocabulary
  // without being about the same subject.
  if (similarity >= 0.7) {
    std::string nl(new_text);
    std::string ol(old_text);
    for (auto& c : nl) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (auto& c : ol) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const char* neg : kNeg) {
      if (nl.find(neg) != std::string::npos || ol.find(neg) != std::string::npos) {
        return DiffSuggestion::Conflict;
      }
    }
  }
  if (similarity > 0.9 && !is_extension) {
    return restatement();
  }
  return DiffSuggestion::Update;
}

std::string diff_suggestion_str(DiffSuggestion s) {
  switch (s) {
  case DiffSuggestion::Add:
    return "ADD";
  case DiffSuggestion::Duplicate:
    return "DUPLICATE";
  case DiffSuggestion::Conflict:
    return "CONFLICT";
  case DiffSuggestion::Update:
    return "UPDATE";
  }
  return "ADD";
}

// 1) Keyword candidates, blend token vs cosine sim when embeddings exist.
// 2) Second pass: high-cosine pairs missed by keyword search (embedding-only near-dupes).
DiffResult diff_insights(const std::vector<Insight>& insights, std::string_view new_content, const DiffOptions& opts) {
  int lim = opts.limit > 0 ? opts.limit : 5;
  auto candidates = keyword_search(insights, new_content, lim);
  std::unordered_map<std::string, std::span<const float>> embed_map;
  for (const auto& e : opts.existing_embed) {
    embed_map[e.id] = e.embedding;
  }

  std::vector<DiffMatch> matches;
  std::vector<float> cand_cos;
  if (!opts.new_embedding.empty()) {
    std::vector<std::span<const float>> cand_vecs;
    cand_vecs.reserve(candidates.size());
    for (const auto& c : candidates) {
      auto it = embed_map.find(c.insight.id);
      if (it != embed_map.end() && !it->second.empty()) {
        cand_vecs.push_back(it->second);
      } else {
        cand_vecs.push_back({});
      }
    }
    cand_cos = mnemon::cosine_similarity_many(opts.new_embedding, cand_vecs);
  }
  for (size_t idx = 0; idx < candidates.size(); ++idx) {
    const auto& c = candidates[idx];
    double token_sim = jaccard_similarity(new_content, c.insight.content);
    double cosine_sim = 0;
    if (!cand_cos.empty()) {
      cosine_sim = cand_cos[idx];
    }
    double similarity = token_sim;
    // Combined similarity: cosine only contributes when above 0.85.
    // Below that, same-domain content clusters around 0.70–0.84 and produces false UPDATE.
    if (cosine_sim >= 0.85 && cosine_sim > similarity) {
      similarity = cosine_sim;
    }
    auto sug = classify_suggestion(token_sim, similarity, new_content, c.insight.content);
    matches.push_back(DiffMatch{c.insight.id, c.insight.content, token_sim, cosine_sim, similarity, sug});
  }

  if (!opts.new_embedding.empty() && !opts.existing_embed.empty()) {
    std::unordered_set<std::string> seen;
    for (const auto& m : matches) {
      seen.insert(m.id);
    }
    struct P {
      std::string id;
      double sim;
    };
    std::vector<P> top_cos;
    std::vector<std::span<const float>> second_vecs;
    std::vector<std::string> second_ids;
    second_vecs.reserve(opts.existing_embed.size());
    second_ids.reserve(opts.existing_embed.size());
    for (const auto& ei : opts.existing_embed) {
      if (seen.count(ei.id) || ei.embedding.empty()) {
        continue;
      }
      second_ids.push_back(ei.id);
      second_vecs.push_back(ei.embedding);
    }
    auto second_cos = mnemon::cosine_similarity_many(opts.new_embedding, second_vecs);
    for (size_t i = 0; i < second_ids.size(); ++i) {
      double cs = second_cos[i];
      if (cs >= 0.85) {
        top_cos.push_back({second_ids[i], cs});
      }
    }
    std::sort(top_cos.begin(), top_cos.end(), [](const P& a, const P& b) { return a.sim > b.sim; });
    if (static_cast<int>(top_cos.size()) > lim) {
      top_cos.resize(static_cast<size_t>(lim));
    }
    std::unordered_map<std::string, const Insight*> id_to_ins;
    id_to_ins.reserve(insights.size());
    for (const auto& ins : insights) {
      id_to_ins[ins.id] = &ins;
    }
    for (const auto& cp : top_cos) {
      auto it = id_to_ins.find(cp.id);
      if (it == id_to_ins.end()) {
        continue;
      }
      const Insight& ins = *it->second;
      double token_sim = jaccard_similarity(new_content, ins.content);
      double similarity = token_sim;
      if (cp.sim >= 0.85 && cp.sim > similarity) {
        similarity = cp.sim;
      }
      auto sug = classify_suggestion(token_sim, similarity, new_content, ins.content);
      if (sug != DiffSuggestion::Add) {
        matches.push_back(DiffMatch{ins.id, ins.content, token_sim, cp.sim, similarity, sug});
      }
    }
  }

  // Sort by similarity descending so matches[0] is always the strongest candidate.
  // keyword_search orders by token overlap score, which can differ from the final
  // Jaccard-based similarity — a high-keyword-score ADD would otherwise mask a
  // lower-keyword-score UPDATE or DUPLICATE from a more similar candidate.
  std::sort(matches.begin(), matches.end(),
            [](const DiffMatch& a, const DiffMatch& b) { return a.similarity > b.similarity; });

  // Overall suggestion: take the strongest match; any DUPLICATE wins.
  DiffSuggestion overall = DiffSuggestion::Add;
  if (!matches.empty()) {
    overall = matches[0].suggestion;
    for (const auto& m : matches) {
      if (m.suggestion == DiffSuggestion::Duplicate) {
        overall = DiffSuggestion::Duplicate;
        break;
      }
    }
  }
  return DiffResult{overall, std::move(matches)};
}

} // namespace mnemon::search_engine
