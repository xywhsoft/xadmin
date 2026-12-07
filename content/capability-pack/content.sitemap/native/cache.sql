CREATE TABLE IF NOT EXISTS content_sitemap_cache (
	id INTEGER PRIMARY KEY CHECK(id=1),
	revision INTEGER NOT NULL DEFAULT 0,
	dirty_reason TEXT NOT NULL DEFAULT '',
	dirty_content INTEGER NOT NULL DEFAULT 0,
	dirty_time INTEGER NOT NULL DEFAULT 0,
	export_revision INTEGER NOT NULL DEFAULT -1,
	generated_at INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO content_sitemap_cache(id) VALUES(1);
