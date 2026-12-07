CREATE TRIGGER IF NOT EXISTS static_legacy_content_changed
AFTER UPDATE OF title,payload_json,category_id,status,is_draft,delete_time ON content_item
WHEN EXISTS(SELECT 1 FROM content_core_state WHERE native_active=0)
BEGIN
  INSERT OR IGNORE INTO static_legacy_artifact(artifact_id)
  SELECT id FROM static_artifact WHERE target_type='content' AND target_id=new.id;
  UPDATE static_artifact_file SET valid=0 WHERE artifact_id IN
    (SELECT id FROM static_artifact WHERE target_type='content' AND target_id=new.id);
END;

CREATE TRIGGER IF NOT EXISTS static_legacy_processed_update
AFTER UPDATE OF valid ON static_artifact_file WHEN new.valid=1
BEGIN
  DELETE FROM static_legacy_artifact WHERE artifact_id=new.artifact_id;
END;
