DROP INDEX IF EXISTS idx_comment_notification_status;
CREATE INDEX IF NOT EXISTS idx_comment_audit_time ON comment_audit_log(create_time);
CREATE INDEX IF NOT EXISTS idx_comment_notification_time ON comment_notification(create_time);
