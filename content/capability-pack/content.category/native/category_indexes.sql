-- The content column is the indexed projection of existing active bindings.
UPDATE content_item AS item
SET category_id = (
	SELECT bind.category_id FROM content_category_bind AS bind
	WHERE bind.content_id = item.id AND bind.status = 1 AND bind.delete_time = 0
)
WHERE item.delete_time = 0 AND EXISTS (
	SELECT 1 FROM content_category_bind AS bind
	WHERE bind.content_id = item.id AND bind.status = 1 AND bind.delete_time = 0
	  AND bind.category_id <> item.category_id
);

INSERT OR IGNORE INTO content_category_bind(content_id, category_id, status, create_time, update_time, delete_time)
SELECT item.id, item.category_id, 1, strftime('%s','now'), strftime('%s','now'), 0
FROM content_item AS item WHERE item.category_id > 0 AND item.delete_time = 0
  AND NOT EXISTS (SELECT 1 FROM content_category_bind AS bind WHERE bind.content_id = item.id AND bind.delete_time = 0);

CREATE INDEX IF NOT EXISTS idx_content_category_path ON content_category(path) WHERE delete_time = 0;
CREATE INDEX IF NOT EXISTS idx_content_category_slug_live ON content_category(slug, path, id) WHERE delete_time = 0 AND status = 1;
