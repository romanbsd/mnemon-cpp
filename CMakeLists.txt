cmake_minimum_required(VERSION 3.24)
project(mnemon VERSION 0.1.3 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)
find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)

include(FetchContent)

# --- Embedded setup assets (vendored under setup_assets/) ---
set(ASSET_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/setup_assets")
set(EMBED_GEN_HPP "${CMAKE_CURRENT_BINARY_DIR}/embedded_assets.hpp")
set(EMBED_GEN_CPP "${CMAKE_CURRENT_BINARY_DIR}/embedded_assets.cpp")
set(ASSET_DEPS
  "${ASSET_ROOT}/claude/user_prompt.sh"
  "${ASSET_ROOT}/claude/stop.sh"
  "${ASSET_ROOT}/claude/prime.sh"
  "${ASSET_ROOT}/claude/compact.sh"
  "${ASSET_ROOT}/claude/SKILL.md"
  "${ASSET_ROOT}/claude/guide.md"
  "${ASSET_ROOT}/openclaw/SKILL.md"
  "${ASSET_ROOT}/openclaw/hooks/mnemon-prime/HOOK.md"
  "${ASSET_ROOT}/openclaw/hooks/mnemon-prime/handler.js"
  "${ASSET_ROOT}/openclaw/plugin/package.json"
  "${ASSET_ROOT}/openclaw/plugin/openclaw.plugin.json"
  "${ASSET_ROOT}/openclaw/plugin/index.js"
  "${ASSET_ROOT}/nanoclaw/SKILL.md"
  "${ASSET_ROOT}/nanoclaw/container-skill.md"
  "${ASSET_ROOT}/nanobot/SKILL.md"
  "${ASSET_ROOT}/pi/SKILL.md"
  "${ASSET_ROOT}/pi/mnemon.ts"
  "${ASSET_ROOT}/pi/guide.md"
  "${ASSET_ROOT}/hermes/SKILL.md"
  "${ASSET_ROOT}/hermes/prime.sh"
  "${ASSET_ROOT}/hermes/remind.sh"
  "${ASSET_ROOT}/hermes/nudge.sh"
  "${ASSET_ROOT}/hermes/compact.sh"
  "${ASSET_ROOT}/alma/SKILL.md"
  "${ASSET_ROOT}/alma/prime.sh"
  "${ASSET_ROOT}/alma/mem.sh"
  "${ASSET_ROOT}/codex/SKILL.md"
  "${ASSET_ROOT}/codex/prime.sh"
  "${ASSET_ROOT}/codex/stop.sh"
  "${ASSET_ROOT}/codex/user_prompt.sh"
  "${ASSET_ROOT}/cursor/SKILL.md"
  "${ASSET_ROOT}/cursor/prime.sh"
  "${ASSET_ROOT}/cursor/stop.sh"
  "${ASSET_ROOT}/cursor/compact.sh"
  "${ASSET_ROOT}/zcode/SKILL.md"
  "${ASSET_ROOT}/zcode/prime.sh"
  "${ASSET_ROOT}/zcode/user_prompt.sh"
  "${ASSET_ROOT}/zcode/stop.sh"
  "${ASSET_ROOT}/zcode/prime.ps1"
  "${ASSET_ROOT}/zcode/user_prompt.ps1"
  "${ASSET_ROOT}/zcode/stop.ps1"
  "${ASSET_ROOT}/minimax/SKILL.md"
  "${ASSET_ROOT}/trae/SKILL.md"
  "${ASSET_ROOT}/trae/prime.sh"
  "${ASSET_ROOT}/trae/user_prompt.sh"
  "${ASSET_ROOT}/trae/stop.sh"
  "${ASSET_ROOT}/qoder/SKILL.md"
  "${ASSET_ROOT}/qoderwork/SKILL.md"
  "${ASSET_ROOT}/qoder/prime.sh"
  "${ASSET_ROOT}/qoder/user_prompt.sh"
  "${ASSET_ROOT}/qoder/stop.sh"
  "${ASSET_ROOT}/codebuddy/SKILL.md"
  "${ASSET_ROOT}/codebuddy/prime.sh"
  "${ASSET_ROOT}/codebuddy/user_prompt.sh"
  "${ASSET_ROOT}/codebuddy/stop.sh"
  "${ASSET_ROOT}/workbuddy/SKILL.md"
  "${ASSET_ROOT}/workbuddy/prime.sh"
  "${ASSET_ROOT}/workbuddy/user_prompt.sh"
  "${ASSET_ROOT}/workbuddy/stop.sh"
  "${ASSET_ROOT}/kimi/SKILL.md"
  "${ASSET_ROOT}/kimi/prime.sh"
  "${ASSET_ROOT}/kimi/user_prompt.sh"
  "${ASSET_ROOT}/kimi/stop.sh"
  "${ASSET_ROOT}/opencode/SKILL.md"
  "${ASSET_ROOT}/opencode/mnemon.js"
)
add_custom_command(
  OUTPUT ${EMBED_GEN_HPP} ${EMBED_GEN_CPP}
  COMMAND ${Python3_EXECUTABLE}
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_embedded_assets.py"
          "${ASSET_ROOT}" "${EMBED_GEN_HPP}" "${EMBED_GEN_CPP}"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_embedded_assets.py" ${ASSET_DEPS}
  VERBATIM
)

# --- Embedded web workspace (built frontend, vendored under web/dist/) ---
file(GLOB_RECURSE WEB_DIST CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/web/dist/*")
set(WEB_GEN_CPP "${CMAKE_CURRENT_BINARY_DIR}/web_assets.cpp")
add_custom_command(
  OUTPUT ${WEB_GEN_CPP}
  COMMAND ${Python3_EXECUTABLE}
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_web_assets.py"
          "${CMAKE_CURRENT_SOURCE_DIR}/web/dist" "${WEB_GEN_CPP}"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_web_assets.py"
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_embedded_assets.py" ${WEB_DIST}
  VERBATIM
)

# --- SQLite amalgamation ---
set(SQLITE_VERSION 3530100)
set(SQLITE_ZIP "${CMAKE_BINARY_DIR}/sqlite-amalgamation-${SQLITE_VERSION}.zip")
set(SQLITE_SRC "${CMAKE_BINARY_DIR}/sqlite-amalgamation-${SQLITE_VERSION}")
if(NOT EXISTS "${SQLITE_SRC}/sqlite3.c")
  file(DOWNLOAD
    "https://sqlite.org/2026/sqlite-amalgamation-${SQLITE_VERSION}.zip"
    "${SQLITE_ZIP}"
    SHOW_PROGRESS
    TLS_VERIFY ON
  )
  file(ARCHIVE_EXTRACT INPUT "${SQLITE_ZIP}" DESTINATION "${CMAKE_BINARY_DIR}")
endif()
add_library(sqlite3 STATIC "${SQLITE_SRC}/sqlite3.c")
target_include_directories(sqlite3 PUBLIC "${SQLITE_SRC}")
if(MSVC)
  target_compile_definitions(sqlite3 PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(sqlite3 PRIVATE -Wno-unused-but-set-variable)
endif()

FetchContent_Declare(CLI11
  GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
  GIT_TAG v2.7.2
)
FetchContent_MakeAvailable(CLI11)

FetchContent_Declare(json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.12.0
)
FetchContent_MakeAvailable(json)

FetchContent_Declare(httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
  GIT_TAG v0.72.0
)
FetchContent_MakeAvailable(httplib)

FetchContent_Declare(Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG v3.16.1
)
FetchContent_MakeAvailable(Catch2)

add_executable(mnemon
  src/main.cpp
  src/paths.cpp
  src/db.cpp
  src/model.cpp
  src/time_util.cpp
  src/model_json.cpp
  src/tokenize.cpp
  src/unicode_class.cpp
  src/keyword.cpp
  src/diff.cpp
  src/intent.cpp
  src/judge.cpp
  src/recall.cpp
  src/triage.cpp
  src/vector_math.cpp
  src/ollama.cpp
  src/uuid.cpp
  src/entity_model.cpp
  src/graph_extract.cpp
  src/graph_temporal.cpp
  src/graph_entity.cpp
  src/graph_causal.cpp
  src/graph_semantic.cpp
  src/graph_engine.cpp
  src/graph_bfs.cpp
  src/setup.cpp
  src/zcode_hooks.cpp
  src/yaml_lite.cpp
  src/viz.cpp
  src/web.cpp
  src/web_store.cpp
  src/commands.cpp
  ${EMBED_GEN_CPP}
  ${WEB_GEN_CPP}
)
target_include_directories(mnemon PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(mnemon PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(mnemon PRIVATE "${httplib_SOURCE_DIR}")
find_package(Git QUIET)
set(MNEMON_VERSION "${PROJECT_VERSION}")
if(Git_FOUND)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE MNEMON_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
endif()

target_compile_definitions(mnemon PRIVATE MNEMON_VERSION_STR="${MNEMON_VERSION}")
target_link_libraries(mnemon PRIVATE CLI11::CLI11 nlohmann_json::nlohmann_json sqlite3 Threads::Threads)
if(APPLE)
  target_link_libraries(mnemon PRIVATE "-framework Accelerate")
endif()

option(BUILD_TESTING "Build unit tests" ON)
if(BUILD_TESTING)
  enable_testing()
  add_executable(cpp_tests
    tests/smoke_test.cpp
    tests/ollama_test.cpp
    tests/time_util_test.cpp
    tests/yaml_lite_test.cpp
    tests/zcode_hooks_test.cpp
    tests/db_test.cpp
    tests/recall_test.cpp
    tests/intent_test.cpp
    tests/triage_test.cpp
    tests/entity_model_test.cpp
    src/entity_model.cpp
    src/recall.cpp
    src/triage.cpp
    src/intent.cpp
    src/zcode_hooks.cpp
    src/diff.cpp
    src/tokenize.cpp
    src/unicode_class.cpp
    src/keyword.cpp
    src/vector_math.cpp
    src/model.cpp
    src/model_json.cpp
    src/db.cpp
    src/ollama.cpp
    src/time_util.cpp
    src/uuid.cpp
    src/yaml_lite.cpp
  )
  target_include_directories(cpp_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_include_directories(cpp_tests PRIVATE "${httplib_SOURCE_DIR}")
  target_link_libraries(cpp_tests PRIVATE Catch2::Catch2WithMain nlohmann_json::nlohmann_json sqlite3 Threads::Threads)
  if(APPLE)
    target_link_libraries(cpp_tests PRIVATE "-framework Accelerate")
  endif()
  add_test(NAME cpp_smoke COMMAND cpp_tests)
endif()
