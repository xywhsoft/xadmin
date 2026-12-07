ALTER TABLE comment_item ADD COLUMN hide_token_hash TEXT NOT NULL DEFAULT '';

CREATE INDEX IF NOT EXISTS idx_comment_public_order ON comment_item(content_id,create_time,id) WHERE status=1 AND delete_time=0;
CREATE INDEX IF NOT EXISTS idx_comment_content_recent ON comment_item(content_id,create_time) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_comment_ip_recent ON comment_item(ip,create_time) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_comment_pending_order ON comment_item(create_time,id) WHERE status=0 AND delete_time=0;

INSERT OR IGNORE INTO comment_thread(content_id,create_time,update_time)
SELECT content_id,min(create_time),max(update_time) FROM comment_item WHERE content_id>0 GROUP BY content_id;

UPDATE comment_thread AS thread SET
comment_count=(SELECT count(*) FROM comment_item WHERE content_id=thread.content_id AND delete_time=0),
visible_count=(SELECT count(*) FROM comment_item WHERE content_id=thread.content_id AND status=1 AND delete_time=0);
