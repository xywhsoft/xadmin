CREATE TABLE IF NOT EXISTS view_visitor (
    content_id INTEGER NOT NULL,
    visitor_key TEXT NOT NULL,
    last_view_time INTEGER NOT NULL,
    PRIMARY KEY(content_id,visitor_key)
) WITHOUT ROWID;

INSERT INTO view_visitor(content_id,visitor_key,last_view_time)
SELECT content_id,visitor_key,max(create_time) FROM view_log GROUP BY content_id,visitor_key
ON CONFLICT(content_id,visitor_key) DO UPDATE SET last_view_time=max(last_view_time,excluded.last_view_time);

CREATE TRIGGER IF NOT EXISTS view_log_visit AFTER INSERT ON view_log BEGIN
    INSERT INTO view_visitor(content_id,visitor_key,last_view_time) VALUES(new.content_id,new.visitor_key,new.create_time)
    ON CONFLICT(content_id,visitor_key) DO UPDATE SET last_view_time=max(last_view_time,excluded.last_view_time);
END;

CREATE INDEX IF NOT EXISTS idx_view_public_rank ON view_counter(view_count DESC,content_id);
CREATE INDEX IF NOT EXISTS idx_view_admin_rank ON view_counter(view_count DESC,last_view_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_view_log_time ON view_log(create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_view_daily_order ON view_daily_stat(stat_date DESC,view_count DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_view_daily_legacy ON view_daily_stat(stat_date)
WHERE length(stat_date) BETWEEN 8 AND 10 AND stat_date NOT GLOB '*[^0-9]*';
