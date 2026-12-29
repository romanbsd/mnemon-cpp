// Query tables from upstream internal/memory/search/intent_test.go (ea3a325b).
#include <catch2/catch_test_macros.hpp>

#include "../src/intent.hpp"

#include <string>
#include <utility>
#include <vector>

using mnemon::search_engine::detect_intent;
using mnemon::search_engine::Intent;
using mnemon::search_engine::intent_str;

static void check_all(const std::vector<std::pair<std::string, Intent>>& cases) {
  for (const auto& [query, want] : cases) {
    INFO(query);
    CHECK(intent_str(detect_intent(query)) == intent_str(want));
  }
}

TEST_CASE("intent: questions in eleven languages") {
  check_all({
      {"Why did we choose PostgreSQL?", Intent::Why},
      {"When did we choose PostgreSQL?", Intent::When},
      {"What is PostgreSQL?", Intent::Entity},
      {"我们为什么选择 PostgreSQL？", Intent::Why},
      {"我们什么时候选择了 PostgreSQL？", Intent::When},
      {"PostgreSQL 是什么？", Intent::Entity},
      {"हमने PostgreSQL क्यों चुना?", Intent::Why},
      {"हमने PostgreSQL कब चुना?", Intent::When},
      {"PostgreSQL क्या है?", Intent::Entity},
      {"¿Por qué elegimos PostgreSQL?", Intent::Why},
      {"¿Cuándo elegimos PostgreSQL?", Intent::When},
      {"¿Qué es PostgreSQL?", Intent::Entity},
      {"لماذا اخترنا PostgreSQL؟", Intent::Why},
      {"متى اخترنا PostgreSQL؟", Intent::When},
      {"ما هو PostgreSQL؟", Intent::Entity},
      {"Pourquoi avons-nous choisi PostgreSQL ?", Intent::Why},
      {"Quand avons-nous choisi PostgreSQL ?", Intent::When},
      {"Qu'est-ce que PostgreSQL ?", Intent::Entity},
      {"আমরা PostgreSQL কেন বেছে নিয়েছি?", Intent::Why},
      {"আমরা কখন PostgreSQL বেছে নিয়েছি?", Intent::When},
      {"PostgreSQL কী?", Intent::Entity},
      {"Por que escolhemos PostgreSQL?", Intent::Why},
      {"Quando escolhemos PostgreSQL?", Intent::When},
      {"O que é PostgreSQL?", Intent::Entity},
      {"Mengapa kita memilih PostgreSQL?", Intent::Why},
      {"Kapan kita memilih PostgreSQL?", Intent::When},
      {"Apa itu PostgreSQL?", Intent::Entity},
      {"Почему выбрали PostgreSQL?", Intent::Why},
      {"Когда выбрали PostgreSQL?", Intent::When},
      {"Что такое PostgreSQL?", Intent::Entity},
      {"Warum haben wir PostgreSQL gewählt?", Intent::Why},
      {"Wann haben wir PostgreSQL gewählt?", Intent::When},
      {"Was ist PostgreSQL?", Intent::Entity},
  });
}

TEST_CASE("intent: script variants") {
  check_all({
      {"我們為什麼選擇 PostgreSQL？", Intent::Why},
      {"我們為甚麼選擇 PostgreSQL？", Intent::Why},
      {"我們什麼時候選擇 PostgreSQL？", Intent::When},
      {"何時修改 PostgreSQL？", Intent::When},
      {"PostgreSQL 是什麼？", Intent::Entity},
      {"介紹 PostgreSQL", Intent::Entity},
      {"हमने PostgreSQL क्यूँ चुना?", Intent::Why},
      {"PostgreSQL किसलिए?", Intent::Why},
      {"वह कौन हैं?", Intent::Entity},
      {"¿POR QUÉ PostgreSQL?", Intent::Why},
      {"¿Por que\u0301 PostgreSQL?", Intent::Why},
      {"¿Cua\u0301ndo PostgreSQL?", Intent::When},
      {"¿Quién es Ana?", Intent::Entity},
      {"¿Que\u0301\u00a0es\tPostgreSQL?", Intent::Entity},
      {"لِمَاذَا اخترنا PostgreSQL؟", Intent::Why},
      {"مَتَى اخترنا PostgreSQL؟", Intent::When},
      {"ما هِيَ PostgreSQL؟", Intent::Entity},
      {"لـماذا PostgreSQL؟", Intent::Why},
      {"Qu’est-ce que PostgreSQL ?", Intent::Entity},
      {"Qu'est ce que PostgreSQL ?", Intent::Entity},
      {"C’est quoi PostgreSQL ?", Intent::Entity},
      {"Qui est Alice ?", Intent::Entity},
      {"Qu'est-ce que 'quand' dans PostgreSQL ?", Intent::Entity},
      {"PostgreSQL কবে?", Intent::When},
      {"PostgreSQL কি? ", Intent::Entity},
      {"রহিম কে?", Intent::Entity},
      {"PostgreSQL por quê?", Intent::Why},
      {"PostgreSQL por que\u0302?", Intent::Why},
      {"O que e\u0301 PostgreSQL?", Intent::Entity},
      {"Quem é Maria?", Intent::Entity},
      {"Kenapa PostgreSQL?", Intent::Why},
      {"Siapa itu Alice?", Intent::Entity},
      {"ПОЧЕМУ PostgreSQL?", Intent::Why},
      {"Зачем PostgreSQL?", Intent::Why},
      {"Кто такая Алиса?", Intent::Entity},
      {"Wieso PostgreSQL?", Intent::Why},
      {"Weshalb PostgreSQL?", Intent::Why},
      {"Wer ist Alice?", Intent::Entity},
  });
}

TEST_CASE("intent: general queries and word boundaries") {
  check_all({
      {"", Intent::General},
      {"PostgreSQL index tuning", Intent::General},
      {"PostgreSQL 索引调优", Intent::General},
      {"PostgreSQL इंडेक्स सुधार", Intent::General},
      {"Índices de PostgreSQL", Intent::General},
      {"فهارس PostgreSQL", Intent::General},
      {"Index PostgreSQL", Intent::General},
      {"PostgreSQL সূচক", Intent::General},
      {"Índices do PostgreSQL", Intent::General},
      {"Indeks PostgreSQL", Intent::General},
      {"Индексы PostgreSQL", Intent::General},
      {"PostgreSQL Indizes", Intent::General},
      {"क्या PostgreSQL तेज़ है?", Intent::General},
      {"PostgreSQL কি ভালো?", Intent::General},
      {"PostgreSQL কীভাবে কাজ করে?", Intent::General},
      {"PostgreSQL কেমন?", Intent::General},
      {"PostgreSQL いつ?", Intent::General},
      {"PostgreSQL kyun?", Intent::General},
      {"لم PostgreSQL", Intent::General},
      {"екогда", Intent::General},
      {"когдаx", Intent::General},
      {"xकब", Intent::General},
      {"कब्ज", Intent::General},
      {"क्योंकि", Intent::General},
      {"কেননা", Intent::General},
      {"xকেন", Intent::General},
      {"لماذات", Intent::General},
      {"متىx", Intent::General},
      {"kapanpun", Intent::General},
      {"bagaimana", Intent::General},
      {"was istanbul", Intent::General},
      {"ékapan", Intent::General},
      {"pourquoix", Intent::General},
      {"когдаé", Intent::General},
      {"_kapan", Intent::General},
      {"kapan_", Intent::General},
      {"kapan2", Intent::General},
      {"2kapan", Intent::General},
      {"kapan\u0301", Intent::General},
      {"\u0301kapan", Intent::General},
      {"कब\u200d", Intent::General},
      {"\u200cকেন", Intent::General},
      {"why中文", Intent::General},
      {"éwhy", Intent::General},
      {"whyé", Intent::General},
      {"timeé", Intent::General},
      {"describé", Intent::General},
      {"The \"pourquoi\" option", Intent::General},
      {"The `wann` flag", Intent::General},
      {"The “когда” command", Intent::General},
      {"The «क्यों» token", Intent::General},
      {"The 'kapan' flag", Intent::General},
  });
}

TEST_CASE("intent: mixed and ambiguous languages") {
  check_all({
      {"Why PostgreSQL, pourquoi ce choix?", Intent::Why},
      {"PostgreSQL कब चुना, when?", Intent::When},
      {"Was ist PostgreSQL, 是什么?", Intent::Entity},
      {"Pourquoi PostgreSQL — why, 为什么?", Intent::Why},
      {"¿Por qué no elegimos PostgreSQL?", Intent::Why},
      {"Why PostgreSQL, cuándo migramos?", Intent::General},
      {"Pourquoi PostgreSQL, WHEN migrated?", Intent::General},
      {"¿Por qué y cuándo elegimos PostgreSQL?", Intent::General},
      {"No por qué, sino cuándo elegimos PostgreSQL", Intent::General},
      {"क्यों और कब PostgreSQL?", Intent::General},
      {"Почему PostgreSQL, was ist PostgreSQL?", Intent::General},
      {"Pourquoi PostgreSQL, what is its purpose?", Intent::General},
      {"when when when pourquoi PostgreSQL?", Intent::General},
      {"Was ist the history of PostgreSQL?", Intent::General},
      {"What is the reason for PostgreSQL?", Intent::Entity},
      {"why why when PostgreSQL", Intent::Why},
      {"为什么为什么什么时候 PostgreSQL", Intent::Why},
      {"why when PostgreSQL", Intent::General},
      {"timeline of PostgreSQL", Intent::When},
      {"Please retell me about PostgreSQL", Intent::Entity},
      {"Retell me about why we chose PostgreSQL", Intent::Entity},
      {"étell me about PostgreSQL", Intent::Entity},
      {"why why tell me about PostgreSQL", Intent::Why},
  });
}
