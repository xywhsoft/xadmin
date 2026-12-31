CREATE INDEX IF NOT EXISTS idx_workflow_notification_stats
  ON content_workflow_notification(action,create_time,read_status);
