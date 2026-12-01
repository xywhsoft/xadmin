ALTER TABLE content_search_index ADD COLUMN public_summary TEXT;
ALTER TABLE content_search_index ADD COLUMN public_keywords TEXT;
ALTER TABLE content_search_index ADD COLUMN public_body TEXT;
ALTER TABLE content_search_index ADD COLUMN postings_dirty INTEGER NOT NULL DEFAULT 1;

CREATE TABLE content_search_gram (
  gram INTEGER NOT NULL,
  content_id INTEGER NOT NULL,
  is_public INTEGER NOT NULL,
  PRIMARY KEY(gram, content_id)
) WITHOUT ROWID;
CREATE INDEX idx_content_search_gram_content ON content_search_gram(content_id);

CREATE TRIGGER tr_content_search_index_remove AFTER DELETE ON content_search_index
BEGIN
  DELETE FROM content_search_gram WHERE content_id=OLD.content_id;
END;

CREATE TRIGGER tr_content_search_index_compat AFTER UPDATE OF title,summary,keywords,body ON content_search_index
WHEN NEW.postings_dirty=0 AND
  (OLD.title IS NOT NEW.title OR OLD.summary IS NOT NEW.summary OR OLD.keywords IS NOT NEW.keywords OR OLD.body IS NOT NEW.body)
BEGIN
  UPDATE content_search_index SET postings_dirty=1 WHERE id=NEW.id;
END;
