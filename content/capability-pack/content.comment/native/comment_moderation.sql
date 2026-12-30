DROP INDEX IF EXISTS idx_comment_item_audit;
DROP INDEX IF EXISTS idx_comment_pending_order;
CREATE INDEX IF NOT EXISTS idx_comment_item_moderation ON comment_item(delete_time,status,create_time);
CREATE INDEX IF NOT EXISTS idx_comment_hidden ON comment_audit_log(comment_id) WHERE action='hide';
