CREATE TABLE IF NOT EXISTS content_workflow_schedule (
  content_id INTEGER PRIMARY KEY,
  publish_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_content_workflow_schedule_due
  ON content_workflow_schedule(publish_at,content_id);
CREATE INDEX IF NOT EXISTS idx_content_workflow_round
  ON content_workflow_log(content_id,id DESC)
  WHERE action IN ('submit','reject','offline','schedule','publish','scheduled-publish');
CREATE INDEX IF NOT EXISTS idx_content_workflow_approvals
  ON content_workflow_log(content_id,id,operator_id) WHERE action='approve';
