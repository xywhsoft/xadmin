CREATE INDEX IF NOT EXISTS idx_content_tag_item_order ON content_tag(content_id,sort,tag_id);
CREATE INDEX IF NOT EXISTS idx_tag_content_count ON tag(content_count DESC,id) WHERE delete_time=0;

UPDATE tag SET content_count=(SELECT count(*) FROM content_tag WHERE tag_id=tag.id);

CREATE TRIGGER IF NOT EXISTS content_tag_added AFTER INSERT ON content_tag BEGIN
    UPDATE tag SET content_count=content_count+1 WHERE id=new.tag_id;
END;

CREATE TRIGGER IF NOT EXISTS content_tag_removed AFTER DELETE ON content_tag BEGIN
    UPDATE tag SET content_count=content_count-1 WHERE id=old.tag_id;
END;
