CREATE INDEX IF NOT EXISTS idx_topic_content_item_order ON topic_content(content_id,sort,topic_id);
CREATE INDEX IF NOT EXISTS idx_topic_content_topic_order ON topic_content(topic_id,sort,content_id);
CREATE INDEX IF NOT EXISTS idx_topic_content_count ON topic(content_count DESC,id) WHERE delete_time=0;

UPDATE topic SET content_count=(SELECT count(*) FROM topic_content WHERE topic_id=topic.id);

CREATE TRIGGER IF NOT EXISTS topic_content_added AFTER INSERT ON topic_content BEGIN
    UPDATE topic SET content_count=content_count+1 WHERE id=new.topic_id;
END;

CREATE TRIGGER IF NOT EXISTS topic_content_removed AFTER DELETE ON topic_content BEGIN
    UPDATE topic SET content_count=content_count-1 WHERE id=old.topic_id;
END;
