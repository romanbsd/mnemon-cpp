#!/usr/bin/env bash
#
# Mnemon E2E visual test (C++ project root: parent of this script's directory).
# Usage: bash scripts/e2e_test.sh
# Optional: MNEMON_TEST_BINARY=/path/to/mnemon to skip the CMake build.
#
set -euo pipefail

# ── Prerequisites ───────────────────────────────────────────────────────
require_cmd() {
  local bin="$1"
  local hint="${2:-}"
  if ! command -v "$bin" >/dev/null 2>&1; then
    echo "e2e_test.sh: '$bin' is required but not on PATH." >&2
    [ -n "$hint" ] && echo "  $hint" >&2
    exit 1
  fi
}
require_cmd jq "e.g. brew install jq, apt install jq — https://jqlang.github.io/jq/download/"
require_cmd python3 "runs the mock model provider"
if [ -z "${MNEMON_TEST_BINARY:-}" ]; then
  require_cmd cmake "CMake 3.24+ required to build (e.g. brew install cmake, apt install cmake)"
fi

# ── Colors ────────────────────────────────────────────────────────────
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
BOLD='\033[1m'
DIM='\033[2m'
RESET='\033[0m'

PASS=0
FAIL=0
TOTAL=0

# ── Helpers ───────────────────────────────────────────────────────────
banner() {
  echo ""
  echo -e "${BOLD}${CYAN}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${RESET}"
  echo -e "${BOLD}${CYAN}  $1${RESET}"
  echo -e "${BOLD}${CYAN}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${RESET}"
}

step() {
  echo ""
  echo -e "  ${YELLOW}▸${RESET} ${BOLD}$1${RESET}"
}

show_json() {
  echo "$1" | jq '.' 2>/dev/null | head -"${2:-20}" | sed 's/^/    /'
}

pass() {
  local label="$1"; local detail="$2"
  TOTAL=$((TOTAL + 1)); PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} $label ${DIM}$detail${RESET}"
}

fail() {
  local label="$1"; local detail="$2"
  TOTAL=$((TOTAL + 1)); FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} $label ${DIM}$detail${RESET}"
}

# assert_contains LABEL JSON NEEDLE
assert_contains() {
  if echo "$2" | grep -q "$3"; then
    pass "$1" "(contains: $3)"
  else
    fail "$1" "(expected: $3)"
  fi
}

# assert_not_contains LABEL JSON NEEDLE
assert_not_contains() {
  if echo "$2" | grep -q "$3"; then
    fail "$1" "(should NOT contain: $3)"
  else
    pass "$1" "(absent: $3)"
  fi
}

assert_not_exists() {
  if [ -e "$2" ]; then
    fail "$1" "(still exists: $2)"
  else
    pass "$1" "(removed: $2)"
  fi
}

# assert_jq LABEL JSON JQ_FILTER EXPECTED
# e.g. assert_jq "total is 1" "$OUT" '.total_insights' '1'
assert_jq() {
  local label="$1" json="$2" filter="$3" expected="$4"
  local actual
  actual=$(echo "$json" | jq -r "$filter" 2>/dev/null || echo "__ERROR__")
  if [ "$actual" = "$expected" ]; then
    pass "$label" "($filter == $expected)"
  else
    fail "$label" "($filter: expected=$expected, got=$actual)"
  fi
}

# assert_jq_gte LABEL JSON JQ_FILTER EXPECTED
assert_jq_gte() {
  local label="$1" json="$2" filter="$3" expected="$4"
  local actual
  actual=$(echo "$json" | jq -r "$filter" 2>/dev/null || echo "0")
  if [ "$actual" -ge "$expected" ] 2>/dev/null; then
    pass "$label" "($filter=$actual >= $expected)"
  else
    fail "$label" "($filter: expected >= $expected, got=$actual)"
  fi
}

# assert_jq_lte LABEL JSON JQ_FILTER EXPECTED
assert_jq_lte() {
  local label="$1" json="$2" filter="$3" expected="$4"
  local actual
  actual=$(echo "$json" | jq -r "$filter" 2>/dev/null || echo "0")
  if [ "$actual" -le "$expected" ] 2>/dev/null; then
    pass "$label" "($filter=$actual <= $expected)"
  else
    fail "$label" "($filter: expected <= $expected, got=$actual)"
  fi
}

extract_id() {
  echo "$1" | jq -r '.id'
}

# start_mock DIR: run a loopback model provider for the current section and set
# MOCK to its base URL. Requests are logged to DIR/requests.
start_mock() {
  mkdir -p "$1"
  rm -f "$1/port"
  : > "$1/requests"
  python3 "$PROJECT_DIR/scripts/mock_provider.py" "$1/port" "$1/requests" &
  MOCK_PID=$!
  trap 'kill "$MOCK_PID" 2>/dev/null || true' EXIT
  for _ in $(seq 100); do [ -s "$1/port" ] && break; sleep 0.1; done
  MOCK="http://127.0.0.1:$(cat "$1/port")"
}
stop_mock() {
  kill "$MOCK_PID" 2>/dev/null || true
  wait "$MOCK_PID" 2>/dev/null || true
  trap - EXIT
}

# ── Setup ─────────────────────────────────────────────────────────────
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
TESTDATA="$PROJECT_DIR/.testdata"
TESTDIR="$TESTDATA/m1"
DEFAULT_MNEMON="$PROJECT_DIR/build/mnemon"
M="${MNEMON_TEST_BINARY:-$DEFAULT_MNEMON}"

banner "Building mnemon"
cd "$PROJECT_DIR"
if [ -n "${MNEMON_TEST_BINARY:-}" ]; then
  echo -e "  ${GREEN}✔${RESET} Using test binary: $M"
else
  cmake -S "$PROJECT_DIR" -B "$PROJECT_DIR/build" -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}"
  cmake --build "$PROJECT_DIR/build" -j
  M="$DEFAULT_MNEMON"
  echo -e "  ${GREEN}✔${RESET} Binary built: $M"
fi

# Clean previous test data
rm -rf "$TESTDATA"
mkdir -p "$TESTDIR"

# Setup and eject write to user-global directories (~/.hermes, ~/.config/alma,
# ~/.mnemon/prompt). Never let the suite reach the developer's own.
export HOME="$TESTDATA/home"
mkdir -p "$HOME"
unset MNEMON_DATA_DIR MNEMON_STORE CLAUDE_CONFIG_DIR KIMI_CODE_HOME PI_CODING_AGENT_DIR ALMA_CONFIG_DIR
echo -e "  ${DIM}  Test data: $TESTDATA/${RESET}"

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 0: Store Management & Data Isolation"
# ══════════════════════════════════════════════════════════════════════

STORE_DIR="$TESTDATA/store_test"
mkdir -p "$STORE_DIR"

step "store list — empty on fresh dir"
OUT=$($M --data-dir "$STORE_DIR" store list)
assert_contains "no stores message" "$OUT" "no stores yet"

step "store create — create stores"
OUT=$($M --data-dir "$STORE_DIR" store create default)
assert_contains "created default" "$OUT" 'Created store "default"'
OUT=$($M --data-dir "$STORE_DIR" store create work)
assert_contains "created work" "$OUT" 'Created store "work"'

step "store create — reject duplicate"
OUT=$($M --data-dir "$STORE_DIR" store create work 2>&1 || true)
assert_contains "rejects duplicate" "$OUT" "already exists"

step "store create — reject invalid name"
OUT=$($M --data-dir "$STORE_DIR" store create ".bad" 2>&1 || true)
assert_contains "rejects invalid" "$OUT" "invalid store name"

step "store list — shows created stores"
OUT=$($M --data-dir "$STORE_DIR" store list)
assert_contains "lists default" "$OUT" "default"
assert_contains "lists work" "$OUT" "work"

step "store set — switch active store"
$M --data-dir "$STORE_DIR" store set work
OUT=$($M --data-dir "$STORE_DIR" store list)
assert_contains "work is active" "$OUT" "* work"

step "store set — reject nonexistent"
OUT=$($M --data-dir "$STORE_DIR" store set nonexistent 2>&1 || true)
assert_contains "rejects missing" "$OUT" "does not exist"

step "store set — reject invalid name"
OUT=$($M --data-dir "$STORE_DIR" store set "../outside" 2>&1 || true)
assert_contains "store set rejects invalid" "$OUT" "invalid store name"

step "store remove — reject invalid name"
OUT=$($M --data-dir "$STORE_DIR" store remove "../outside" 2>&1 || true)
assert_contains "store remove rejects invalid" "$OUT" "invalid store name"

step "MNEMON_STORE invalid — openDB rejects"
OUT=$(MNEMON_STORE="../outside" $M --data-dir "$STORE_DIR" status 2>&1 || true)
assert_contains "env invalid store rejected" "$OUT" "invalid store name"

step "store list — filters invalid directory names"
mkdir -p "$STORE_DIR/data/.hidden"
OUT=$($M --data-dir "$STORE_DIR" store list)
assert_not_contains "list filters .hidden" "$OUT" ".hidden"

step "store remove — cannot remove active store"
OUT=$($M --data-dir "$STORE_DIR" store remove work 2>&1 || true)
assert_contains "rejects active removal" "$OUT" "cannot remove the active store"

step "store remove — remove inactive store"
$M --data-dir "$STORE_DIR" store create temp
OUT=$($M --data-dir "$STORE_DIR" store remove temp)
assert_contains "removed temp" "$OUT" 'Removed store "temp"'

step "data isolation — memories in different stores are isolated"
MNEMON_STORE=default $M --data-dir "$STORE_DIR" remember --no-diff "I am in default store" --cat fact --imp 3 > /dev/null
MNEMON_STORE=work $M --data-dir "$STORE_DIR" remember --no-diff "I am in work store" --cat fact --imp 3 > /dev/null

OUT=$(MNEMON_STORE=default $M --data-dir "$STORE_DIR" search "default store")
assert_contains "default finds own data" "$OUT" "I am in default store"
assert_not_contains "default not finds work data" "$OUT" "I am in work store"

OUT=$(MNEMON_STORE=work $M --data-dir "$STORE_DIR" search "work store")
assert_contains "work finds own data" "$OUT" "I am in work store"
assert_not_contains "work not finds default data" "$OUT" "I am in default store"

step "MNEMON_STORE env — overrides active file"
# Active is "work", but env says "default"
OUT=$(MNEMON_STORE=default $M --data-dir "$STORE_DIR" status)
assert_contains "env override db path" "$OUT" "data/default/mnemon.db"

step "migration — moves legacy DB + WAL/SHM sidecars to data/default/"
MIGRATE_DIR="$TESTDATA/migrate_test"
rm -rf "$MIGRATE_DIR" && mkdir -p "$MIGRATE_DIR"
# Create a valid legacy-layout SQLite DB and fake sidecar files
sqlite3 "$MIGRATE_DIR/mnemon.db" "CREATE TABLE IF NOT EXISTS insights (id TEXT PRIMARY KEY);"
printf 'fake-wal' > "$MIGRATE_DIR/mnemon.db-wal"
printf 'fake-shm' > "$MIGRATE_DIR/mnemon.db-shm"
# Trigger migration (any command that calls open_db); SQLite may clean up WAL on close
$M --data-dir "$MIGRATE_DIR" status > /dev/null 2>&1 || true
assert_contains "db migrated" "$(ls "$MIGRATE_DIR/data/default/" 2>/dev/null)" "mnemon.db"
# WAL/SHM should no longer be at the root after migration (moved or cleaned up by SQLite)
if [ -f "$MIGRATE_DIR/mnemon.db-wal" ]; then fail "legacy wal gone" "(should not remain at root)"; else pass "legacy wal gone" "(absent from root)"; fi
if [ -f "$MIGRATE_DIR/mnemon.db-shm" ]; then fail "legacy shm gone" "(should not remain at root)"; else pass "legacy shm gone" "(absent from root)"; fi

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 1: Basic CRUD"
# ══════════════════════════════════════════════════════════════════════

step "remember — store insight with tags"
OUT=$($M --data-dir "$TESTDIR" remember --no-diff "User prefers Qdrant for vector DB" --cat preference --imp 4 --tags " tool , db ")
show_json "$OUT" 20
ID1=$(extract_id "$OUT")
assert_jq "category is preference" "$OUT" '.category' 'preference'
assert_jq "importance is 4"        "$OUT" '.importance' '4'
assert_contains "tags include tool" "$OUT" '"tool"'
assert_contains "tags include db" "$OUT" '"db"'
assert_contains "entities has Qdrant" "$OUT" '"Qdrant"'

step "recall — keyword search (compact default)"
OUT=$($M --data-dir "$TESTDIR" recall "Qdrant")
show_json "$OUT" 10
assert_contains "found Qdrant insight" "$OUT" "User prefers Qdrant"
assert_contains "compact has confidence" "$OUT" '"confidence"'
assert_not_contains "compact omits signals" "$OUT" '"signals"'
assert_not_contains "compact omits anchor_count" "$OUT" '"anchor_count"'

step "recall — no match returns sparse hint (compact)"
OUT=$($M --data-dir "$TESTDIR" recall "nonexistent_xyz")
assert_contains "sparse hint" "$OUT" "sparse_results"

step "recall --verbose — full payload"
OUT=$($M --data-dir "$TESTDIR" recall "Qdrant" --verbose)
assert_contains "verbose has meta" "$OUT" '"meta"'
assert_contains "verbose has signals" "$OUT" '"signals"'
assert_contains "verbose has anchor_count" "$OUT" '"anchor_count"'

step "status — statistics"
OUT=$($M --data-dir "$TESTDIR" status)
show_json "$OUT"
assert_jq "total is 1"          "$OUT" '.total_insights' '1'
assert_jq "preference count"    "$OUT" '.by_category.preference' '1'
assert_jq "no deleted insights" "$OUT" '.deleted_insights' '0'

step "forget — soft delete"
OUT=$($M --data-dir "$TESTDIR" forget "$ID1")
show_json "$OUT"
assert_jq "status is deleted" "$OUT" '.status' 'deleted'

OUT=$($M --data-dir "$TESTDIR" status)
assert_jq "total now 0"    "$OUT" '.total_insights'   '0'
assert_jq "deleted now 1"  "$OUT" '.deleted_insights'  '1'

step "remember diff — distinct subjects retain independent facts without embeddings"
DIFF_DIR="$TESTDATA/distinct-facts"
diff_cli() {
  MNEMON_EMBED_ENDPOINT="http://127.0.0.1:1" MNEMON_MAX_INSIGHTS=1000 \
    "$M" --data-dir "$DIFF_DIR" --store default "$@"
}
FACT_ALPHA="Project Alpha uses PostgreSQL database for persistent application storage"
FACT_BETA="Project Beta uses PostgreSQL database for persistent application storage"
ALPHA_OUT=$(diff_cli remember "$FACT_ALPHA" --cat fact --imp 5)
BETA_OUT=$(diff_cli remember "$FACT_BETA" --cat fact --imp 5)
ALPHA_ID=$(extract_id "$ALPHA_OUT")
BETA_ID=$(extract_id "$BETA_OUT")
assert_jq "first fact is added" "$ALPHA_OUT" '.action' 'added'
assert_jq "distinct subject is added" "$BETA_OUT" '.action' 'added'
assert_jq "UPDATE remains advisory" "$BETA_OUT" '.diff_suggestion' 'UPDATE'
assert_jq "distinct fact has no replaced id" "$BETA_OUT" 'has("replaced_id")' 'false'
assert_jq "embedding endpoint is unavailable" "$BETA_OUT" '.embedded' 'false'
assert_jq "Alpha remains addressable" "$(diff_cli show "$ALPHA_ID")" '.content' "$FACT_ALPHA"
assert_jq "Beta remains addressable" "$(diff_cli show "$BETA_ID")" '.content' "$FACT_BETA"
OUT=$(diff_cli recall "Project Alpha storage")
assert_contains "recall retains Alpha" "$OUT" "$FACT_ALPHA"
assert_contains "recall retains Beta" "$OUT" "$FACT_BETA"
OUT=$(diff_cli status)
assert_jq "both facts are active" "$OUT" '.total_insights' '2'
assert_jq "no fact was soft-deleted" "$OUT" '.deleted_insights' '0'

step "remember diff — exact repeats skip, changed values need deliberate forgetting"
OUT=$(diff_cli remember "$FACT_BETA" --cat fact --imp 5)
assert_jq "exact repeat skips" "$OUT" '.action' 'skipped'
assert_jq "repeat identifies existing Beta" "$OUT" '.replaced_id' "$BETA_ID"
OUT=$(diff_cli remember "Project Alpha uses SQLite database for persistent application storage" --cat fact --imp 5)
CORRECTED_ID=$(extract_id "$OUT")
assert_jq "changed value is added" "$OUT" '.action' 'added'
assert_jq "all three facts are active" "$(diff_cli status)" '.total_insights' '3'
assert_jq "explicit forget deletes selected Alpha" "$(diff_cli forget "$ALPHA_ID")" '.status' 'deleted'
assert_jq "corrected fact remains addressable" "$(diff_cli show "$CORRECTED_ID")" '.id' "$CORRECTED_ID"
assert_jq "unrelated Beta remains addressable" "$(diff_cli show "$BETA_ID")" '.id' "$BETA_ID"

step "remember diff — near duplicate subjects are both stored"
DIFF_DIR="$TESTDATA/distinct-long-facts"
FACT_DETAILS=" with indexed customer records, transaction history, audit events, replication, backups, failover, monitoring, access controls, migrations, connection pooling, and disaster recovery"
diff_cli remember "$FACT_ALPHA$FACT_DETAILS" --cat fact --imp 5 > /dev/null
OUT=$(diff_cli remember "$FACT_BETA$FACT_DETAILS" --cat fact --imp 5)
assert_jq "near duplicate is added" "$OUT" '.action' 'added'
assert_jq "heuristic duplicate remains advisory" "$OUT" '.diff_suggestion' 'DUPLICATE'
assert_jq "both long facts are active" "$(diff_cli status)" '.total_insights' '2'

step "import diff — retain distinct subjects and reuse exact duplicate ids"
DIFF_DIR="$TESTDATA/distinct-import-facts"
jq -n --arg alpha "$FACT_ALPHA" --arg beta "$FACT_BETA" '{schema_version: "1", insights: [
  {content: $alpha, category: "fact", importance: 5},
  {content: $beta, category: "fact", importance: 5},
  {content: $alpha, category: "fact", importance: 5}
]}' > "$TESTDATA/distinct-import.json"
OUT=$(diff_cli import "$TESTDATA/distinct-import.json")
assert_jq "import adds both subjects" "$OUT" '.imported' '2'
assert_jq "import never auto-replaces" "$OUT" '.updated' '0'
assert_jq "import skips one exact repeat" "$OUT" '.skipped' '1'
assert_jq "import preserves exact duplicate index mapping" "$OUT" '.results[0].id == .results[2].id' 'true'
assert_jq "both imported facts remain active" "$(diff_cli status)" '.total_insights' '2'

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 2: Graph Edge Auto-Generation"
# ══════════════════════════════════════════════════════════════════════

# Fresh DB for cleaner edge tests
TESTDIR2="$TESTDATA/m2"
mkdir -p "$TESTDIR2"

step "remember 3 insights — check temporal + causal edges"
OUT1=$($M --data-dir "$TESTDIR2" remember --no-diff "User prefers Qdrant for vector DB" --cat preference --imp 4)
ID_A=$(extract_id "$OUT1")
assert_jq "first: no temporal" "$OUT1" '.edges_created.temporal' '0'

sleep 1  # ensure distinct timestamps

OUT2=$($M --data-dir "$TESTDIR2" remember --no-diff "Chose Qdrant because of Rust performance" --cat decision --imp 5)
ID_B=$(extract_id "$OUT2")
assert_jq "second: 2 temporal" "$OUT2" '.edges_created.temporal' '2'
assert_jq "second: 1 causal"   "$OUT2" '.edges_created.causal'   '1'

sleep 1

OUT3=$($M --data-dir "$TESTDIR2" remember --no-diff "Qdrant benchmark shows 10ms p99 latency" --cat fact --imp 3)
ID_C=$(extract_id "$OUT3")
assert_jq_gte "third: >= 2 temporal (backbone + proximity)" "$OUT3" '.edges_created.temporal' '2'

step "status — verify edge count"
OUT=$($M --data-dir "$TESTDIR2" status)
assert_jq_gte "edges >= 5" "$OUT" '.edge_count' '5'

step "related — temporal traversal from B"
OUT=$($M --data-dir "$TESTDIR2" related "$ID_B" --edge temporal)
show_json "$OUT" 20
assert_contains "finds A via temporal" "$OUT" "$ID_A"
assert_contains "finds C via temporal" "$OUT" "$ID_C"

step "related — causal traversal from B"
OUT=$($M --data-dir "$TESTDIR2" related "$ID_B" --edge causal)
show_json "$OUT" 10
assert_contains "finds A via causal" "$OUT" "$ID_A"

step "Entity extraction — CamelCase"
OUT=$($M --data-dir "$TESTDIR2" remember --no-diff "We use HttpServer and DataStore in the project" --cat fact)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "HttpServer extracted" "$OUT" '"HttpServer"'
assert_contains "DataStore extracted"  "$OUT" '"DataStore"'
ID_D=$(extract_id "$OUT")

sleep 1

step "Entity edge — shared entity creates link"
OUT=$($M --data-dir "$TESTDIR2" remember --no-diff "HttpServer handles all API requests" --cat fact)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')  edges: $(echo "$OUT" | jq -c '.edges_created')${RESET}"
assert_jq_gte "entity edges created (bidirectional)" "$OUT" '.edges_created.entity' '2'
ID_E=$(extract_id "$OUT")

step "Entity edge — bidirectional traversal"
OUT=$($M --data-dir "$TESTDIR2" related "$ID_E" --edge entity)
assert_contains "E → D via entity" "$OUT" "$ID_D"
OUT=$($M --data-dir "$TESTDIR2" related "$ID_D" --edge entity)
assert_contains "D → E via entity (reverse)" "$OUT" "$ID_E"

step "Entity extraction — file paths"
OUT=$($M --data-dir "$TESTDIR2" remember --no-diff "Config lives at ./cmd/root.go and internal/store/db.go" --cat fact)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "file path extracted" "$OUT" './cmd/root.go'

step "Entity extraction — numbers, abbreviations and emphasis are not entities"
OUT=$($M --data-dir "$TESTDIR2" remember --no-diff "Scores 0.52 and 127.0.0.1, e.g. the J.Y. case on p.4, live in cmd/main.go, llama.cpp and example.org" --cat fact)
assert_jq "only real paths and names" "$OUT" '.entities | sort | join(" ")' 'cmd/main.go example.org llama.cpp'
OUT=$($M --data-dir "$TESTDIR2" remember --no-diff "NEVER skip the API check; ONLY use HTTP. Status: OK, FIXED" --cat fact)
assert_jq "only real acronyms" "$OUT" '.entities | sort | join(" ")' 'API HTTP'

step "Entity extraction — Chinese book titles"
OUT=$($M --data-dir "$TESTDIR2" remember --no-diff "推荐阅读《深入理解计算机系统》这本书" --cat fact)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "Chinese title extracted" "$OUT" '深入理解计算机系统'

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 3: Search + Diff"
# ══════════════════════════════════════════════════════════════════════

step "search — token-scored search"
OUT=$($M --data-dir "$TESTDIR2" search "Rust performance")
show_json "$OUT" 15
assert_contains "finds decision insight" "$OUT" "Chose Qdrant"
assert_contains "has score field"        "$OUT" '"score"'

step "search — no match returns []"
OUT=$($M --data-dir "$TESTDIR2" search "zzz_no_match_zzz")
assert_jq "empty array" "$OUT" 'length' '0'


# ══════════════════════════════════════════════════════════════════════
banner "Diff safety: CONFLICT and cosine-only UPDATE never destroy memories (e71f4241)"
# ══════════════════════════════════════════════════════════════════════
# Suggestions are advisory (cfc20ced): CONFLICT and UPDATE keep both memories and
# the caller decides. Token similarity is the only signal here (no embeddings).

step "CONFLICT keeps both memories (added, no soft-delete)"
DIFFDIR="$TESTDATA/diff_conflict"
mkdir -p "$DIFFDIR"
$M --data-dir "$DIFFDIR" remember --no-diff "the auth login service no longer uses Redis backend cache" --cat fact > /dev/null
OUT=$($M --data-dir "$DIFFDIR" remember "the auth login service no longer uses Memcached backend cache" --cat fact)
show_json "$OUT" 12
assert_jq "conflict suggestion surfaced" "$OUT" '.diff_suggestion' 'CONFLICT'
assert_jq "conflict does not replace"    "$OUT" '.action' 'added'
assert_jq "both memories kept"           "$($M --data-dir "$DIFFDIR" status)" '.total_insights' '2'

step "UPDATE with token overlap >=0.6 is added, not replaced"
DIFFDIR2="$TESTDATA/diff_update_token"
mkdir -p "$DIFFDIR2"
$M --data-dir "$DIFFDIR2" remember --no-diff "Go service uses PostgreSQL database storage" --cat fact > /dev/null
OUT=$($M --data-dir "$DIFFDIR2" remember "Go service uses SQLite database storage" --cat fact)
show_json "$OUT" 12
assert_jq "update suggestion surfaced" "$OUT" '.diff_suggestion' 'UPDATE'
assert_jq "high token overlap does not replace" "$OUT" '.action' 'added'
assert_jq "both memories kept"         "$($M --data-dir "$DIFFDIR2" status)" '.total_insights' '2'

step "UPDATE with token overlap <0.6 is added, not replaced"
DIFFDIR3="$TESTDATA/diff_update_lowtoken"
mkdir -p "$DIFFDIR3"
$M --data-dir "$DIFFDIR3" remember --no-diff "alpha bravo charlie delta echo foxtrot golf" --cat fact > /dev/null
OUT=$($M --data-dir "$DIFFDIR3" remember "alpha bravo charlie delta echo hotel india" --cat fact)
show_json "$OUT" 12
assert_jq "update suggestion surfaced"   "$OUT" '.diff_suggestion' 'UPDATE'
assert_jq "weak token overlap does not replace" "$OUT" '.action' 'added'
assert_jq "both memories kept"           "$($M --data-dir "$DIFFDIR3" status)" '.total_insights' '2'


# ══════════════════════════════════════════════════════════════════════
banner "Milestone 4: Intent-Aware Smart Recall"
# ══════════════════════════════════════════════════════════════════════

# Fresh DB for multi-level traversal test
TESTDIR3="$TESTDATA/m4"
mkdir -p "$TESTDIR3"

step "multi-level traversal — build A→B→C causal chain"
# A: anchor (keyword-matched), B: 1-hop, C: 2-hop (only reachable with depth>=2)
OUT_X=$($M --data-dir "$TESTDIR3" remember --no-diff "Alpha service handles request routing" --cat fact --imp 3)
ID_X=$(extract_id "$OUT_X")

sleep 1

OUT_Y=$($M --data-dir "$TESTDIR3" remember --no-diff "Request routing uses Alpha service because of low latency" --cat decision --imp 4)
ID_Y=$(extract_id "$OUT_Y")
assert_jq_gte "Y has causal edge to X" "$OUT_Y" '.edges_created.causal' '1'

sleep 1

OUT_Z=$($M --data-dir "$TESTDIR3" remember --no-diff "Low latency achieved because of edge caching" --cat fact --imp 3)
ID_Z=$(extract_id "$OUT_Z")
assert_jq_gte "Z has causal edge to Y" "$OUT_Z" '.edges_created.causal' '1'

step "multi-level traversal — smart recall finds depth-2 node"
OUT=$($M --data-dir "$TESTDIR3" recall "why Alpha service routing" --smart --verbose)
echo -e "    ${DIM}intent: $(echo "$OUT" | jq -r '.results[0].intent // "N/A"')  results: $(echo "$OUT" | jq '.results | length')${RESET}"
echo "$OUT" | jq -r '.results[] | "    \(.via)\t\(.score | tostring | .[:6])\t\(.insight.content[:50])"' 2>/dev/null
assert_contains "finds anchor X (Alpha)" "$OUT" "$ID_X"
assert_contains "finds depth-1 Y (routing)" "$OUT" "$ID_Y"
assert_contains "finds depth-2 Z (caching)" "$OUT" "$ID_Z"

step "smart recall — WHY intent"
OUT=$($M --data-dir "$TESTDIR2" recall "why did we choose Qdrant" --smart --verbose)
echo -e "    ${DIM}intent: $(echo "$OUT" | jq -r '.results[0].intent // "N/A"')  results: $(echo "$OUT" | jq '.results | length')${RESET}"
assert_contains "intent is WHY" "$OUT" '"WHY"'
assert_contains "finds Qdrant insight" "$OUT" "Qdrant"

step "smart recall — WHEN intent"
OUT=$($M --data-dir "$TESTDIR2" recall "when did we choose vector db" --smart --verbose)
echo -e "    ${DIM}intent: $(echo "$OUT" | jq -r '.results[0].intent // "N/A"')  results: $(echo "$OUT" | jq '.results | length')${RESET}"
assert_contains "intent is WHEN" "$OUT" '"WHEN"'

step "smart recall — graph augments results"
OUT=$($M --data-dir "$TESTDIR2" recall "why Qdrant performance" --smart --verbose)
COUNT=$(echo "$OUT" | jq '.results | length')
TOTAL=$((TOTAL + 1))
if [ "$COUNT" -ge 2 ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Returns multiple results ${DIM}(count=$COUNT)${RESET}"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected >= 2 results, got $COUNT"
fi

# ══════════════════════════════════════════════════════════════════════
banner "Recall filters: --cat and --source"
# ══════════════════════════════════════════════════════════════════════

FILTERDIR="$TESTDATA/recall_filter"
frem() { $M --data-dir "$FILTERDIR" remember --no-diff "$@" > /dev/null; }
frem "auth uses session cookies" --cat decision --source agent
frem "auth tokens were rejected" --cat decision --source user
frem "auth service owns login" --cat fact --source agent
for i in $(seq 25); do frem "auth distractor number $i" --cat fact --source user --imp 5; done
# Every smart output must return what --basic returns.
for case in "--cat decision:2" "--source agent:2" "--cat decision --source agent:1" "--cat Decision:0" "--source nobody:0"; do
  for mode in "--basic --brief" "" "--brief" "--verbose"; do
    OUT=$($M --data-dir "$FILTERDIR" recall auth ${case%:*} $mode)
    assert_jq "recall ${case%:*} ${mode:-(compact)}" "$OUT" '.results | length' "${case##*:}"
  done
done

# ══════════════════════════════════════════════════════════════════════
banner "Supersedes edges demote replaced insights in recall"

# ══════════════════════════════════════════════════════════════════════
SUPDIR="$TESTDATA/supersedes"
SUP_OLD=$(extract_id "$($M --data-dir "$SUPDIR" remember --no-diff "Gateway deploy port is 8080" --cat fact --imp 3)")
SUP_NEW=$(extract_id "$($M --data-dir "$SUPDIR" remember --no-diff "Gateway deploy port moved to 9090" --cat fact --imp 3)")
OUT=$($M --data-dir "$SUPDIR" recall "Gateway deploy port 8080" --verbose)
assert_jq "stale insight leads before the link" "$OUT" '.results[0].insight.id' "$SUP_OLD"
assert_jq "superseded key omitted when false" "$OUT" '[.results[] | has("superseded")] | any' 'false'
SUP_BEFORE=$(echo "$OUT" | jq -r --arg id "$SUP_OLD" '.results[] | select(.insight.id==$id) | .score')

OUT=$($M --data-dir "$SUPDIR" link "$SUP_NEW" "$SUP_OLD" --type supersedes --weight 1)
assert_jq "link accepts supersedes" "$OUT" '.edge_type' 'supersedes'
OUT=$($M --data-dir "$SUPDIR" link "$SUP_NEW" "$SUP_OLD" --type bogus 2>&1 || true)
assert_contains "link error lists every valid type" "$OUT" 'invalid edge type "bogus"; valid: causal, entity, semantic, supersedes, temporal'

OUT=$($M --data-dir "$SUPDIR" recall "Gateway deploy port 8080" --verbose)
assert_jq "stale insight flagged" "$OUT" ".results[] | select(.insight.id==\"$SUP_OLD\") | .superseded" 'true'
assert_jq "stale insight score demoted" "$OUT" ".results[] | select(.insight.id==\"$SUP_OLD\") | .score < $SUP_BEFORE * 0.5" 'true'
assert_jq "correction itself is not superseded" "$OUT" ".results[] | select(.insight.id==\"$SUP_NEW\") | has(\"superseded\")" 'false'
OUT=$($M --data-dir "$SUPDIR" recall "Gateway deploy port 8080")
assert_jq "compact recall keeps the flag" "$OUT" ".results[] | select(.id==\"$SUP_OLD\") | .superseded" 'true'
OUT=$($M --data-dir "$SUPDIR" recall "Gateway deploy port 8080" --brief)
assert_jq "brief recall keeps the flag" "$OUT" ".results[] | select(.id==\"$SUP_OLD\") | .superseded" 'true'
assert_jq "brief recall omits it on current results" "$OUT" ".results[] | select(.id==\"$SUP_NEW\") | has(\"superseded\")" 'false'
OUT=$($M --data-dir "$SUPDIR" related "$SUP_NEW" --edge supersedes)
assert_jq "related filters by supersedes" "$OUT" '.[0].via_edge_type' 'supersedes'
OUT=$($M --data-dir "$SUPDIR" related "$SUP_NEW" --edge bogus 2>&1 || true)
assert_contains "related error lists every valid type" "$OUT" 'invalid edge type "bogus"; valid: causal, entity, semantic, supersedes, temporal'
cat > "$SUPDIR/draft.json" << 'DRAFTEOF'
{"schema_version": "1", "insights": [{"content": "zulu yankee fact"}, {"content": "whiskey victor fact"}],
 "edges": [{"source_index": 0, "target_index": 1, "edge_type": "supersedes"}]}
DRAFTEOF
OUT=$($M --data-dir "$SUPDIR" import "$SUPDIR/draft.json")
assert_jq "import accepts a supersedes edge" "$OUT" '.edges_inserted' '1'
sed 's/supersedes/bogus/' "$SUPDIR/draft.json" > "$SUPDIR/draft_bad.json"
OUT=$($M --data-dir "$SUPDIR" import "$SUPDIR/draft_bad.json" 2>&1 || true)
assert_contains "import error lists every valid type" "$OUT" 'invalid edge_type "bogus" (valid: causal, entity, semantic, supersedes, temporal)'
OUT=$($M --data-dir "$SUPDIR" link "$SUP_NEW" "$SUP_NEW" --type supersedes 2>&1 || true)
assert_contains "self supersession is rejected" "$OUT" "create edge ${SUP_NEW}→${SUP_NEW}: supersedes requires distinct insights"
cat > "$SUPDIR/draft_self.json" << 'DRAFTEOF'
{"schema_version": "1", "insights": [{"content": "tango sierra fact"}, {"content": "tango sierra fact"}],
 "edges": [{"source_index": 0, "target_index": 1, "edge_type": "supersedes"}]}
DRAFTEOF
OUT=$($M --data-dir "$SUPDIR" import "$SUPDIR/draft_self.json" 2>"$SUPDIR/self.err")
assert_jq "import skips an edge whose ends deduplicate" "$OUT" '.edges_inserted' '0'
assert_contains "import warns about the skipped edge" "$(cat "$SUPDIR/self.err")" 'warning: insert explicit edge 0→1: supersedes requires distinct insights'

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 5: Semantic Edges (Claude-in-the-loop)"
# ══════════════════════════════════════════════════════════════════════

step "remember — output includes semantic_candidates field"
TESTDIR5="$TESTDATA/m5"
mkdir -p "$TESTDIR5"
OUT=$($M --data-dir "$TESTDIR5" remember --no-diff "Go is great for building CLI tools" --cat fact --imp 3)
assert_contains "has semantic_candidates" "$OUT" '"semantic_candidates"'
assert_jq "semantic field is 0 in edges_created" "$OUT" '.edges_created.semantic' '0'
ID_S1=$(extract_id "$OUT")

sleep 1

step "remember — similar content generates candidates"
OUT=$($M --data-dir "$TESTDIR5" remember --no-diff "Building CLI tools in Go is efficient" --cat fact --imp 3)
assert_contains "has semantic_candidates" "$OUT" '"semantic_candidates"'
ID_S2=$(extract_id "$OUT")
# Should find the first insight as a candidate (high token overlap)
SC_COUNT=$(echo "$OUT" | jq '.semantic_candidates | length')
TOTAL=$((TOTAL + 1))
if [ "$SC_COUNT" -ge 1 ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Found $SC_COUNT semantic candidate(s)"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected >= 1 semantic candidates, got $SC_COUNT"
fi

step "remember — unrelated content has fewer candidates"
OUT=$($M --data-dir "$TESTDIR5" remember --no-diff "Xylophone zebra quantum platypus" --cat fact --imp 2)
SC_COUNT=$(echo "$OUT" | jq '.semantic_candidates | length')
# With embeddings, generic similarity may still produce low-score candidates (cosine > 0.30).
# Verify count is within bounds (≤ maxSemanticCandidates=5).
assert_jq_lte "unrelated: limited candidates" "$OUT" '.semantic_candidates | length' '5'

step "link — create semantic edge"
OUT=$($M --data-dir "$TESTDIR5" link "$ID_S1" "$ID_S2" --type semantic --weight 0.85)
show_json "$OUT" 10
assert_jq "status is linked" "$OUT" '.status' 'linked'
assert_jq "edge type is semantic" "$OUT" '.edge_type' 'semantic'
assert_contains "created_by claude" "$OUT" '"created_by"'

step "link — verify bidirectional edges"
OUT=$($M --data-dir "$TESTDIR5" related "$ID_S1" --edge semantic)
assert_contains "S1 → S2 via semantic" "$OUT" "$ID_S2"
OUT=$($M --data-dir "$TESTDIR5" related "$ID_S2" --edge semantic)
assert_contains "S2 → S1 via semantic (reverse)" "$OUT" "$ID_S1"

step "link — weight validation"
OUT=$($M --data-dir "$TESTDIR5" link "$ID_S1" "$ID_S2" --type semantic --weight 1.5 2>&1 || true)
assert_contains "rejects weight > 1.0" "$OUT" "weight must be"

step "link — nonexistent insight"
OUT=$($M --data-dir "$TESTDIR5" link "$ID_S1" "nonexistent-id-000" --type semantic --weight 0.5 2>&1 || true)
assert_contains "rejects missing insight" "$OUT" "not found"

step "smart recall — semantic edges participate in traversal"
OUT=$($M --data-dir "$TESTDIR5" recall "Go CLI" --smart --verbose)
COUNT=$(echo "$OUT" | jq '.results | length')
TOTAL=$((TOTAL + 1))
if [ "$COUNT" -ge 2 ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Semantic-linked insights found ${DIM}(count=$COUNT)${RESET}"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected >= 2 results via semantic edges, got $COUNT"
fi

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 6: Retention Lifecycle (effective_importance)"
# ══════════════════════════════════════════════════════════════════════

TESTDIR6="$TESTDATA/m6"
mkdir -p "$TESTDIR6"

step "setup — create insights with varying importance"
$M --data-dir "$TESTDIR6" remember --no-diff "Critical architecture decision: use SQLite" --cat decision --imp 5 > /dev/null
sleep 1
$M --data-dir "$TESTDIR6" remember --no-diff "Minor note about formatting" --cat general --imp 1 > /dev/null
ID_LOW=$(extract_id "$($M --data-dir "$TESTDIR6" remember --no-diff "Temporary context note" --cat context --imp 1)")
sleep 1
$M --data-dir "$TESTDIR6" remember --no-diff "Important user preference for dark mode" --cat preference --imp 4 > /dev/null

step "remember — output includes effective_importance and auto_pruned"
OUT=$($M --data-dir "$TESTDIR6" remember --no-diff "Test insight for lifecycle" --cat fact --imp 3)
assert_contains "has effective_importance" "$OUT" '"effective_importance"'
assert_contains "has auto_pruned" "$OUT" '"auto_pruned"'
assert_jq "auto_pruned is 0 (under cap)" "$OUT" '.auto_pruned' '0'

step "gc — suggest mode returns candidates with effective_importance"
OUT=$($M --data-dir "$TESTDIR6" gc --threshold 0.7)
show_json "$OUT" 25
assert_contains "has candidates field" "$OUT" '"candidates"'
assert_contains "has actions field"    "$OUT" '"actions"'
assert_contains "has max_insights"     "$OUT" '"max_insights"'
assert_jq "total_insights is 5" "$OUT" '.total_insights' '5'

step "gc — low-importance non-immune insights appear as candidates"
CAND_COUNT=$(echo "$OUT" | jq '.candidates_found')
TOTAL=$((TOTAL + 1))
if [ "$CAND_COUNT" -ge 1 ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Found $CAND_COUNT GC candidate(s)"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected >= 1 GC candidates, got $CAND_COUNT"
fi

step "gc — candidates have effective_importance and immune fields"
FIRST=$(echo "$OUT" | jq '.candidates[0]')
assert_contains "has effective_importance" "$FIRST" '"effective_importance"'
assert_contains "has days_since"           "$FIRST" '"days_since_access"'
assert_contains "has immune field"         "$FIRST" '"immune"'

step "gc — immune insights (imp>=4) are excluded from candidates"
# Check that no candidate has importance >= 4
HIGH_IMP=$(echo "$OUT" | jq '[.candidates[] | select(.insight.importance >= 4)] | length')
assert_jq "no high-imp candidates" "$OUT" '[.candidates[] | select(.insight.importance >= 4)] | length' '0'

step "gc --keep — boost retention"
OUT=$($M --data-dir "$TESTDIR6" gc --keep "$ID_LOW")
show_json "$OUT" 10
assert_jq "status is retained" "$OUT" '.status' 'retained'
assert_jq "access count boosted" "$OUT" '.new_access' '3'
assert_contains "has effective_importance" "$OUT" '"effective_importance"'
assert_contains "has immune field"         "$OUT" '"immune"'

step "gc — kept insight becomes immune (access_count >= 3)"
OUT_AFTER=$($M --data-dir "$TESTDIR6" gc --threshold 0.7)
KEPT_STILL=$(echo "$OUT_AFTER" | jq --arg id "$ID_LOW" '[.candidates[].insight.id] | index($id)')
TOTAL=$((TOTAL + 1))
if [ "$KEPT_STILL" = "null" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Boosted insight is now immune (not in candidates)"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Boosted insight should be immune but still in candidates"
fi

step "gc --keep — nonexistent insight"
OUT=$($M --data-dir "$TESTDIR6" gc --keep "nonexistent-id-000" 2>&1 || true)
assert_contains "rejects missing insight" "$OUT" "not found"

step "gc --compact — rewrites the database and reports its size"
OUT=$($M --data-dir "$TESTDIR6" gc --compact 2>&1 || true)
assert_jq "compact status" "$OUT" '.status' 'compacted'
assert_jq "compact reports sizes" "$OUT" '.bytes_after > 0 and .bytes_after <= .bytes_before' 'true'
assert_contains "log has gc_compact" "$($M --data-dir "$TESTDIR6" log)" 'gc_compact'
OUT=$($M --data-dir "$TESTDIR6" --readonly gc --compact 2>&1 || true)
assert_contains "compact needs a writable database" "$OUT" 'gc --compact'
assert_contains "compact names the readonly flag" "$OUT" 'readonly'

step "gc — high threshold returns more candidates"
OUT=$($M --data-dir "$TESTDIR6" gc --threshold 2.0)
HIGH_COUNT=$(echo "$OUT" | jq '.candidates_found')
TOTAL=$((TOTAL + 1))
if [ "$HIGH_COUNT" -ge "$CAND_COUNT" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Higher threshold → more candidates ($HIGH_COUNT >= $CAND_COUNT)"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected higher threshold to find more candidates"
fi

# ══════════════════════════════════════════════════════════════════════
banner "Observability: Operation Log"
# ══════════════════════════════════════════════════════════════════════

step "log — shows operations from TESTDIR2"
OUT=$($M --data-dir "$TESTDIR2" log --limit 30)
echo "$OUT" | head -10 | sed 's/^/    /'
assert_contains "log has remember ops" "$OUT" "remember"
assert_contains "log has recall ops"   "$OUT" "recall"

step "log — shows link and gc operations"
OUT=$($M --data-dir "$TESTDIR5" log --limit 30)
assert_contains "log has link ops" "$OUT" "link"

OUT=$($M --data-dir "$TESTDIR6" log --limit 30)
assert_contains "log has gc ops" "$OUT" "gc"

step "previews truncate by character, not byte"
CJKDIR="$TESTDATA/cjk_preview"
repeat() { printf "%0.s$1" $(seq "$2"); }
$M --data-dir "$CJKDIR" remember --no-diff "$(repeat 记 70)" --cat fact > /dev/null
assert_jq "log keeps 57 characters" "$($M --data-dir "$CJKDIR" log | tail -1 | jq -Rc '[scan("记")] | length')" '.' '57'
assert_contains "log marks the cut" "$($M --data-dir "$CJKDIR" log)" "记[.][.][.]"
assert_jq "viz keeps 60 characters" "$($M --data-dir "$CJKDIR" viz --format dot | grep -m1 记 | jq -Rc '[scan("记")] | length')" '.' '60'
OUT=$($M --data-dir "$CJKDIR" remember "x" --tags "$(repeat 记 40)" 2>&1 || true)
assert_contains "tag error counts bytes, echoes characters" "$OUT" "tag too long (120 chars, max 100): $(repeat 记 40)"
OUT=$($M --data-dir "$CJKDIR" remember "x" --entities "$(repeat 记 70)" 2>&1 || true)
assert_contains "entity error echoes 50 characters" "$OUT" "entity too long (210 chars, max 200): $(repeat 记 50)"

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 7: Embedding Support (Ollama)"
# ══════════════════════════════════════════════════════════════════════

step "embed --status — always works (even without Ollama)"
TESTDIR7="$TESTDATA/m7"
mkdir -p "$TESTDIR7"
$M --data-dir "$TESTDIR7" remember --no-diff "Embedding test insight one" --cat fact --imp 3 > /dev/null
$M --data-dir "$TESTDIR7" remember --no-diff "Embedding test insight two" --cat fact --imp 3 > /dev/null
OUT=$($M --data-dir "$TESTDIR7" embed --status)
show_json "$OUT"
assert_jq "total_insights is 2" "$OUT" '.total_insights' '2'
assert_contains "has ollama_available" "$OUT" '"ollama_available"'
assert_contains "has embedding_available" "$OUT" '"embedding_available"'
assert_contains "has coverage field" "$OUT" '"coverage"'

step "embed --status — reports protocol (default ollama)"
assert_jq "default protocol is ollama" "$OUT" '.protocol' 'ollama'
OUT_OA=$(MNEMON_EMBED_PROTOCOL=openai $M --data-dir "$TESTDIR7" embed --status)
assert_jq "MNEMON_EMBED_PROTOCOL=openai reports openai" "$OUT_OA" '.protocol' 'openai'

step "embed — unavailable error is protocol-specific"
ERR_OLL=$(MNEMON_EMBED_ENDPOINT="http://127.0.0.1:1" $M --data-dir "$TESTDIR7" embed --all 2>&1 || true)
assert_contains "ollama unavailable message" "$ERR_OLL" "Ollama embedding provider not available"
ERR_OA=$(MNEMON_EMBED_ENDPOINT="http://127.0.0.1:1/v1" $M --data-dir "$TESTDIR7" embed --all 2>&1 || true)
assert_contains "openai unavailable message" "$ERR_OA" "OpenAI-compatible embedding provider not available"

# Check if Ollama is available for the remaining tests
OLLAMA_OK=$(echo "$OUT" | jq -r '.ollama_available')
if [ "$OLLAMA_OK" = "true" ]; then
  step "remember — auto-embeds when Ollama available"
  OUT=$($M --data-dir "$TESTDIR7" remember --no-diff "This insight should be auto-embedded" --cat fact --imp 3)
  assert_jq "embedded is true" "$OUT" '.embedded' 'true'
  ID_E1=$(extract_id "$OUT")

  step "embed --all — backfill un-embedded insights"
  # Create an insight without auto-embedding by pointing Ollama to a dead endpoint
  MNEMON_EMBED_ENDPOINT="http://127.0.0.1:1" $M --data-dir "$TESTDIR7" remember --no-diff "Un-embedded test insight" --cat fact --imp 2 > /dev/null

  # Backfill all — should find the un-embedded one
  OUT=$($M --data-dir "$TESTDIR7" embed --all)
  show_json "$OUT"
  assert_jq "backfill status" "$OUT" '.status' 'backfill_complete'
  assert_contains "has succeeded count" "$OUT" '"succeeded"'

  step "embed --status — verify coverage after backfill"
  OUT=$($M --data-dir "$TESTDIR7" embed --status)
  assert_jq "all embedded" "$OUT" '.coverage' '100%'

  step "recall --smart — uses hybrid search with embeddings"
  OUT=$($M --data-dir "$TESTDIR7" recall "embedding test" --smart --verbose)
  COUNT=$(echo "$OUT" | jq '.results | length')
  TOTAL=$((TOTAL + 1))
  if [ "$COUNT" -ge 1 ]; then
    PASS=$((PASS + 1))
    echo -e "    ${GREEN}✔${RESET} Smart recall with embeddings works ${DIM}(count=$COUNT)${RESET}"
  else
    FAIL=$((FAIL + 1))
    echo -e "    ${RED}✘${RESET} Expected >= 1 results, got $COUNT"
  fi
else
  echo -e "  ${DIM}  Ollama not available — skipping embedding integration tests${RESET}"
  echo -e "  ${DIM}  Install: brew install ollama && ollama pull nomic-embed-text${RESET}"

  step "remember — embedded=false when Ollama unavailable"
  OUT=$($M --data-dir "$TESTDIR7" remember --no-diff "This insight will not be embedded" --cat fact --imp 3)
  assert_jq "embedded is false" "$OUT" '.embedded' 'false'
fi

# ══════════════════════════════════════════════════════════════════════
banner "Embedding model failures are visible"
# ══════════════════════════════════════════════════════════════════════

PROBEDIR="$TESTDATA/embed_probe"
start_mock "$PROBEDIR"
probe() { NO_PROXY=127.0.0.1 MNEMON_EMBED_PROTOCOL="${PROTO:-ollama}" MNEMON_EMBED_DIMENSIONS='' MNEMON_EMBED_ENDPOINT="$MOCK/$1" $M --data-dir "$PROBEDIR" --embed-model selected-model "${@:2}"; }
probe ok remember --no-diff "SQLite snapshot memory" --cat fact > /dev/null

step "embed --status — probes the configured model"
for case in ok:true missing:false empty:false; do
  OUT=$(probe "${case%:*}" embed --status)
  assert_jq "${case%:*}: embedding_available" "$OUT" '.embedding_available' "${case#*:}"
  assert_jq "${case%:*}: ollama_available is reachability" "$OUT" '.ollama_available' 'true'
  assert_jq "${case%:*}: stored coverage unaffected" "$OUT" '.coverage' '100%'
done
assert_jq "openai missing model" "$(PROTO=openai probe missing embed --status)" '.embedding_available' 'false'
assert_jq "probe sends the selected model and synthetic text" "$(tail -1 "$PROBEDIR/requests")" '.body.model + "|" + .body.input' 'selected-model|availability probe'

step "embed --status — a slow provider without model discovery is available"
assert_jq "fallback probe outlives the discovery timeout" "$(PROTO=openai probe slow embed --status)" '[.embedding_available, .ollama_available] | join(" ")' 'true true'

step "triage — compares stored vectors with labeled examples"
TRIAGE_IDS=()
for text in "useful example" "rejected example" "candidate note"; do
  TRIAGE_IDS+=("$(probe ok remember --no-diff "$text" --cat fact | jq -r .id)")
done
OUT=$(probe ok triage --used "${TRIAGE_IDS[0]}" --skipped "${TRIAGE_IDS[1]}" "${TRIAGE_IDS[2]}" absent --readonly)
assert_jq "triage keeps input order" "$OUT" '.results | map(.id == "absent") | tostring' '[false,true]'
assert_jq "equal vectors abstain with evidence" "$OUT" '.results[0] | [.decision, .reason, .used.similarity, .skipped.similarity] | map(tostring | sub("\\.0$"; "")) | join(" ")' 'abstain ambiguous 1 1'
assert_jq "unknown candidate abstains without evidence" "$OUT" '.results[1] | [.decision, .reason, has("used")] | map(tostring) | join(" ")' 'abstain unavailable false'
OUT=$($M --data-dir "$PROBEDIR/absent" triage --used x --skipped x y 2>&1 || true)
assert_contains "conflicting labels are rejected" "$OUT" "examples and candidates must have nonempty, distinct IDs"
if [ -e "$PROBEDIR/absent" ]; then fail "invalid triage leaves no store" "(created)"; else pass "invalid triage leaves no store" ""; fi

step "recall — warns once when the query cannot be embedded, and still answers"
for mode in "" --brief --verbose; do
  OUT=$(probe missing recall SQLite $mode 2>"$PROBEDIR/err")
  assert_jq "result kept $mode" "$OUT" '.results | length > 0' 'true'
  assert_jq "one warning line $mode" "$(wc -l < "$PROBEDIR/err")" '.' '1'
done
assert_contains "warning names the model and the fix" "$(cat "$PROBEDIR/err")" "warning: query embedding failed for model \"selected-model\"; continuing without vector similarity (check --embed-model or MNEMON_EMBED_MODEL and run 'mnemon embed --status')"
assert_not_contains "provider text stays out" "$OUT$(cat "$PROBEDIR/err")" "private-provider-echo"
probe empty recall SQLite > /dev/null 2>"$PROBEDIR/err"
assert_contains "empty vector warns too" "$(cat "$PROBEDIR/err")" "without vector similarity"
probe ok recall SQLite > /dev/null 2>"$PROBEDIR/err"
assert_jq "healthy recall is quiet" "$(wc -c < "$PROBEDIR/err")" '.' '0'
stop_mock

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 8: Causal Candidates (2-hop BFS Neighborhood)"
# ══════════════════════════════════════════════════════════════════════

TESTDIR8="$TESTDATA/m8"
mkdir -p "$TESTDIR8"

step "causal candidates — output includes causal_candidates field"
OUT=$($M --data-dir "$TESTDIR8" remember --no-diff "Causal test baseline insight about caching" --cat fact --imp 3)
assert_contains "has causal_candidates" "$OUT" '"causal_candidates"'
ID_CC1=$(extract_id "$OUT")

step "causal candidates — BFS finds neighbors via edges"
sleep 1
OUT=$($M --data-dir "$TESTDIR8" remember --no-diff "Chose Redis because of latency requirements in caching" --cat decision --imp 4)
assert_contains "has causal_candidates" "$OUT" '"causal_candidates"'
ID_CC2=$(extract_id "$OUT")
CC_COUNT=$(echo "$OUT" | jq '.causal_candidates | length')
TOTAL=$((TOTAL + 1))
if [ "$CC_COUNT" -ge 1 ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Found $CC_COUNT causal candidate(s) via BFS"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected >= 1 causal candidates, got $CC_COUNT"
fi

step "causal candidates — candidate has hop and via_edge fields"
if [ "$CC_COUNT" -ge 1 ]; then
  FIRST_CC=$(echo "$OUT" | jq '.causal_candidates[0]')
  assert_contains "has hop" "$FIRST_CC" '"hop"'
  assert_contains "has via_edge" "$FIRST_CC" '"via_edge"'
  assert_contains "has causal_signal" "$FIRST_CC" '"causal_signal"'
  assert_contains "has suggested_sub_type" "$FIRST_CC" '"suggested_sub_type"'
fi

step "causal candidates — hop-2 discovery via graph"
sleep 1
OUT=$($M --data-dir "$TESTDIR8" remember --no-diff "Edge caching reduces Redis load significantly" --cat fact --imp 3)
ID_CC3=$(extract_id "$OUT")
CC_COUNT2=$(echo "$OUT" | jq '.causal_candidates | length')
TOTAL=$((TOTAL + 1))
if [ "$CC_COUNT2" -ge 2 ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} Found $CC_COUNT2 candidates (includes hop-2 via BFS)"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected >= 2 causal candidates (hop-1 + hop-2), got $CC_COUNT2"
fi

step "entity extraction — dictionary-based (tech terms)"
TESTDIR_DICT="$TESTDATA/m_dict"
mkdir -p "$TESTDIR_DICT"
OUT=$($M --data-dir "$TESTDIR_DICT" remember --no-diff "We use React and TypeScript with Redis for caching" --cat fact --imp 3)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "React extracted via dictionary" "$OUT" '"React"'
assert_contains "TypeScript extracted via dictionary" "$OUT" '"TypeScript"'
assert_contains "Redis extracted via dictionary" "$OUT" '"Redis"'

step "entity extraction — acronyms (ALLCAPS)"
OUT=$($M --data-dir "$TESTDIR_DICT" remember --no-diff "The API uses gRPC and JWT for authentication over HTTP" --cat fact --imp 3)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "API extracted" "$OUT" '"API"'
assert_contains "JWT extracted" "$OUT" '"JWT"'
assert_contains "HTTP extracted" "$OUT" '"HTTP"'

step "entity extraction — stopwords not extracted"
OUT=$($M --data-dir "$TESTDIR_DICT" remember --no-diff "IF YOU CAN SEE THE WAY TO DO IT" --cat fact --imp 2)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_not_contains "IF not extracted" "$OUT" '"IF"'
assert_not_contains "YOU not extracted" "$OUT" '"YOU"'

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 9: LLM Entity Injection (--entities flag)"
# ══════════════════════════════════════════════════════════════════════

TESTDIR9="$TESTDATA/m9"
mkdir -p "$TESTDIR9"

step "--entities — LLM-provided entities appear in output"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "The new caching layer improves performance significantly" --cat fact --imp 3 --entities "caching-layer,performance-optimization")
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "LLM entity present" "$OUT" '"caching-layer"'
assert_contains "LLM entity present" "$OUT" '"performance-optimization"'

step "--entities — merges with regex-extracted entities"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "We deploy HttpServer on Docker with Redis" --cat fact --imp 3 --entities "deployment-pipeline,high-availability")
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
# LLM-provided
assert_contains "LLM entity: deployment-pipeline" "$OUT" '"deployment-pipeline"'
assert_contains "LLM entity: high-availability" "$OUT" '"high-availability"'
# Regex/dictionary-extracted
assert_contains "regex entity: HttpServer" "$OUT" '"HttpServer"'
assert_contains "dict entity: Docker" "$OUT" '"Docker"'
assert_contains "dict entity: Redis" "$OUT" '"Redis"'

step "--entities — creates entity edges with shared LLM entities"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "Upgrading the caching layer for better throughput" --cat decision --imp 4 --entities "caching-layer,throughput")
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')  edges: $(echo "$OUT" | jq -c '.edges_created')${RESET}"
# "caching-layer" is shared with the first insight → should create entity edges
assert_jq_gte "entity edges from shared LLM entity" "$OUT" '.edges_created.entity' '2'

step "--entities — no flag still works (regex only)"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "Python and FastAPI are great for prototyping" --cat fact --imp 3)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "dict entity: Python" "$OUT" '"Python"'
assert_contains "dict entity: FastAPI" "$OUT" '"FastAPI"'

step "--entity-mode provided — only LLM-provided entities are used"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "We deploy HttpServer on Docker with Redis" --cat fact --imp 3 --entities "strict-entity" --entity-mode provided 2>&1 || true)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities' 2>/dev/null)${RESET}"
assert_contains "provided entity present" "$OUT" '"strict-entity"'
assert_not_contains "regex entity omitted in provided mode" "$OUT" '"HttpServer"'
assert_not_contains "dict entity omitted in provided mode" "$OUT" '"Docker"'

step "--entity-mode auto — ignores LLM-provided entities"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "We deploy HttpServer on Docker with Redis" --cat fact --imp 3 --entities "ignored-entity" --entity-mode auto 2>&1 || true)
echo -e "    ${DIM}entities: $(echo "$OUT" | jq -c '.entities' 2>/dev/null)${RESET}"
assert_not_contains "provided entity ignored in auto mode" "$OUT" '"ignored-entity"'
assert_contains "regex entity present in auto mode" "$OUT" '"HttpServer"'
assert_contains "dict entity present in auto mode" "$OUT" '"Docker"'

step "--entity-mode invalid — rejects unknown modes"
OUT=$($M --data-dir "$TESTDIR9" remember --no-diff "test" --cat fact --imp 3 --entity-mode bogus 2>&1 || true)
assert_contains "invalid entity mode rejected" "$OUT" "invalid entity mode"

# ══════════════════════════════════════════════════════════════════════
banner "Opt-in entity extraction model"
# ══════════════════════════════════════════════════════════════════════

EXTRACTDIR="$TESTDATA/extract"
start_mock "$EXTRACTDIR"
EXTRACT_TEXT="CEO Jane Rivera of the Acme Foundation approved docs/plan.md"
extract() { MNEMON_EXTRACT_MODEL=clairic MNEMON_EXTRACT_API_KEY=k-secret MNEMON_EXTRACT_ENDPOINT="$MOCK/$1" $M --data-dir "$EXTRACTDIR/$1" "${@:2}" 2>"$EXTRACTDIR/err"; }

step "remember — model names replace the acronym guess"
OUT=$(extract extract remember --no-diff "$EXTRACT_TEXT" --cat fact)
assert_jq "real names and exact paths" "$OUT" '.entities | sort | join("|")' 'Acme Foundation|Jane Rivera|docs/plan.md'
assert_jq "request names the model and carries the memory" "$(tail -1 "$EXTRACTDIR/requests")" '.body | .model + "|" + .state + "|" + .fields.entities.type' "clairic|$EXTRACT_TEXT|list"
OUT=$(extract extract remember --no-diff "$EXTRACT_TEXT" --cat fact --entities zebra)
assert_jq "given entities skip the model" "$OUT" '.entities | contains(["zebra", "CEO"])' 'true'
extract extract recall "Jane Rivera" > /dev/null
assert_jq "one request in all" "$(wc -l < "$EXTRACTDIR/requests")" '.' '1'

step "a failing model warns once and falls back"
OUT=$(extract missing remember --no-diff "$EXTRACT_TEXT" --cat fact)
assert_jq "heuristic entities" "$OUT" '.entities | sort | join("|")' 'CEO|docs/plan.md'
assert_jq "warning keeps provider text out" "$(jq -Rs . < "$EXTRACTDIR/err")" '.' 'warning: entity extraction unavailable, using heuristic extraction: extraction server returned status 404'
cat > "$EXTRACTDIR/draft.json" <<'EOF'
{"schema_version": "1", "insights": [
  {"content": "Jane Rivera joined the Acme Foundation", "category": "fact", "importance": 3},
  {"content": "Zebra deploys to staging-east", "category": "fact", "importance": 3}]}
EOF
: > "$EXTRACTDIR/requests"
extract missing import "$EXTRACTDIR/draft.json" > /dev/null
assert_jq "import stops asking after a failure" "$(wc -l < "$EXTRACTDIR/requests")" '.' '1'
assert_jq "import warns once" "$(grep -c 'entity extraction unavailable' "$EXTRACTDIR/err")" '.' '1'
extract extract import "$EXTRACTDIR/draft.json" > /dev/null
assert_contains "import uses the model" "$(extract extract search joined | jq -r '.[0].id' | xargs $M --data-dir "$EXTRACTDIR/extract" show)" "Acme Foundation"
OUT=$(MNEMON_EXTRACT_MODEL=clairic $M --data-dir "$EXTRACTDIR/none" remember --no-diff "plain note" 2>&1 >/dev/null)
assert_contains "model without endpoint" "$OUT" "warning: entity extraction disabled: MNEMON_EXTRACT_MODEL is set but MNEMON_EXTRACT_ENDPOINT is not"
stop_mock

# ══════════════════════════════════════════════════════════════════════
banner "Opt-in decision-model judge (--judge)"
# ══════════════════════════════════════════════════════════════════════

JUDGEDIR="$TESTDATA/judge"
start_mock "$JUDGEDIR"
judge() { MNEMON_JUDGE_MODEL=sys1 MNEMON_JUDGE_ENDPOINT="$MOCK/$1" $M --data-dir "$JUDGEDIR" "${@:2}" 2>"$JUDGEDIR/err"; }
$M --data-dir "$JUDGEDIR" remember --no-diff "The harbour ferry leaves at nine" --cat fact > /dev/null
for i in $(seq 17); do $M --data-dir "$JUDGEDIR" remember --no-diff "Harbour crane number $i" --cat fact > /dev/null; done
accesses() { $M --data-dir "$JUDGEDIR" --readonly search "Harbour crane number 3" --limit 1 | jq -r '.[0].id' | xargs $M --data-dir "$JUDGEDIR" --readonly show | jq .access_count; }

step "recall --judge — drops irrelevant results"
OUT=$(judge judge recall harbour --limit 18 --judge)
assert_jq "only the relevant memory stays" "$OUT" '.results | map(.relevance | tostring) | join(",")' '0.912'
assert_jq "18 questions in two requests" "$(jq -s -c '[.[].body.questions | length]' "$JUDGEDIR/requests")" '. | tostring' '[16,2]'
assert_jq "standard path and model" "$(tail -1 "$JUDGEDIR/requests")" '.path + " " + .body.model' '/judge/v1/systemone sys1'
assert_jq "dropped results are not counted as read" "$(accesses)" '.' '0'
OUT=$(judge judge/v1 recall harbour --limit 18 --judge --brief)
assert_jq "--brief shows relevance, /v1 is not doubled" "$OUT" '.results[0].relevance' '0.912'
OUT=$(judge judge recall harbour --limit 18 --judge --judge-min 0.4996 --verbose)
assert_jq "the minimum applies to raw scores" "$OUT" '.results | length' '18'
assert_jq "recall without --judge has no relevance" "$(judge judge recall harbour)" '.results | any(has("relevance"))' 'false'

step "recall --judge — fails open"
OUT=$(judge judge-bad recall harbour --limit 18 --judge)
assert_jq "all results kept" "$OUT" '[(.results | length), (.results | any(has("relevance")))] | map(tostring) | join(" ")' '18 false'
assert_contains "one-line warning" "$(cat "$JUDGEDIR/err")" "warning: judge unavailable, returning unjudged results: question \"m0\": missing or out-of-range noul value"
judge missing recall harbour --judge > /dev/null
assert_jq "provider text stays out" "$(jq -Rs . < "$JUDGEDIR/err")" '.' 'warning: judge unavailable, returning unjudged results: judge server returned status 404'
$M --data-dir "$JUDGEDIR" recall harbour --judge 2>"$JUDGEDIR/err" > /dev/null
assert_contains "no model set" "$(cat "$JUDGEDIR/err")" "warning: --judge ignored: MNEMON_JUDGE_MODEL is not set"
judge judge recall harbour --judge --basic > /dev/null
assert_contains "--basic" "$(cat "$JUDGEDIR/err")" "warning: --judge is ignored with --basic"
OUT=$($M --data-dir "$JUDGEDIR" recall harbour --judge --judge-min 1.5 2>&1 || true)
assert_contains "minimum out of range" "$OUT" "judge-min must be between 0 and 1, got 1.5"

step "remember --judge — classifies semantic candidates"
OUT=$(judge judge remember --no-diff "The harbour ferry leaves at ten" --cat fact --judge)
assert_jq "relation and probability" "$OUT" '.semantic_candidates[0].judgment | .relation + " " + (.probability | tostring)' 'supersedes 0.877'
OUT=$(judge judge-bad remember --no-diff "The harbour ferry leaves at noon" --cat fact --judge)
assert_jq "bad answer leaves candidates as they were" "$OUT" '.semantic_candidates | length > 0 and all(has("judgment") | not)' 'true'
assert_not_contains "answer text stays out" "$(cat "$JUDGEDIR/err")" "private-provider-echo"
stop_mock

# ══════════════════════════════════════════════════════════════════════
banner "Local web workspace (mnemon web)"
# ══════════════════════════════════════════════════════════════════════

WEBDIR="$TESTDATA/web"
WEBAPI=/api/stores/default
web_add() { $M --data-dir "$WEBDIR" remember --no-diff "$@" | jq -r .id; }
WEB_OLD=$(web_add "Ferry leaves at nine" --cat fact --entities "Ferry,中文" --tags travel)
WEB_NEW=$(web_add "Ferry leaves at ten, 100%_ sure" --cat decision --entities Ferry --imp 5)
WEB_GONE=$(web_add "private removed content" --cat fact --source secret-agent)
$M --data-dir "$WEBDIR" link "$WEB_NEW" "$WEB_OLD" --type supersedes > /dev/null
$M --data-dir "$WEBDIR" forget "$WEB_GONE" > /dev/null
web_state() { $M --data-dir "$WEBDIR" --readonly recall --basic ferry | jq -r 'map("\(.id) \(.access_count)") | join(",")'; }
WEB_BEFORE=$(web_state)
$M --data-dir "$WEBDIR" web --port 0 > "$WEBDIR/out" 2> "$WEBDIR/err" &
WEBPID=$!
trap 'kill "$WEBPID" 2>/dev/null || true' EXIT
for _ in $(seq 100); do grep -q stop "$WEBDIR/out" && break; sleep 0.1; done
WEBURL=$(sed -n 's/^Mnemon Web: //p' "$WEBDIR/out")
web() { curl -s --max-time 10 "$WEBURL$1"; }
web_status() { curl -s --max-time 10 -o /dev/null -w '%{http_code}' --path-as-is "${@:2}" "$WEBURL$1"; }

step "web — read-only API"
assert_contains "loopback address" "$WEBURL" "http://127.0.0.1:"
assert_jq "meta" "$(web /api/meta)" '[.initial_store, (.categories | length), (.edge_types | join(","))] | join(" ")' 'default 6 causal,entity,semantic,supersedes,temporal'
assert_jq "stores" "$(web /api/stores)" '.stores | join(",")' 'default'
assert_jq "overview skips deleted memories" "$(web $WEBAPI/overview)" '[.total, .by_category.fact, .entities[0].name, .entities[0].count, (.sources | join(",")), .tags[0], (.recent | length)] | map(tostring) | join(" ")' '2 1 Ferry 2 user travel 2'
assert_jq "superseded memory" "$(web "$WEBAPI/memories/$WEB_OLD")" '[.superseded_by[0], (.replaces | length), .related[0].id] | map(tostring) | join(" ")' "$WEB_NEW 0 $WEB_NEW"
assert_jq "superseding memory" "$(web "$WEBAPI/memories/$WEB_NEW")" '.replaces[0]' "$WEB_OLD"
assert_jq "activity hides operation details" "$(web "$WEBAPI/activity")" '[(.items | any(has("detail"))), (.items[] | select(.operation == "forget") | .available)] | map(tostring) | join(" ")' 'false false'
assert_jq "literal search" "$(web "$WEBAPI/memories?q=100%25_")" '.items | map(.id) | join(",")' "$WEB_NEW"
assert_jq "filters combine" "$(web "$WEBAPI/memories?entity=%E4%B8%AD%E6%96%87&tag=travel&source=user&category=fact&importance=3&since=2000-01-01&until=2100-01-01&sort=updated")" '.total' '1'
WEB_CURSOR=$(web "$WEBAPI/memories?limit=1&sort=importance" | jq -r .next_cursor)
assert_jq "next page" "$(web "$WEBAPI/memories?limit=1&sort=importance&cursor=$WEB_CURSOR")" '[.items[0].id, .next_cursor] | join("|")' "$WEB_OLD|"
assert_jq "reads leave no trace" "$(web_state | jq -R .)" '.' "$WEB_BEFORE"
WEB_LIVE=$(web_add "Written while the server runs" --cat fact)
assert_jq "new memories appear at once" "$(web "$WEBAPI/memories")" "any(.items[]; .id==\"$WEB_LIVE\")" 'true'

step "web — rejects bad queries"
for Q in "limit=201" "limit=0" "sort=bad" "importance=6" "since=2026-99-99" "since=2026-10-19&until=2026-10-18" "category=bad" "cursor=garbage" "q=a&q=b" "unknown=x" "q=%zz" "q=%ff" "cursor=$WEB_CURSOR"; do
  assert_jq "memories?$Q" "$(web_status "$WEBAPI/memories?$Q")" '.' '400'
done
assert_jq "error shape" "$(web "$WEBAPI/graph?cursor=x")" '.error' 'invalid query or cursor; restart from the first page'
assert_jq "unknown focus" "$(web_status "$WEBAPI/graph?focus=missing")" '.' '404'
assert_jq "deleted memory" "$(web_status "$WEBAPI/memories/$WEB_GONE")" '.' '404'

step "web — only this machine and this origin"
WEBHOST=${WEBURL#http://}
web_guard() { assert_jq "$1" "$(web_status "$2" "${@:4}")" '.' "$3"; }
web_guard "localhost" /api/meta 200 -H "Host: LOCALHOST:1"
web_guard "IPv6 loopback" /api/meta 200 -H "Host: [::1]:1"
web_guard "same origin" /api/meta 200 -H "Origin: http://$WEBHOST"
web_guard "rebound domain" /api/meta 403 -H "Host: evil.test:8484"
web_guard "lookalike host" /api/meta 403 -H "Host: 127.0.0.1.evil.test"
web_guard "other origin" /api/meta 403 -H "Origin: https://evil.test"
web_guard "other port" /api/meta 403 -H "Origin: http://127.0.0.1:1"
web_guard "null origin" / 403 -H "Origin: null"
web_guard "repeated origin" /api/meta 403 -H "Origin: http://$WEBHOST" -H "origin: http://$WEBHOST"
web_guard "cross-site fetch" /api/meta 403 -H "Sec-Fetch-Site: cross-site"
web_guard "POST" /api/meta 405 -X POST -d x=1
web_guard "HEAD on the API" /api/meta 405 -I
assert_contains "content security policy" "$(curl -sI "$WEBURL/")" "script-src 'self';"

step "web — assets"
curl -s "$WEBURL/" | cmp -s - web/dist/index.html && WEB_DIFF="" || WEB_DIFF="/"
for F in $(cd web/dist && find . -type f ! -name .DS_Store | cut -c3-); do
  curl -s "$WEBURL/$F" | cmp -s - "web/dist/$F" || WEB_DIFF="$WEB_DIFF $F"
done
assert_jq "every built file is served unchanged" "$(jq -n --arg d "$WEB_DIFF" '$d')" '.' ''
web_guard "page address" "/s/default/memories/one" 200
web_guard "missing file" /missing.js 404
web_guard "path traversal" /../index.html 404
web_guard "traversal without extension" /../../etc/passwd 404
web_guard "unknown endpoint" /api/unknown 404

step "web — stores it must not open"
mkdir -p "$WEBDIR/data/escaped" "$WEBDIR/data/old"
ln -s default "$WEBDIR/data/linked"
ln -s "$WEBDIR/data/default/mnemon.db" "$WEBDIR/data/escaped/mnemon.db"
python3 -c 'import sqlite3, sys; sqlite3.connect(sys.argv[1]).execute("CREATE TABLE insights (id TEXT)")' "$WEBDIR/data/old/mnemon.db"
web_guard "linked store" /api/stores/linked/overview 503
web_guard "linked database" /api/stores/escaped/overview 503
web_guard "old schema" /api/stores/old/overview 409
web_guard "missing store" /api/stores/missing/overview 404
assert_jq "no store was created" "$([ -e "$WEBDIR/data/missing" ] && echo true || echo false)" '.' 'false'
assert_jq "linked stores are not listed" "$(web /api/stores)" '.stores | join(",")' 'default,old'

step "web — graph limits"
python3 - "$WEBDIR/data/default/mnemon.db" <<'EOF'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1], timeout=10)
at = "2026-01-01T00:00:00Z"
db.executemany("INSERT INTO insights (id, content, category, importance, tags, entities, source, created_at, updated_at)"
               " VALUES (?, 'node', 'fact', 3, '[]', '[]', 'bulk', ?, ?)", [(f"n{n:03}", at, at) for n in range(205)])
db.executemany("INSERT INTO edges (source_id, target_id, edge_type, weight, metadata, created_at) VALUES (?, ?, 'entity', 1, '{}', ?)",
               [(f"n{n:03}", f"n{(n + j) % 205:03}", at) for n in range(205) for j in range(1, 6)])
db.commit()
EOF
assert_jq "200 nodes, 800 edges" "$(web "$WEBAPI/graph?source=bulk")" '[(.nodes | length), (.edges | length), .total, .truncated] | map(tostring) | join(" ")' '200 800 205 true'
assert_jq "focus comes first" "$(web "$WEBAPI/graph?focus=n000&edge_type=entity&limit=3")" '[.total, (.nodes | length), .nodes[0].id] | map(tostring) | join(" ")' '11 3 n000'
assert_jq "relevance with focus" "$(web "$WEBAPI/graph?focus=n000&q=node&sort=relevance&limit=2")" '.nodes[0].id' 'n000'

step "web — command line"
OUT=$($M --data-dir "$WEBDIR" web --port "${WEBURL##*:}" 2>&1 || true)
assert_contains "port in use" "$OUT" "listen for web workspace"
OUT=$($M --data-dir "$WEBDIR" web --port 70000 2>&1 || true)
assert_contains "port out of range" "$OUT" "port must be between 0 and 65535"
OUT=$($M --data-dir "$WEBDIR" --readonly web --port 0 2>&1 || true)
assert_contains "--readonly" "$OUT" "web uses live read-only access; --readonly selects an immutable CLI snapshot and cannot be used with web"
kill -TERM "$WEBPID"
WEBEXIT=0
wait "$WEBPID" || WEBEXIT=$?
trap - EXIT
assert_jq "stops cleanly" "$WEBEXIT" '.' '0'

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 10: Auto-Prune Lifecycle"
# ══════════════════════════════════════════════════════════════════════

TESTDIR10="$TESTDATA/m10"
mkdir -p "$TESTDIR10"

step "auto-prune — default grace protects a same-second write burst"
for i in 1 2 3; do
  OUT=$(MNEMON_MAX_INSIGHTS=2 $M --data-dir "$TESTDIR10" remember --no-diff "Low importance note $i" --cat general --imp 1)
done
assert_jq "newborn memories are not pruned" "$OUT" '.auto_pruned' '0'
assert_jq "newborn prune id list is empty" "$OUT" '.auto_pruned_ids | length' '0'

step "auto-prune — explicit zero grace returns ids and durable audit rows"
OUT=$(MNEMON_MAX_INSIGHTS=2 MNEMON_AUTO_PRUNE_MIN_AGE=0 $M --data-dir "$TESTDIR10" remember --no-diff "High importance decision" --cat decision --imp 5)
assert_jq "two excess memories are pruned" "$OUT" '.auto_pruned' '2'
assert_jq "pruned ids match count" "$OUT" '.auto_pruned_ids | length' '2'
PRUNED_PREFIX=$(echo "$OUT" | jq -r '.auto_pruned_ids[0][0:8]')
LOG_OUT=$($M --data-dir "$TESTDIR10" log --limit 20)
assert_contains "auto-prune operation is visible" "$LOG_OUT" "auto-prune"
assert_contains "auto-prune log names returned id" "$LOG_OUT" "$PRUNED_PREFIX"

step "auto-prune — effective_importance varies by importance level"
# imp=5 should have much higher EI than imp=1
OUT_HIGH=$($M --data-dir "$TESTDIR10" gc --threshold 999)
# All non-immune candidates should be imp=1 or 2
TOTAL=$((TOTAL + 1))
IMMUNE_IN_CAND=$(echo "$OUT_HIGH" | jq '[.candidates[] | select(.immune == true)] | length')
if [ "$IMMUNE_IN_CAND" = "0" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} No immune insights in candidates"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Found $IMMUNE_IN_CAND immune insights in candidates"
fi

step "effective_importance — high imp > low imp"
EI_LOW=$(echo "$OUT_HIGH" | jq '.candidates[0].effective_importance')
EI_CONTEXT=$($M --data-dir "$TESTDIR10" remember --no-diff "Another high imp fact" --cat fact --imp 5 | jq '.effective_importance')
TOTAL=$((TOTAL + 1))
# EI for imp=5 should be > EI for imp=1
LOW_INT=$(echo "$EI_LOW" | awk '{printf "%d", $1 * 1000}')
HIGH_INT=$(echo "$EI_CONTEXT" | awk '{printf "%d", $1 * 1000}')
if [ "$HIGH_INT" -gt "$LOW_INT" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} imp=5 EI ($EI_CONTEXT) > imp=1 EI ($EI_LOW)"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} Expected imp=5 EI > imp=1 EI (got $EI_CONTEXT vs $EI_LOW)"
fi


# ══════════════════════════════════════════════════════════════════════
banner "Configurable Auto-Prune Ceiling (MNEMON_MAX_INSIGHTS)"
# ══════════════════════════════════════════════════════════════════════

TESTDIRMAX="$TESTDATA/maxins"
mkdir -p "$TESTDIRMAX"

step "gc — default ceiling is 1000"
# env -u: clear any inherited MNEMON_MAX_INSIGHTS so the built-in default is tested.
OUT=$(env -u MNEMON_MAX_INSIGHTS $M --data-dir "$TESTDIRMAX" gc --threshold 0.7)
assert_jq "default max_insights=1000" "$OUT" '.max_insights' '1000'

step "gc — MNEMON_MAX_INSIGHTS overrides the ceiling"
OUT=$(MNEMON_MAX_INSIGHTS=7 $M --data-dir "$TESTDIRMAX" gc --threshold 0.7)
assert_jq "override max_insights=7" "$OUT" '.max_insights' '7'

step "gc — MNEMON_MAX_INSIGHTS=0 reports unlimited as 0"
OUT=$(MNEMON_MAX_INSIGHTS=0 $M --data-dir "$TESTDIRMAX" gc --threshold 0.7)
assert_jq "unlimited max_insights=0" "$OUT" '.max_insights' '0'

step "gc — negative MNEMON_MAX_INSIGHTS is treated as unlimited"
OUT=$(MNEMON_MAX_INSIGHTS=-1 $M --data-dir "$TESTDIRMAX" gc --threshold 0.7)
assert_jq "negative max_insights=0" "$OUT" '.max_insights' '0'

step "gc — unparseable MNEMON_MAX_INSIGHTS warns and falls back to 1000"
OUT=$(MNEMON_MAX_INSIGHTS=notanumber $M --data-dir "$TESTDIRMAX" gc --threshold 0.7 2>"$TESTDIRMAX/warn.txt")
assert_jq "invalid falls back to 1000" "$OUT" '.max_insights' '1000'
assert_contains "invalid value warns on stderr" "$(cat "$TESTDIRMAX/warn.txt")" "invalid MNEMON_MAX_INSIGHTS"

step "remember — small ceiling prunes older low-importance insights (zero grace)"
TESTDIRMAX2="$TESTDATA/maxins2"
mkdir -p "$TESTDIRMAX2"
OUT=$(MNEMON_MAX_INSIGHTS=1 MNEMON_AUTO_PRUNE_MIN_AGE=0 $M --data-dir "$TESTDIRMAX2" remember --no-diff "Ceiling note A" --cat general --imp 1)
assert_jq "first insert under cap prunes nothing" "$OUT" '.auto_pruned' '0'
OUT=$(MNEMON_MAX_INSIGHTS=1 MNEMON_AUTO_PRUNE_MIN_AGE=0 $M --data-dir "$TESTDIRMAX2" remember --no-diff "Ceiling note B" --cat general --imp 1)
assert_jq "second insert over cap prunes one" "$OUT" '.auto_pruned' '1'

step "remember — default grace protects newborns even over the ceiling"
TESTDIRMAXG="$TESTDATA/maxins_grace"
mkdir -p "$TESTDIRMAXG"
MNEMON_MAX_INSIGHTS=1 $M --data-dir "$TESTDIRMAXG" remember --no-diff "Grace note A" --cat general --imp 1 > /dev/null
OUT=$(MNEMON_MAX_INSIGHTS=1 $M --data-dir "$TESTDIRMAXG" remember --no-diff "Grace note B" --cat general --imp 1)
assert_jq "newborn is protected by default grace" "$OUT" '.auto_pruned' '0'

step "remember — MNEMON_MAX_INSIGHTS=0 disables pruning"
TESTDIRMAX3="$TESTDATA/maxins3"
mkdir -p "$TESTDIRMAX3"
MNEMON_MAX_INSIGHTS=0 $M --data-dir "$TESTDIRMAX3" remember --no-diff "Unlimited note A" --cat general --imp 1 > /dev/null
OUT=$(MNEMON_MAX_INSIGHTS=0 $M --data-dir "$TESTDIRMAX3" remember --no-diff "Unlimited note B" --cat general --imp 1)
assert_jq "no pruning when unlimited" "$OUT" '.auto_pruned' '0'

# import honors the same ceiling (import reports auto_pruned too).
cat > "$TESTDIRMAX/prune_draft.json" << 'DRAFTEOF'
{
  "schema_version": "1",
  "insights": [
    {"content": "Import ceiling note A", "category": "general", "importance": 1},
    {"content": "Import ceiling note B", "category": "general", "importance": 1}
  ]
}
DRAFTEOF

step "import — small ceiling prunes down to the cap (zero grace)"
TESTDIRMAX4="$TESTDATA/maxins4"
mkdir -p "$TESTDIRMAX4"
OUT=$(MNEMON_MAX_INSIGHTS=1 MNEMON_AUTO_PRUNE_MIN_AGE=0 $M --data-dir "$TESTDIRMAX4" import --no-diff "$TESTDIRMAX/prune_draft.json")
assert_jq "import over cap prunes one" "$OUT" '.auto_pruned' '1'
assert_jq "import reports pruned id list" "$OUT" '.auto_pruned_ids | length' '1'

step "import — MNEMON_MAX_INSIGHTS=0 disables pruning"
TESTDIRMAX5="$TESTDATA/maxins5"
mkdir -p "$TESTDIRMAX5"
OUT=$(MNEMON_MAX_INSIGHTS=0 $M --data-dir "$TESTDIRMAX5" import --no-diff "$TESTDIRMAX/prune_draft.json")
assert_jq "import prunes nothing when unlimited" "$OUT" '.auto_pruned' '0'


# ══════════════════════════════════════════════════════════════════════
banner "Token-Friendly Brief Retrieval (--brief / show)"
# ══════════════════════════════════════════════════════════════════════

TDBRIEF="$TESTDATA/brief"
mkdir -p "$TDBRIEF"
BID=$($M --data-dir "$TDBRIEF" remember --no-diff "Alpha service handles authentication and authorization for the platform across many regions and teams worldwide" --cat decision --imp 4 | jq -r '.id')

step "recall --brief — compact discovery projection"
OUT=$($M --data-dir "$TDBRIEF" recall "Alpha service" --brief --excerpt-chars 30)
assert_jq "brief has detail_command" "$OUT" '.detail_command' 'mnemon show <id>'
assert_jq "brief result id matches" "$OUT" '.results[0].id' "$BID"
assert_jq "brief result omits full content" "$OUT" '.results[0] | has("content")' 'false'
assert_jq "brief excerpt truncated with ellipsis" "$OUT" '.results[0].excerpt | endswith("…")' 'true'
assert_jq "brief smart result has confidence" "$OUT" '.results[0] | has("confidence")' 'true'

step "recall --basic --brief — no score/confidence"
OUT=$($M --data-dir "$TDBRIEF" recall "Alpha" --basic --brief)
assert_jq "basic brief has category" "$OUT" '.results[0].category' 'decision'
assert_jq "basic brief omits score" "$OUT" '.results[0] | has("score")' 'false'

step "search --brief — score without confidence"
OUT=$($M --data-dir "$TDBRIEF" search "Alpha" --brief)
assert_jq "search brief has score" "$OUT" '.results[0] | has("score")' 'true'
assert_jq "search brief omits confidence" "$OUT" '.results[0] | has("confidence")' 'false'

step "--brief and --verbose are mutually exclusive"
OUT=$($M --data-dir "$TDBRIEF" recall "Alpha" --brief --verbose 2>&1 || true)
assert_contains "brief+verbose rejected" "$OUT" "brief and --verbose cannot be used together"

step "--excerpt-chars must be positive under --brief"
OUT=$($M --data-dir "$TDBRIEF" recall "Alpha" --brief --excerpt-chars 0 2>&1 || true)
assert_contains "excerpt-chars 0 rejected" "$OUT" "excerpt-chars must be greater than 0"

step "brief excerpt is Unicode-safe"
$M --data-dir "$TDBRIEF" remember --no-diff "跨会话记忆测试内容需要足够长以触发截断逻辑" --cat fact --imp 3 > /dev/null
OUT=$($M --data-dir "$TDBRIEF" recall "跨会话" --basic --brief --excerpt-chars 5)
assert_jq "unicode excerpt ends with ellipsis" "$OUT" '.results[0].excerpt | endswith("…")' 'true'
assert_jq "unicode excerpt keeps 5 codepoints" "$OUT" '.results[0].excerpt | length' '5'

step "show — returns one full insight and logs the op"
OUT=$($M --data-dir "$TDBRIEF" show "$BID")
assert_jq "show id matches" "$OUT" '.id' "$BID"
assert_contains "show returns full content" "$OUT" "across many regions and teams worldwide"
LOG=$($M --data-dir "$TDBRIEF" log --limit 20)
assert_contains "show op logged" "$LOG" "show"

step "show — missing id errors"
OUT=$($M --data-dir "$TDBRIEF" show "nonexistent-id" 2>&1 || true)
assert_contains "show missing errors" "$OUT" "not found"

step "search --brief — empty results omit detail_command"
OUT=$($M --data-dir "$TDBRIEF" search "zzzznotarealtokenzzz" --brief)
assert_jq "empty brief omits detail_command" "$OUT" 'has("detail_command")' 'false'


# ══════════════════════════════════════════════════════════════════════
banner "Read-Only Mode Enforcement (--readonly)"
# ══════════════════════════════════════════════════════════════════════

RODIR="$TESTDATA/readonly"
mkdir -p "$RODIR"
RO_ID=$($M --data-dir "$RODIR" remember --no-diff "Readonly seed insight" --cat fact --imp 3 | jq -r '.id')

step "readonly — remember is rejected with an actionable error"
OUT=$($M --data-dir "$RODIR" --readonly remember --no-diff "should fail" --cat fact 2>&1 || true)
assert_contains "remember rejected" "$OUT" "remember is unavailable with --readonly: database writes are disabled"

step "readonly — reads still work"
OUT=$($M --data-dir "$RODIR" --readonly recall "Readonly seed" 2>&1 || true)
assert_contains "recall works readonly" "$OUT" "Readonly seed insight"

step "readonly — forget is rejected"
OUT=$($M --data-dir "$RODIR" --readonly forget "$RO_ID" 2>&1 || true)
assert_contains "forget rejected" "$OUT" "forget is unavailable with --readonly"

step "readonly — gc --keep is rejected but plain gc reports"
OUT=$($M --data-dir "$RODIR" --readonly gc --keep "$RO_ID" 2>&1 || true)
assert_contains "gc --keep rejected" "$OUT" "gc --keep is unavailable with --readonly"
OUT=$($M --data-dir "$RODIR" --readonly gc --threshold 0.7 2>&1 || true)
assert_contains "plain gc reports readonly" "$OUT" '"candidates"'

step "readonly — store create is rejected"
OUT=$($M --data-dir "$RODIR" --readonly store create extra 2>&1 || true)
assert_contains "store create rejected" "$OUT" "store create is unavailable with --readonly"

step "readonly — embed --status works, embed --all rejected"
OUT=$($M --data-dir "$RODIR" --readonly embed --status 2>&1 || true)
assert_contains "embed status readonly" "$OUT" '"embedding_available"'
OUT=$($M --data-dir "$RODIR" --readonly embed --all 2>&1 || true)
assert_contains "embed write rejected" "$OUT" "embed is unavailable with --readonly"

step "readonly — rejected writes leave data unchanged"
OUT=$($M --data-dir "$RODIR" --readonly status 2>&1 || true)
assert_jq "one insight remains" "$OUT" '.total_insights' '1'


# ══════════════════════════════════════════════════════════════════════
banner "Milestone 11: Smart Recall Reranking + Signals"
# ══════════════════════════════════════════════════════════════════════

step "smart recall — --intent override"
OUT=$($M --data-dir "$TESTDIR3" recall "Alpha service" --smart --intent WHY --verbose)
assert_jq "intent is WHY" "$OUT" '.meta.intent' 'WHY'
assert_jq "intent_source is override" "$OUT" '.meta.intent_source' 'override'

step "smart recall — auto-detected intent source"
OUT=$($M --data-dir "$TESTDIR3" recall "why Alpha service routing" --smart --verbose)
assert_jq "intent_source is auto" "$OUT" '.meta.intent_source' 'auto'

step "smart recall — multilingual intent and language-independent override"
while IFS='|' read -r language expected query; do
  OUT=$($M --data-dir "$TESTDIR3" recall "$query" --verbose)
  assert_jq "$language automatic intent" "$OUT" '.meta.intent' "$expected"
  assert_jq "$language automatic source" "$OUT" '.meta.intent_source' 'auto'
  OUT=$($M --data-dir "$TESTDIR3" recall "$query" --intent GENERAL --verbose)
  assert_jq "$language override wins" "$OUT" '.meta.intent' 'GENERAL'
  assert_jq "$language override source" "$OUT" '.meta.intent_source' 'override'
done <<'INTENT_CASES'
Traditional Chinese|WHY|為什麼選擇 Alpha？
Hindi|WHY|हमने Alpha क्यों चुना?
Spanish|WHEN|¿Cuándo elegimos Alpha?
Arabic|ENTITY|ما هو Alpha؟
French|ENTITY|Qu’est-ce que Alpha ?
Bengali|ENTITY|Alpha কী?
Portuguese|WHY|Alpha por quê?
Indonesian|WHEN|Kapan memilih Alpha?
Russian|WHY|Почему выбрали Alpha?
German|ENTITY|Was ist Alpha?
General|GENERAL|Alpha index tuning
Unicode boundary|GENERAL|Alpha কখনো कब्ज যখন
Ambiguous|GENERAL|¿Por qué y cuándo elegimos Alpha?
Mixed conflict|GENERAL|Why Alpha, wann gewählt?
Mixed agreement|WHY|Pourquoi Alpha, why?
INTENT_CASES

step "smart recall — multilingual intent is reported even with no results"
OUT=$($M --data-dir "$TESTDATA/intent-empty" recall "हमने PostgreSQL कब चुना?" --verbose)
assert_jq "empty store temporal intent" "$OUT" '.meta.intent' 'WHEN'
assert_jq "empty store automatic source" "$OUT" '.meta.intent_source' 'auto'
assert_jq "empty store results" "$OUT" '.results | length' '0'
OUT=$($M --data-dir "$TESTDATA/intent-empty" recall "PostgreSQL いつ?" --intent WHEN --verbose)
assert_jq "unsupported form override" "$OUT" '.meta.intent' 'WHEN'
assert_jq "unsupported form override source" "$OUT" '.meta.intent_source' 'override'


step "smart recall — signals metadata present"
OUT=$($M --data-dir "$TESTDIR3" recall "Alpha service routing" --smart --verbose)
FIRST=$(echo "$OUT" | jq '.results[0]')
assert_contains "has signals" "$FIRST" '"signals"'
assert_contains "has keyword signal" "$FIRST" '"keyword"'
assert_contains "has graph signal" "$FIRST" '"graph"'

step "smart recall — meta fields present"
assert_contains "has anchor_count" "$OUT" '"anchor_count"'
assert_contains "has traversed" "$OUT" '"traversed"'
assert_jq_gte "anchor_count >= 1" "$OUT" '.meta.anchor_count' '1'

step "smart recall — invalid intent rejected"
OUT=$($M --data-dir "$TESTDIR3" recall "test" --smart --intent INVALID 2>&1 || true)
assert_contains "rejects invalid intent" "$OUT" "unknown intent"

# ══════════════════════════════════════════════════════════════════════
banner "Update command"

# ══════════════════════════════════════════════════════════════════════
OUT=$($M update 2>&1 >/dev/null; echo "exit=$?") || true
assert_contains "update points at the npm migration" "$OUT" 'this Mnemon installation is not managed by npm; migrate once with: npm install --global @mnemon-dev/mnemon@latest'
assert_contains "update exits nonzero" "$OUT" 'exit=1'
OUT=$($M update extra 2>&1 || true)
assert_not_contains "update rejects arguments" "$OUT" 'migrate once with'

# ══════════════════════════════════════════════════════════════════════
banner "Input Validation: limit flags"
# ══════════════════════════════════════════════════════════════════════

VALDIR="$TESTDATA/val_test"
mkdir -p "$VALDIR"
$M --data-dir "$VALDIR" remember --no-diff "validation test insight" --cat fact --imp 3 > /dev/null

step "recall — rejects --limit 0"
OUT=$($M --data-dir "$VALDIR" recall "test" --limit 0 2>&1 || true)
assert_contains "recall limit 0 rejected" "$OUT" "must be at least 1"

step "search — rejects --limit 0"
OUT=$($M --data-dir "$VALDIR" search "test" --limit 0 2>&1 || true)
assert_contains "search limit 0 rejected" "$OUT" "must be at least 1"

step "log — rejects --limit 0"
OUT=$($M --data-dir "$VALDIR" log --limit 0 2>&1 || true)
assert_contains "log limit 0 rejected" "$OUT" "must be at least 1"

step "gc — rejects --limit 0"
OUT=$($M --data-dir "$VALDIR" gc --limit 0 2>&1 || true)
assert_contains "gc limit 0 rejected" "$OUT" "must be at least 1"

step "gc — rejects negative --threshold"
OUT=$($M --data-dir "$VALDIR" gc --threshold -0.1 2>&1 || true)
assert_contains "gc threshold negative rejected" "$OUT" "must be non-negative"

# ══════════════════════════════════════════════════════════════════════
banner "Setup: Nanobot target validation"
# ══════════════════════════════════════════════════════════════════════

SETUPDIR="$TESTDATA/setup_nanobot"
mkdir -p "$SETUPDIR"

step "setup --target nanobot --yes — accepted (installs skill)"
OUT=$($M --data-dir "$SETUPDIR" setup --target nanobot --yes 2>&1 || true)
assert_contains "nanobot target accepted" "$OUT" "Skill"

step "setup --target bogus — still rejected"
OUT=$($M --data-dir "$SETUPDIR" setup --target bogus 2>&1 || true)
assert_contains "bogus target rejected" "$OUT" "invalid target"

step "setup --target bogus error mentions nanobot"
assert_contains "error mentions nanobot" "$OUT" "nanobot"

step "setup --target codex --yes — accepted (installs skill)"
OUT=$($M --data-dir "$SETUPDIR" setup --target codex --yes 2>&1 || true)
assert_contains "codex target accepted" "$OUT" "Skill"

step "setup --target bogus error mentions codex"
OUT=$($M --data-dir "$SETUPDIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions codex" "$OUT" "codex"

CODEX_SETUP_DIR="$TESTDATA/setup_codex"
mkdir -p "$CODEX_SETUP_DIR"
step "setup --target codex — context hooks emit structured JSON"
(cd "$CODEX_SETUP_DIR" && $M --data-dir "$CODEX_SETUP_DIR" setup --target codex --yes > /dev/null 2>&1) || true
CODEX_PRIME="$CODEX_SETUP_DIR/.codex/hooks/mnemon/prime.sh"
if [ -f "$CODEX_PRIME" ]; then
  assert_contains "codex prime wraps context in hookSpecificOutput" "$(cat "$CODEX_PRIME")" "hookSpecificOutput"
  assert_contains "codex prime uses additionalContext" "$(cat "$CODEX_PRIME")" "additionalContext"
else
  fail "codex prime.sh written" "missing $CODEX_PRIME"
fi
CODEX_UP="$CODEX_SETUP_DIR/.codex/hooks/mnemon/user_prompt.sh"
if [ -f "$CODEX_UP" ]; then
  assert_contains "codex user_prompt emits structured JSON" "$(cat "$CODEX_UP")" "hookSpecificOutput"
else
  fail "codex user_prompt.sh written" "missing $CODEX_UP"
fi

CURSOR_SETUP_DIR="$TESTDATA/setup_cursor"
mkdir -p "$CURSOR_SETUP_DIR"

step "setup --target cursor --yes — accepted (installs skill + hooks.json)"
OUT=$(cd "$CURSOR_SETUP_DIR" && $M --data-dir "$CURSOR_SETUP_DIR" setup --target cursor --yes 2>&1 || true)
assert_contains "cursor target accepted" "$OUT" "Skill"
CURSOR_HOOKS="$CURSOR_SETUP_DIR/.cursor/hooks.json"
if [ -f "$CURSOR_HOOKS" ]; then
  HJSON="$(cat "$CURSOR_HOOKS")"
  assert_jq "cursor version field" "$HJSON" '.version' 1
  assert_jq "cursor sessionStart prime hook" "$HJSON" '.hooks.sessionStart[0].command | endswith("hooks/mnemon/prime.sh")' true
  assert_jq "cursor stop hook loop_limit" "$HJSON" '.hooks.stop[0].loop_limit' 1
  assert_jq "cursor no preCompact by default" "$HJSON" '.hooks | has("preCompact")' false
else
  fail "cursor hooks.json written" "missing $CURSOR_HOOKS"
fi

step "setup --target bogus error mentions cursor"
OUT=$($M --data-dir "$CURSOR_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions cursor" "$OUT" "cursor"

ZCODE_SETUP_DIR="$TESTDATA/setup_zcode"
mkdir -p "$ZCODE_SETUP_DIR"

step "setup --target zcode --yes — local installs skill only (no project hooks)"
OUT=$(cd "$ZCODE_SETUP_DIR" && $M --data-dir "$ZCODE_SETUP_DIR" setup --target zcode --yes 2>&1 || true)
assert_contains "zcode local skill installed" "$OUT" "Skill"
assert_contains "zcode local mentions project-level hooks" "$OUT" "ignores project-level hooks"
if [ -f "$ZCODE_SETUP_DIR/.zcode/skills/mnemon/SKILL.md" ]; then
  PASS=$((PASS + 1)); TOTAL=$((TOTAL + 1))
  echo -e "    ${GREEN}✔${RESET} zcode local SKILL.md written"
else
  FAIL=$((FAIL + 1)); TOTAL=$((TOTAL + 1))
  echo -e "    ${RED}✘${RESET} zcode local SKILL.md missing"
fi
TOTAL=$((TOTAL + 1))
if [ ! -f "$ZCODE_SETUP_DIR/.zcode/cli/config.json" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} zcode local writes no cli/config.json"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} zcode local should not write cli/config.json"
fi

step "setup --target zcode --yes --global — installs skill + lifecycle hooks in cli/config.json"
ZCODE_HOME="$TESTDATA/zcode_home"
mkdir -p "$ZCODE_HOME"
OUT=$(HOME="$ZCODE_HOME" $M --data-dir "$ZCODE_HOME/.mnemon-data" setup --target zcode --yes --global 2>&1 || true)
assert_contains "zcode global skill installed" "$OUT" "Skill"
ZCODE_CFG="$ZCODE_HOME/.zcode/cli/config.json"
if [ -f "$ZCODE_CFG" ]; then
  ZJSON="$(cat "$ZCODE_CFG")"
  assert_jq "zcode hooks enabled" "$ZJSON" '.hooks.enabled' true
  assert_jq "zcode SessionStart matcher" "$ZJSON" '.hooks.events.SessionStart[0].matcher' 'startup|clear|compact'
  assert_jq "zcode SessionStart process type" "$ZJSON" '.hooks.events.SessionStart[0].hooks[0].type' 'process'
  assert_jq "zcode SessionStart prime arg" "$ZJSON" '.hooks.events.SessionStart[0].hooks[0].args[0] | endswith("hooks/mnemon/prime.sh")' true
  assert_jq "zcode SessionStart timeoutMs" "$ZJSON" '.hooks.events.SessionStart[0].hooks[0].timeoutMs' 30000
  assert_jq "zcode UserPromptSubmit remind arg" "$ZJSON" '.hooks.events.UserPromptSubmit[0].hooks[0].args[0] | endswith("hooks/mnemon/user_prompt.sh")' true
  assert_jq "zcode Stop nudge arg" "$ZJSON" '.hooks.events.Stop[0].hooks[0].args[0] | endswith("hooks/mnemon/stop.sh")' true
else
  fail "zcode cli/config.json written" "missing $ZCODE_CFG"
fi

step "setup --eject --target zcode --global — removes skill and cleans hooks"
HOME="$ZCODE_HOME" $M --data-dir "$ZCODE_HOME/.mnemon-data" setup --eject --target zcode --global --yes > /dev/null 2>&1 || true
TOTAL=$((TOTAL + 1))
if [ ! -f "$ZCODE_HOME/.zcode/skills/mnemon/SKILL.md" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} zcode eject removed skill"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} zcode eject left skill behind"
fi

step "setup --target bogus error mentions zcode"
OUT=$($M --data-dir "$ZCODE_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions zcode" "$OUT" "zcode"

MINIMAX_SETUP_DIR="$TESTDATA/setup_minimax"
mkdir -p "$MINIMAX_SETUP_DIR"

step "setup --target minimax-code --yes — installs skill only"
OUT=$(cd "$MINIMAX_SETUP_DIR" && $M --data-dir "$MINIMAX_SETUP_DIR" setup --target minimax-code --yes 2>&1 || true)
assert_contains "minimax skill installed" "$OUT" "Skill"
assert_contains "minimax activation message" "$OUT" "Start a new MiniMax Code conversation"
TOTAL=$((TOTAL + 1))
if [ -f "$MINIMAX_SETUP_DIR/.minimax/skills/mnemon/SKILL.md" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} minimax SKILL.md written"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} minimax SKILL.md missing"
fi

step "setup --eject --target minimax-code — removes skill"
(cd "$MINIMAX_SETUP_DIR" && $M --data-dir "$MINIMAX_SETUP_DIR" setup --eject --target minimax-code --yes > /dev/null 2>&1) || true
TOTAL=$((TOTAL + 1))
if [ ! -f "$MINIMAX_SETUP_DIR/.minimax/skills/mnemon/SKILL.md" ]; then
  PASS=$((PASS + 1))
  echo -e "    ${GREEN}✔${RESET} minimax eject removed skill"
else
  FAIL=$((FAIL + 1))
  echo -e "    ${RED}✘${RESET} minimax eject left skill behind"
fi

step "setup --target bogus error mentions minimax-code"
OUT=$($M --data-dir "$MINIMAX_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions minimax-code" "$OUT" "minimax-code"

TRAE_SETUP_DIR="$TESTDATA/setup_trae"
mkdir -p "$TRAE_SETUP_DIR"

step "setup --target trae --yes — accepted (installs skill + hooks.json)"
OUT=$(cd "$TRAE_SETUP_DIR" && $M --data-dir "$TRAE_SETUP_DIR" setup --target trae --yes 2>&1 || true)
assert_contains "trae target accepted" "$OUT" "Skill"
TRAE_HOOKS="$TRAE_SETUP_DIR/.trae/hooks.json"
if [ -f "$TRAE_HOOKS" ]; then
  THJSON="$(cat "$TRAE_HOOKS")"
  assert_jq "trae version field" "$THJSON" '.version' 1
  assert_jq "trae SessionStart prime hook" "$THJSON" '.hooks.SessionStart[0].hooks[0].command | endswith("hooks/mnemon/prime.sh")' true
  assert_jq "trae UserPromptSubmit remind hook" "$THJSON" '.hooks.UserPromptSubmit[0].hooks[0].command | endswith("hooks/mnemon/user_prompt.sh")' true
  assert_jq "trae Stop loop_limit" "$THJSON" '.hooks.Stop[0].loop_limit' 1
  assert_jq "trae hook timeout" "$THJSON" '.hooks.SessionStart[0].hooks[0].timeout' 30
else
  fail "trae hooks.json written" "missing $TRAE_HOOKS"
fi

step "setup --target bogus error mentions trae"
OUT=$($M --data-dir "$TRAE_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions trae" "$OUT" "trae"

QODER_SETUP_DIR="$TESTDATA/setup_qoder"
mkdir -p "$QODER_SETUP_DIR"

step "setup --target qoder --yes — accepted (installs skill + settings.json)"
OUT=$(cd "$QODER_SETUP_DIR" && $M --data-dir "$QODER_SETUP_DIR" setup --target qoder --yes 2>&1 || true)
assert_contains "qoder target accepted" "$OUT" "Skill"
QODER_SETTINGS="$QODER_SETUP_DIR/.qoder/settings.json"
if [ -f "$QODER_SETTINGS" ]; then
  QJSON="$(cat "$QODER_SETTINGS")"
  assert_jq "qoder SessionStart prime hook" "$QJSON" '.hooks.SessionStart[0].hooks[0].command | endswith("hooks/mnemon/prime.sh")' true
  assert_jq "qoder UserPromptSubmit remind hook" "$QJSON" '.hooks.UserPromptSubmit[0].hooks[0].command | endswith("hooks/mnemon/user_prompt.sh")' true
  assert_jq "qoder Stop nudge hook" "$QJSON" '.hooks.Stop[0].hooks[0].command | endswith("hooks/mnemon/stop.sh")' true
  assert_jq "qoder hook type command" "$QJSON" '.hooks.SessionStart[0].hooks[0].type' command
else
  fail "qoder settings.json written" "missing $QODER_SETTINGS"
fi

step "setup --target bogus error mentions qoder"
OUT=$($M --data-dir "$QODER_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions qoder" "$OUT" "qoder"

QODERWORK_HOME="$TESTDATA/setup_qoderwork_home"
mkdir -p "$QODERWORK_HOME"

step "setup --target qoderwork --yes — accepted (user-global ~/.qoderwork)"
OUT=$(HOME="$QODERWORK_HOME" $M --data-dir "$QODERWORK_HOME/.mnemon-data" setup --target qoderwork --yes 2>&1 || true)
assert_contains "qoderwork target accepted" "$OUT" "Skill"
QODERWORK_SETTINGS="$QODERWORK_HOME/.qoderwork/settings.json"
if [ -f "$QODERWORK_SETTINGS" ]; then
  QWJSON="$(cat "$QODERWORK_SETTINGS")"
  assert_jq "qoderwork SessionStart prime hook" "$QWJSON" '.hooks.SessionStart[0].hooks[0].command | endswith("hooks/mnemon/prime.sh")' true
  if [ -f "$QODERWORK_HOME/.qoderwork/skills/mnemon/SKILL.md" ]; then
    pass "qoderwork skill written" ""
  else
    fail "qoderwork skill written" "missing SKILL.md"
  fi
else
  fail "qoderwork settings.json written" "missing $QODERWORK_SETTINGS"
fi

CODEBUDDY_SETUP_DIR="$TESTDATA/setup_codebuddy"
mkdir -p "$CODEBUDDY_SETUP_DIR"

step "setup --target codebuddy --yes — accepted (installs skill + settings.json)"
OUT=$(cd "$CODEBUDDY_SETUP_DIR" && $M --data-dir "$CODEBUDDY_SETUP_DIR" setup --target codebuddy --yes 2>&1 || true)
assert_contains "codebuddy target accepted" "$OUT" "Skill"
CODEBUDDY_SETTINGS="$CODEBUDDY_SETUP_DIR/.codebuddy/settings.json"
if [ -f "$CODEBUDDY_SETTINGS" ]; then
  CBJSON="$(cat "$CODEBUDDY_SETTINGS")"
  assert_jq "codebuddy SessionStart prime hook" "$CBJSON" '.hooks.SessionStart[0].hooks[0].command | endswith("hooks/mnemon/prime.sh")' true
  assert_jq "codebuddy UserPromptSubmit remind hook" "$CBJSON" '.hooks.UserPromptSubmit[0].hooks[0].command | endswith("hooks/mnemon/user_prompt.sh")' true
  assert_jq "codebuddy Stop nudge hook" "$CBJSON" '.hooks.Stop[0].hooks[0].command | endswith("hooks/mnemon/stop.sh")' true
else
  fail "codebuddy settings.json written" "missing $CODEBUDDY_SETTINGS"
fi

step "setup --target bogus error mentions codebuddy"
OUT=$($M --data-dir "$CODEBUDDY_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions codebuddy" "$OUT" "codebuddy"

WORKBUDDY_SETUP_DIR="$TESTDATA/setup_workbuddy"
mkdir -p "$WORKBUDDY_SETUP_DIR"

step "setup --target workbuddy --yes — accepted (installs skill + settings.json)"
OUT=$(cd "$WORKBUDDY_SETUP_DIR" && $M --data-dir "$WORKBUDDY_SETUP_DIR" setup --target workbuddy --yes 2>&1 || true)
assert_contains "workbuddy target accepted" "$OUT" "Skill"
WORKBUDDY_SETTINGS="$WORKBUDDY_SETUP_DIR/.workbuddy/settings.json"
if [ -f "$WORKBUDDY_SETTINGS" ]; then
  WBJSON="$(cat "$WORKBUDDY_SETTINGS")"
  assert_jq "workbuddy SessionStart prime hook" "$WBJSON" '.hooks.SessionStart[0].hooks[0].command | endswith("hooks/mnemon/prime.sh")' true
  assert_jq "workbuddy UserPromptSubmit remind hook" "$WBJSON" '.hooks.UserPromptSubmit[0].hooks[0].command | endswith("hooks/mnemon/user_prompt.sh")' true
  assert_jq "workbuddy Stop nudge hook" "$WBJSON" '.hooks.Stop[0].hooks[0].command | endswith("hooks/mnemon/stop.sh")' true
else
  fail "workbuddy settings.json written" "missing $WORKBUDDY_SETTINGS"
fi

step "setup --target bogus error mentions workbuddy"
OUT=$($M --data-dir "$WORKBUDDY_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions workbuddy" "$OUT" "workbuddy"

step "setup eject shared JSON cleanup — removes generated Cursor files"
OUT=$(cd "$CURSOR_SETUP_DIR" && $M --data-dir "$CURSOR_SETUP_DIR" setup --eject --target cursor --yes 2>&1 || true)
assert_contains "cursor eject ran" "$OUT" "Removing Cursor integration"
assert_not_exists "cursor hooks config removed" "$CURSOR_HOOKS"
assert_not_exists "cursor skill removed" "$CURSOR_SETUP_DIR/.cursor/skills/mnemon/SKILL.md"

step "setup eject shared JSON cleanup — preserves unrelated Trae hooks"
TRAE_TMP="$TRAE_HOOKS.tmp"
jq '.hooks.SessionStart += [{"hooks":[{"type":"command","command":"/tmp/unrelated.sh"}]}]' "$TRAE_HOOKS" > "$TRAE_TMP"
mv "$TRAE_TMP" "$TRAE_HOOKS"
OUT=$(cd "$TRAE_SETUP_DIR" && $M --data-dir "$TRAE_SETUP_DIR" setup --eject --target trae --yes 2>&1 || true)
assert_contains "trae eject ran" "$OUT" "Removing Trae integration"
if [ -f "$TRAE_HOOKS" ]; then
  THJSON="$(cat "$TRAE_HOOKS")"
  assert_jq "trae unrelated hook preserved" "$THJSON" '.hooks.SessionStart[0].hooks[0].command' '/tmp/unrelated.sh'
  assert_not_contains "trae mnemon hooks removed" "$THJSON" "hooks/mnemon"
else
  fail "trae unrelated hook preserved" "missing $TRAE_HOOKS"
fi
assert_not_exists "trae skill removed" "$TRAE_SETUP_DIR/.trae/skills/mnemon/SKILL.md"

step "setup eject shared JSON cleanup — removes generated Qoder files"
OUT=$(cd "$QODER_SETUP_DIR" && $M --data-dir "$QODER_SETUP_DIR" setup --eject --target qoder --yes 2>&1 || true)
assert_contains "qoder eject ran" "$OUT" "Removing Qoder integration"
assert_not_exists "qoder settings removed" "$QODER_SETTINGS"
assert_not_exists "qoder skill removed" "$QODER_SETUP_DIR/.qoder/skills/mnemon/SKILL.md"

step "setup eject shared JSON cleanup — removes generated CodeBuddy files"
OUT=$(cd "$CODEBUDDY_SETUP_DIR" && $M --data-dir "$CODEBUDDY_SETUP_DIR" setup --eject --target codebuddy --yes 2>&1 || true)
assert_contains "codebuddy eject ran" "$OUT" "Removing CodeBuddy integration"
assert_not_exists "codebuddy settings removed" "$CODEBUDDY_SETTINGS"
assert_not_exists "codebuddy skill removed" "$CODEBUDDY_SETUP_DIR/.codebuddy/skills/mnemon/SKILL.md"

KIMI_HOME="$TESTDATA/setup_kimi_home"
mkdir -p "$KIMI_HOME"

step "setup --target kimi --yes — trims KIMI_CODE_HOME and installs native config"
OUT=$(KIMI_CODE_HOME="  $KIMI_HOME/.kimi-code  " $M --data-dir "$KIMI_HOME/.mnemon-data" setup --target kimi --yes 2>&1 || true)
assert_contains "kimi target accepted" "$OUT" "Skill"
assert_contains "kimi output shows config.toml" "$OUT" "config.toml"
KIMI_CONFIG="$KIMI_HOME/.kimi-code/config.toml"
if [ -f "$KIMI_CONFIG" ]; then
  KCFG="$(cat "$KIMI_CONFIG")"
  assert_contains "kimi config has [[hooks]]" "$KCFG" "[[hooks]]"
  assert_contains "kimi SessionStart event" "$KCFG" 'event = "SessionStart"'
  assert_contains "kimi UserPromptSubmit event" "$KCFG" 'event = "UserPromptSubmit"'
  assert_contains "kimi Stop event" "$KCFG" 'event = "Stop"'
  assert_contains "kimi prime hook command" "$KCFG" "prime.sh"
  assert_contains "kimi hook timeout" "$KCFG" "timeout = 10"
  if [ -f "$KIMI_HOME/.kimi-code/skills/mnemon/SKILL.md" ]; then
    pass "kimi skill written" ""
  else
    fail "kimi skill written" "missing SKILL.md"
  fi
else
  fail "kimi config.toml written" "missing $KIMI_CONFIG"
fi

step "setup --target bogus error mentions kimi"
OUT=$($M --data-dir "$KIMI_HOME/.mnemon-data" setup --target bogus 2>&1 || true)
assert_contains "error mentions kimi" "$OUT" "kimi"

OPENCODE_SETUP_DIR="$TESTDATA/setup_opencode"
mkdir -p "$OPENCODE_SETUP_DIR"

step "setup --target opencode --yes — accepted (installs skill + plugin + opencode.json)"
OUT=$(cd "$OPENCODE_SETUP_DIR" && $M --data-dir "$OPENCODE_SETUP_DIR" setup --target opencode --yes 2>&1 || true)
assert_contains "opencode target accepted" "$OUT" "Skill"
assert_contains "opencode output shows plugin" "$OUT" "Plugin"
if [ -f "$OPENCODE_SETUP_DIR/.opencode/skills/mnemon/SKILL.md" ]; then
  pass "opencode skill written" ""
else
  fail "opencode skill written" "missing SKILL.md"
fi
if [ -f "$OPENCODE_SETUP_DIR/.opencode/plugins/mnemon.js" ]; then
  pass "opencode plugin written" ""
else
  fail "opencode plugin written" "missing plugins/mnemon.js"
fi
OPENCODE_CONFIG="$OPENCODE_SETUP_DIR/opencode.json"
if [ -f "$OPENCODE_CONFIG" ]; then
  OCJSON="$(cat "$OPENCODE_CONFIG")"
  assert_jq "opencode schema set" "$OCJSON" '.["$schema"]' 'https://opencode.ai/config.json'
  assert_jq "opencode instruction registered" "$OCJSON" '.instructions[0] | endswith("guide.md")' true
else
  fail "opencode.json written" "missing $OPENCODE_CONFIG"
fi

step "setup --eject --target opencode --yes — removes mnemon files"
OUT=$(cd "$OPENCODE_SETUP_DIR" && $M --data-dir "$OPENCODE_SETUP_DIR" setup --eject --target opencode --yes 2>&1 || true)
assert_contains "opencode eject ran" "$OUT" "Removing OpenCode integration"
if [ -f "$OPENCODE_SETUP_DIR/.opencode/plugins/mnemon.js" ]; then
  fail "opencode plugin removed" "plugins/mnemon.js still present"
else
  pass "opencode plugin removed" ""
fi

step "setup --target bogus error mentions opencode"
OUT=$($M --data-dir "$OPENCODE_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions opencode" "$OUT" "opencode"

OPENCLAW_SETUP_DIR="$TESTDATA/setup_openclaw"
mkdir -p "$OPENCLAW_SETUP_DIR"

step "setup --target openclaw --yes — accepted (installs skill)"
OUT=$(cd "$OPENCLAW_SETUP_DIR" && $M --data-dir "$OPENCLAW_SETUP_DIR" setup --target openclaw --yes 2>&1 || true)
assert_contains "openclaw target accepted" "$OUT" "Skill"

step "openclaw handler.js has MNEMON_DATA_DIR prompt support"
HANDLER_JS="$OPENCLAW_SETUP_DIR/.openclaw/hooks/mnemon-prime/handler.js"
if [ -f "$HANDLER_JS" ]; then
  assert_contains "openclaw handler uses MNEMON_DATA_DIR" "$(cat "$HANDLER_JS")" "MNEMON_DATA_DIR"
else
  fail "openclaw handler.js exists" "(not found: $HANDLER_JS)"
fi

# ══════════════════════════════════════════════════════════════════════
banner "Setup: MNEMON_DATA_DIR prompt path"
# ══════════════════════════════════════════════════════════════════════

PROMPTDIR_TEST="$TESTDATA/setup_prompt_dir"
mkdir -p "$PROMPTDIR_TEST"

step "setup --target nanobot with MNEMON_DATA_DIR — output shows custom prompt path"
OUT=$(MNEMON_DATA_DIR="$PROMPTDIR_TEST" $M --data-dir "$TESTDATA/setup_prompt_dir_db" setup --target nanobot --yes 2>&1 || true)
assert_contains "prompt path reflects MNEMON_DATA_DIR" "$OUT" "$PROMPTDIR_TEST/prompt"

step "setup prompt files written under MNEMON_DATA_DIR"
if [ -f "$PROMPTDIR_TEST/prompt/guide.md" ]; then
  pass "guide.md under MNEMON_DATA_DIR" "(file exists)"
else
  fail "guide.md under MNEMON_DATA_DIR" "(file missing: $PROMPTDIR_TEST/prompt/guide.md)"
fi

# ══════════════════════════════════════════════════════════════════════
banner "Setup eject: markdown cleanup"
# ══════════════════════════════════════════════════════════════════════

EJECT_DIR="$TESTDATA/eject_test"
mkdir -p "$EJECT_DIR/.claude"

step "eject — removes mnemon block even when stale end-marker precedes start-marker"
# This tests the fix for: end_idx was searched from pos 0, so a <!-- mnemon:end -->
# fragment appearing BEFORE <!-- mnemon:start --> caused the wrong range to be found
# and the block was left intact.
cat > "$EJECT_DIR/CLAUDE.md" << 'MDEOF'
# My Project

Some text <!-- mnemon:end --> in passing.

<!-- mnemon:start -->
## Mnemon Memory Guidance
Instructions for agent.
<!-- mnemon:end -->

## Development Notes

Keep going.
MDEOF

(cd "$EJECT_DIR" && $M setup --eject --yes 2>&1 || true)
EJECT_MD=$(cat "$EJECT_DIR/CLAUDE.md" 2>/dev/null || echo "FILE_DELETED")
assert_not_contains "removed start marker" "$EJECT_MD" "mnemon:start"
assert_contains "preserved pre-block content" "$EJECT_MD" "My Project"
assert_contains "preserved post-block content" "$EJECT_MD" "Development Notes"

step "eject — no triple newlines after removing sandwiched block"
cat > "$EJECT_DIR/CLAUDE.md" << 'MDEOF'
# Header

Content before.

<!-- mnemon:start -->
Guidance.
<!-- mnemon:end -->

Content after.
MDEOF

(cd "$EJECT_DIR" && $M setup --eject --yes 2>&1 || true)
EJECT_MD2=$(cat "$EJECT_DIR/CLAUDE.md" 2>/dev/null || echo "FILE_DELETED")
# $(printf '\n\n\n') is stripped by command substitution; detect via awk instead
CONSEC_BLANKS=$(awk '/^$/{c++; if(c>=2){found=1;exit}} !/^$/{c=0} END{print found+0}' "$EJECT_DIR/CLAUDE.md" 2>/dev/null || echo "0")
if [ "$CONSEC_BLANKS" = "0" ]; then pass "no triple newlines" "(absent: consecutive blank lines)"; else fail "no triple newlines" "(should NOT contain: consecutive blank lines)"; fi
assert_contains "preserved header" "$EJECT_MD2" "Header"
assert_contains "preserved content" "$EJECT_MD2" "Content after"

# ══════════════════════════════════════════════════════════════════════
banner "Setup: Claude Code user-global config collision guard"
# ══════════════════════════════════════════════════════════════════════
# A project-local install run with cwd == $HOME makes "./.claude" the same
# directory as "~/.claude" (Claude Code's user-global config). Relative hook
# commands written there only resolve when the session cwd is $HOME, so the
# install must detect the collision and write absolute commands instead.

step "setup --target claude-code with cwd == \$HOME — writes absolute hook commands"
CLAUDE_HOME="$TESTDATA/claude_home_collision"
rm -rf "$CLAUDE_HOME" && mkdir -p "$CLAUDE_HOME"
(cd "$CLAUDE_HOME" && HOME="$CLAUDE_HOME" CLAUDE_CONFIG_DIR= $M --data-dir "$CLAUDE_HOME/.mnemon-data" setup --target claude-code --yes > /dev/null 2>&1 || true)
PRIME_CMD=$(jq -r '.hooks.SessionStart[0].hooks[0].command' "$CLAUDE_HOME/.claude/settings.json" 2>/dev/null || echo "")
case "$PRIME_CMD" in
  /*) pass "collision: SessionStart command is absolute" "($PRIME_CMD)" ;;
  *)  fail "collision: SessionStart command is absolute" "(expected absolute path, got: $PRIME_CMD)" ;;
esac

step "setup --target claude-code in a genuine project dir — keeps relative hook commands"
CLAUDE_PROJ="$TESTDATA/claude_proj_local"
CLAUDE_PROJ_HOME="$TESTDATA/claude_home_unrelated"
rm -rf "$CLAUDE_PROJ" "$CLAUDE_PROJ_HOME" && mkdir -p "$CLAUDE_PROJ" "$CLAUDE_PROJ_HOME"
(cd "$CLAUDE_PROJ" && HOME="$CLAUDE_PROJ_HOME" CLAUDE_CONFIG_DIR= $M --data-dir "$CLAUDE_PROJ/.mnemon-data" setup --target claude-code --yes > /dev/null 2>&1 || true)
PRIME_CMD2=$(jq -r '.hooks.SessionStart[0].hooks[0].command' "$CLAUDE_PROJ/.claude/settings.json" 2>/dev/null || echo "")
case "$PRIME_CMD2" in
  /*) fail "project-local: SessionStart command stays relative" "(expected relative path, got absolute: $PRIME_CMD2)" ;;
  *)  pass "project-local: SessionStart command stays relative" "($PRIME_CMD2)" ;;
esac

step "setup --target claude-code — symlinked \$HOME vs physical cwd still collides"
SYMBASE="$TESTDATA/claude_symlink_base"
rm -rf "$SYMBASE" && mkdir -p "$SYMBASE/realhome/.claude"
ln -s "$SYMBASE/realhome" "$SYMBASE/linkhome"
(cd "$SYMBASE/realhome" && HOME="$SYMBASE/linkhome" CLAUDE_CONFIG_DIR= $M --data-dir "$SYMBASE/realhome/.mnemon-data" setup --target claude-code --yes > /dev/null 2>&1 || true)
PRIME_CMD3=$(jq -r '.hooks.SessionStart[0].hooks[0].command' "$SYMBASE/realhome/.claude/settings.json" 2>/dev/null || echo "")
case "$PRIME_CMD3" in
  /*) pass "symlinked \$HOME: SessionStart command is absolute" "($PRIME_CMD3)" ;;
  *)  fail "symlinked \$HOME: SessionStart command is absolute" "(expected absolute path, got: $PRIME_CMD3)" ;;
esac

step "claude Stop hook keeps memory sub-agents as leaf writers (5d2e9c34)"
CLAUDE_LEAF="$TESTDATA/claude_leaf_writer"
rm -rf "$CLAUDE_LEAF" && mkdir -p "$CLAUDE_LEAF"
(cd "$CLAUDE_LEAF" && HOME="$CLAUDE_LEAF" CLAUDE_CONFIG_DIR= $M --data-dir "$CLAUDE_LEAF/.mnemon-data" setup --target claude-code --yes > /dev/null 2>&1 || true)
CLAUDE_STOP=$(cat "$CLAUDE_LEAF/.claude/hooks/mnemon/stop.sh" 2>/dev/null)
assert_contains "claude Stop branches on SubagentStop" "$CLAUDE_STOP" '"hook_event_name"'
assert_contains "claude Stop SubagentStop matcher" "$CLAUDE_STOP" 'SubagentStop'
assert_contains "claude Stop leaf-writer guidance" "$CLAUDE_STOP" 'do not spawn another sub-agent'

# ══════════════════════════════════════════════════════════════════════
banner "Embeddings: one-time float64 → float32 storage migration"
# ══════════════════════════════════════════════════════════════════════
# Legacy databases persisted embeddings as raw little-endian float64 blobs
# (8 bytes/dim). Current databases use float32 (4 bytes/dim — half the size,
# ample precision for cosine ranking). PRAGMA user_version gates a one-time,
# in-place rewrite of every legacy blob on first open of an old database;
# malformed or already-migrated blobs are left untouched rather than risk
# corrupting them.

step "legacy float64 embeddings rewritten to float32 on open; malformed blobs untouched"
EMBMIG_DIR="$TESTDATA/embed_float32_migrate"
rm -rf "$EMBMIG_DIR"
GOOD_ID=$(extract_id "$($M --data-dir "$EMBMIG_DIR" remember "legacy embedding fixture good" --cat fact)")
BAD_ID=$(extract_id "$($M --data-dir "$EMBMIG_DIR" remember "legacy embedding fixture malformed" --cat fact)")
EMBMIG_DB="$EMBMIG_DIR/data/default/mnemon.db"
# [1.5, -2.25] as little-endian float64 — upstream's own migration test fixture;
# 5 raw bytes is not a multiple of 8 and must survive the migration unchanged.
sqlite3 "$EMBMIG_DB" "UPDATE insights SET embedding = X'000000000000F83F00000000000002C0' WHERE id = '$GOOD_ID';
                      UPDATE insights SET embedding = X'0102030405' WHERE id = '$BAD_ID';
                      PRAGMA user_version = 0;"

$M --data-dir "$EMBMIG_DIR" status > /dev/null 2>&1 || true

GOOD_LEN=$(sqlite3 "$EMBMIG_DB" "SELECT length(embedding) FROM insights WHERE id = '$GOOD_ID'")
GOOD_HEX=$(sqlite3 "$EMBMIG_DB" "SELECT hex(embedding) FROM insights WHERE id = '$GOOD_ID'")
BAD_HEX=$(sqlite3 "$EMBMIG_DB" "SELECT hex(embedding) FROM insights WHERE id = '$BAD_ID'")
EMBMIG_USER_VERSION=$(sqlite3 "$EMBMIG_DB" "PRAGMA user_version")

case "$GOOD_LEN-$GOOD_HEX" in
  8-0000C03F000010C0) pass "legacy [1.5, -2.25] rewritten as 8-byte float32 LE blob" "($GOOD_HEX)" ;;
  *)                  fail "legacy [1.5, -2.25] rewritten as 8-byte float32 LE blob" "(len=$GOOD_LEN hex=$GOOD_HEX)" ;;
esac

case "$BAD_HEX" in
  0102030405) pass "malformed 5-byte blob left untouched by migration" "($BAD_HEX)" ;;
  *)          fail "malformed 5-byte blob left untouched by migration" "(got $BAD_HEX)" ;;
esac

case "$EMBMIG_USER_VERSION" in
  1) pass "user_version advanced to 1 despite malformed blob" "($EMBMIG_USER_VERSION)" ;;
  *) fail "user_version advanced to 1 despite malformed blob" "(got $EMBMIG_USER_VERSION)" ;;
esac

banner "Milestone 12: --embed-model Flag"
EMBEDMODEL_DIR="$TESTDATA/embed_model"
mkdir -p "$EMBEDMODEL_DIR"

step "--embed-model flag is accepted (no error)"
OUT=$($M --data-dir "$EMBEDMODEL_DIR" --embed-model nomic-embed-text embed --status 2>&1)
assert_contains "embed-model flag accepted" "$OUT" "ollama_available"

step "--embed-model overrides MNEMON_EMBED_MODEL env var"
OUT=$(MNEMON_EMBED_MODEL="env-model" $M --data-dir "$EMBEDMODEL_DIR" --embed-model "flag-model" embed --status 2>&1)
assert_contains "embed-model flag overrides env" "$OUT" "ollama_available"

banner "Milestone 14: Import Command"
IMPORT_DIR="$TESTDATA/import"
mkdir -p "$IMPORT_DIR"

step "import — dry-run validates draft without writing"
cat > "$IMPORT_DIR/draft_basic.json" << 'DRAFTEOF'
{
  "schema_version": "1",
  "source": "chat-export",
  "insights": [
    {
      "content": "User prefers concise answers in English.",
      "category": "preference",
      "importance": 4,
      "tags": ["ux"],
      "created_at": "2024-01-15T09:30:00Z"
    }
  ]
}
DRAFTEOF
OUT=$($M --data-dir "$IMPORT_DIR" import --dry-run "$IMPORT_DIR/draft_basic.json" 2>&1)
assert_contains "dry-run output" "$OUT" "Dry run"

step "import — basic import returns expected JSON fields"
OUT=$($M --data-dir "$IMPORT_DIR" import "$IMPORT_DIR/draft_basic.json" 2>&1)
assert_jq "imported count is 1"      "$OUT" '.imported'      '1'
assert_jq "updated count is 0"       "$OUT" '.updated'       '0'
assert_jq "skipped count is 0"       "$OUT" '.skipped'       '0'
assert_jq "errors count is 0"        "$OUT" '.errors'        '0'
assert_jq "edges_inserted is 0"      "$OUT" '.edges_inserted' '0'
assert_jq "results is an array"      "$OUT" '.results | type' 'array'
assert_jq "results[0].action added"  "$OUT" '.results[0].action' 'added'

step "import — explicit edge is inserted"
cat > "$IMPORT_DIR/draft_edges.json" << 'DRAFTEOF'
{
  "schema_version": "1",
  "insights": [
    {"content": "alpha insight for edge test", "category": "fact", "importance": 3},
    {"content": "beta insight for edge test",  "category": "fact", "importance": 3}
  ],
  "edges": [
    {"source_index": 0, "target_index": 1, "edge_type": "semantic", "weight": 0.8, "reason": "related topics"}
  ]
}
DRAFTEOF
OUT=$($M --data-dir "$IMPORT_DIR" import --no-diff "$IMPORT_DIR/draft_edges.json" 2>&1)
assert_jq "edges_inserted is 1" "$OUT" '.edges_inserted' '1'

step "import — bad schema_version is rejected"
cat > "$IMPORT_DIR/bad_schema.json" << 'DRAFTEOF'
{"schema_version": "99", "insights": [{"content": "test"}]}
DRAFTEOF
OUT=$($M --data-dir "$IMPORT_DIR" import "$IMPORT_DIR/bad_schema.json" 2>&1 || true)
assert_contains "schema version error" "$OUT" "schema_version"

step "import — empty insights array is rejected"
cat > "$IMPORT_DIR/empty_insights.json" << 'DRAFTEOF'
{"schema_version": "1", "insights": []}
DRAFTEOF
OUT=$($M --data-dir "$IMPORT_DIR" import "$IMPORT_DIR/empty_insights.json" 2>&1 || true)
assert_contains "empty insights error" "$OUT" "empty"

step "import — invalid category is rejected"
cat > "$IMPORT_DIR/bad_cat.json" << 'DRAFTEOF'
{"schema_version": "1", "insights": [{"content": "x", "category": "note"}]}
DRAFTEOF
OUT=$($M --data-dir "$IMPORT_DIR" import "$IMPORT_DIR/bad_cat.json" 2>&1 || true)
assert_contains "invalid category error" "$OUT" "category"

banner "Import keeps conflicting memories"
CONFDIR="$TESTDATA/import_conflict"
import_one() {
  jq -n --arg c "$1" '{schema_version: "1", insights: [{content: $c, importance: 5}]}' > "$CONFDIR/one.json"
  MNEMON_EMBED_ENDPOINT="http://127.0.0.1:1" $M --data-dir "$CONFDIR" import "$CONFDIR/one.json"
}
mkdir -p "$CONFDIR"
import_one "Production deployment supports Python services" > /dev/null
OUT=$(import_one "Production deployment no longer supports Python services")
assert_jq "conflicting import is added" "$OUT" '.results[0].action' 'added'
assert_jq "both sides of the conflict stay" "$($M --data-dir "$CONFDIR" status)" '.total_insights' '2'
OUT=$(import_one "Production deployment supports Python services")
assert_jq "exact duplicate is still skipped" "$OUT" '.results[0].action' 'skipped'

banner "Milestone 13: Privacy-Safe Memory Receipts"
RECEIPT_DIR="$TESTDATA/receipt"
mkdir -p "$RECEIPT_DIR"

step "receipt — empty oplog returns valid JSON receipt"
OUT=$($M --data-dir "$RECEIPT_DIR" receipt 2>&1)
assert_jq "receipt schema" "$OUT" '.schema' 'mnemon.memory.receipt.v1'
assert_jq "receipt privacy raw_detail_included false" "$OUT" '.privacy.raw_detail_included' 'false'
assert_jq "receipt count 0" "$OUT" '.count' '0'

step "receipt — after remember, receipt omits raw content"
$M --data-dir "$RECEIPT_DIR" remember "secret sauce recipe" --cat fact --imp 3 > /dev/null
OUT=$($M --data-dir "$RECEIPT_DIR" receipt 2>&1)
assert_jq "receipt count 1" "$OUT" '.count' '1'
assert_jq "receipt event name" "$OUT" '.events[0].event_name' 'mnemon.memory.operation.observed'
assert_jq "receipt no raw content" "$OUT" 'any(.events[]; has("content"))' 'false'
assert_jq "receipt has detail_present" "$OUT" '.events[0].detail_present' 'true'

step "receipt --limit controls max events"
OUT=$($M --data-dir "$RECEIPT_DIR" receipt --limit 1 2>&1)
assert_jq "receipt limit respected" "$OUT" '.events | length' '1'

# ══════════════════════════════════════════════════════════════════════
banner "Harness Event Seam: event emit command"
# ══════════════════════════════════════════════════════════════════════

EVENT_DIR="$TESTDATA/event_seam"
mkdir -p "$EVENT_DIR"

step "event emit — valid topic succeeds"
OUT=$($M event emit memory.hot_write_observed --root "$EVENT_DIR" --payload '{"k":"v"}' --correlation-id corr-1 --loop memory --host mnemon 2>&1)
assert_contains "event emit output has emitted" "$OUT" "emitted"
assert_contains "event emit output has path" "$OUT" "path:"

step "event emit — events.jsonl created under root"
EVENTS_FILE="$EVENT_DIR/.mnemon/events.jsonl"
if [ -f "$EVENTS_FILE" ]; then
  pass "events.jsonl exists" "(found: $EVENTS_FILE)"
else
  fail "events.jsonl exists" "(not found: $EVENTS_FILE)"
fi

step "event emit — events.jsonl has correct type"
assert_contains "events.jsonl type field" "$(cat "$EVENTS_FILE" 2>/dev/null)" '"memory.hot_write_observed"'

step "event emit — events.jsonl has correlation_id"
assert_contains "events.jsonl correlation_id" "$(cat "$EVENTS_FILE" 2>/dev/null)" '"corr-1"'

step "event emit — events.jsonl has schema_version 1"
assert_contains "events.jsonl schema_version" "$(cat "$EVENTS_FILE" 2>/dev/null)" '"schema_version":1'

step "event emit — invalid topic rejected"
OUT=$($M event emit not-a-valid-topic --root "$EVENT_DIR" 2>&1 || true)
assert_contains "invalid topic rejected" "$OUT" "lower-case dot-separated"

step "remember — no event emitted without MNEMON_HARNESS_EVENT_EMIT"
EVENT_DIR2="$TESTDATA/event_seam2"
mkdir -p "$EVENT_DIR2"
OUT=$(cd "$EVENT_DIR2" && $M --data-dir "$EVENT_DIR2" remember --no-diff "test memory" --cat fact 2>&1)
if [ -f "$EVENT_DIR2/.mnemon/events.jsonl" ]; then
  fail "no event without flag" "(events.jsonl should not exist)"
else
  pass "no event without flag" "(events.jsonl absent)"
fi

step "remember — event emitted with MNEMON_HARNESS_EVENT_EMIT=1"
EVENT_DIR3="$TESTDATA/event_seam3"
mkdir -p "$EVENT_DIR3"
EVENTS_LOG3="$EVENT_DIR3/remember_events.jsonl"
OUT=$(cd "$EVENT_DIR3" && MNEMON_HARNESS_EVENT_EMIT=1 MNEMON_HARNESS_EVENTLOG="$EVENTS_LOG3" $M --data-dir "$EVENT_DIR3" remember --no-diff "test memory event" --cat fact 2>&1)
if [ -f "$EVENTS_LOG3" ]; then
  assert_contains "remember event type" "$(cat "$EVENTS_LOG3")" '"memory.hot_write_observed"'
else
  fail "remember event emitted" "(events.jsonl not found: $EVENTS_LOG3)"
fi

# ══════════════════════════════════════════════════════════════════════
banner "Setup: Hermes Agent integration"
# ══════════════════════════════════════════════════════════════════════

HERMES_SETUP_DIR="$TESTDATA/setup_hermes"
mkdir -p "$HERMES_SETUP_DIR"

step "setup --target hermes --yes — accepted (installs skill)"
OUT=$(cd "$HERMES_SETUP_DIR" && HOME="$HERMES_SETUP_DIR" $M --data-dir "$HERMES_SETUP_DIR" setup --target hermes --yes 2>&1 || true)
assert_contains "hermes target accepted" "$OUT" "Skill"
assert_contains "hermes target shows config" "$OUT" "Setup complete"

step "hermes output shows skill path"
assert_contains "hermes skill path in output" "$OUT" "skills/mnemon/SKILL.md"

step "hermes output shows hooks path"
assert_contains "hermes hooks path in output" "$OUT" "config.yaml"

step "hermes hooks decode IO as utf-8 (38e2b40a)"
HERMES_HOME_DIR="$TESTDATA/setup_hermes_home"
mkdir -p "$HERMES_HOME_DIR"
HOME="$HERMES_HOME_DIR" $M --data-dir "$HERMES_HOME_DIR/.mnemon-data" setup --target hermes --yes > /dev/null 2>&1 || true
HERMES_REMIND=$(cat "$HERMES_HOME_DIR/.hermes/agent-hooks/mnemon/remind.sh" 2>/dev/null)
HERMES_NUDGE=$(cat "$HERMES_HOME_DIR/.hermes/agent-hooks/mnemon/nudge.sh" 2>/dev/null)
assert_contains "hermes remind reads payload utf-8" "$HERMES_REMIND" 'payload_path.read_text(encoding="utf-8")'
assert_contains "hermes remind reads state utf-8" "$HERMES_REMIND" 'path.read_text(encoding="utf-8").strip()'
assert_contains "hermes remind recall errors replace" "$HERMES_REMIND" 'errors="replace"'
assert_contains "hermes nudge reads payload utf-8" "$HERMES_NUDGE" 'read_text(encoding="utf-8")'

step "setup --target bogus error mentions hermes"
OUT=$($M --data-dir "$HERMES_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions hermes" "$OUT" "hermes"

# ══════════════════════════════════════════════════════════════════════
banner "Setup: Pi integration"
# ══════════════════════════════════════════════════════════════════════

PI_SETUP_DIR="$TESTDATA/setup_pi"
mkdir -p "$PI_SETUP_DIR"

step "setup --target pi --yes — accepted (installs skill)"
OUT=$(cd "$PI_SETUP_DIR" && $M --data-dir "$PI_SETUP_DIR" setup --target pi --yes 2>&1 || true)
assert_contains "pi target accepted" "$OUT" "Skill"

step "pi skill installed"
if [ -f "$PI_SETUP_DIR/.pi/skills/mnemon/SKILL.md" ]; then
  pass "pi SKILL.md exists" "(found)"
else
  fail "pi SKILL.md exists" "(not found: $PI_SETUP_DIR/.pi/skills/mnemon/SKILL.md)"
fi

step "pi extension installed"
if [ -f "$PI_SETUP_DIR/.pi/extensions/mnemon.ts" ]; then
  pass "pi mnemon.ts exists" "(found)"
else
  fail "pi mnemon.ts exists" "(not found: $PI_SETUP_DIR/.pi/extensions/mnemon.ts)"
fi

step "pi — global directory override and its own prompt files"
PI_HOME="$TESTDATA/setup_pi_home"
mkdir -p "$PI_HOME"
pi_global() { HOME="$PI_HOME" MNEMON_DATA_DIR="$PI_HOME/data" PI_CODING_AGENT_DIR="$1" CLAUDE_CONFIG_DIR= $M setup --target "$2" --yes --global 2>&1 || true; }
for override in "" "~/custom agent" "$PI_HOME/absolute agent"; do
  case "$override" in
    "") want="$PI_HOME/.pi/agent" ;;
    "~/"*) want="$PI_HOME/${override#\~/}" ;;
    *) want="$override" ;;
  esac
  pi_global "$override" pi > /dev/null
  assert_contains "pi global dir '$override'" "$(ls "$want/extensions" 2>&1)" "mnemon.ts"
done
pi_global "" claude-code > /dev/null
for pair in guide.md:claude/guide.md skill.md:claude/SKILL.md pi/guide.md:pi/guide.md pi/skill.md:pi/SKILL.md; do
  if cmp -s "$PI_HOME/data/prompt/${pair%%:*}" "$PROJECT_DIR/setup_assets/${pair##*:}"; then
    pass "prompt/${pair%%:*} matches its host" "(identical)"
  else
    fail "prompt/${pair%%:*} matches its host" "(differs from ${pair##*:})"
  fi
done

step "setup --target bogus error mentions pi"
OUT=$($M --data-dir "$PI_SETUP_DIR" setup --target bogus 2>&1 || true)
assert_contains "error mentions pi" "$OUT" "pi"

step "setup --target pi --eject --yes — removes integration"
OUT=$(cd "$PI_SETUP_DIR" && $M --data-dir "$PI_SETUP_DIR" setup --eject --target pi --yes 2>&1 || true)
assert_not_contains "pi SKILL.md removed" "$(ls "$PI_SETUP_DIR/.pi/skills/mnemon/" 2>/dev/null || echo 'removed')" "SKILL.md"

# ══════════════════════════════════════════════════════════════════════
banner "Setup: Alma integration"
# ══════════════════════════════════════════════════════════════════════

ALMA_HOME="$TESTDATA/setup_alma_home"
ALMA_DIR="$ALMA_HOME/.config/alma"
ALMA_BRIDGE="$ALMA_DIR/mnemon-bridge"
mkdir -p "$ALMA_HOME/bin" "$ALMA_DIR"
ln -s "$M" "$ALMA_HOME/bin/mnemon"
alma() { HOME="$ALMA_HOME" PATH="$ALMA_HOME/bin:$PATH" MNEMON_DATA_DIR="$ALMA_HOME/data" "$@" 2>&1; }
alma $M remember --no-diff "Alma hot index decision" --cat decision --imp 5 > /dev/null
cat > "$ALMA_DIR/hooks.json" <<'EOF'
{"version": 2, "hooks": {
  "app.ready": [{"matcher": ".*", "hooks": [{"command": "/keep/warmup.sh"}, {"command": "/old/mnemon-bridge/prime.sh"}]}],
  "tool.willExecute": [{"matcher": "^bash$", "hooks": [{"command": "/keep/audit.sh"}]}]}}
EOF
printf 'User notes\n' > "$ALMA_DIR/MEMORY.md"

step "global flags work after the command, and command names work as text"
ARGDIR="$TESTDATA/global_flags"
OUT=$($M remember --no-diff status is link --data-dir "$ARGDIR" --store other 2>&1 || true)
assert_jq "text made of command names is stored" "$OUT" '.content' 'status is link'
OUT=$($M status --store other --data-dir "$ARGDIR" --readonly 2>&1 || true)
assert_jq "status reads the store named after it" "$OUT" '.total_insights' '1'
OUT=$($M store create status --data-dir "$ARGDIR" 2>&1 || true)
assert_contains "store named like a command" "$OUT" 'status'
assert_not_contains "only store create ran" "$OUT" 'total_insights'
OUT=$($M gc --readonly --data-dir "$ARGDIR" --store other --keep x 2>&1 || true)
assert_contains "trailing --readonly still blocks writes" "$OUT" 'readonly'

step "setup --target alma --yes — installs skill, shim and hook"
OUT=$(alma $M setup --target alma --yes || true)
assert_contains "alma setup completes" "$OUT" "Setup complete!"
for pair in skills/mnemon/SKILL.md:SKILL.md mnemon-bridge/mem:mem.sh mnemon-bridge/prime.sh:prime.sh; do
  if cmp -s "$ALMA_DIR/${pair%%:*}" "$PROJECT_DIR/setup_assets/alma/${pair##*:}"; then
    pass "${pair%%:*} installed" "(identical)"
  else
    fail "${pair%%:*} installed" "(missing or differs)"
  fi
done
if [ -x "$ALMA_BRIDGE/mem" ] && [ -x "$ALMA_BRIDGE/prime.sh" ]; then
  pass "alma scripts are executable" ""
else
  fail "alma scripts are executable" ""
fi

step "setup --target alma — replaces only its own hooks, also on reinstall"
alma $M setup --target alma --yes > /dev/null || true
ALMA_HOOKS=$(cat "$ALMA_DIR/hooks.json" 2>/dev/null || echo '{}')
assert_jq "app.ready commands" "$ALMA_HOOKS" '[.hooks["app.ready"][].hooks[].command] | join(" ")' "/keep/warmup.sh $ALMA_BRIDGE/prime.sh"
assert_jq "alma hook entry" "$ALMA_HOOKS" '.hooks["app.ready"][1] | [.matcher, .hooks[0].timeout, .hooks[0].enabled] | map(tostring) | join(" ")' '.* 5000 true'
assert_jq "other events and version kept" "$ALMA_HOOKS" '[.version, .hooks["tool.willExecute"][0].hooks[0].command] | map(tostring) | join(" ")' '2 /keep/audit.sh'
if command -v sqlite3 >/dev/null 2>&1; then
  assert_contains "hot index seeded" "$(cat "$ALMA_DIR/MEMORY.md")" "Alma hot index decision"
fi

step "setup --eject --target alma — keeps user data"
printf 'User notes\n\n<!-- mnemon:begin -->\nblock\n<!-- mnemon:end -->\nMore notes\n' > "$ALMA_DIR/MEMORY.md"
echo draft > "$ALMA_BRIDGE/draft.md"
OUT=$(alma $M setup --eject --target alma --yes || true)
assert_contains "alma eject ran" "$OUT" "Removing Alma integration"
assert_jq "only the memory block is stripped" "$(jq -Rs . < "$ALMA_DIR/MEMORY.md")" '. | @json' '"User notes\n\nMore notes\n"'
assert_jq "user files stay in the bridge dir" "$(ls -A "$ALMA_BRIDGE" | jq -Rsc .)" '. | @json' '"draft.md\n"'
assert_jq "foreign hooks stay" "$(cat "$ALMA_DIR/hooks.json")" '[.hooks[][].hooks[].command] | join(" ")' '/keep/warmup.sh /keep/audit.sh'
assert_not_contains "alma skill removed" "$(ls "$ALMA_DIR")" "skills"

step "setup --eject --target alma — half a marker is an error, empty config is removed"
printf 'Notes\n<!-- mnemon:begin -->\n' > "$ALMA_DIR/MEMORY.md"
echo '{"version": 2}' > "$ALMA_DIR/hooks.json"
if OUT=$(alma $M setup --eject --target alma --yes); then
  fail "half marker fails the eject" "(exit 0)"
else
  pass "half marker fails the eject" "(nonzero exit)"
fi
assert_contains "half marker error" "$OUT" "malformed markers in $ALMA_DIR/MEMORY.md; left untouched"
assert_contains "half-marked file untouched" "$(cat "$ALMA_DIR/MEMORY.md")" "mnemon:begin"
if [ -e "$ALMA_DIR/hooks.json" ]; then fail "version-only hooks.json removed" "(still present)"; else pass "version-only hooks.json removed" ""; fi
printf '<!-- mnemon:begin -->\nx\n<!-- mnemon:end -->\n' > "$ALMA_DIR/MEMORY.md"
alma $M setup --eject --target alma --yes > /dev/null || true
if [ -e "$ALMA_DIR/MEMORY.md" ]; then fail "block-only MEMORY.md removed" "(still present)"; else pass "block-only MEMORY.md removed" ""; fi

# ══════════════════════════════════════════════════════════════════════
banner "Milestone 15: Index-Aware Entity Extraction (Fourth Path)"
# ══════════════════════════════════════════════════════════════════════

TESTDIR15="$TESTDATA/m15"
mkdir -p "$TESTDIR15"

step "index-aware: seed single-segment CamelCase via --entities"
# "Athena" is single-segment CamelCase — the default regex+dict paths skip it.
# Providing it explicitly seeds it into the entity index.
OUT=$($M --data-dir "$TESTDIR15" remember --no-diff "Athena is our internal project codename" --cat fact --imp 3 --entities "Athena")
echo -e "    ${DIM}entities (seeded): $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "seed insight contains Athena" "$OUT" '"Athena"'

step "index-aware: fourth path admits known entity on subsequent insight"
# "Athena" is now in the entity index. The indexed extractor should admit it
# via the fourth path (wide-cast capitalized token filter against known set).
OUT=$($M --data-dir "$TESTDIR15" remember --no-diff "Working on Athena today with some updates" --cat fact --imp 3)
echo -e "    ${DIM}entities (fourth-path): $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "fourth-path admits Athena" "$OUT" '"Athena"'

step "index-aware: unknown single-segment CamelCase not admitted"
# "Banana" is not in the entity index — the fourth path must NOT admit it.
OUT=$($M --data-dir "$TESTDIR15" remember --no-diff "Banana is a tasty fruit and Athena is great" --cat fact --imp 3)
echo -e "    ${DIM}entities (filter): $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_not_contains "Banana not admitted (not in index)" "$OUT" '"Banana"'
assert_contains "Athena still admitted" "$OUT" '"Athena"'

step "index-aware: lowercase known vocab admitted via fourth path B"
# Seed a lowercase project name via provided entities.
OUT=$($M --data-dir "$TESTDIR15" remember --no-diff "openclaw is the harness layer" --cat fact --imp 3 --entities "openclaw")
assert_contains "seed openclaw in index" "$OUT" '"openclaw"'
# Now a subsequent insight containing 'openclaw' should pick it up via tokenized scan.
OUT=$($M --data-dir "$TESTDIR15" remember --no-diff "see openclaw docs for integration" --cat fact --imp 3)
echo -e "    ${DIM}entities (lowercase fourth-path): $(echo "$OUT" | jq -c '.entities')${RESET}"
assert_contains "lowercase openclaw admitted" "$OUT" '"openclaw"'

# ── Report ────────────────────────────────────────────────────────────
echo ""
echo -e "${BOLD}${CYAN}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${RESET}"
echo -e "${BOLD}${CYAN}  Results${RESET}"
echo -e "${BOLD}${CYAN}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${RESET}"
echo ""
echo -e "  Total:  ${BOLD}$TOTAL${RESET}"
echo -e "  Passed: ${GREEN}${BOLD}$PASS${RESET}"
if [ "$FAIL" -gt 0 ]; then
  echo -e "  Failed: ${RED}${BOLD}$FAIL${RESET}"
fi
echo ""

# Cleanup ephemeral single-file build (Go harness); keep CMake output in build/
if [ -z "${MNEMON_TEST_BINARY:-}" ] && [ -f "$PROJECT_DIR/mnemon" ] && [ "$M" = "$PROJECT_DIR/mnemon" ]; then
  rm -f "$M"
fi
echo -e "  ${DIM}Test DBs preserved at: $TESTDATA/${RESET}"
echo -e "  ${DIM}Run 'rm -rf .testdata' (from project root) to clean up${RESET}"

if [ "$FAIL" -gt 0 ]; then
  echo -e "  ${RED}${BOLD}FAIL${RESET}"
  exit 1
else
  echo -e "  ${GREEN}${BOLD}ALL PASSED ✔${RESET}"
  exit 0
fi
