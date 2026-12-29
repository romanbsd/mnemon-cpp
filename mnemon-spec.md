# Mnemon — Drop-In Replacement Specification

> **Audience.** This document specifies the behavior an implementation must reproduce to be a drop-in replacement for the reference Go binary. It is fully self-contained: an implementer should not need to read the Go source. Language and library choices are deferred to the implementer; this spec pins only the externally observable contract and the algorithms that affect that contract.

---

## 1. Purpose & Drop-In Contract

Mnemon is a single-binary memory daemon for LLM agents. Reference implementation: Go, SQLite (WAL), no CGO, no external service required. This spec covers a re-implementation in any language (Rust and modern C++ are both viable targets).

**Drop-in means: an existing user can replace the upstream binary with the new one and observe no externally-visible difference.** Specifically:

1. **CLI compatibility** — every command, subcommand, flag (long and short), positional argument, exit-code convention, and stdout JSON shape matches §6.
2. **Schema compatibility** — the new binary opens existing `~/.mnemon/data/<store>/mnemon.db` files written by the Go binary without conversion, and writes back rows readable by the Go binary. Schema is pinned in §4.
3. **On-disk layout compatibility** — same path layout under `MNEMON_DATA_DIR` (default `~/.mnemon`), same `active` file format, same `prompt/` shared directory, same legacy migration target (§3).
4. **Hook/setup compatibility** — `mnemon setup` writes byte-identical hook scripts, skill files, plugin manifests, and `settings.json` blocks to the same target paths. `--eject` removes everything `setup` installed.

**Out of scope** (§15):
- New edge types, new categories, schema additions.
- Stable internal API or library bindings — the contract surface is the CLI and the on-disk files.
- Re-deriving the embedded assets (hook scripts, skills, guides). The implementer **copies these bytes verbatim** into `setup_assets/` (same tree as the reference monorepo’s `internal/memory/setup/assets/`). They are a fixed corpus, not specified inline here.

**Conformance test** (§13): `scripts/e2e_test.sh` in this project is the authoritative behavioral test. It must pass against the new binary (use `MNEMON_TEST_BINARY` to point at a prebuilt binary if needed).

---

## 2. System Overview

### 2.1 The LLM-Supervised Pattern

Mnemon does **not** embed an LLM. The host LLM (Claude Code, OpenClaw, etc.) is the supervisor: it decides what to remember, what to link, when to forget. The binary handles deterministic computation: storage, graph indexing, retrieval, lifecycle decay.

By default the binary needs **no API keys** and makes no network calls beyond an optional request to a local Ollama instance for embeddings (§8). Three model features exist and each is off or harmless until configured: embeddings (§8), entity extraction (§8.5) and the judge (§8.6). All of them fail open, and none is ever called while a SQL transaction is open.

It is a CLI that emits JSON. The one long-running command is `mnemon web` (§16), a read-only server on the loopback interface.

### 2.2 Five-Layer Architecture

```
Integration   hooks, skills, guides (assets embedded into the binary, copied to disk by `setup`)
CLI           command parsing, flag validation, JSON output
Engine        recall (intent + RRF + beam search + rerank), edge generators, diff/dedup
Storage       SQLite WAL, transactions, schema migration, oplog
External      model HTTP clients: embeddings, entity extraction, judge (all optional)
```

The implementer's module/crate boundaries should respect these layers. Engine code must not reach into CLI parsing; storage code must not reach into engine algorithms; model clients must never be called while a SQL transaction is held (§7.3, §7.6, §8).

### 2.3 Canonical Flows

**`remember <content>`:**

1. Validate content/category/importance/tags/entities (§6.2 limits).
2. Generate UUID v4. Capture `now = UTC RFC3339`.
3. **If an embedding provider is available** (§8.2): embed `<content>`. *This call must not hold a SQL transaction.*
4. **If `--no-diff` not set**: load all active insights and
   - compute the advisory `diff_suggestion` (§7.3): `ADD`, `DUPLICATE`, `CONFLICT` or `UPDATE`;
   - look for an active insight whose content is **byte-identical**. Only that skips the write: log `diff-skip`, emit `action: "skipped"` JSON, exit 0 without inserting.

   Every other suggestion still inserts a new row. Similarity cannot show that two facts share a subject and value, so the binary never replaces or drops a memory because of it. The caller merges, links (`supersedes`) or forgets deliberately.
5. **If an extraction model is configured and applies** (§8.5): ask it for entities, still outside the transaction.
6. **Begin transaction.**
   - Insert the new insight row.
   - If embedding present: write `embedding` blob.
   - Run edge engine (§7.4): resolve entities, then create temporal, entity, causal, semantic edges.
   - Update the `entities` field with the resolved entities.
   - Recompute and persist `effective_importance` (§7.7).
   - Run `AutoPrune` (§7.7.5), excluding the just-inserted ID.
   - Log `remember`.
   - **Commit.**
7. **Outside the transaction**, compute `semantic_candidates` and `causal_candidates` for the JSON response (read-only), and with `--judge` classify the semantic ones (§8.6).
8. Emit JSON (§6.2).

**`recall <query>`:**

1. If `--basic`: SQL `LIKE '%<query>%'` filter plus `--cat`/`--source`, ordered by `importance DESC, created_at DESC`. Record the read (§10.4) as `recall:basic`. Emit array.
2. Otherwise: intent-aware recall (§7.6).
   - Resolve intent (override or auto-detect).
   - Try to embed query (optional). If a provider is available but the embedding fails, warn on stderr and continue without vectors.
   - Extract entities from query (§7.2, including entities already known to the store).
   - Restrict to `--cat`/`--source` before ranking, when given.
   - Run RRF anchor selection (3 signals: keyword, vector if embeddings, time).
   - Beam-search from each anchor with intent-weighted edge transitions.
   - Multi-factor rerank (keyword, entity, similarity, graph); superseded insights are demoted.
   - For `WHY` intent: causal topological sort (Kahn's, ties by rank).
   - Hint `"sparse_results"` if results are < `limit/2`.
   - With `--judge`: drop results the judge scores below `--judge-min` (§8.6).
   - Record the read (§10.4) as `recall`, counting only returned insights.
   - Emit the response (§6.2).

---

## 3. On-Disk Layout & Migration

### 3.1 Layout

```
$MNEMON_DATA_DIR/                       (default: $HOME/.mnemon, /tmp/.mnemon if HOME unset)
├── active                              plain text: name of the active store + trailing "\n"
├── prompt/                             shared across stores
│   ├── guide.md                        behavioral guide (copied from upstream assets)
│   ├── skill.md                        skill definition (copied from upstream assets)
│   └── pi/                             Pi's own guide.md and skill.md
└── data/
    ├── default/                        always present (auto-created on first use)
    │   ├── mnemon.db                   SQLite database
    │   ├── mnemon.db-wal               (WAL mode sidecar, runtime)
    │   └── mnemon.db-shm               (WAL mode sidecar, runtime)
    └── <store-name>/                   additional named stores
        └── mnemon.db
```

### 3.2 Path Resolution

- `MNEMON_DATA_DIR` env var overrides default.
- Default = `$HOME/.mnemon`. If `$HOME` is unset and `os.UserHomeDir()`-equivalent fails, fall back to `/tmp/.mnemon`.
- Store directory = `<base>/data/<store>`.
- Active file path = `<base>/active`.
- Database file path = `<base>/data/<store>/mnemon.db`.

### 3.3 Legacy Migration (always run before opening a writable DB)

If `<base>/mnemon.db` exists *and* `<base>/data/default/mnemon.db` does **not** exist:

1. `mkdir -p <base>/data/default`.
2. Move `<base>/mnemon.db` → `<base>/data/default/mnemon.db`.
3. If `<base>/mnemon.db-wal` exists, move it to `<base>/data/default/mnemon.db-wal`.
4. If `<base>/mnemon.db-shm` exists, move it to `<base>/data/default/mnemon.db-shm`.
5. Print `mnemon: migrated database to <new path>` to stderr.

Idempotent: re-running on a migrated tree is a no-op. Read-only mode (`--readonly`) skips this.

### 3.4 Active File

- File contents: store name followed by a single `\n`. Trim whitespace on read.
- Empty or missing → resolve to `"default"`.
- Written with mode `0644`; parent directory created with `0755` if missing.

### 3.5 Store Name Validation

Regex (anchored): `^[a-zA-Z0-9][a-zA-Z0-9_-]*$`. Rejects names starting with `-` or `_`, names containing path separators, dots, spaces, or other punctuation.

---

## 4. SQLite Schema (authoritative)

### 4.1 Initial Schema

The implementation must execute the following on every `Open` against a writable database. All statements are `IF NOT EXISTS` so this is idempotent.

```sql
CREATE TABLE IF NOT EXISTS insights (
    id          TEXT PRIMARY KEY,
    content     TEXT NOT NULL,
    category    TEXT DEFAULT 'general',
    importance  INTEGER DEFAULT 3,
    tags        TEXT DEFAULT '[]',
    entities    TEXT DEFAULT '[]',
    source      TEXT DEFAULT 'user',
    access_count INTEGER DEFAULT 0,
    stored_at   TEXT,
    created_at  TEXT NOT NULL,
    updated_at  TEXT NOT NULL,
    deleted_at  TEXT
);

CREATE TABLE IF NOT EXISTS edges (
    source_id   TEXT NOT NULL,
    target_id   TEXT NOT NULL,
    edge_type   TEXT NOT NULL CHECK(edge_type IN ('temporal','semantic','causal','entity','supersedes')),
    weight      REAL DEFAULT 1.0,
    metadata    TEXT DEFAULT '{}',
    created_at  TEXT NOT NULL,
    PRIMARY KEY (source_id, target_id, edge_type),
    FOREIGN KEY (source_id) REFERENCES insights(id) ON DELETE CASCADE,
    FOREIGN KEY (target_id) REFERENCES insights(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_insights_category    ON insights(category);
CREATE INDEX IF NOT EXISTS idx_insights_deleted     ON insights(deleted_at);
CREATE INDEX IF NOT EXISTS idx_insights_active_created
    ON insights(deleted_at, created_at DESC) WHERE deleted_at IS NULL;
CREATE INDEX IF NOT EXISTS idx_insights_active_source_created
    ON insights(source, created_at) WHERE deleted_at IS NULL;
CREATE INDEX IF NOT EXISTS idx_insights_active_ranked
    ON insights(deleted_at, importance DESC, created_at DESC) WHERE deleted_at IS NULL;
DROP INDEX IF EXISTS idx_insights_importance;   -- replaced by the three above
DROP INDEX IF EXISTS idx_insights_created;
DROP INDEX IF EXISTS idx_insights_source;
CREATE INDEX IF NOT EXISTS idx_edges_type           ON edges(edge_type);
CREATE INDEX IF NOT EXISTS idx_edges_source_type    ON edges(source_id, edge_type);
CREATE INDEX IF NOT EXISTS idx_edges_target_type    ON edges(target_id, edge_type);

CREATE TABLE IF NOT EXISTS oplog (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    operation   TEXT NOT NULL,
    insight_id  TEXT,
    detail      TEXT DEFAULT '',
    created_at  TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_oplog_created ON oplog(created_at);
```

### 4.2 Additive Migrations (run after the initial schema, in order)

These were added in successive upstream versions. The implementation must apply them on every `Open`. Each `ALTER TABLE ADD COLUMN` may report "duplicate column name"; that error is to be ignored, all other errors propagated.

```sql
ALTER TABLE insights ADD COLUMN last_accessed_at      TEXT;
ALTER TABLE insights ADD COLUMN embedding             BLOB;
ALTER TABLE insights ADD COLUMN effective_importance  REAL DEFAULT 0.5;

ALTER TABLE insights ADD COLUMN stored_at TEXT;
UPDATE insights SET stored_at = created_at WHERE stored_at IS NULL OR stored_at = '';

CREATE TRIGGER IF NOT EXISTS set_insight_stored_at
AFTER INSERT ON insights
WHEN NEW.stored_at IS NULL OR NEW.stored_at = ''
BEGIN
    UPDATE insights SET stored_at = strftime('%Y-%m-%dT%H:%M:%SZ', 'now') WHERE id = NEW.id;
END;

CREATE INDEX IF NOT EXISTS idx_insights_stored ON insights(stored_at);
CREATE INDEX IF NOT EXISTS idx_insights_effective_imp ON insights(effective_importance);
CREATE INDEX IF NOT EXISTS idx_prune_candidates ON insights(deleted_at, importance, access_count, effective_importance);
CREATE INDEX IF NOT EXISTS idx_prune_age_candidates ON insights(deleted_at, importance, access_count, stored_at, effective_importance);

-- after the edge-type migration (§4.3), because a table rebuild drops indexes
CREATE INDEX IF NOT EXISTS idx_edges_source_cover ON edges(source_id, target_id, edge_type, weight);
CREATE INDEX IF NOT EXISTS idx_edges_target_cover ON edges(target_id, source_id, edge_type, weight);
CREATE INDEX IF NOT EXISTS idx_edges_supersedes   ON edges(target_id, source_id) WHERE edge_type = 'supersedes';
DROP INDEX IF EXISTS idx_edges_source;   -- replaced by the covering indexes
DROP INDEX IF EXISTS idx_edges_target;
```

`stored_at` is when a row entered this store. It differs from `created_at` for backdated imports and drives the auto-prune grace period (§7.7.5). The trigger covers other writers that omit the column.

### 4.3 Edge-Type Migration

Older databases allowed `edge_type = 'narrative'` or lacked `'supersedes'`. SQLite cannot alter a CHECK in place, so one rebuild fixes both:

1. `PRAGMA foreign_keys=OFF` (outside any transaction; it is a no-op inside one). Restore it to `ON` afterwards, on failure too.
2. For each of `supersedes` and `narrative`, probe whether the CHECK admits it: insert a row with random endpoint IDs inside a transaction that is always rolled back. Only an `SQLITE_CONSTRAINT_CHECK` failure means "not admitted". Any other failure (trigger, lock, I/O) aborts the open.
3. If `narrative` is admitted or `supersedes` is not, in one transaction: delete `narrative` edges, rename `edges` to `edges_old`, create `edges` as in §4.1, copy every row (orphaned edges included), drop `edges_old`, and recreate the three `edges` indexes from §4.1.

### 4.4 Narrative-Category Cleanup

Detect with `SELECT COUNT(*) FROM insights WHERE category = 'narrative' AND deleted_at IS NULL`. If non-zero:

```sql
UPDATE insights SET deleted_at = datetime('now')
WHERE category = 'narrative' AND deleted_at IS NULL;
```

(Skip the `UPDATE` when count is zero — avoids unnecessary writes.)

### 4.5 Open Pragmas

**Read-write open:**
```
journal_mode = WAL
foreign_keys = ON
busy_timeout = 5000 ms
```
Single open connection (the equivalent of `MaxOpenConns=1` in Go). SQLite is a single-writer engine; running multiple writers from one process produces lock contention without parallelism gain.

**Read-only open** (`--readonly`): URI `file://<path>?mode=ro&immutable=1`, plus `foreign_keys = ON`.

`immutable=1` means SQLite reads only the main database file and creates no WAL/SHM sidecars, so a read-only mount works. Data that exists only in an uncheckpointed WAL may not be visible. Reject the open if the file does not exist (do not auto-create in read-only mode).

**Live read-only open** (`mnemon web` only): see §16.2.

---

## 5. Data Model

### 5.1 Insight

| Field | Type | JSON key | Storage |
|---|---|---|---|
| ID | UUID v4 string (lowercase hex with hyphens, RFC 4122 §4.4 random) | `id` | `TEXT PRIMARY KEY` |
| Content | string, ≤ 8000 chars | `content` | `TEXT NOT NULL` |
| Category | enum: `preference \| decision \| fact \| insight \| context \| general` | `category` | `TEXT` |
| Importance | int 1..5 | `importance` | `INTEGER` |
| Tags | array of strings, each ≤ 100 chars, ≤ 20 items | `tags` | `TEXT` (JSON-encoded array) |
| Entities | array of strings, each ≤ 200 chars, ≤ 50 items | `entities` | `TEXT` (JSON-encoded array) |
| Source | string, no enum constraint at storage level (CLI defaults to `user`/`agent`/`external`) | `source` | `TEXT` |
| AccessCount | int, default 0 | `access_count` | `INTEGER` |
| CreatedAt | RFC 3339 UTC | `created_at` | `TEXT` |
| UpdatedAt | RFC 3339 UTC | `updated_at` | `TEXT` |
| DeletedAt | RFC 3339 UTC, nullable | `deleted_at` (omitted if null) | `TEXT NULL` |
| LastAccessedAt | RFC 3339 UTC, nullable; falls back to `CreatedAt` when null | not in standard JSON | `TEXT NULL` |
| Embedding | float32 vector, nullable | not in standard JSON | `BLOB` (see §5.4) |
| StoredAt | RFC 3339 UTC, set on insert | not in standard JSON | `TEXT` |
| EffectiveImportance | float, default 0.5 | not in standard `Insight` JSON; surfaced in `gc` and `remember` | `REAL` |

**`tags` and `entities`** are stored as JSON arrays of strings. On insert, an empty list is stored as the literal `"[]"` (never NULL). On read, a NULL or unparseable value yields an empty list.

**Timestamps** are RFC 3339 with explicit timezone offset, always UTC (e.g. `2026-05-10T12:34:56Z`). The implementation must serialize using the equivalent of Go's `time.RFC3339` format and parse the same.

### 5.2 Categories

```
preference   — user preference
decision     — architectural/technical decision
fact         — objective fact
insight      — reasoning conclusion
context      — project context
general      — fallback
```

Validation: any other value passed to `--cat` produces error `invalid category "<x>"; valid: preference, decision, fact, insight, context, general` and exit code non-zero.

### 5.3 Edge

| Field | Type | JSON key | Storage |
|---|---|---|---|
| SourceID | UUID string | `source_id` | `TEXT` (FK insights.id) |
| TargetID | UUID string | `target_id` | `TEXT` (FK insights.id) |
| EdgeType | enum: `temporal \| semantic \| causal \| entity \| supersedes` | `edge_type` | `TEXT` (CHECK constrained) |
| Weight | float 0..1 | `weight` | `REAL` |
| Metadata | map<string,string> | `metadata` | `TEXT` (JSON-encoded object) |
| CreatedAt | RFC 3339 UTC | `created_at` | `TEXT` |

**Composite PK**: `(source_id, target_id, edge_type)`. `INSERT OR REPLACE` semantics for upsert.

**`supersedes`** is directed: the source replaces the target. It is an authority claim, not a similarity signal, so it is never mirrored (§6.2 `link`), and an insight cannot supersede itself: inserting such an edge is an error. `mnemon link` and the automatic generators store the other four types in both directions, except `causal` edges created automatically (§7.4.3). `mnemon import` stores each edge of a draft once, as listed.

**`metadata`** is a flat string→string map. Common keys: `sub_type` (e.g. `"backbone"`, `"proximity"`, `"causes"`, `"enables"`, `"prevents"`), `direction` (`"precedes"`/`"succeeds"`), `created_by` (`"auto"`, `"claude"`), `cosine`, `overlap`, `entity`, `hours_diff`, `reason`, `via` (§5.6). Empty `metadata` serializes as `"{}"`.

### 5.4 Embedding Blob Format

```
Encoding: little-endian sequence of IEEE 754 binary32 values
Length:   N * 4 bytes for an N-dimensional vector
NULL:     no embedding present
```

Serialize: for each `f32` in the vector, write 4 little-endian bytes. Deserialize: if `len(blob) % 4 != 0` or `len(blob) == 0`, treat as missing (return null). Otherwise slice into `f32`s. There is intentionally no per-blob header — the database migration marker (below) makes decoding unambiguous.

Vector dimensionality is determined by the embedding model (default 768 for `nomic-embed-text`). The schema does not validate dimensions — vectors of mismatched length are simply incompatible for cosine similarity (which returns 0 in that case, §7.3).

**Migration from float64.** Older databases persisted embeddings as raw little-endian binary64 blobs (`N * 8` bytes). On every writable open, `migrate()` checks `PRAGMA user_version`: databases below `1` have each non-null `embedding` blob decoded as legacy binary64, validated for plausibility (finite, magnitude ≤ `1e6` — guards against misreading an already-migrated binary32 blob as binary64, which yields NaN/Inf/extreme values with overwhelming probability), re-encoded as binary32, and written back inside one transaction; `user_version` is then set to `1`. A blob that fails to parse as a plausible legacy vector (wrong length, or implausible decoded values) is left untouched and logged to stderr — aborting the whole migration over one bad row would permanently block the database from opening. New databases and already-migrated databases (`user_version >= 1`) write binary32 directly.

### 5.5 UUID Format

Standard RFC 4122 v4 (random), formatted as 36 chars: `xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx` where `y ∈ {8,9,a,b}`, all hex lowercase. Existing databases were written with `github.com/google/uuid` defaults — the implementation must use the same canonical formatting (lowercase, hyphenated, no `urn:uuid:` prefix).

### 5.6 Soft Delete

`deleted_at` is the soft-delete tombstone. Conventions:

- All read paths filter `WHERE deleted_at IS NULL` unless explicitly fetching deleted rows.
- Soft-deleting an insight and removing its edges happen in one transaction.
- Before its edges are removed, whatever superseded the insight takes over what the insight had superseded, so dropping the middle of a chain of corrections does not bring the oldest version back. For each pair `newer → node → older` insert `newer → older` with type `supersedes`, the smaller of the two weights and metadata `{created_by:"auto", via:"<node>"}`. Skip pairs where `newer = older`, and keep an existing direct edge unchanged (`ON CONFLICT DO NOTHING`).
- Then `DELETE FROM edges WHERE source_id = ? OR target_id = ?` — soft delete on a node means hard delete on its edges. The intent is that edges to dead nodes are never traversed.
- The FK `ON DELETE CASCADE` on `edges` is a defense-in-depth: it triggers only when an `insights` row is hard-deleted (which the application code never does).

---

## 6. CLI Surface

### 6.1 Global Flags

Available on every command:

| Flag | Default | Behavior |
|---|---|---|
| `--data-dir <path>` | `$MNEMON_DATA_DIR` or `$HOME/.mnemon` | base data directory |
| `--store <name>` | (auto, see §9) | named memory store (overrides env and `active` file) |
| `--readonly` | `false` | open an immutable snapshot (§4.5); commands that write are refused |
| `--embed-model <name>` | `$MNEMON_EMBED_MODEL` or `nomic-embed-text` | embedding model |
| `--version` / `-v` | | print version and exit 0 |
| `--help` / `-h` | | print command help and exit 0 |

Global flags may come before or after the command (`mnemon status --store work`). A positional argument that happens to equal a command name is an argument, not a command: `mnemon remember status is link` stores `status is link`.

With `--readonly`, writing commands fail with `<action> is unavailable with --readonly: database writes are disabled`. Reads work but record nothing.

A `--limit` below 1 is an error: `--limit must be at least 1, got <n>`.

**Help text** is generated from the command tree; minor wording differences from upstream are acceptable so long as flag names, defaults, and value formats match.

**Exit codes**: `0` on success; non-zero on any error (Go's `os.Exit(1)`-on-error pattern). The exact non-zero value is not contractually pinned — only "0 vs non-zero" matters for `e2e_test.sh`.

**Error output**: writes `<error-message>\n` to stderr and exits non-zero. Output to stdout on the success path is the only thing the test harness inspects with `jq`.

### 6.2 Commands

#### `mnemon remember <content...>`

Stores a new insight. `content` is the concatenation of all positional args separated by single spaces.

| Flag | Default | Validation |
|---|---|---|
| `--cat` | `general` | one of the six categories (§5.2) |
| `--imp` | `3` | integer 1..5 |
| `--tags` | `""` | comma-separated; each tag ≤ 100 chars; ≤ 20 tags |
| `--entities` | `""` | comma-separated; each ≤ 200 chars; ≤ 50 entries |
| `--source` | `user` | free text, conventionally `user`/`agent`/`external` |
| `--entity-mode` | `merge` | `merge` (given plus extracted), `provided` (given only), `auto` (extracted only) |
| `--no-diff` | `false` | skip the diff and the exact-duplicate check; always inserts, `diff_suggestion` is `ADD` |
| `--judge` | `false` | classify semantic candidates (§8.6) |

**Length error**: content > 8000 bytes → `content too long (<n> chars, max 8000); consider chunking into multiple remember calls`. Exit non-zero.

**JSON output, `action=skipped`** (an active insight has byte-identical content):

```json
{
  "id": "<new-uuid-that-was-not-inserted>",
  "content": "<input content>",
  "action": "skipped",
  "diff_suggestion": "DUPLICATE",
  "replaced_id": "<existing-id>"
}
```

**JSON output, `action=added`:**

```json
{
  "id": "<uuid>",
  "content": "<content>",
  "category": "<category>",
  "importance": <int>,
  "tags": ["..."],
  "entities": ["..."],
  "action": "added",
  "diff_suggestion": "ADD" | "DUPLICATE" | "CONFLICT" | "UPDATE",   // advisory, §7.3
  "created_at": "<RFC3339>",
  "edges_created": {
    "temporal": <int>,
    "entity":   <int>,
    "causal":   <int>,
    "semantic": <int>
  },
  "semantic_candidates": [
    { "id": "...", "content": "...", "category": "...",
      "similarity": 0.0, "auto_linked": false,
      "judgment": { "relation": "supersedes", "probability": 0.877 } }   // only with --judge
  ],
  "causal_candidates": [
    { "id": "...", "content": "...", "category": "...",
      "hop": 1, "via_edge": "entity",
      "causal_signal": "because", "suggested_sub_type": "causes" }
  ],
  "embedded": <bool>,
  "effective_importance": <float>,
  "auto_pruned": <int>,
  "auto_pruned_ids": ["..."]
}
```

JSON serializer must indent with two spaces and emit a trailing newline (matches `json.NewEncoder(os.Stdout).SetIndent("", "  ").Encode(...)`). All other commands use the same encoder, except the single-line output of `--brief` and `triage`.

`semantic_candidates` and `causal_candidates` are always present as arrays (never null); `[]` when empty.

#### `mnemon recall <query...>`

| Flag | Default | Notes |
|---|---|---|
| `--cat` | `""` | keep only this category, in both modes |
| `--source` | `""` | keep only this source, in both modes |
| `--limit` | `10` | max results |
| `--basic` | `false` | use SQL LIKE matching instead of intent-aware recall |
| `--intent` | `""` | override intent: `WHY`, `WHEN`, `ENTITY`, `GENERAL` |
| `--verbose` | `false` | full insight objects, signals and `meta` |
| `--brief` | `false` | short excerpts on one line; not with `--verbose` |
| `--excerpt-chars` | `240` | excerpt length for `--brief`, at least 1 |
| `--judge` | `false` | drop results judged irrelevant (§8.6); ignored with a warning in `--basic` mode |
| `--judge-min` | `0.5` | minimum judged relevance, 0..1 |
| `--smart` | (hidden, deprecated, no-op) | accepted for backward compat; not advertised |

**Basic mode** (`--basic`) output is a JSON array of `Insight` objects, ordered `importance DESC, created_at DESC`, limited to `--limit`. SQL: `WHERE deleted_at IS NULL AND content LIKE '%<query>%' [AND category = ?] [AND source = ?]`.

**Smart mode** (default) output:

```json
{
  "results": [
    {
      "id": "...", "content": "...", "category": "...", "importance": <int>,
      "intent":      "WHY" | "WHEN" | "ENTITY" | "GENERAL",
      "matched_via": "keyword" | "vector" | "time" | "hybrid" | "<edge-type>",
      "confidence":  "low" | "medium" | "high",   // score < 0.25, < 0.6, else
      "score":       <float, 3 decimals>,
      "superseded":  true,                        // omitted when false
      "relevance":   <float, 3 decimals>          // only when judged
    }
  ],
  "hint": "sparse_results"                        // omitted when empty
}
```

**`--verbose`** output:

```json
{
  "results": [
    {
      "insight": { /* full Insight object */ },
      "score":   <float>,
      "intent":  "...",
      "via":     "...",
      "signals": { "keyword": <float>, "entity": <float>, "similarity": <float>, "graph": <float> },
      "superseded": true,                         // omitted when false
      "relevance":  <float, 3 decimals>           // only when judged
    }
  ],
  "meta": {
    "intent":        "WHY" | "WHEN" | "ENTITY" | "GENERAL",
    "intent_source": "auto" | "override",
    "anchor_count":  <int>,
    "traversed":     <int>,
    "hint":          "sparse_results"             // omitted when empty
  }
}
```

**`--brief`** output (also for `--basic` and `search`), on one line:

```json
{"results":[{"id":"...","excerpt":"...","category":"...","score":0.42,"confidence":"medium","superseded":true}],"hint":"sparse_results","detail_command":"mnemon show <id>"}
```

An excerpt has its whitespace collapsed to single spaces and is cut to `--excerpt-chars` characters, the last being `…`. `score` and `confidence` are absent in `--basic` mode, `confidence` is absent for `search`, `relevance` appears when judged, and `detail_command` is absent when there are no results.

Both modes record the read (§10.4).

#### `mnemon search <query...>`

Token-scored keyword search (no graph traversal).

| Flag | Default |
|---|---|
| `--limit` | `10` |

Also accepts `--brief` and `--excerpt-chars` as in `recall`.

Output: JSON array of `{id, content, category, importance, tags, score}`. Score = `|intersection(query_tokens, content_tokens)| / |query_tokens|` (§7.1). Sort by score desc; tie-break by importance desc.

#### `mnemon show <id>`

Print one full `Insight` object. Records the read as `show`. Error if missing or deleted: `insight <id> not found`.

#### `mnemon triage <id...>`

Suggest which recalled insights to include, by comparing their stored embeddings with examples the caller labeled. It calls no model and records nothing.

| Flag | Default | Validation |
|---|---|---|
| `--used <id>` | | repeatable; at least one |
| `--skipped <id>` | | repeatable; at least one |
| `--min-similarity` | `0.85` | in (0, 1] |
| `--min-margin` | `0.05` | in [0, 2] |

1 to 128 candidates, at most 128 examples, and all IDs distinct and nonempty. All rows are read as one snapshot. An example that cannot be compared is an error, `invalid triage example "<id>": <reason>`, because losing one side would bias every result.

For each candidate, take the most similar example on each side (first listed wins ties). Output, on one line:

```json
{"results":[{"id":"...","decision":"include","used":{"id":"...","similarity":0.97},"skipped":{"id":"...","similarity":0.41}}]}
```

`decision` is `include`, `skip` or `abstain`. An abstention has a `reason`: `unavailable`, `superseded`, `no_embedding`, `invalid_embedding`, `dimension_mismatch` (these omit `used`/`skipped`), `no_support` (the better similarity is below the minimum) or `ambiguous` (the margin is below the minimum, or a tie). Comparisons allow a roundoff of 1e-12.

#### `mnemon link <source_id> <target_id>`

| Flag | Default | Validation |
|---|---|---|
| `--type` | `semantic` | one of `temporal`, `semantic`, `causal`, `entity`, `supersedes` |
| `--weight` | `0.5` | float 0..1 |
| `--meta` | `""` | optional JSON object string; merged into edge metadata |

Validates both IDs reference active insights. Creates `(source→target)` and, for every type except `supersedes`, the mirrored `(target→source)`, with the given type, weight and metadata (forced `created_by: "claude"`). For `supersedes` the source is the newer insight; a self-link is an error.

Output:
```json
{
  "status":    "linked",
  "source_id": "...",
  "target_id": "...",
  "edge_type": "...",
  "weight":    0.5,
  "metadata":  { "created_by": "claude", ... }
}
```

#### `mnemon related <id>`

| Flag | Default | Validation |
|---|---|---|
| `--edge` | `""` | filter by edge type (empty = all) |
| `--depth` | `2` | max BFS depth |

BFS from `<id>` over active nodes only, optionally filtered by edge type (§7.4 BFS rules). Output: JSON array of `{id, content, category, importance, depth, via_edge_type}`.

#### `mnemon forget <id>`

Soft-delete the insight (sets `deleted_at`, removes its edges). Output:
```json
{ "id": "...", "status": "deleted", "message": "Insight soft-deleted successfully" }
```
Error if ID missing or already deleted. Links around the insight are kept as described in §5.6.

#### `mnemon gc`

| Flag | Default |
|---|---|
| `--threshold` | `0.5` |
| `--limit` | `20` |
| `--keep <id>` | `""` |
| `--compact` | `false` |

**Compact mode** (`--compact`): rewrite the database file with `VACUUM`, which speeds up cold recalls. Log `gc_compact`. Output `{"status":"compacted","bytes_before":<int>,"bytes_after":<int>}`. Takes precedence over `--keep`.

**Keep mode** (when `--keep` is set): boost the insight's `access_count` by 3, refresh `last_accessed_at` and `updated_at`, recompute `effective_importance`. Log `gc_keep`. Output:
```json
{
  "status": "retained",
  "id": "<id>",
  "content": "<content>",
  "new_access": <int>,
  "effective_importance": <float>,
  "immune": <bool>
}
```

**Suggest mode** (default): compute fresh `effective_importance` for all active insights (and persist them in a single transaction; failures are warnings, not fatal). Return non-immune insights with `EI < threshold`, sorted by EI ascending, capped to `--limit`. Output:
```json
{
  "total_insights":   <int>,
  "threshold":        <float>,
  "candidates_found": <int>,
  "candidates": [
    {
      "insight":              { /* Insight */ },
      "effective_importance": <float>,
      "days_since_access":    <float>,
      "edge_count":           <int>,
      "immune":               false
    }
  ],
  "max_insights": 1000,                 // the configured cap; 0 = none (§7.7.5)
  "actions": {
    "purge": "mnemon forget <id>",
    "keep":  "mnemon gc --keep <id>"
  }
}
```

#### `mnemon embed [<id>]`

| Flag | Default |
|---|---|
| `--all` | `false` |
| `--status` | `false` |

**`--status` mode** (no DB writes):
```json
{
  "total_insights":  <int>,
  "embedded":        <int>,
  "coverage":        "<int>%",          // "0%" when total=0
  "embedding_available": <bool>,        // the configured model returned a vector
  "ollama_available": <bool>,           // the provider answered discovery (§8.2)
  "protocol":        "ollama" | "openai",
  "model":           "nomic-embed-text"
}
```
The two availability fields differ when the server runs but the model is missing. Only this command pays for the extra probe.

Coverage is formatted as `"<n>%"` where `n = round(embedded / max(total,1) * 100)`.

**Single-insight mode** (positional `<id>`): embed the insight's content via Ollama, store the blob. Errors if no provider is available (§8.4). Output:
```json
{ "status":"embedded", "id":"<id>", "dimension": <int>, "model":"<name>" }
```

**`--all` (backfill)**: iterate active insights with NULL embedding, embed each, store. Continue past per-row errors. Output:
```json
{ "status":"backfill_complete", "succeeded": <int>, "failed": <int>, "model":"<name>" }
```
If no rows missing embeddings:
```json
{ "status":"complete", "message":"all insights already have embeddings" }
```

If neither `--all`, `--status`, nor `<id>` given: error `specify --all to backfill, --status to check coverage, or provide an insight ID`.

#### `mnemon viz`

| Flag | Default |
|---|---|
| `--format` | `dot` (one of `dot`, `html`) |
| `-o`, `--output` | `-` (stdout) |

Output rules in §11.

#### `mnemon status`

```json
{
  "total_insights":   <int>,
  "deleted_insights": <int>,
  "by_category":      { "<cat>": <int>, ... },
  "edge_count":       <int>,
  "top_entities":     [ { "entity":"<name>", "count": <int> }, ... ],   // top 20 by distinct insights
  "oplog_count":      <int>,
  "db_path":          "<absolute path>",
  "db_size_bytes":    <int>
}
```

`top_entities` is queried via SQLite's `json_each` over `insights.entities`:
```sql
SELECT je.value, COUNT(DISTINCT i.id) AS cnt
FROM insights i, json_each(i.entities) je
WHERE i.deleted_at IS NULL
GROUP BY je.value ORDER BY cnt DESC LIMIT 20;
```
Implementations without bundled `json_each` must replicate this aggregate (e.g. by parsing entities in application code) — output must be identical.

#### `mnemon log`

| Flag | Default |
|---|---|
| `--limit` | `20` |

**Tabular output** to stdout (not JSON). Use a tab-separated layout that prints aligned columns when piped through column-stretching tabwriter logic equivalent to Go's `text/tabwriter` with min-width 0, tabwidth 0, padding 2, padchar `' '`:

```
TIME                  OP        INSIGHT   DETAIL
----                  --        -------   ------
2026-05-10T12:34:56Z  remember  abcd1234  Chose Qdrant over Milvus...
```

`INSIGHT` truncated to first 8 chars. `DETAIL` truncated to 60 chars; if longer, suffix `...` (so visible width is 60: `[..57 chars]...`).

Empty oplog: print exactly `No operations recorded yet.\n`.

#### `mnemon receipt`

`--limit` (default 20). Export recent operations without their contents: IDs and details appear only as SHA-256 hashes.

```json
{
  "schema": "mnemon.memory.receipt.v1", "generated_at": "...", "store": "...", "limit": 20, "count": 1,
  "privacy": { "raw_detail_included": false, "hash_algorithm": "sha256", "note": "..." },
  "events": [ { "event_name": "mnemon.memory.operation.observed", "operation": "...", "created_at": "...",
                "insight_id_hash": "...", "detail_hash": "...", "detail_present": true } ]
}
```

#### `mnemon import <file>`

Import a memory draft. `--dry-run` validates without writing; `--no-diff` skips the exact-duplicate check.

Draft: `{"schema_version":"1","source":"...","insights":[{content, category, importance, tags, entities, source, created_at}],"edges":[{source_index, target_index, edge_type, weight, reason}]}`. Only `content` is required per insight. Defaults: `general`, `3`, source `import`, edge weight `0.5`. Validation covers the whole file before anything is written; errors start with `invalid draft:`.

Each insight is written in its own transaction with entity mode `merge` and without automatic temporal edges. A byte-identical active insight is skipped (`import-skip`) and its ID stands in for the draft's index in `edges`. A final transaction inserts the explicit edges, rebuilds the temporal backbone around the imported insights, refreshes their importance and prunes.

Output: `{imported, updated, skipped, errors, edges_inserted, auto_pruned, auto_pruned_ids, results:[{index, id, content, action, error}]}`. `updated` is always 0.

#### `mnemon event emit <topic>`

Kept in the C++ port only: upstream removed this command. Append one lifecycle event to the harness event log (`<root>/.mnemon/events.jsonl`). Flags: `--root` (`.`), `--payload` (JSON object), `--correlation-id`, `--loop`, `--host`. The topic is dotted lowercase, such as `session.started`. Prints `emitted <id>` and `path: <file>`.

#### `mnemon update`

Handled by the npm launcher. In the binary itself it fails: `this Mnemon installation is not managed by npm; migrate once with: npm install --global @mnemon-dev/mnemon@latest`.

#### `mnemon web`

`--port` (default 8484, 0 picks a free one). Serves the workspace described in §16.

#### `mnemon store list`

Print one store name per line, each prefixed by `* ` (active) or `  ` (inactive). Empty:

```
  (no stores yet — run 'mnemon store create <name>' or any command to create default)
```

#### `mnemon store create <name>`

Validate name (§3.5). Error if exists. Create directory, open + initialize DB, close. Print `Created store "<name>"`.

#### `mnemon store set <name>`

Error if store does not exist (`'mnemon store create <name>' first`). Write `<name>\n` to `<base>/active`. Print `Active store set to "<name>"`.

#### `mnemon store remove <name>`

Error if store does not exist. Error if `<name>` resolves as the active store (`cannot remove the active store "<name>" (switch first with 'mnemon store set <other>')`). Remove the directory recursively. Print `Removed store "<name>"`.

#### `mnemon setup`

| Flag | Default |
|---|---|
| `--target` | `""` (auto-detect) — values in §12.2 |
| `--global` | `false` — install to the user-level directory instead of the project |
| `--eject` | `false` — uninstall mode |
| `--yes` | `false` — non-interactive: accept defaults |

Behavior covered in §12.

---

## 7. Algorithms

### 7.1 Tokenization

Used by keyword search, dedup similarity, causal-edge overlap.

```
Input:  free-text string
Output: set of distinct lowercase tokens
```

1. Lowercase the input.
2. Walk the string code point by code point.
3. **CJK runes** (Unicode `Han` script — code points in CJK Unified Ideographs and related blocks):
   - Buffer them. When the run ends (or string ends), emit *character bigrams* (consecutive 2-rune slices).
   - If the run is exactly 1 rune long, emit that single rune as a token.
4. **Letters and digits** (Unicode letter and decimal digit categories): accumulate into the current word. **Combining marks** (vowel signs, accents) and the zero-width joiners used inside words continue a word that has already started; they never start one. Variation selectors only choose how a symbol is drawn, so they separate words.
5. **Anything else** (whitespace, punctuation in any script such as `’ ， 。`, symbols): terminates the current word. Emit it if non-empty and not in the stopword list (§7.1.1).
6. Deduplicate by inserting into a set.

Token weights: every emitted token contributes 1.0 (set semantics — no count). Tokens that are present in the stopword list are dropped *before* deduplication (so an all-stopword query produces an empty set).

#### 7.1.1 Stopword List (verbatim)

```
a an the is are was were be been being have has had do does did
will would could should may might shall can to of in for on with at by
from as into about that this it its or and but if not no so up out
than then too very just also more some any all each
i me my we you your he she they them his her our their
what which who how when where
```

These are the literal Go map keys; preserve them exactly.

### 7.2 Entity Extraction

Used to populate `insight.entities` (merged with anything the LLM passed via `--entities`).

#### 7.2.1 Regex Patterns (run in order, all in case-sensitive mode unless noted)

```
1. CamelCase                \b([A-Z][a-z]+(?:[A-Z][a-z]+)+)\b
2. ALLCAPS acronym 2..6     \b([A-Z]{2,6})\b
3. File path                (?:^|[\s"'(])([.\w/-]+\.\w{1,10})(?:[\s"'),.]|$)
4. URL                      https?://[^\s"'<>)]+
5. @mention                 @([a-zA-Z_]\w+)
6. CJK book/quote marks     [《「]([^》」]+)[》」]
```

For each match, take the **last** capture group (or the whole match for the URL pattern, which has no group).

A match of pattern 3 counts only if it contains an ASCII letter and has at least one dot-separated segment longer than one character. That rejects numbers, versions and addresses (`0.52`, `127.0.0.1`) and forms like `e.g` or `p.4`.

#### 7.2.2 Acronym Stopwords

After regex extraction, drop any candidate that matches a member of the acronym stopword set (case-sensitive ALLCAPS):

```
IN ON AT TO BY OR AN IF IS IT OF AS DO NO SO UP WE HE MY BE GO
THE AND FOR ARE BUT NOT YOU ALL CAN HER WAS ONE OUR OUT HAS HAD
HOW MAN NEW NOW OLD SEE WAY MAY SAY SHE TWO USE BOY DID GET HIM
HIS LET PUT TOP TOO ANY

OK YES TRUE FALSE ONLY BOTH NEVER ALWAYS MUST STILL SAME ALSO EVERY OTHER OWN
REAL WORTH HARD FULL EMPTY ZERO KEEP SKIP LEFT WITH FROM THAT THIS THAN WHAT
WHY DOES CANNOT NEEDS BEFORE AFTER FIRST SECOND THIRD FINAL THREE FOUR FIVE
HIGH PASS FAIL FAILED FIX FIXED DONE WRONG STALE ARMED OPEN CLOSED FOUND SENT
SAFE CLEAN VERIFY CHECK REVIEW DRAFT PROOF NOTE NOTES LESSON RULE FACT FACTS
DEFECT CAUSE GOTCHA TRAP BUG ISSUE ERROR
```

The second block holds ordinary words written in capitals for emphasis. Words that double as technical names (`HEAD`, `POST`, `PATH`, `HOME`, `REST`) are deliberately absent.

#### 7.2.3 Tech Dictionary

After regex extraction, also scan the input by splitting on non-`[a-zA-Z0-9]` runs (preserving original case) and add any word that exact-matches an entry in this dictionary:

```
Languages:    Go Rust Python Java Kotlin Swift Ruby Elixir Zig Lua
              Dart Scala Perl Haskell OCaml Julia Clojure
JS:           JavaScript TypeScript React Vue Angular Svelte Next Nuxt
              Node Deno Bun Vite Webpack
DBs:          SQLite PostgreSQL Postgres MySQL Redis MongoDB DynamoDB Cassandra
              Qdrant Milvus Chroma Pinecone Neo4j Weaviate Elasticsearch
Infra:        Docker Kubernetes Terraform Ansible Nginx Caddy Kafka RabbitMQ
              AWS GCP Azure Vercel Netlify Cloudflare Supabase Firebase
AI/ML:        Ollama OpenAI Claude Anthropic PyTorch TensorFlow LangChain
              LlamaIndex FAISS Hugging
Tools:        Git GitHub GitLab Cobra FastAPI Flask Django Rails Spring
              Express Gin Echo Fiber Pytest Jest Vitest
Protocols:    gRPC GraphQL WebSocket OAuth JWT YAML TOML Protobuf
Mnemon:       MAGMA MCP RLM
```

Match is case-sensitive and exact-token (no substring). Implementations should hold this as a hash set.

#### 7.2.4 Known Entities

Entities already stored on active insights widen extraction. Add any capitalized token (`\b([A-Z][a-zA-Z0-9]+)\b`), then any `[a-zA-Z0-9]+` word, that exactly matches a known entity and is not an acronym stopword.

An entity found on more than `max(20, 1% of active insights)` distinct active insights does not count as known: it carries little ranking signal, and ordinary words would otherwise spread from write to write. Pattern matches, dictionary matches and provided entities are not affected.

#### 7.2.5 Result

`extracted` = regex matches in pattern order, then dictionary matches, then known entities, deduplicated keeping the first occurrence. `--entity-mode` decides the final list:

- `merge` (default): provided entities first, then extracted ones.
- `provided`: provided entities only.
- `auto`: extracted entities only.

When an extraction model ran (§8.5), the result is instead the model's entities followed by `extracted` computed **without** pattern 2 (acronyms), the one pattern that guesses.

### 7.3 Diff

The diff produces the advisory `diff_suggestion` of `remember`. It never decides whether the memory is stored: only byte-identical content is skipped (§2.3).

Inputs: new content string, all active insights, optional new embedding vector, optional pre-loaded existing embeddings.

**Step 1** — Keyword candidates: run keyword search across all active insights, return top 5 (parameter `Limit`, default 5).

**Step 2** — Score each candidate:
- `tokenSim` = Jaccard similarity `|A∩B| / |A∪B|` over tokenized content (§7.1).
- `cosineSim` = cosine similarity between new and existing embedding if both present, else 0.
- **Combined**: `similarity = tokenSim`; if `cosineSim ≥ 0.85` and `cosineSim > tokenSim`, use `cosineSim` instead. Below 0.85, unrelated texts from one domain cluster together.

**Step 3** — Cosine fan-out: if a query embedding exists, also evaluate cosine against every embedded insight not yet in the candidate set; keep those with `cosineSim ≥ 0.85`; sort desc; take top `Limit`. For each, recompute the combined similarity. Drop entries that classify as `ADD`.

**Step 4** — Classify each candidate, first rule that applies. `extension` means the new text is more than 25% longer (in bytes) than the existing one.

```
similarity < 0.5                                               → ADD
tokenSim > 0.9 and not extension                               → restatement
similarity ≥ 0.7 and a state-change phrase in either text      → CONFLICT
similarity > 0.9 and not extension                             → restatement
otherwise                                                      → UPDATE

restatement = CONFLICT if exactly one of the two texts is negated, else DUPLICATE
```

State-change phrases, matched as substrings of the lowercased text:
```
no longer, don't, doesn't, never, switched from, instead of, rather than,
replaced, deprecated, 不再, 放弃, 替换, 取消
```

A text is *negated* if it contains one of these as a whole word by Unicode word boundaries: `not no never cannot without none`, or a contraction ending in `n't` or `n’t`. "X is allowed" and "X is not allowed" have the same tokens, so this has to be read from the original text. It applies only to restatements: a bare "not" in longer prose does not make a conflict.

**Step 5** — Sort matches by similarity descending. The overall suggestion is that of the strongest match, or `ADD` without matches. If any match is `DUPLICATE`, the overall suggestion is `DUPLICATE`.

### 7.4 Edge Engine

Run inside the `remember` transaction, after the new insight row is inserted. Order matters: temporal → entity → causal → semantic.

#### 7.4.1 Temporal

Constants: `windowHours = 24`, `maxProximityEdges = 10`.

1. **Backbone**: query the most recent active insight by `source` excluding the new ID (`SELECT ... ORDER BY created_at DESC, rowid DESC LIMIT 1`). If found:
   - Insert `prev → new` with type `temporal`, weight `1.0`, metadata `{sub_type:"backbone", direction:"precedes"}`.
   - Insert `new → prev` with same type/weight, metadata `{sub_type:"backbone", direction:"succeeds"}`.
2. **Proximity**: query active insights with `source = ?` and `created_at >= now - 24h`, excluding the new ID, ordered by `created_at DESC LIMIT 10`. (Note: upstream uses *all sources* in the proximity window, not source-filtered — see implementation reference: `GetRecentInsightsInWindow` filters only by ID and time window. Match this behavior.)
3. For each proximity neighbor (skipping the backbone target):
   - `hoursDiff = abs(new.CreatedAt - near.CreatedAt) / 1h`
   - `weight = 1 / (1 + hoursDiff)`
   - Insert bidirectional `temporal` edges, metadata `{sub_type:"proximity", hours_diff: "<%.2f>"}`.

Returns count of successfully-inserted edges.

#### 7.4.2 Entity Co-occurrence

Constants: `maxEntityLinks = 5` (per entity), `maxTotalEntityEdges = 50` (per insight).

For each entity in `insight.entities` (after `mergeEntities`):
- Query distinct active insight IDs that contain this entity in their JSON `entities` array, excluding the new ID, ordered `created_at DESC`, LIMIT 5:
  ```sql
  SELECT DISTINCT i.id FROM insights i, json_each(i.entities) je
   WHERE i.deleted_at IS NULL AND i.id != ? AND je.value = ?
   ORDER BY i.created_at DESC LIMIT 5
  ```
- For each result, insert bidirectional `entity` edges with weight `1.0`, metadata `{entity:"<name>"}`. Stop early once `maxTotalEntityEdges` edges have been created in total.

#### 7.4.3 Causal

Constants: `causalLookback = 10`, `minCausalOverlap = 0.15`.

Causal keyword regex (case-insensitive):
```
\b(because|therefore|due to|caused by|as a result|decided to|chosen because|so that|in order to|leads to|results in)\b
| (因为|所以|由于|导致|因此|决定|为了|以便)
```

1. Get the 10 most recent insights from the same `source` (excluding the new ID).
2. Tokenize new content (§7.1). If empty, return 0.
3. `newHasSignal = causalRegex.test(new.content)`.
4. For each prev:
   - `prevHasSignal = causalRegex.test(prev.content)`.
   - If neither has signal, skip.
   - `overlap = |intersection(newTokens, prevTokens)| / max(|newTokens|, |prevTokens|)`.
   - If `overlap < 0.15`, skip.
   - **Direction**: the side with the keyword is the *effect*; the other is the *cause*; edge direction is cause → effect.
     - new has signal → `prev → new`
     - prev has signal (and not new) → `new → prev`
   - Sub-type from `(new.content + " " + prev.content)`:
     ```
     prevents:  \b(despite|prevented|prevents|blocked)\b | (阻止|防止)
     enables:   \b(so that|in order to|enables|leads to)\b | (为了|以便)
     causes:    \b(because|caused by|due to)\b | (因为|由于)
     default:   "causes"
     ```
     (Check `prevents` first, then `enables`, then `causes`.)
   - Insert single-direction `causal` edge with `weight = overlap`, metadata `{overlap:"<%.4f>", sub_type:"<sub>"}`.

#### 7.4.4 Semantic Auto-Link

Constants: `autoSemanticThreshold = 0.80`, `maxAutoSemanticEdges = 3`.

Requires embeddings. Skipped if the new insight has no embedding.

Equal cosine similarities are ordered by insight ID, here and in §7.4.5, so results do not depend on map order. The token-overlap fallback has no such tie-break.

1. Iterate the embed cache (or query `GetAllEmbeddings`). For each `(otherID, otherVec)` where `otherID != new.ID`:
   - Compute `cosSim = cosine(insightVec, otherVec)`.
   - If `cosSim ≥ 0.80`, add to candidates.
2. Sort candidates by similarity desc, keep top 3.
3. For each, insert bidirectional `semantic` edges with `weight = cosSim`, metadata `{created_by:"auto", cosine:"<%.4f>"}`.

#### 7.4.5 Semantic Candidates (read-only, for JSON response)

Constants: `reviewSemanticThreshold = 0.40`, `maxSemanticCandidates = 5`, `minSemanticSimilarity = 0.10` (token-overlap fallback).

If embeddings available:
1. Compute cosine vs every other embedding, retain those with `cosSim ≥ 0.40`, sort desc, top 5.
2. Mark `auto_linked = (cosSim ≥ 0.80)`.
3. Filter out any whose insight is missing or soft-deleted (defensive: the cache may have entries pruned mid-transaction).
4. If the filtered result is non-empty, return it; else fall through to token overlap.

Token-overlap fallback: load all active insights, compute `ContentSimilarity` = `max(|A∩B|/|A|, |A∩B|/|B|)` over tokens vs each, keep those `≥ 0.10`, top 5.

#### 7.4.6 Causal Candidates (read-only, for JSON response)

Constant: `maxCausalCandidates = 10`.

Run a 2-hop BFS neighborhood from the new insight (all edge types), capped at 10 nodes. Annotate each with:
- `causal_signal` = first matching causal keyword in the neighbor's content; if empty, the keyword in the new insight's content.
- `suggested_sub_type` per §7.4.3 sub-type rule on `(new.content + " " + neighbor.content)`.

#### 7.4.7 BFS Traversal Rules

Used by `mnemon related` and the candidates above.

- Pre-load all active insights and all edges into memory (avoid N+1).
- Build adjacency lists keyed by either endpoint (treat edges as undirected for traversal even though they're stored directional).
- Visit each node at most once. Skip soft-deleted / missing nodes.
- Apply `MaxDepth` (hop count from start) and optional `MaxNodes` cap and optional `EdgeFilter`.
- Result is hop-ordered (BFS layer order).

### 7.5 Intent Detection

Lexical cues in specific languages, not semantic understanding. Two mechanisms run on the lowercased query.

**Keyword counts** (English and Chinese). English cues need word boundaries on both sides; Chinese cues match anywhere:

```
why    : why reason because cause motivation rationale
         为什么 為什麼 為甚麼 原因 理由
when   : when timeline time date before after during history sequence
         什么时候 什麼時候 甚麼時候 何时 何時 时间 時間 之前 之后 之後
entity : "what is" "who is" "tell me about" describe about
         是什么 是什麼 是甚麼 谁是 誰是 关于 關於 介绍 介紹
```

**Question forms** (whole words; a space matches any run of spaces). Quoted and code spans, Arabic vowel marks and tatweel are removed first:

| Language | WHY | WHEN | ENTITY |
|---|---|---|---|
| Hindi | क्यों, क्यूँ, किसलिए | कब | क्या है/हैं, कौन है/हैं |
| Spanish | por qué | cuándo | qué es, quién es |
| Arabic | لماذا | متى | ما هو/هي, من هو/هي |
| French | pourquoi | quand | qu'est-ce que, qu'est ce que, qui est, c'est quoi |
| Bengali | কেন | কখন, কবে | কী, কি, কে, only as the last word |
| Portuguese | por que, por quê | quando | o que é, quem é |
| Indonesian | mengapa, kenapa | kapan | apa itu, siapa itu |
| Russian | почему, зачем | когда | что такое, кто такой/такая/такие |
| German | warum, wieso, weshalb | wann | was ist/sind, wer ist/sind |

Accents match in precomposed and decomposed form, and `'` and `’` are equivalent.

Decision:
1. If question forms of different intents match → `GENERAL`.
2. If question forms give one intent → that intent, unless a keyword count for a different intent is positive, then `GENERAL`.
3. Otherwise by keyword counts: `WHY` if `why` is strictly the largest; else `WHEN` if `when` is strictly the largest; else `ENTITY` if `entity > 0`; else `GENERAL`.

Override via `--intent`: parse case-insensitively, accept `WHY|WHEN|ENTITY|GENERAL` only.

#### 7.5.1 Intent → Edge Weight Tables

```
WHY:     causal=0.70  temporal=0.20  entity=0.05  semantic=0.05
WHEN:    temporal=0.65 causal=0.15  entity=0.10  semantic=0.10
ENTITY:  entity=0.55  semantic=0.30 temporal=0.05 causal=0.10
GENERAL: temporal=0.25 semantic=0.25 causal=0.25 entity=0.25
```

Used as `φ(edgeType, intent)` in beam-search transitions. `supersedes` has no entry and so adds no structural score.

#### 7.5.2 Intent → Traversal Parameters

```
WHY:     beamWidth=15 maxDepth=5 maxVisited=500
WHEN:    beamWidth=10 maxDepth=5 maxVisited=400
ENTITY:  beamWidth=10 maxDepth=4 maxVisited=400
GENERAL: beamWidth=10 maxDepth=4 maxVisited=500
```

### 7.6 Intent-Aware Recall (`IntentAwareRecall`)

Inputs: query string, optional query embedding, query entities (extracted via §7.2 from the query), `limit`, optional intent override, optional category and source.

**Filters** apply to the pool of insights before anything is ranked, so `limit` counts matching insights only. The beam search neither returns nor passes through insights outside the filter.

**Ties** never depend on map order: equal vector similarities, equal transitions and equal final results are ordered by insight ID as noted below.

**Step 1 — Intent**: per §7.5. `intent_source = "auto"` or `"override"`.

**Step 2 — Anchor selection (RRF)**: `RRF_K = 60`, `anchorTopK = 20`.

Compute three signal rankings:

1. **Keyword**: §7.1 keyword search over all active insights, top 20.
2. **Vector** (only if embeddings cache is non-empty): cosine vs all embedded insights, drop similarity ≤ 0.1, top 20 by similarity desc.
3. **Time**: all active insights sorted by `created_at` desc, take top 20.

For each signal, each result gets `RRF_score = 1 / (60 + rank + 1)` (rank 0-indexed). When the same insight appears in multiple signals, sum the RRF scores. Track `via`:

```
keyword only            → "keyword"
vector only             → "vector"
time only               → "time"
keyword + vector        → "hybrid"   (set the moment a keyword/vector anchor gets a second signal)
keyword + time          → "hybrid"
vector + time           → "hybrid"
all three               → "hybrid"
```

Implementation note: when a time-signal anchor lands on an existing keyword/vector anchor, set its via to `"hybrid"`; when a new time-only anchor is created, leave via as `"time"`.

Normalize: divide all anchor scores by `max(score)` so the highest-ranked anchor is `1.0`.

`anchor_count` = number of distinct anchors.

**Step 3 — Beam search from each anchor**: per §7.5.2 traversal params. Constants: `λ₁ = 1.0` (structural), `λ₂ = 0.4` (semantic).

Process anchors in ID order. Rank each node's transitions once by score gain descending, then neighbor ID, then edge type.

For each anchor, run an independent beam search seeded with `(anchor.id, anchor.score, depth=0)`:

- Maintain a `scoreMap` (id → best-known score), `viaMap` (id → via label, "<edge-type>" once a node is reached via traversal), `insightMap` (id → resolved insight).
- At each depth level, expand all current beam nodes:
  - For each edge incident to the current node (treat undirected):
    - `neighborID = the other endpoint`.
    - `structural = weights[edge.edge_type] * edge.weight`.
    - `semantic = max(0, cosine(queryVec, neighborVec))` if both present, else 0.
    - `neighborScore = currentScore + λ₁ * structural + λ₂ * semantic`.
    - If `neighborScore > scoreMap[neighborID]` (or absent), update scoreMap / viaMap (via = edge.edge_type) / insightMap.
    - If neighbor not yet visited in this beam, mark visited, push onto next-level heap.
- Stop expanding when `MaxVisited` reached or beam exhausted or `MaxDepth` reached.
- After each level, prune to `BeamWidth` highest-scored nodes for the next level.

`traversed` = `len(scoreMap)` after all anchors processed.

**Step 4 — Reranking**: compute four signals per candidate, weighted-sum.

For each candidate id in `scoreMap`:
- `kwScore` = `|Q ∩ T| / |Q|` where Q is query tokens, T is the insight's `Tokenize(content) ∪ Tokenize(tags) ∪ Tokenize(entities)`.
- `entScore` = `|matched| / max(1, |queryEntities|)` where `matched` is count of insight entities (lowercased) found in the lowercased query-entity set.
- `simScore` = cosine(queryVec, insightVec) if both present and > 0, else 0.
- `graphScore` = `(graphRaw - graphMin) / (graphMax - graphMin)` (min-max normalization across the candidate set; if range is 0, use 1.0 to avoid divide-by-zero).

Weighted sum:

```
hasEmbeddings = embedCache non-empty AND queryVec available
if hasEmbeddings:
    final = 0.30*kwScore + 0.15*entScore + 0.35*simScore + 0.20*graphScore
else:
    final = 0.45*kwScore + 0.25*entScore + 0   *simScore + 0.30*graphScore
```

If the insight is the target of any `supersedes` edge, multiply `final` by `0.25` and mark the result `superseded`. It stays reachable but stops outranking what replaced it. If that lookup fails, recall fails: serving corrected content without its marker is worse.

Sort by `final` desc; tie-break by `importance` desc, then ID ascending. Truncate to `limit`.

**Step 5 — WHY topological sort**: if intent is `WHY`, reorder results so causes come before effects.

- Build the adjacency among the result-set IDs from `causal` edges only (`source → target` means source causes target).
- Apply Kahn's algorithm; among available nodes take the one ranked highest in step 4.
- Append any remaining nodes (cycle members) at the end in their original order.

**Step 6 — Hint**: `hint = "sparse_results"` if `len(results) == 0` or (`limit > 0` and `len(results) < limit/2`); else hint is omitted from the JSON.

### 7.7 Effective Importance & Lifecycle

Constants: `HalfLifeDays = 30.0`, `MaxInsights = 1000`, `PruneBatchSize = 10`, `MaxOplogEntries = 5000`.

#### 7.7.1 Formula

```
base_weight(importance):
    5 → 1.00
    4 → 0.80
    3 → 0.50
    2 → 0.30
    other → 0.15           (treats 1 and any out-of-range as the lowest tier)

access_factor = max(1.0, log(1 + access_count))         // ln, not log10
decay_factor  = 0.5 ^ (days_since_access / 30)
edge_factor   = 1.0 + 0.1 * min(edge_count, 5)

EI = base_weight * access_factor * decay_factor * edge_factor
```

`days_since_access` is computed from `last_accessed_at` if non-null, otherwise from `created_at`. Both timestamps must be parseable as RFC 3339; on parse failure, propagate a wrapped error.

`edge_count` = `(SELECT COUNT(*) FROM edges WHERE source_id = ?) + (SELECT COUNT(*) FROM edges WHERE target_id = ?)`. Counts both directions even though most edges are bidirectional — this is intentional (the doubling effectively rewards highly-connected nodes more, and was preserved in upstream).

Implementations should hold this as one helper `compute_effective_importance(importance, access_count, days_since_access, edge_count) -> f64`.

#### 7.7.2 Immunity

```
is_immune(importance, access_count) = importance >= 4 OR access_count >= 3
```

Immune insights are **never** auto-pruned and never appear as `gc` candidates.

#### 7.7.3 RefreshEffectiveImportance(id)

Single-row recompute and persist:

1. Read `(importance, access_count, created_at, last_accessed_at)`.
2. Compute `days_since_access`.
3. Count edges (single SQL with a sum of two subqueries).
4. Compute EI per §7.7.1.
5. `UPDATE insights SET effective_importance = ? WHERE id = ?`.
6. Return EI.

#### 7.7.4 GetRetentionCandidates(threshold, limit)

For `gc` suggest mode. Pulls everything in two bulk queries (avoid N+1):

```sql
-- 1. all active insights including last_accessed_at
SELECT id, content, category, importance, tags, entities, source, access_count,
       created_at, updated_at, deleted_at, last_accessed_at
  FROM insights WHERE deleted_at IS NULL;

-- 2. edge counts grouped by node id (single query, not N)
SELECT id, SUM(cnt) FROM (
    SELECT source_id AS id, COUNT(*) AS cnt FROM edges GROUP BY source_id
    UNION ALL
    SELECT target_id AS id, COUNT(*) AS cnt FROM edges GROUP BY target_id
) GROUP BY id;
```

Then in memory:
- For each insight, compute EI per §7.7.1.
- If `EI < threshold` and not immune → add to candidates.
- Persist all recomputed EIs in one transaction (best-effort: failure logs to stderr but the returned candidates are still emitted).
- Sort candidates by EI ascending. Apply `--limit`.

Returns `(candidates, total_active_count)`.

#### 7.7.5 AutoPrune(maxInsights, excludeIDs)

Run inside the `remember` transaction (or wrap a fresh transaction if not already in one).

Configuration, read at call time:

| Var | Default | Meaning |
|---|---|---|
| `MNEMON_MAX_INSIGHTS` | `1000` | capacity; `0` or below switches auto-pruning off; an unparseable value warns and is ignored |
| `MNEMON_AUTO_PRUNE_MIN_AGE` | `24h` | grace period for new rows: a Go duration (`30m`, `1h30m`), days (`7d`), or `0` for none; invalid or negative values warn and use the default |

1. `total = SELECT COUNT(*) FROM insights WHERE deleted_at IS NULL`.
2. If `total ≤ maxInsights`, return nothing.
3. `excess = min(total - maxInsights, PruneBatchSize)`.
4. Pick prune candidates, where `<cutoff>` is now minus the grace period:
   ```sql
   SELECT id FROM insights
    WHERE deleted_at IS NULL AND importance < 4 AND access_count < 3
      AND id NOT IN (<excludeIDs>)
      AND julianday(COALESCE(stored_at, created_at)) <= julianday(<cutoff>)
    ORDER BY effective_importance ASC, created_at ASC, id ASC LIMIT <excess>
   ```
5. For each id: soft-delete it (§5.6) and record a `prune` operation in the same transaction. Unlike other operations this one is not best-effort: if it cannot be recorded, the pruning rolls back. Return the pruned IDs.

#### 7.7.6 BoostRetention (used by `gc --keep`)

```sql
UPDATE insights
   SET access_count = access_count + 3,
       last_accessed_at = ?,
       updated_at = ?
 WHERE id = ? AND deleted_at IS NULL
```

Then `RefreshEffectiveImportance(id)`.

---

## 8. Embedding Subsystem (Optional)

The embedding subsystem is **optional**. The binary must function fully without it. Detection is at runtime,
per invocation. Ollama is the default API. OpenAI-compatible servers are supported, and llama.cpp has its own mode.

### 8.1 Configuration

Environment variables:

| Var | Default | Meaning |
|---|---|---|
| `MNEMON_EMBED_PROTOCOL` | auto | `ollama` or `openai`; auto picks `openai` when the endpoint path ends in `/v1`. An invalid value warns and falls back to auto |
| `MNEMON_EMBED_API` | unset | C++ port only: `ollama` or `llama.cpp`; overrides the protocol |
| `MNEMON_EMBED_ENDPOINT` | `http://localhost:11434` | Embedding server base URL |
| `MNEMON_EMBED_MODEL` | `nomic-embed-text` | Model name sent to the API |
| `MNEMON_EMBED_DIMENSIONS` | unset (use model native) | Optional positive output dimension |
| `MNEMON_EMBED_API_KEY` | unset | Bearer token for OpenAI-compatible servers; never sent to Ollama |
| `MNEMON_EMBED_KEEP_ALIVE` | `30m` | Sent to Ollama as `keep_alive` with every embedding, which overrides the server's own setting |

`--embed-model` overrides `MNEMON_EMBED_MODEL`.

**Proxies.** Requests to a remote endpoint follow `HTTPS_PROXY`, `HTTP_PROXY` and `NO_PROXY`. Loopback endpoints never use a proxy: a system proxy would misroute them. This applies to every model client. The C++ port supports `http://` proxies only; with any other scheme or an invalid port the provider counts as unavailable, so credentials are never sent unencrypted by accident.

**HTTPS** endpoints need a build with OpenSSL. Without it the provider counts as unavailable.

### 8.2 Availability Probe

The availability path is `GET <endpoint>/api/tags` for Ollama, `GET <endpoint>/models` for OpenAI-compatible
servers and `GET <endpoint>/health` for llama.cpp. The timeout is 2 seconds. The service is available iff the
response status is 200.

Some OpenAI-compatible providers have no models route. For those, a 404, 405 or 501 falls back to embedding a
short text with a separate 10-second timeout. Authentication, quota and server errors still mean unavailable.

The probe runs at the start of `remember`, `recall`, `import` and `embed`. The 2-second cap prevents an unresponsive server from blocking the CLI.

### 8.3 Embed Request

Ollama:

```
POST <endpoint>/api/embed
Body: { "model": "<model>", "input": "<text>", "dimensions": <int>?, "keep_alive": "<value>"? }
Response: { "embeddings": [[<float>, ...]] }
```

OpenAI-compatible:

```
POST <endpoint>/embeddings
Body: { "model": "<model>", "input": "<text>", "dimensions": <int>? }
Response: { "data": [{ "embedding": [<float>, ...] }] }
```

These servers may treat `dimensions` as a hint, so their vector is accepted at any length.

llama.cpp:

```
POST <endpoint>/v1/embeddings
Body: {
  "model": "<model>",
  "input": "search_document: <text>" | "search_query: <text>",
  "encoding_format": "float",
  "dimensions": <int>?
}
Response: { "data": [{ "embedding": [<float>, ...] }] }
```

Use the document prefix for stored insight content and the query prefix for recall queries. These prefixes are
required by Nomic v1.5 and are used only in llama.cpp mode. `dimensions` is included only when
`MNEMON_EMBED_DIMENSIONS` is positive. If configured, except for OpenAI-compatible servers,
the response vector length must match it. Because some llama-server versions ignore the OpenAI `dimensions`
field, a longer llama.cpp response is truncated to its leading requested dimensions; a shorter response is an
error. The command layer normalizes the resulting vector before storage or comparison.

Timeouts: 5 s connect, 30 s read and write.

### 8.4 Optional, Not Required

When the selected embedding service is unavailable:
- `remember` proceeds without embedding (no error). The new row has NULL `embedding`.
- `recall` runs without `simScore`; rerank weights redistribute (§7.6 step 4). If the provider is available but the query embedding fails, it also warns: `warning: query embedding failed for model "<model>"; continuing without vector similarity (check --embed-model or MNEMON_EMBED_MODEL and run 'mnemon embed --status')`.
- `mnemon embed <id>` and `mnemon embed --all` error with `Ollama embedding provider not available at <endpoint> — install with: brew install ollama && ollama pull <model>` or `OpenAI-compatible embedding provider not available at <endpoint>`.
- `mnemon embed --status` reports `embedding_available: false` but still emits the rest of the stats.

### 8.5 Entity Extraction Model

Off unless `MNEMON_EXTRACT_MODEL` is set.

| Var | Default | Meaning |
|---|---|---|
| `MNEMON_EXTRACT_MODEL` | unset (off) | model name |
| `MNEMON_EXTRACT_ENDPOINT` | none, required | full URL to POST to |
| `MNEMON_EXTRACT_API_KEY` | unset | Bearer token |
| `MNEMON_EXTRACT_TIMEOUT` | `15s` | Go duration for the whole request; an invalid value warns and uses 15 s |

`remember` and `import` ask it only when entities would otherwise come from extraction alone: mode `auto`, or mode `merge` with no entities given. The call comes after the duplicate check and before the transaction.

Request: `{"model", "state": "<content>", "fields": {"entities": {"type": "list", "items": "text", "instructions": "..."}}}`.
Reply: `{"answers": {"entities": {"type": "list", "value": ["..."]}}}`, or the same inside `{"success", "result"}`. Replies over 1 MiB are rejected.

**Grounding.** A returned name is trimmed of surrounding spaces, quotes and separators, then kept only if it has at least two characters, one of them a letter, is at most 200 bytes, and occurs in the content as a whole token. An occurrence does not count if a word character touches it, directly or across one of `. - / \ : @`: `TW` is not a name in `zh-TW`, nor `v5.1` in `v5.1.0`. Han, kana and hangul do not count as word characters, since those scripts do not separate words. At most 50 names are kept. So the model can find names but not invent or shorten them.

The names are combined as in §7.2.5. On failure the command warns once, `warning: entity extraction unavailable, using heuristic extraction: <reason>`, uses §7.2 alone, and does not ask again during that command. A missing endpoint warns `warning: entity extraction disabled: MNEMON_EXTRACT_MODEL is set but MNEMON_EXTRACT_ENDPOINT is not`. Reasons never contain the endpoint or any text from the server.

### 8.6 Judge

A decision model for second opinions, used only with `--judge`.

| Var | Default | Meaning |
|---|---|---|
| `MNEMON_JUDGE_MODEL` | unset | model name; without it `--judge` warns and does nothing |
| `MNEMON_JUDGE_ENDPOINT` | `http://localhost:11434` | base URL; `/v1/systemone` is appended, without repeating a part already there |
| `MNEMON_JUDGE_API_KEY` | unset | Bearer token |
| `MNEMON_JUDGE_TIMEOUT` | `15s` | budget for all requests of one command |

Request: `{"model", "state", "questions": {"<name>": {"type": "noul" | "choice", "instructions", "criteria"?}}}`, at most 16 questions per request, every request carrying the same state.
Reply: `{"answers": {"<name>": {"type", "noul", "choice", "probabilities", "confidence"}}}`. Probabilities must lie in [0, 1] and a choice must be one that was offered. For the chosen option, `confidence` is used if `probabilities` lacks it.

- **`recall --judge`** asks per result whether the memory concerns the same subject as the query (`noul`). State: `{"query", "memories": {"m0": ...}}`, each memory cut to 1200 characters. Results whose unrounded score is below `--judge-min` are dropped before the read is recorded. The rest carry `relevance`.
- **`remember --judge`** asks how the new memory relates to each semantic candidate (`choice`): `duplicate`, `supersedes`, `contradicts`, `related` or `unrelated`. State: `{"new_memory", "existing_memories": {"c0": ...}}`. Each candidate gets `judgment`. Nothing is linked or removed because of it.

The judge fails open: one bad answer discards all judgments, the command prints `warning: judge unavailable, returning unjudged results: <reason>` (or `..., leaving candidates unjudged: <reason>`), and its output is the same as without `--judge`.

---

## 9. Store Resolution

```
Effective store name:
    --store <name>           (CLI flag, highest priority)
  > $MNEMON_STORE             (environment variable)
  > <base>/active             (file contents, trimmed)
  > "default"                 (fallback)
```

Used for every command that touches a store DB. `mnemon store list` separately checks which stores exist by enumerating `<base>/data/`.

**Concurrency model**: per-process. Different processes can use different stores via `MNEMON_STORE` simultaneously without contention. SQLite WAL allows concurrent readers but only one writer at a time within a single DB file — so two writers against the *same* store will serialize at the OS level.

---

## 10. Oplog & Observability

### 10.1 Oplog Operations

The following operations are logged to the `oplog` table:

| Operation | When | Detail field |
|---|---|---|
| `remember` | New insight inserted | `<insight content>` |
| `diff-skip` | Byte-identical content skipped | `duplicate of <existing-id>` |
| `import` | Insight imported | `<insight content>` |
| `import-skip` | Byte-identical draft insight skipped | `duplicate of <existing-id>` |
| `prune` | Auto-prune removed an insight | `auto-prune: over capacity (active=<n>, max=<n>, min_age=<d>) trigger=<id>` |
| `show` | Full insight shown | `full insight` |
| `recall` | Smart recall completed | `q=<query> hits=<int>` |
| `recall:basic` | Basic recall completed | `q=<query> hits=<int>` |
| `search` | Token search completed | `q=<query> hits=<int>` |
| `link` | Edge created via CLI | `<src8>→<tgt8> type=<t> weight=<w>` |
| `forget` | Soft-delete via CLI | empty |
| `gc` | Suggest-mode listing | `threshold=<f> found=<n> total=<n>` |
| `gc_keep` | `--keep` invocation | `<insight content>` |
| `gc_compact` | `--compact` invocation | `bytes <before> -> <after>` |
| `embed` | Single-id embedding | `dim=<n> model=<name>` |
| `embed:backfill` | `--all` completion | `succeeded=<n> failed=<n> model=<name>` |

Oplog writes are **best-effort**: log failures emit a warning to stderr but do not propagate. The exception is `prune` (§7.7.5).

### 10.2 Trim Policy

After each `INSERT INTO oplog`, run:

```sql
DELETE FROM oplog WHERE id <= (SELECT MAX(id) FROM oplog) - 5000
```

This keeps at most ~5000 entries (using monotonic AUTOINCREMENT ids — gaps after deletes are fine). Common case is a no-op when count is below the cap.

### 10.3 `mnemon log` Output

Tabular, see §6.2 `log`.

### 10.4 Recording Reads

`recall`, `search` and `show` increment `access_count` and set `last_accessed_at` for each returned insight and log one operation, all in **one transaction**: both happen or neither does. If another writer holds the lock past one busy timeout (5 s), the command warns `warning: read metadata: <reason>`, skips the recording and still prints its results.

---

## 11. Visualization Output

`mnemon viz --format dot` and `--format html`.

### 11.1 Common Rules

- Pre-load all active insights and all edges.
- Filter edges where either endpoint is soft-deleted or absent.
- **Node label**: short content (truncated to 60 chars + `...` if longer).
- **Tooltip / title** (HTML only): full content with `\n` escaped to literal `\\n` in JSON.

### 11.2 Color Tables

```
Node colors (by category):
  decision    #e74c3c
  fact        #3498db
  insight     #9b59b6
  preference  #2ecc71
  context     #f39c12
  general/other #95a5a6

Edge colors (by edge_type):
  temporal  #aaaaaa
  semantic  #3498db
  causal    #e74c3c
  entity    #2ecc71
  supersedes, fallback  #cccccc
```

### 11.3 DOT Output

```
digraph mnemon {
  rankdir=LR;
  node [shape=box, style="filled,rounded", fontsize=10, fontname="Helvetica"];
  edge [fontsize=8, fontname="Helvetica"];

  "<full-id>" [label="<short-id8>: [<category>] <content...>", fillcolor="<hex>", fontcolor="white"];
  ...
  "<src>" -> "<tgt>" [label="<sub_type or edge_type>", color="<hex>", fontcolor="<hex>"];
  ...
}
```

Edge label = `metadata.sub_type` if present, else `edge_type`. Quote escaping: replace `"` with `\"` in node labels before quoting; replace `\n` with space.

### 11.4 HTML Output

A self-contained HTML file using vis-network from CDN:

```html
<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Mnemon Knowledge Graph</title>
<script src="https://unpkg.com/vis-network/standalone/umd/vis-network.min.js"></script>
<style>
  body { margin: 0; padding: 0; background: #1a1a2e; font-family: sans-serif; }
  #graph { width: 100vw; height: 100vh; }
  #legend { position: fixed; top: 10px; right: 10px; background: rgba(0,0,0,0.7);
    color: white; padding: 12px; border-radius: 8px; font-size: 12px; }
  .leg-item { display: flex; align-items: center; margin: 4px 0; }
  .leg-dot { width: 12px; height: 12px; border-radius: 50%; margin-right: 8px; }
  .leg-line { width: 20px; height: 3px; margin-right: 8px; }
</style>
</head>
<body>
<div id="graph"></div>
<div id="legend"> /* node + edge legend with the §11.2 colors */ </div>
<script>
var nodes = new vis.DataSet([ /* {id,label,title,color,font:{color:"white"}} per node */ ]);
var edges = new vis.DataSet([ /* {from,to,label,color:{color},arrows:"to",font:{color,size:10}} per edge */ ]);
var container = document.getElementById("graph");
var data = { nodes: nodes, edges: edges };
var options = {
  physics: { solver: "forceAtlas2Based", forceAtlas2Based: { gravitationalConstant: -30 } },
  interaction: { hover: true, tooltipDelay: 100 },
  nodes: { shape: "box", margin: 8, borderWidth: 0, font: { size: 11 } },
  edges: { smooth: { type: "continuous" }, font: { size: 9 } }
};
new vis.Network(container, data, options);
</script>
</body>
</html>
```

Use JSON-encoded string literals (`JSON.stringify`-equivalent) for every value embedded in JS, to safely escape quotes, backslashes, and newlines.

### 11.5 Output Sink

If `-o`/`--output` is `""` or `"-"` → write to stdout. Otherwise write to the named file with mode `0644`, then write `written to <path>\n` to stderr.

---

## 12. Hook & Setup Behavior

`mnemon setup` installs a skill, prompts and, where the host supports them, hooks for the agent hosts in §12.2. NanoClaw is integrated via a separate skill in the NanoClaw repo and not driven by `mnemon setup` directly (its skill content is included in the embedded assets but is consumed by the user, not deployed by this binary).

### 12.1 Asset Corpus (verbatim copy from upstream)

The implementation embeds the files under `setup_assets/` **byte-for-byte**. They are identical to the reference monorepo's `internal/memory/setup/assets/`, one directory per host. `setup_assets/assets.go` is the authoritative file list; `tools/gen_embedded_assets.py` and `CMakeLists.txt` repeat it.

Files are written as they are, except that `openclaw.plugin.json` gets the binary's version. Scripts are written with mode 0755.

### 12.2 Targets

`DetectEnvironments(global)` returns a list of environments with `{name, display, version, configDir, detected}`. A host is detected if its executable is on `$PATH` or its user-level directory exists. Version comes from running the executable, best effort.

| `--target` | Host | Project directory | With `--global` | Hook registration |
|---|---|---|---|---|
| `claude-code` | Claude Code | `.claude` | `~/.claude` | `settings.json` |
| `codex` | Codex | `.codex` | `~/.codex` | `hooks.json` |
| `cursor` | Cursor | `.cursor` | `~/.cursor` | `hooks.json` |
| `zcode` | ZCode | `.zcode`, skill only | `~/.zcode` | `cli/config.json`, global only |
| `minimax-code` | MiniMax Code | `.minimax` | `~/.minimax` | none, skill only |
| `trae` | Trae | `.trae` | `~/.trae` | `hooks.json` |
| `qoder` | Qoder | `.qoder` | `~/.qoder` | `settings.json` |
| `qoderwork` | QoderWork | always `~/.qoderwork` | same | `settings.json` |
| `codebuddy` | CodeBuddy | `.codebuddy` | `~/.codebuddy` | `settings.json` |
| `workbuddy` | WorkBuddy | `.workbuddy` | `~/.workbuddy` | `settings.json` |
| `kimi` | Kimi Code | always `~/.kimi-code` or `$KIMI_CODE_HOME` | same | `config.toml` |
| `opencode` | OpenCode | `.opencode` | `~/.config/opencode` or `$OPENCODE_CONFIG_DIR` | `opencode.json` and a plugin |
| `openclaw` | OpenClaw | `.openclaw` | `~/.openclaw` | `openclaw.json` and a plugin |
| `nanobot` | Nanobot | `.nanobot` | `~/.nanobot/workspace` | none, skill only |
| `pi` | Pi | `.pi` | `~/.pi/agent` or `$PI_CODING_AGENT_DIR` | an extension |
| `hermes` | Hermes Agent | always `~/.hermes` | same | `config.yaml` |
| `alma` | Alma | always `~/.config/alma` | same | `hooks.json` |

Exceptions to detection: MiniMax Code also counts with a legacy `~/.mavis` directory or an executable named `minimax` or `mavis`; Alma counts with `/Applications/Alma.app` or its executable, not with its directory.

### 12.3 Install

Phases:

1. **Skill**: write `<configDir>/skills/mnemon/SKILL.md`.
2. **Prompts**: write `~/.mnemon/prompt/guide.md` and `skill.md`. Pi has its own copies in `~/.mnemon/prompt/pi/`, because its guide differs. Alma has none.
3. **Hooks**: write the scripts and register them in the host's configuration, keeping all other entries. Running setup again replaces the mnemon entries instead of adding more.
4. **Init default store**: run §3.3 migration, ensure `<base>/data/default/` exists with an initialized DB.
5. Print summary: `Setup complete!`, the installed hook list, the prompt path, hint about `mnemon setup --eject`.

| Hook | Default | When it runs | Script |
|---|---|---|---|
| prime | always | session start; loads the guide | `prime.sh` |
| remind | on | each user prompt; suggests a recall | `user_prompt.sh` |
| nudge | on | end of a turn; suggests remembering | `stop.sh` |
| compact | off | before context compaction, where the host supports it | `compact.sh` |

Scripts go to `<configDir>/hooks/mnemon/`. A host without an event for a hook does not get that hook; Cursor, for example, has no remind hook. Claude Code project installs register relative paths, the others absolute ones.

### 12.4 Hosts That Differ

- **OpenClaw**: internal hook `hooks/mnemon-prime/{HOOK.md, handler.js}` and plugin `extensions/mnemon/{index.js, package.json, openclaw.plugin.json}`. `openclaw.json` gets `plugins.entries.mnemon` with `enabled` and the choices for remind, nudge and compact.
- **OpenCode**: plugin `plugins/mnemon.js`. The absolute path of `guide.md` is added to `instructions` in `opencode.json`, which for a project install sits in the project root.
- **Pi**: extension `extensions/mnemon.ts`, found by Pi without registration.
- **Hermes**: scripts `agent-hooks/mnemon/{prime,remind,nudge}.sh` for `on_session_start`, `pre_llm_call` and `post_llm_call`.
- **Alma**: scripts `mnemon-bridge/{prime.sh, mem}`, registered for `app.ready`.
- **ZCode**: on Windows, PowerShell versions of the scripts.

### 12.5 Eject

`--eject` removes everything `setup` installed for the selected environment(s):

- Delete the skill, hook, plugin and extension files from §12.3 and §12.4, then the directories this leaves empty.
- Remove the mnemon entries from the host's configuration without disturbing other entries.
- Optionally (interactive prompt, default yes) remove the memory-guidance block from `./CLAUDE.md` (Claude Code) or `./AGENTS.md` (the other hosts, except Cursor, ZCode, MiniMax Code, Nanobot and Alma). The block is delimited by markdown markers that the install path inserts (match upstream `EjectMemoryBlock`).

`~/.mnemon/` is **not** touched by eject — user data is preserved.

### 12.6 Interactive vs Non-Interactive

- `--yes` accepts all defaults, makes no prompts.
- `--target <name>` skips environment selection.
- TTY detection (e.g. `isatty(stderr)` in C / `IsTerminal` in Go / `atty` crate in Rust) determines whether to render interactive selectors.
- Non-interactive without `--target` and without `--yes`: install all detected environments.

### 12.7 Console Output Conventions

Status lines use a consistent prefix/glyph scheme. The upstream `setup` package prints:

```
Detecting LLM CLI environments...

  ✔  Claude Code <version>           (~/.claude)
  ✘  OpenClaw                        (not detected)

Setting up Claude Code (.claude)...

[1/3] Skill
  ✔  Skill           .claude/skills/mnemon/SKILL.md

[2/3] Prompts
  ✔  Prompts         ~/.mnemon/prompt/

[3/3] Optional hooks
...

Setup complete!
  Hooks   prime, remind, nudge
  Prompts ~/.mnemon/prompt/ (guide.md, skill.md)

Start a new Claude Code session to activate.
Edit ~/.mnemon/prompt/guide.md to customize behavior.
Run 'mnemon setup --eject' to remove.
```

Exact glyphs and line-breaking are not contractually pinned (the `e2e_test.sh` does not parse setup output), but a clean readable format is expected.

---

## 13. Conformance Test

`scripts/e2e_test.sh` is the authoritative behavioral test. It:

- Builds the binary and exercises every command.
- Asserts JSON shapes via `jq`.
- Tests dedup, intent-aware recall, edge auto-creation, `gc`, `store` management, soft-delete, `viz`, `log`, `status`, `embed`, `triage`, `import`, `setup` per target, the model features and `web`.
- Starts `scripts/mock_provider.py`, a loopback stand-in for the model servers, so no real provider is needed.
- Uses an isolated `.testdata/` directory, including its own `HOME`, so `setup` never touches the real one.

The implementation passes if `bash scripts/e2e_test.sh` exits 0 with `FAIL=0` (optional: `MNEMON_TEST_BINARY=/path/to/mnemon` to skip the default CMake build).

The implementer **may** add a language-native test suite, but the e2e harness is the cross-implementation checkpoint.

---

## 14. Implementation Guidance

### 14.1 Concurrency & Transactions

- One process holds **one** SQLite connection. SQLite is a single-writer engine; multiple connections from one process produce lock contention without parallelism.
- A `remember` transaction wraps: insert insight, write embedding blob, run all edge generators, refresh effective importance, auto-prune. **Model HTTP calls must happen *before* `BEGIN` or after `COMMIT`.** Holding a transaction across one risks WAL bloat and lock contention if the server is slow.
- The "candidates" computation for the JSON response (semantic + causal) runs *after* `COMMIT` — read-only, cheap to recompute.
- The embedding cache passed into the edge engine is mutable (the new insight's vector is added before `CreateSemanticEdges`). On rollback, discard the cache: it has been mutated to reflect a state that didn't commit.

### 14.2 N+1 Avoidance

The reference implementation eliminates several N+1 patterns. Match these:

- **Recall** pre-loads all embeddings once into a `HashMap<String, Vec<f32>>` instead of fetching per beam-search hop.
- **GC suggest** uses one `SELECT` for all insights (with `last_accessed_at`) and one grouped `SELECT` for edge counts, then computes EI in memory and persists in one transaction.
- **BFS** pre-loads all active insights and all edges into adjacency-lists.
- **Keyword search** computes a per-insight token set once, optionally caches it for reuse during reranking.

### 14.3 Binary Layout (single static binary)

- The reference uses `modernc.org/sqlite` (pure-Go SQLite, no CGO) so the binary has zero runtime deps.
- Rust: prefer `rusqlite` with the `bundled` feature (statically links sqlite3) for the same property.
- C++: vendor `sqlite3.c` directly, or use a well-known wrapper (`sqlite_modern_cpp`) atop a bundled amalgamation. Avoid system sqlite3 unless distributing per-platform packages.

### 14.4 Language Sidebars

#### Rust

- **Errors**: `thiserror` for typed errors per module + `anyhow::Result` at command boundaries works well. Match the upstream `fmt.Errorf("context: %w", err)` style with `.context("...")` from `anyhow` or `.map_err(|e| MyError::Wrapped(e))`.
- **CLI**: `clap` with derive macros covers cobra's surface cleanly. Replicate flag defaults, alias rules, and the hidden `--smart` flag (Cobra's `MarkHidden`).
- **JSON**: `serde` + `serde_json` with `#[serde(rename = "...")]` for Go-style snake_case keys. Preserve **two-space indent + trailing newline** to match the Go encoder.
- **SQLite**: `rusqlite` (synchronous, matches the single-connection model) or `sqlx` (async — more complex, only worth it if you have a reason). For drop-in fidelity, sync `rusqlite` is the natural fit.
- **HTTP**: `ureq` (sync, no Tokio runtime, smaller binary) is a closer match to the Go `net/http.Client` than `reqwest`.
- **UUID**: `uuid` crate, `Uuid::new_v4().to_string()` produces the exact lowercase hyphenated format.
- **Embed**: `include_bytes!` macro for the asset corpus; `include_dir` crate if you want directory tree embedding.

#### C++ (C++20 / C++23)

- **Errors**: `std::expected<T, Error>` (C++23) or `tl::expected` (C++20 backport) at internal boundaries; `std::system_error` / typed exceptions at the top level. Match upstream's "wrap every error with context" by carrying a string message.
- **CLI**: `CLI11` is the closest analog to Cobra (subcommands, flags, defaults, validation). `cxxopts` works for simpler cases. Hidden flags require `->group("")` in CLI11.
- **JSON**: `nlohmann/json` is the de-facto choice; configure to indent with two spaces + trailing newline for byte-equivalent output.
- **SQLite**: bundle `sqlite3.c` or use `sqlite_modern_cpp`. RAII the connection and prepared statements.
- **HTTP**: `cpp-httplib` (header-only, sync) for the model calls. Avoid pulling in libcurl unless you need it elsewhere.
- **UUID**: `stduuid` or hand-rolled with `<random>` + careful formatting; verify the output is RFC 4122 v4 lowercase hyphenated.
- **Embed**: C++23 `#embed` if your toolchain supports it; otherwise CMake `configure_file` + `xxd -i`-style codegen at build time. Some teams use a small Python script to emit a `.cpp` from each asset.

### 14.5 Things That Look Like Cleanups But Aren't

A few apparent oddities are intentional and load-bearing:

- **`access_factor = max(1, log(1 + access_count))`** — the `max(1, ...)` is the baseline for new/0-access insights. Removing it makes EI collapse to 0 for new rows.
- **`edge_count` doubles bidirectional edges** — `(SELECT ... source) + (SELECT ... target)` counts each direction independently. Capped at 5 in the formula. The reference implementation chose this; preserve it.
- **`keyword + time → "hybrid"` but `time-only → "time"`** — the via label "time" should appear only when time is the sole signal.
- **Best-effort oplog** — failures must not propagate. The user-visible operation should not fail because logging failed.
- **Best-effort batch EI update in GC** — the returned candidates already have EI computed in memory; rolling back the batch update and warning to stderr is the correct behavior.
- **`mnemon embed --all` continues past row failures** — never aborts the whole backfill on one row.
- **HTTP proxies ignored for loopback endpoints** — many users have `HTTP_PROXY` set; for `localhost:11434` that is a misroute. Remote endpoints do follow it, because some gateways add credentials at the proxy.
- **Only byte-identical content is skipped** — a near-duplicate may differ in the one word that matters.

---

## 15. Out of Scope / Non-Goals

- New edge types beyond the five pinned in §5.3.
- New categories beyond §5.2.
- A stable internal API or library bindings — the contract is the CLI.
- Replacing SQLite as the storage engine.
- Authentication, multi-user, or network-exposed daemons. This binary is a local CLI; `mnemon web` listens on loopback only.
- The other programs in the upstream repository (`mnemon-horizon`, `mnemon-index`, the AML backend, the npm launcher).
- Re-deriving the embedded asset bytes. They are a fixed corpus copied from upstream.
- Integrations with hosts that are not listed in §12.2.
- Cross-store queries or any feature that would turn this into a multi-tenant system.

---

## 16. Web Workspace (`mnemon web`)

A read-only browser view of the stores: memories, graph, entities and activity.

### 16.1 Server

- Listens on `127.0.0.1:<port>` only. Prints `Mnemon Web: http://127.0.0.1:<port>` and `Read-only workspace · press Ctrl+C to stop` once ready. SIGINT and SIGTERM stop it with exit code 0.
- Errors: `web uses live read-only access; --readonly selects an immutable CLI snapshot and cannot be used with web`; `--port must be between 0 and 65535`; `listen for web workspace: ...` when the port is taken.
- Serves the files of `web/dist/`, vendored from upstream and embedded byte for byte. An unknown path without a file extension gets `index.html`, because pages are routed in the browser. Anything else unknown is 404. To refresh the files, copy `web/dist/` from the upstream commit being ported and rebuild; `tools/gen_web_assets.py` embeds whatever is there.
- Every response carries `Cache-Control: no-store`, `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer` and a Content-Security-Policy that allows only same-origin content. No CORS headers are sent.

**Request guard** (403). `Host` must be `localhost`, `127.0.0.0/8` or `[::1]`, with an optional port. `Sec-Fetch-Site`, if present, must be `same-origin` or `none`. `Origin`, if present, must appear once and equal `http://<Host>`. This keeps web pages from reading memories through DNS rebinding or cross-site requests.

**Methods.** The API accepts `GET`; assets accept `GET` and `HEAD`. Anything else is 405 with an `Allow` header.

Errors are `{"error": "<message>"}`: 400 bad query or cursor, 404 unknown store, memory or endpoint, 409 schema too old, 503 store unavailable or read timed out.

### 16.2 Live Reads

Each request opens the database with `mode=ro` (not immutable), `query_only=1` and a 250 ms busy timeout, reads in one transaction, and is cut off after 5 seconds. It sees every commit made before the request. It never migrates, records reads or creates a store. A store is refused (503) if `data`, the store directory or the database is a symlink, and is then not listed either.

### 16.3 API

| Endpoint | Parameters | Result |
|---|---|---|
| `/api/meta` | | `version`, `initial_store`, `categories`, `edge_types` |
| `/api/stores` | | `stores` |
| `/api/stores/<s>/overview` | | `total`, `edge_count`, `by_category`, `entities`, `sources`, `tags` (≤ 200 each), `recent` (12) |
| `/api/stores/<s>/memories` | filters, `limit` (24, ≤ 100), `cursor` | `items`, `total`, `next_cursor`, `truncated` |
| `/api/stores/<s>/memories/<id>` | | `memory`, `related`, `edges`, `superseded_by`, `replaces`, `truncated` |
| `/api/stores/<s>/graph` | filters, `limit` (200, ≤ 200), `focus`, `edge_type` | `nodes`, `edges` (≤ 800), `total`, `truncated` |
| `/api/stores/<s>/entities` | `q`, `limit` (50, ≤ 200), `cursor` | `items` of `{name, count}`, `total`, `next_cursor` |
| `/api/stores/<s>/activity` | `limit` (50, ≤ 200), `cursor` | `items` of `{id, operation, insight_id, available, created_at}`, `next_cursor` |

Every store result also has `updated_at`. Deleted insights and their edges never appear. Activity omits operation details, which can hold deleted content.

**Filters**: `q` (literal substring), `category`, `entity`, `tag`, `source` (exact), `importance` (minimum), `since` and `until` (`YYYY-MM-DD`, both inclusive), `sort` (`newest`, `updated`, `importance`, `relevance`). `relevance` without `q` means `newest`; with it, it prefers earlier occurrences, then shorter content, and ranks only the newest 5000 matches. Unknown or repeated parameters are errors.

**Cursors** are opaque and bound to the store and query that produced them. Their encoding differs from the Go binary's. Paging stops at 100,000 rows.

---

## Appendix A — JSON Output Sample (`mnemon remember`)

For a fresh database receiving `mnemon remember "Chose Qdrant over Milvus" --cat decision --imp 5 --entities Qdrant,Milvus`:

```json
{
  "id": "f47ac10b-58cc-4372-a567-0e02b2c3d479",
  "content": "Chose Qdrant over Milvus",
  "category": "decision",
  "importance": 5,
  "tags": [],
  "entities": ["Qdrant", "Milvus"],
  "action": "added",
  "diff_suggestion": "ADD",
  "created_at": "2026-05-10T12:34:56Z",
  "edges_created": {
    "temporal": 0,
    "entity":   0,
    "causal":   0,
    "semantic": 0
  },
  "semantic_candidates": [],
  "causal_candidates": [],
  "embedded": false,
  "effective_importance": 1.0,
  "auto_pruned": 0,
  "auto_pruned_ids": []
}
```

## Appendix B — Reference Constants Quick-Reference

```
HalfLifeDays                = 30.0
MaxInsights                 = 1000      (MNEMON_MAX_INSIGHTS)
AutoPruneMinAge             = 24 h      (MNEMON_AUTO_PRUNE_MIN_AGE)
PruneBatchSize              = 10
MaxOplogEntries             = 5000
MaxContentChars             = 8000
MaxTagChars                 = 100
MaxTagsPerInsight           = 20
MaxEntityChars              = 200
MaxEntitiesPerInsight       = 50

temporalWindowHours         = 24.0
maxProximityEdges           = 10

maxEntityLinks              = 5         (per-entity neighbor cap)
maxTotalEntityEdges         = 50

minCausalOverlap            = 0.15
causalLookback              = 10

minSemanticSimilarity       = 0.10      (token-overlap fallback)
reviewSemanticThreshold     = 0.40
autoSemanticThreshold       = 0.80
maxSemanticCandidates       = 5
maxAutoSemanticEdges        = 3

maxCausalCandidates         = 10

anchorTopK                  = 20        (per-signal RRF cap)
RRF_K                       = 60
λ₁ (structural)             = 1.0
λ₂ (semantic)               = 0.4
vector-search threshold     = 0.1       (drop hits with cos ≤ 0.1)

superseded score factor     = 0.25

rerank weights with embed   = kw 0.30, ent 0.15, sim 0.35, graph 0.20
rerank weights no embed     = kw 0.45, ent 0.25,           graph 0.30

per-intent traversal:
  WHY     beam 15  depth 5  visited 500
  WHEN    beam 10  depth 5  visited 400
  ENTITY  beam 10  depth 4  visited 400
  GENERAL beam 10  depth 4  visited 500

immune predicate            = importance ≥ 4 OR access_count ≥ 3
base_weight (importance)    = 5→1.00, 4→0.80, 3→0.50, 2→0.30, else→0.15

diff cosine threshold       = 0.85
diff phrase lists (en+zh)   = §7.3
stopwords (en)              = §7.1.1
acronym stopwords           = §7.2.2
tech dictionary             = §7.2.3
intent edge weights         = §7.5.1
intent cues                 = §7.5
causal regex                = §7.4.3
sub-type regex              = §7.4.3 (prevents/enables/causes)
entity regex (6 patterns)   = §7.2.1

UUID                        = RFC 4122 v4, lowercase hyphenated
Timestamps                  = RFC 3339 UTC
Embedding blob              = little-endian f32 sequence
Default Ollama endpoint     = http://localhost:11434
Default Ollama model        = nomic-embed-text
Probe timeout               = 2 s       (10 s for the embedding fallback)
Extraction, judge timeout   = 15 s
Judge questions per request = 16
Embed request timeout       = 30 s read/write, 5 s connect
```
