#ifndef XADMIN_NATIVE_SITEMAP_INTERNAL_H
#define XADMIN_NATIVE_SITEMAP_INTERNAL_H

#include "sitemap.h"
#include "pack_http.h"

#define SITEMAP_PAGE_ROWS 5000
#define SITEMAP_STATUS_FILTER INT32_MAX
#define SITEMAP_ORDER " ORDER BY content_item.update_time DESC,content_item.id DESC"

enum SitemapDocument {SITEMAP_XML, SITEMAP_INDEX, SITEMAP_RSS, SITEMAP_ROBOTS, SITEMAP_DOCUMENT_COUNT};
enum SitemapStatement {SITEMAP_UPSERT, SITEMAP_DISABLE, SITEMAP_DIRTY, SITEMAP_STATE, SITEMAP_REVISION, SITEMAP_PUBLISH,
	SITEMAP_ENTRIES, SITEMAP_STATS, SITEMAP_STATEMENT_COUNT};

typedef struct SitemapState {
	int64 revision;
	int64 dirtyContent;
	int64 dirtyTime;
	int64 exportRevision;
	int64 generatedAt;
	char reason[32];
} SitemapState;

typedef struct SitemapMemory {
	xstrbuf body;
	int64 revision;
	uint64 savedAt;
} SitemapMemory;

extern struct SitemapPack {
	sqlite3* db;
	sqlite3_stmt* stmt[SITEMAP_STATEMENT_COUNT];
	ContentPublicQuery page;
	ContentPublicQuery feed;
	ContentPublicQuery rebuild;
	ContentPublicQuery item;
	ContentPublicQuery count;
	ContentPublicQuery prune;
	int pageLimit;
	int pageOffset;
	int feedLimit;
	int rebuildLimit;
	int itemId;
	int pruneLimit;
	int pruneTime;
	const char* xid;
	const char* dataPath;
	const char* keyField;
	char* baseUrl;
	int ttl;
	int maxEntries;
	int maxRefresh;
	int maxRss;
	bool access;
	SitemapMemory memory[SITEMAP_DOCUMENT_COUNT];
} Sitemap;

extern const char SitemapWorkbench[];
extern const char* const SitemapFileNames[SITEMAP_DOCUMENT_COUNT + 2];

char* Sitemap_ItemPath(int64 id, const char* key, char fallback[128]);
char* Sitemap_Absolute(const char* path);
bool Sitemap_Count(int64* value);
bool Sitemap_ReadState(SitemapState* state);
bool Sitemap_ReadRevision(int64* revision);
bool Sitemap_Rebuild(int limit, int* saved);
bool Sitemap_BuildDocument(enum SitemapDocument kind, int64 page, xstrbuf* body);
bool Sitemap_BuildIndex(int64 total, xstrbuf* body);
bool Sitemap_Publish(int64 generation, const SitemapState* state);

#endif
