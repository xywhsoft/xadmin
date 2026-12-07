ALTER TABLE content_media_ref ADD COLUMN position INTEGER NOT NULL DEFAULT 0;
CREATE INDEX IF NOT EXISTS idx_media_ref_content_type ON content_media_ref(content_id,ref_type,media_id);
CREATE INDEX IF NOT EXISTS idx_media_ref_content_order ON content_media_ref(content_id,position,id);
CREATE INDEX IF NOT EXISTS idx_media_ref_public ON content_media_ref(media_id,id,content_id) WHERE content_id>0;
CREATE INDEX IF NOT EXISTS idx_media_ref_media_time ON content_media_ref(media_id,create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_media_ref_time ON content_media_ref(create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_media_admin_mime ON content_media(mime,id DESC) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_media_admin_mime_status ON content_media(mime,status,id DESC) WHERE delete_time=0;
