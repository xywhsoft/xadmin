CREATE INDEX IF NOT EXISTS idx_content_access_active_target
ON content_access_rule(content_id) WHERE status=1 AND delete_time=0;
