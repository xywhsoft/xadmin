ALTER TABLE content_redirect ADD COLUMN content_id INTEGER;
CREATE INDEX IF NOT EXISTS idx_content_redirect_owner ON content_redirect(content_id)
	WHERE content_id>0 AND delete_time=0;
CREATE INDEX IF NOT EXISTS idx_content_redirect_legacy ON content_redirect(id)
	WHERE content_id IS NULL;
