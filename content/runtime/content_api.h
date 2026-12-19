#ifndef XADMIN_CONTENT_API_H
#define XADMIN_CONTENT_API_H

enum ContentListScope {
	CONTENT_LIST_PUBLIC, CONTENT_LIST_ADMIN, CONTENT_LIST_DRAFTS, CONTENT_LIST_BASE_COUNT,
	CONTENT_LIST_SCOPE_COUNT = CONTENT_LIST_BASE_COUNT * (CONTENT_HAS_CATEGORY ? 2 : 1)
};

enum ContentCursorSort {CONTENT_CURSOR_ID, CONTENT_CURSOR_UPDATED, CONTENT_CURSOR_SORT_COUNT};

typedef struct ContentStatements {
	sqlite3* db;
	sqlite3_stmt* publicDetail;
	sqlite3_stmt* adminDetail;
#ifdef CONTENT_MODEL_SELECT
	sqlite3_stmt* modelDetail;
#endif
	sqlite3_stmt* publicReadable;
#ifdef CONTENT_DETAIL_KEY_COLUMN
	sqlite3_stmt* publicDetailKey;
	sqlite3_stmt* adminDetailKey;
#endif
#if CONTENT_POLICY_ENABLED
	sqlite3_stmt* publicExists;
#endif
#if CONTENT_HAS_CATEGORY
	sqlite3_stmt* categoryContents;
#endif
	sqlite3_stmt* lists[CONTENT_LIST_SCOPE_COUNT][CONTENT_SORT_COUNT][2];
	sqlite3_stmt* counts[CONTENT_LIST_SCOPE_COUNT];
	sqlite3_stmt* cursors[1 + CONTENT_HAS_CATEGORY][CONTENT_CURSOR_SORT_COUNT][2][2];
	sqlite3_stmt* insert;
	sqlite3_stmt* update;
	sqlite3_stmt* remove;
	xtemplate* detailPage;
	xtemplate* indexPage;
} ContentStatements;

static ContentStatements G_Content;
static const XAdminHostContext* G_ContentHost;
#if CONTENT_ISOLATED_WRITES
static xmutex* ContentWriter;
#endif

static void Content_LockWriter(void)
{
#if CONTENT_ISOLATED_WRITES
	xrtMutexLock(ContentWriter);
#endif
}

static void Content_UnlockWriter(void)
{
#if CONTENT_ISOLATED_WRITES
	xrtMutexUnlock(ContentWriter);
#endif
}

static void Content_CloseReadStatements(ContentStatements* runtime)
{
	sqlite3_finalize(runtime->publicDetail);
	for (size_t scope = 0; scope < CONTENT_LIST_SCOPE_COUNT; scope++) {
		sqlite3_finalize(runtime->counts[scope]);
		for (size_t sort = 0; sort < CONTENT_SORT_COUNT; sort++)
			for (size_t asc = 0; asc < 2; asc++) sqlite3_finalize(runtime->lists[scope][sort][asc]);
	}
	for (size_t scope = 0; scope <= CONTENT_HAS_CATEGORY; scope++)
		for (size_t sort = 0; sort < CONTENT_CURSOR_SORT_COUNT; sort++)
			for (size_t asc = 0; asc < 2; asc++)
				for (size_t after = 0; after < 2; after++)
					sqlite3_finalize(runtime->cursors[scope][sort][asc][after]);
}

static void Content_ReleaseRuntime(void)
{
#if CONTENT_ISOLATED_WRITES
	if (ContentWriter) xrtMutexDestroy(ContentWriter);
	ContentWriter = NULL;
#endif
	Content_CloseReadStatements(&G_Content);
	sqlite3_finalize(G_Content.adminDetail);
#ifdef CONTENT_MODEL_SELECT
	sqlite3_finalize(G_Content.modelDetail);
#endif
	sqlite3_finalize(G_Content.publicReadable);
#ifdef CONTENT_DETAIL_KEY_COLUMN
	sqlite3_finalize(G_Content.publicDetailKey);
	sqlite3_finalize(G_Content.adminDetailKey);
#endif
#if CONTENT_POLICY_ENABLED
	sqlite3_finalize(G_Content.publicExists);
#endif
#if CONTENT_HAS_CATEGORY
	sqlite3_finalize(G_Content.categoryContents);
#endif
	sqlite3_finalize(G_Content.insert);
	sqlite3_finalize(G_Content.update);
	sqlite3_finalize(G_Content.remove);
	if (G_Content.db) sqlite3_close(G_Content.db);
	xrtTemplateRelease(G_Content.detailPage);
	xrtTemplateRelease(G_Content.indexPage);
	memset(&G_Content, 0, sizeof(G_Content));
}

#if CONTENT_PARALLEL_LIST
static struct {
	xmutex* mutex;
	xcond* available;
	const char* database;
	bool busy[CONTENT_READER_POOL_SIZE];
	ContentStatements readers[CONTENT_READER_POOL_SIZE];
	int64 borrowed, waits, waitMs, active, peak;
} ContentReaders;

static bool Content_OpenReaders(const char* database)
{
	ContentReaders.database = database;
	ContentReaders.mutex = xrtMutexCreate();
	ContentReaders.available = xrtCondCreate();
	return ContentReaders.mutex && ContentReaders.available && Core_Exec(G_Content.db, "PRAGMA journal_mode=WAL");
}

static void Content_CloseReaders(void)
{
	for (size_t i = 0; i < sizeof(ContentReaders.busy) / sizeof(*ContentReaders.busy); i++) {
		ContentStatements* reader = &ContentReaders.readers[i];
		Content_CloseReadStatements(reader);
		if (reader->db) sqlite3_close(reader->db);
	}
	if (ContentReaders.available) xrtCondDestroy(ContentReaders.available);
	if (ContentReaders.mutex) xrtMutexDestroy(ContentReaders.mutex);
	memset(&ContentReaders, 0, sizeof(ContentReaders));
}

static ContentStatements* Content_BorrowReader(void)
{
	xrtMutexLock(ContentReaders.mutex);
	int64 waiting = 0;
	for (;;) {
		for (size_t i = 0; i < sizeof(ContentReaders.busy) / sizeof(*ContentReaders.busy); i++) {
			if (ContentReaders.busy[i]) continue;
			ContentReaders.busy[i] = true;
			ContentReaders.borrowed++;
			if (++ContentReaders.active > ContentReaders.peak) ContentReaders.peak = ContentReaders.active;
			if (waiting) {
				int64 elapsed = xrtNow() - waiting;
				if (elapsed > 0) ContentReaders.waitMs += elapsed;
			}
			xrtMutexUnlock(ContentReaders.mutex);
			return &ContentReaders.readers[i];
		}
		if (!waiting) { waiting = xrtNow(); ContentReaders.waits++; }
		xrtCondWait(ContentReaders.available, ContentReaders.mutex);
	}
}

static void Content_ReturnReader(ContentStatements* reader)
{
	xrtMutexLock(ContentReaders.mutex);
	ContentReaders.busy[reader - ContentReaders.readers] = false;
	ContentReaders.active--;
	xrtCondSignal(ContentReaders.available);
	xrtMutexUnlock(ContentReaders.mutex);
}

static bool Content_ConnectReader(ContentStatements* reader)
{
	if (reader->db) return true;
	if (sqlite3_open_v2(ContentReaders.database, &reader->db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) == SQLITE_OK &&
		sqlite3_busy_timeout(reader->db, 3000) == SQLITE_OK &&
		sqlite3_db_config(reader->db, SQLITE_DBCONFIG_ENABLE_QPSG, 1, (int*)NULL) == SQLITE_OK) return true;
	if (reader->db) sqlite3_close(reader->db);
	reader->db = NULL;
	return false;
}
#endif

static bool Content_OpenRuntime(const char* database, const ContentColumnMigration* columns,
	const ContentPackMigration* packs, int publishStatus)
{
#if CONTENT_ISOLATED_WRITES
	ContentWriter = xrtMutexCreate();
	if (!ContentWriter) return false;
#endif
	return sqlite3_open_v2(database, &G_Content.db,
		SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) == SQLITE_OK &&
#if CONTENT_PARALLEL_LIST
		Content_OpenReaders(database) &&
#endif
		sqlite3_db_config(G_Content.db, SQLITE_DBCONFIG_ENABLE_QPSG, 1, (int*)NULL) == SQLITE_OK &&
		sqlite3_busy_timeout(G_Content.db, 3000) == SQLITE_OK && Core_Exec(G_Content.db, "BEGIN IMMEDIATE") &&
		Core_Migrate(G_Content.db, columns, packs, publishStatus);
}

static bool Content_BindList(sqlite3_stmt* stmt, int64 status, int64 draft, const char* search,
	XS_RequestObject req, bool publicOnly, int64 category)
{
	(void)req;
	(void)publicOnly;
	(void)category;
	return sqlite3_bind_int64(stmt, 1, status) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, draft) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 3, search, -1, SQLITE_STATIC) == SQLITE_OK
#if CONTENT_HAS_CATEGORY
		&& (category <= 0 || sqlite3_bind_int64(stmt, 6, category) == SQLITE_OK)
#endif
#if CONTENT_HAS_FILTERS
		&& Content_BindFilters(stmt, req, publicOnly)
#endif
#if CONTENT_PACK_LIST_FILTERS
		&& Content_BindPackListFilters(stmt, req)
#endif
		;
}

#endif
