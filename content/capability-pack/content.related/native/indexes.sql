CREATE INDEX IF NOT EXISTS idx_related_visible_order
ON content_related(source_content_id,weight DESC,update_time DESC,id DESC)
WHERE status=1 AND delete_time=0;

CREATE INDEX IF NOT EXISTS idx_related_admin_order
ON content_related(update_time DESC,id DESC) WHERE delete_time=0;

CREATE INDEX IF NOT EXISTS idx_related_live_rules_by_target
ON content_related(related_content_id,source_content_id) WHERE relation_type='rule' AND delete_time=0;
