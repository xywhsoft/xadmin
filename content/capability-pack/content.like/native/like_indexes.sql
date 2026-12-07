CREATE INDEX IF NOT EXISTS idx_like_counter_rank ON like_counter(like_count DESC,update_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_like_record_update ON like_record(update_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_like_record_content_update ON like_record(content_id,update_time DESC,id DESC);

INSERT INTO like_counter(content_id,like_count,update_time)
SELECT content_id,sum(status=1),max(update_time) FROM like_record WHERE content_id>0 GROUP BY content_id
ON CONFLICT(content_id) DO UPDATE SET like_count=excluded.like_count;

UPDATE like_counter SET like_count=0
WHERE NOT EXISTS (SELECT 1 FROM like_record WHERE content_id=like_counter.content_id);
