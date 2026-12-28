#include "intent.hpp"

#include "tokenize.hpp"
#include "unicode_class.hpp"

#include <cctype>
#include <initializer_list>
#include <string>
#include <string_view>

namespace mnemon::search_engine {

std::string intent_str(Intent i) {
  switch (i) {
  case Intent::Why:
    return "WHY";
  case Intent::When:
    return "WHEN";
  case Intent::Entity:
    return "ENTITY";
  case Intent::General:
    return "GENERAL";
  }
  return "GENERAL";
}

std::optional<Intent> intent_from_string(std::string_view sv) {
  std::string s(sv);
  for (auto& c : s) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  if (s == "WHY") {
    return Intent::Why;
  }
  if (s == "WHEN") {
    return Intent::When;
  }
  if (s == "ENTITY") {
    return Intent::Entity;
  }
  if (s == "GENERAL") {
    return Intent::General;
  }
  return std::nullopt;
}

namespace {

// Code points of s, lowercased for the scripts the cues use (ASCII, Latin-1,
// Cyrillic).
std::u32string fold(std::string_view s) {
  std::u32string out;
  uint32_t cp = 0;
  for (size_t i = 0; utf8_next(s, i, cp);) {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) || (cp >= 0x410 && cp <= 0x42F)) {
      cp += 32;
    }
    out.push_back(cp);
  }
  return out;
}

// Marks and joiners stay attached to words in Indic and Arabic text.
bool is_word(char32_t c) {
  return c == U'_' || c == 0x200C || c == 0x200D || unicode_class(c) != UnicodeClass::other;
}

bool is_space(char32_t c) {
  return (c >= 9 && c <= 13) || c == U' ' || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 ||
         c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

// End of cue matched at pos, or 0. A space in the cue matches any run of spaces.
size_t match_at(std::u32string_view text, size_t pos, std::u32string_view cue) {
  for (const char32_t c : cue) {
    if (c == U' ') {
      const size_t start = pos;
      while (pos < text.size() && is_space(text[pos])) {
        ++pos;
      }
      if (pos == start) {
        return 0;
      }
    } else if (pos < text.size() && text[pos] == c) {
      ++pos;
    } else {
      return 0;
    }
  }
  return pos;
}

// English and Chinese keyword counts. English needs word boundaries; Chinese
// matches without spaces. "timeline" precedes "time" so the longer cue wins.
int keyword_score(std::u32string_view text, std::initializer_list<std::u32string_view> cues) {
  int score = 0;
  for (size_t pos = 0; pos < text.size();) {
    size_t next = pos + 1;
    for (const auto cue : cues) {
      size_t end = pos + cue.size();
      if (text.substr(pos, cue.size()) != cue) {
        continue;
      }
      // A rejected compound can still contain a valid cue ("retell me about"),
      // so only an accepted one is consumed.
      if (is_han(cue[0]) || !((pos > 0 && is_word(text[pos - 1])) || (end < text.size() && is_word(text[end])))) {
        ++score;
        next = end;
      }
      break;
    }
    pos = next;
  }
  return score;
}

// Question forms, not translated bags of generic words such as "time". There is
// no language identification: every matching form counts.
struct Cue {
  Intent intent;
  std::u32string_view text;
};
constexpr Cue kQuestionCues[] = {
    // Hindi. Bare क्या also starts yes/no questions, so require a copula.
    {Intent::Why, U"क्यों"}, {Intent::Why, U"क्यूँ"}, {Intent::Why, U"किसलिए"},
    {Intent::When, U"कब"},
    {Intent::Entity, U"क्या है"}, {Intent::Entity, U"क्या हैं"}, {Intent::Entity, U"कौन है"}, {Intent::Entity, U"कौन हैं"},
    // Spanish, with precomposed and decomposed accents.
    {Intent::Why, U"por qu\u00E9"}, {Intent::Why, U"por que\u0301"},
    {Intent::When, U"cu\u00E1ndo"}, {Intent::When, U"cua\u0301ndo"},
    {Intent::Entity, U"qu\u00E9 es"}, {Intent::Entity, U"que\u0301 es"},
    {Intent::Entity, U"qui\u00E9n es"}, {Intent::Entity, U"quie\u0301n es"},
    // Modern Standard Arabic; vowel marks and tatweel are removed beforehand.
    {Intent::Why, U"لماذا"},
    {Intent::When, U"متى"},
    {Intent::Entity, U"ما هو"}, {Intent::Entity, U"ما هي"}, {Intent::Entity, U"من هو"}, {Intent::Entity, U"من هي"},
    // French.
    {Intent::Why, U"pourquoi"},
    {Intent::When, U"quand"},
    {Intent::Entity, U"qu'est-ce que"}, {Intent::Entity, U"qu\u2019est-ce que"},
    {Intent::Entity, U"qu'est ce que"}, {Intent::Entity, U"qu\u2019est ce que"},
    {Intent::Entity, U"qui est"}, {Intent::Entity, U"c'est quoi"}, {Intent::Entity, U"c\u2019est quoi"},
    // Bengali. Its entity cues must end the query; see question_intent.
    {Intent::Why, U"কেন"},
    {Intent::When, U"কখন"}, {Intent::When, U"কবে"},
    // Portuguese.
    {Intent::Why, U"por que"}, {Intent::Why, U"por qu\u00EA"}, {Intent::Why, U"por que\u0302"},
    {Intent::When, U"quando"},
    {Intent::Entity, U"o que \u00E9"}, {Intent::Entity, U"o que e\u0301"},
    {Intent::Entity, U"quem \u00E9"}, {Intent::Entity, U"quem e\u0301"},
    // Indonesian.
    {Intent::Why, U"mengapa"}, {Intent::Why, U"kenapa"},
    {Intent::When, U"kapan"},
    {Intent::Entity, U"apa itu"}, {Intent::Entity, U"siapa itu"},
    // Russian.
    {Intent::Why, U"почему"}, {Intent::Why, U"зачем"},
    {Intent::When, U"когда"},
    {Intent::Entity, U"что такое"}, {Intent::Entity, U"кто такой"}, {Intent::Entity, U"кто такая"},
    {Intent::Entity, U"кто такие"},
    // German.
    {Intent::Why, U"warum"}, {Intent::Why, U"wieso"}, {Intent::Why, U"weshalb"},
    {Intent::When, U"wann"},
    {Intent::Entity, U"was ist"}, {Intent::Entity, U"was sind"}, {Intent::Entity, U"wer ist"}, {Intent::Entity, U"wer sind"},
};

// Drops paired quoted and code spans, then Arabic tatweel and vowel marks. A
// single quote after a letter is an apostrophe (qu'est-ce), not a quotation.
std::u32string strip_quotes_and_marks(std::u32string_view text) {
  std::u32string out;
  size_t consumed = 0; // end of the last removed span
  for (size_t i = 0; i < text.size(); ++i) {
    const char32_t c = text[i];
    const char32_t close = c == U'"' ? U'"' : c == 0x201C ? 0x201D : c == 0xAB ? 0xBB : c == U'`' ? U'`' : c == U'\'' ? U'\'' : 0;
    const bool apostrophe = c == U'\'' && i > 0 && (is_word(text[i - 1]) || consumed == i);
    const size_t end = close && !apostrophe ? text.find(close, i + 1) : std::u32string_view::npos;
    if (end != std::u32string_view::npos) {
      out.push_back(U' ');
      i = end;
      consumed = end + 1;
    } else if (!(c == 0x640 || (c >= 0x64B && c <= 0x652) || c == 0x670)) {
      out.push_back(c);
    }
  }
  return out;
}

// Intent of the question forms in text; nullopt when they contradict.
std::optional<Intent> question_intent(std::u32string_view query) {
  const std::u32string text = strip_quotes_and_marks(query);
  size_t last = text.size();
  while (last > 0 && is_space(text[last - 1])) {
    --last;
  }
  Intent found = Intent::General;
  const auto add = [&](Intent intent) {
    const bool agrees = found == Intent::General || found == intent;
    found = intent;
    return agrees;
  };
  for (size_t pos = 0; pos < last; ++pos) {
    if (pos > 0 && is_word(text[pos - 1])) {
      continue;
    }
    for (const auto& cue : kQuestionCues) {
      const size_t end = match_at(text, pos, cue.text);
      if (end && (end == text.size() || !is_word(text[end])) && !add(cue.intent)) {
        return std::nullopt;
      }
    }
    // A final কী/কি/কে asks for an entity; mid-sentence কি can be yes/no.
    for (const std::u32string_view cue : {U"কী", U"কি", U"কে"}) {
      size_t end = match_at(text, pos, cue);
      if (!end) {
        continue;
      }
      while (end < last && is_space(text[end])) {
        ++end;
      }
      if (end < last && (text[end] == U'?' || text[end] == 0xFF1F)) {
        ++end;
      }
      if (end == last && !add(Intent::Entity)) {
        return std::nullopt;
      }
    }
  }
  return found;
}

} // namespace

// Bounded, language-specific lexical cues, not semantic understanding. English
// and Chinese keep their keyword counts (tie-break WHY > WHEN > ENTITY);
// conflicting cues involving the other languages fall back to GENERAL.
Intent detect_intent(std::string_view query) {
  const std::u32string q = fold(query);
  const int why_score = keyword_score(q, {U"why", U"reason", U"because", U"cause", U"motivation", U"rationale",
                                          U"为什么", U"為什麼", U"為甚麼", U"原因", U"理由"});
  const int when_score = keyword_score(
      q, {U"when", U"timeline", U"time", U"date", U"before", U"after", U"during", U"history", U"sequence", U"什么时候",
          U"什麼時候", U"甚麼時候", U"何时", U"何時", U"时间", U"時間", U"之前", U"之后", U"之後"});
  const int entity_score =
      keyword_score(q, {U"what is", U"who is", U"tell me about", U"describe", U"about", U"是什么", U"是什麼", U"是甚麼",
                        U"谁是", U"誰是", U"关于", U"關於", U"介绍", U"介紹"});

  const auto question = question_intent(q);
  if (!question) {
    return Intent::General;
  }
  if (*question != Intent::General) {
    if ((why_score > 0 && *question != Intent::Why) || (when_score > 0 && *question != Intent::When) ||
        (entity_score > 0 && *question != Intent::Entity)) {
      return Intent::General;
    }
    return *question;
  }
  if (why_score > when_score && why_score > entity_score) {
    return Intent::Why;
  }
  if (when_score > why_score && when_score > entity_score) {
    return Intent::When;
  }
  if (entity_score > 0) {
    return Intent::Entity;
  }
  return Intent::General;
}

// Per-intent reranking prior over MAGMA edge types (sums need not be 1; recall normalizes downstream).
IntentWeights get_weights(Intent intent) {
  switch (intent) {
  case Intent::Why:
    return {{EdgeType::causal, 0.70}, {EdgeType::temporal, 0.20}, {EdgeType::entity, 0.05}, {EdgeType::semantic, 0.05}};
  case Intent::When:
    return {{EdgeType::temporal, 0.65}, {EdgeType::causal, 0.15}, {EdgeType::entity, 0.10}, {EdgeType::semantic, 0.10}};
  case Intent::Entity:
    return {{EdgeType::entity, 0.55}, {EdgeType::semantic, 0.30}, {EdgeType::temporal, 0.05}, {EdgeType::causal, 0.10}};
  case Intent::General:
    return {{EdgeType::temporal, 0.25}, {EdgeType::semantic, 0.25}, {EdgeType::causal, 0.25}, {EdgeType::entity, 0.25}};
  }
  return get_weights(Intent::General);
}

} // namespace mnemon::search_engine
