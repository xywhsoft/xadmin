CREATE TABLE IF NOT EXISTS content_import_payload (
  job_id INTEGER PRIMARY KEY REFERENCES content_import_job(id) ON DELETE CASCADE,
  payload BLOB NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_import_job_status ON content_import_job(status,create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_export_job_status ON content_export_job(status,create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_import_job_failures ON content_import_job(finish_time DESC,id DESC) WHERE fail_count>0;
