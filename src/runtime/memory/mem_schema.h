// mem_schema.h — SQLite DDL shared verbatim with kimix_native._memory_compat.SCHEMA_SQL.
// Mirrored constant (regenerate via tests when schema version bumps).
#pragma once

namespace kimix::runtime::memory {

inline const char kMemorySchemaSql[] = R"SQLMEM(
CREATE TABLE IF NOT EXISTS meta (
  key TEXT PRIMARY KEY,
  value TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS snapshots (
  snapshot_id TEXT PRIMARY KEY,
  repo_id TEXT NOT NULL,
  kind TEXT NOT NULL CHECK(kind IN ('commit', 'worktree')),
  commit_sha TEXT,
  base_commit_sha TEXT,
  branch TEXT,
  worktree_id TEXT,
  tree_hash TEXT NOT NULL,
  created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS snapshot_files (
  snapshot_id TEXT NOT NULL REFERENCES snapshots(snapshot_id) ON DELETE CASCADE,
  path TEXT NOT NULL,
  content BLOB,
  PRIMARY KEY (snapshot_id, path)
);

CREATE TABLE IF NOT EXISTS task_runs (
  task_id TEXT PRIMARY KEY,
  repo_id TEXT NOT NULL,
  base_rev_id TEXT NOT NULL,
  result_rev_id TEXT,
  worktree_id TEXT,
  intent TEXT NOT NULL,
  outcome TEXT NOT NULL CHECK(outcome IN ('success', 'partial', 'failed', 'aborted')),
  verification_json TEXT NOT NULL DEFAULT '{}',
  diff_excerpt TEXT,
  trajectory_uri TEXT,
  created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS memories (
  id TEXT PRIMARY KEY,
  repo_scope TEXT NOT NULL,
  branch_scope TEXT NOT NULL DEFAULT '*',
  kind TEXT NOT NULL CHECK(kind IN ('task_summary','lesson','experience','pitfall','decision','fact')),
  title TEXT NOT NULL,
  trigger_text TEXT NOT NULL DEFAULT '',
  body_json TEXT NOT NULL,
  keywords_json TEXT NOT NULL DEFAULT '[]',
  scope_json TEXT NOT NULL DEFAULT '{}',
  lifecycle TEXT NOT NULL DEFAULT 'draft' CHECK(lifecycle IN ('draft','active','superseded','archived')),
  superseded_by TEXT REFERENCES memories(id) ON DELETE SET NULL,
  trust_level TEXT NOT NULL DEFAULT 'agent_inferred' CHECK(trust_level IN ('human_verified','test_verified','agent_inferred','untrusted_import')),
  locked_by_human INTEGER NOT NULL DEFAULT 0 CHECK(locked_by_human IN (0, 1)),
  importance REAL NOT NULL DEFAULT 0.5,
  version INTEGER NOT NULL DEFAULT 1,
  embed_model_id TEXT,
  embed_source_hash TEXT,
  created_by TEXT NOT NULL,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  last_verified_at TEXT
);

CREATE INDEX IF NOT EXISTS idx_memories_scope_life
  ON memories(repo_scope, lifecycle, branch_scope, kind);
CREATE INDEX IF NOT EXISTS idx_memories_updated
  ON memories(updated_at DESC);

CREATE TABLE IF NOT EXISTS anchors (
  id TEXT PRIMARY KEY,
  repo_id TEXT NOT NULL,
  kind TEXT NOT NULL CHECK(kind IN ('range','file','path_glob','symbol','test_ref')),
  path TEXT,
  start_line INTEGER,
  end_line INTEGER,
  byte_start INTEGER,
  byte_end INTEGER,
  symbol_key TEXT,
  watch_scope TEXT NOT NULL DEFAULT 'range' CHECK(watch_scope IN ('range','signature','file','path_glob')),
  verified_rev_id TEXT NOT NULL,
  bound_blob_hash TEXT,
  bound_range_hash TEXT,
  bound_norm_hash TEXT,
  bound_sig_hash TEXT,
  code_excerpt_at_verified TEXT,
  version INTEGER NOT NULL DEFAULT 1
);

CREATE INDEX IF NOT EXISTS idx_anchors_repo_path ON anchors(repo_id, path);
CREATE INDEX IF NOT EXISTS idx_anchors_symbol ON anchors(repo_id, symbol_key);

CREATE TABLE IF NOT EXISTS memory_anchors (
  memory_id TEXT NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
  anchor_id TEXT NOT NULL REFERENCES anchors(id) ON DELETE CASCADE,
  rel TEXT NOT NULL CHECK(rel IN ('applies_to','evidence_at','demonstrated_by','tested_by','counterexample')),
  role TEXT NOT NULL DEFAULT 'primary' CHECK(role IN ('primary','context','example','anti_example','test')),
  strength TEXT NOT NULL DEFAULT 'explicit' CHECK(strength IN ('explicit','symbol','inferred')),
  weight REAL NOT NULL DEFAULT 1.0,
  PRIMARY KEY (memory_id, anchor_id, rel, role)
);

CREATE INDEX IF NOT EXISTS idx_mem_anchors_anchor ON memory_anchors(anchor_id);

CREATE TABLE IF NOT EXISTS anchor_observations (
  anchor_id TEXT NOT NULL REFERENCES anchors(id) ON DELETE CASCADE,
  snapshot_id TEXT NOT NULL REFERENCES snapshots(snapshot_id) ON DELETE CASCADE,
  path TEXT,
  start_line INTEGER,
  end_line INTEGER,
  match_state TEXT NOT NULL CHECK(match_state IN ('unchanged','shifted','moved_candidate','partial','modified','deleted','ambiguous')),
  norm_hash TEXT,
  sig_hash TEXT,
  candidate_path TEXT,
  candidate_start_line INTEGER,
  candidate_end_line INTEGER,
  confidence REAL NOT NULL DEFAULT 1.0,
  observed_at TEXT NOT NULL,
  PRIMARY KEY (anchor_id, snapshot_id)
);

CREATE INDEX IF NOT EXISTS idx_obs_range
  ON anchor_observations(snapshot_id, path, start_line, end_line);

CREATE TABLE IF NOT EXISTS memory_links (
  src_id TEXT NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
  dst_id TEXT NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
  rel TEXT NOT NULL CHECK(rel IN ('supports','contradicts','supersedes','related','derived_from','part_of')),
  weight REAL NOT NULL DEFAULT 1.0,
  created_at TEXT NOT NULL,
  PRIMARY KEY (src_id, dst_id, rel),
  CHECK (src_id != dst_id)
);

CREATE INDEX IF NOT EXISTS idx_links_dst ON memory_links(dst_id, rel);

CREATE TABLE IF NOT EXISTS memory_events (
  seq INTEGER PRIMARY KEY AUTOINCREMENT,
  memory_id TEXT NOT NULL,
  version INTEGER NOT NULL,
  op TEXT NOT NULL CHECK(op IN ('create','patch','link','unlink','rebind','verify','archive','restore','delete','purge','import')),
  actor TEXT NOT NULL,
  reason TEXT,
  patch_json TEXT NOT NULL,
  idempotency_key TEXT UNIQUE,
  created_at TEXT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_events_mem_ver ON memory_events(memory_id, version);

CREATE TABLE IF NOT EXISTS impact_batches (
  batch_id TEXT PRIMARY KEY,
  repo_id TEXT NOT NULL,
  base_rev_id TEXT NOT NULL,
  target_rev_id TEXT NOT NULL,
  policy_json TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'open' CHECK(status IN ('open','closed')),
  created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS impact_items (
  batch_id TEXT NOT NULL REFERENCES impact_batches(batch_id) ON DELETE CASCADE,
  memory_id TEXT NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
  anchor_id TEXT NOT NULL REFERENCES anchors(id) ON DELETE CASCADE,
  hint_level TEXT NOT NULL CHECK(hint_level IN ('H0_RELOCATED','H1_CONTEXT','H2_MODIFIED','H3_MISSING','H4_CONTRADICTED')),
  facts_json TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'pending' CHECK(status IN ('pending','deferred','resolved','dismissed')),
  resolution_json TEXT,
  updated_at TEXT NOT NULL,
  PRIMARY KEY (batch_id, memory_id, anchor_id)
);

CREATE TABLE IF NOT EXISTS outbox (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  kind TEXT NOT NULL,
  entity_id TEXT NOT NULL,
  source_hash TEXT,
  payload_json TEXT NOT NULL DEFAULT '{}',
  attempts INTEGER NOT NULL DEFAULT 0,
  status TEXT NOT NULL DEFAULT 'pending' CHECK(status IN ('pending','processing','done','failed')),
  last_error TEXT,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS memory_feedback (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  memory_id TEXT NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
  task_id TEXT,
  signal TEXT NOT NULL CHECK(signal IN ('helpful','misleading','irrelevant','test_failed')),
  note TEXT NOT NULL DEFAULT '',
  actor TEXT NOT NULL,
  created_at TEXT NOT NULL
);

CREATE VIRTUAL TABLE IF NOT EXISTS memories_fts_word USING fts5(
  memory_id UNINDEXED,
  title,
  trigger_text,
  body_text,
  keywords_text,
  identifier_tokens,
  path_symbol_text,
  tokenize = "unicode61 remove_diacritics 2",
  prefix = "2 3"
);

CREATE VIRTUAL TABLE IF NOT EXISTS memories_fts_ngram USING fts5(
  memory_id UNINDEXED,
  ngram_tokens,
  tokenize = "unicode61"
);
)SQLMEM";

} // namespace kimix::runtime::memory
