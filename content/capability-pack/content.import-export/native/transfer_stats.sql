DROP INDEX IF EXISTS idx_import_job_status;
CREATE INDEX idx_import_job_status ON content_import_job(
    status,create_time DESC,id DESC,total_count,success_count,fail_count,finish_time);
DROP INDEX IF EXISTS idx_export_job_status;
CREATE INDEX idx_export_job_status ON content_export_job(
    status,create_time DESC,id DESC,total_count,finish_time);
