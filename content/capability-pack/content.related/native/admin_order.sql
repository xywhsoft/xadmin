DROP INDEX IF EXISTS idx_content_related_source;
CREATE INDEX idx_content_related_source ON content_related(source_content_id,update_time) WHERE delete_time=0;
DROP INDEX IF EXISTS idx_content_related_target;
CREATE INDEX idx_content_related_target ON content_related(related_content_id,update_time) WHERE delete_time=0;
