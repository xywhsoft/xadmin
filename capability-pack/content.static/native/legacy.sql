CREATE TABLE IF NOT EXISTS static_legacy_artifact (
  artifact_id INTEGER PRIMARY KEY
);

INSERT OR IGNORE INTO static_legacy_artifact(artifact_id)
SELECT id FROM static_artifact
WHERE NOT EXISTS(SELECT 1 FROM static_artifact_file f WHERE f.artifact_id=static_artifact.id);

CREATE TRIGGER IF NOT EXISTS static_legacy_enqueue AFTER INSERT ON static_artifact
BEGIN
  INSERT OR IGNORE INTO static_legacy_artifact(artifact_id) VALUES(new.id);
END;

CREATE TRIGGER IF NOT EXISTS static_legacy_discard AFTER DELETE ON static_artifact
BEGIN
  DELETE FROM static_legacy_artifact WHERE artifact_id=old.id;
END;

CREATE TRIGGER IF NOT EXISTS static_legacy_processed AFTER INSERT ON static_artifact_file
BEGIN
  DELETE FROM static_legacy_artifact WHERE artifact_id=new.artifact_id;
END;
