CREATE TABLE IF NOT EXISTS static_access_refresh(
    artifact_id INTEGER PRIMARY KEY,
    due INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO static_access_refresh(artifact_id) SELECT artifact_id FROM static_artifact_file WHERE restricted=1;
CREATE INDEX IF NOT EXISTS idx_static_access_refresh_due ON static_access_refresh(due,artifact_id);
