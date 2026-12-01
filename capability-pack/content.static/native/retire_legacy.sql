CREATE TABLE IF NOT EXISTS static_legacy_public (
  path TEXT PRIMARY KEY COLLATE NOCASE,
  archive_key TEXT NOT NULL DEFAULT '',
  pending INTEGER NOT NULL DEFAULT 1
);
CREATE INDEX IF NOT EXISTS idx_static_legacy_public_pending ON static_legacy_public(path) WHERE pending=1;

INSERT OR IGNORE INTO static_legacy_public(path)
SELECT path FROM static_artifact WHERE target_type='content' AND length(hash)<>64;

CREATE TRIGGER IF NOT EXISTS static_legacy_public_written AFTER INSERT ON static_artifact
WHEN new.target_type='content' AND length(new.hash)<>64
BEGIN
  INSERT INTO static_legacy_public(path) VALUES(new.path)
    ON CONFLICT(path) DO UPDATE SET pending=1;
END;
