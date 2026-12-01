CREATE INDEX IF NOT EXISTS idx_static_rule_enabled ON static_rule(id) WHERE status=1;
CREATE INDEX IF NOT EXISTS idx_static_artifact_target ON static_artifact(target_type,target_id,update_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_static_artifact_url_ci ON static_artifact(path COLLATE NOCASE,id DESC);

CREATE TABLE IF NOT EXISTS static_artifact_file (
  artifact_id INTEGER PRIMARY KEY,
  file_key TEXT NOT NULL,
  size INTEGER NOT NULL,
  valid INTEGER NOT NULL DEFAULT 1,
  restricted INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_static_artifact_file_key ON static_artifact_file(file_key);

CREATE TABLE IF NOT EXISTS static_retired_file (
  file_key TEXT PRIMARY KEY
);
CREATE TABLE IF NOT EXISTS static_retired_url (
  path TEXT PRIMARY KEY COLLATE NOCASE
);

CREATE TRIGGER IF NOT EXISTS static_artifact_forget_on_delete AFTER DELETE ON static_artifact
BEGIN
  INSERT OR IGNORE INTO static_retired_url(path) VALUES(old.path);
  DELETE FROM static_artifact_file WHERE artifact_id=old.id;
END;

CREATE TRIGGER IF NOT EXISTS static_artifact_retire_renamed_url AFTER UPDATE OF path ON static_artifact
  WHEN old.path<>new.path COLLATE NOCASE
BEGIN
  INSERT OR IGNORE INTO static_retired_url(path) VALUES(old.path);
END;

CREATE TRIGGER IF NOT EXISTS static_file_retire_on_delete AFTER DELETE ON static_artifact_file
BEGIN
  INSERT OR IGNORE INTO static_retired_file(file_key) VALUES(old.file_key);
END;

CREATE TRIGGER IF NOT EXISTS static_file_retire_on_replace AFTER UPDATE OF file_key ON static_artifact_file
  WHEN old.file_key<>new.file_key
BEGIN
  INSERT OR IGNORE INTO static_retired_file(file_key) VALUES(old.file_key);
END;
