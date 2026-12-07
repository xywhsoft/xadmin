CREATE INDEX IF NOT EXISTS idx_revision_order ON content_revision(revision_no DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_revision_action_order ON content_revision(action,revision_no DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_revision_status_order ON content_revision(status,revision_no DESC,id DESC);
