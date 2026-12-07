#include "sitemap_internal.h"
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

static void Sitemap_ReplyData(XS_ResponseObject resp, xvalue* data, bool ok, const char* error)
{
	xvalue* reply = ValueObject();
	ok = ok && reply && ValueSetRef(reply, "data", data);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? NULL : error);
}

static bool Sitemap_AppendAdminRow(sqlite3_stmt* stmt, xvalue* rows)
{
	xvalue* item = Content_ReadAdminItem(stmt);
	int64 id = ValueInt(item, "id");
	char fallback[128];
	char* path = item ? Sitemap_ItemPath(id, ValueText(item, "slug"), fallback) : NULL;
	char* loc = Sitemap_Absolute(path);
	bool ok = loc && ValueSetInt(item, "contentId", id) && ValueSetText(item, "loc", loc) &&
		ValueSetText(item, "changefreq", "weekly") && ValueSetFloat(item, "priority", 0.8) && ValueArrayRef(rows, item);
	xrtFree(loc);
	if (path != fallback) xrtFree(path);
	xrtValueRelease(item);
	return ok;
}

void Sitemap_Entries(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Sitemap.maxEntries, Sitemap.maxEntries);
	int64 id = Pack_Query(req, "contentId", 0), status = Pack_Query(req, "status", SITEMAP_STATUS_FILTER);
	xvalue* reply = ValueObject(), *rows = ValueArray();
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_ENTRIES];
	bool ok = reply && rows && Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, status) && Pack_BindInt(stmt, 3, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) ok = Sitemap_AppendAdminRow(stmt, rows);
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(reply, "data", rows) && ValueSetInt(reply, "limit", limit) &&
		ValueSetInt(reply, "maxEntryListRows", Sitemap.maxEntries) && ValueSetInt(reply, "contentIdFilter", id) &&
		(status == SITEMAP_STATUS_FILTER || ValueSetInt(reply, "statusFilter", status));
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? NULL : "could not list sitemap entries");
}

static int Sitemap_RefreshLimit(XS_RequestObject req)
{
	return Pack_Limit(Pack_Query(req, "limit", 0), Sitemap.maxRefresh, Sitemap.maxRefresh);
}

void Sitemap_RefreshPlan(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Sitemap_RefreshLimit(req);
	int64 eligible = 0;
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_STATS];
	xvalue* data = ValueObject();
	bool ok = data && Sitemap_Count(&eligible) && sqlite3_step(stmt) == SQLITE_ROW &&
		ValueSetInt(data, "limit", limit) && ValueSetInt(data, "maxRefreshRows", Sitemap.maxRefresh) &&
		ValueSetInt(data, "eligibleCount", eligible) && ValueSetInt(data, "currentEntryCount", sqlite3_column_int64(stmt, 3)) &&
		ValueSetInt(data, "willRefreshRows", eligible < limit ? eligible : limit) && ValueSetBool(data, "willTruncate", eligible > limit) &&
		ValueSetInt(data, "cacheTtlSeconds", Sitemap.ttl) && ValueSetBool(data, "accessFiltered", Sitemap.access) &&
		ValueSetText(data, "cachePolicy", "revisioned") && ValueSetText(data, "writeMode", "preview-only") &&
		ValueSetBool(data, "writesData", false);
	Pack_Reset(stmt);
	Sitemap_ReplyData(resp, data, ok, "could not plan sitemap refresh");
}

static char* Sitemap_ExportDir(int64 generation)
{
	return generation > 0 ? xrtFormat("%s/sitemap/%lld", Sitemap.dataPath, (long long)generation) : NULL;
}

static void Sitemap_RemoveExport(int64 generation)
{
	char* dir = Sitemap_ExportDir(generation);
	if (!dir) return;
	for (size_t i = 0; i < SITEMAP_DOCUMENT_COUNT + 2; i++) {
		char* path = xrtPathJoin(dir, SitemapFileNames[i]);
		if (path) xrtFileDelete(path);
		xrtFree(path);
	}
	xrtDirRemove(dir);
	xrtFree(dir);
}

static bool Sitemap_WriteFile(const char* dir, size_t file, const char* data, size_t size)
{
	char* path = xrtPathJoin(dir, SitemapFileNames[file]);
	bool ok = path && xrtFileWriteAtomic(path, (xbytesview){(cbytes)data, size});
	xrtFree(path);
	return ok;
}

static int64 Sitemap_CacheExpiry(int64 generatedAt)
{
	int64 ms;
	xtime expires;
	return Sitemap.ttl && generatedAt > 0 && xrtTimeToUnixMs(generatedAt, &ms) &&
		ms <= INT64_MAX - (int64)Sitemap.ttl * 1000 &&
		xrtTimeFromUnixMs(ms + (int64)Sitemap.ttl * 1000, &expires) ? expires : 0;
}

static bool Sitemap_WriteExport(int64 generation, int64 count)
{
	char* dir = Sitemap_ExportDir(generation);
	bool ok = dir && xrtDirCreateAll(dir);
	for (int i = 0; ok && i < SITEMAP_DOCUMENT_COUNT; i++) {
		xstrbuf body = {0};
		bool built = i == SITEMAP_INDEX ? Sitemap_BuildIndex(count, &body) :
			Sitemap_BuildDocument((enum SitemapDocument)i, 1, &body);
		ok = built && Sitemap_WriteFile(dir, i, body.Data, body.Size);
		xrtStrBufFree(&body);
	}
	char* cache = ok ? xrtFormat("{\"generatedAt\":%lld,\"entryCount\":%lld,\"policy\":\"revisioned\",\"ttlSeconds\":%d,\"expiresAt\":%lld}\n",
		(long long)generation, (long long)count, Sitemap.ttl, (long long)Sitemap_CacheExpiry(generation)) : NULL;
	char* dirty = cache ? xrtFormat("{\"dirty\":false,\"generatedAt\":%lld,\"entryCount\":%lld}\n",
		(long long)generation, (long long)count) : NULL;
	ok = dirty && Sitemap_WriteFile(dir, SITEMAP_DOCUMENT_COUNT, cache, strlen(cache)) &&
		Sitemap_WriteFile(dir, SITEMAP_DOCUMENT_COUNT + 1, dirty, strlen(dirty));
	xrtFree(dirty);
	xrtFree(cache);
	xrtFree(dir);
	return ok;
}

void Sitemap_Refresh(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_POST)) return;
	int limit = Sitemap_RefreshLimit(req);
	int64 eligible = 0, generation = 0, task = 0;
	int saved = 0;
	SitemapState old = {0};
	xvalue* reply = ValueObject();
	bool ok = reply && Pack_Exec(Sitemap.db, "BEGIN IMMEDIATE");
	if (ok) {
		ok = Sitemap_ReadState(&old) && Sitemap_Count(&eligible) && Sitemap_Rebuild(limit, &saved);
		if (ok && old.generatedAt < INT64_MAX) {
			generation = xrtNow();
			if (generation <= old.generatedAt) generation = old.generatedAt + 1;
			ok = Sitemap_WriteExport(generation, eligible) && Sitemap_Publish(generation, &old);
		} else ok = false;
		char* payload = ok ? xrtFormat("{\"limit\":%d,\"sync\":true}", limit) : NULL;
		char* result = payload ? xrtFormat("{\"total\":%d,\"saved\":%d,\"cacheWritten\":true}", saved, saved) : NULL;
		if (result) task = Content_RecordCompletedTask("content.sitemap.refresh", "sitemap", 0, payload, result);
		ok = task > 0 && ValueSetInt(reply, "total", saved) && ValueSetInt(reply, "saved", saved) &&
			ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxRefreshRows", Sitemap.maxRefresh) &&
			ValueSetBool(reply, "cacheWritten", true) && ValueSetInt(reply, "backgroundTaskId", task) && ValueSetBool(reply, "queued", true);
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
		ok = ok && AuditLog_Record("sitemap", 0, "sitemap.refresh", "refresh sitemap entries", result, req, session);
#else
		(void)session;
#endif
		xrtFree(result);
		xrtFree(payload);
		ok = Pack_Commit(Sitemap.db, ok);
		Sitemap_RemoveExport(ok ? old.generatedAt : generation);
	}
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? "sitemap refreshed" : "sitemap refresh rolled back");
}

static bool Sitemap_FileDiagnostics(xvalue* data, int64 generatedAt)
{
	xvalue* files = ValueArray();
	char* dir = Sitemap_ExportDir(generatedAt);
	bool ok = files && (generatedAt <= 0 || dir);
	for (size_t i = 0; ok && i < SITEMAP_DOCUMENT_COUNT + 2; i++) {
		char* label = xrtFormat("sitemap/%s", SitemapFileNames[i]);
		char* path = dir ? xrtPathJoin(dir, SitemapFileNames[i]) : NULL;
		xfileinfo file = {0};
		bool exists = path && xrtPathStat(path, false, &file) && file.Type == XFILE_TYPE_FILE;
		xvalue* row = ValueObject();
		ok = row && label && (!dir || path) && ValueSetText(row, "path", label) && ValueSetBool(row, "exists", exists) &&
			ValueSetInt(row, "sizeBytes", exists ? file.Size : 0) &&
			Pack_SetTime(row, "updateTimeText", exists ? file.Modified : 0) && ValueArrayRef(files, row);
		xrtValueRelease(row);
		xrtFree(path);
		xrtFree(label);
	}
	ok = ok && ValueSetRef(data, "cacheFiles", files);
	xrtFree(dir);
	xrtValueRelease(files);
	return ok;
}

void Sitemap_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* data = ValueObject();
	SitemapState state;
	sqlite3_stmt* stmt = Sitemap.stmt[SITEMAP_STATS];
	bool ok = data && Sitemap_ReadState(&state) && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		bool dirty = state.revision != state.exportRevision;
		int64 expires = Sitemap_CacheExpiry(state.generatedAt);
		int64 enabled = sqlite3_column_int64(stmt, 0), disabled = sqlite3_column_int64(stmt, 1);
		int64 last = sqlite3_column_int64(stmt, 2);
		ok = ValueSetInt(data, "enabledCount", enabled) && ValueSetInt(data, "disabledCount", disabled) &&
			ValueSetInt(data, "totalCount", enabled + disabled) && ValueSetInt(data, "lastUpdate", last) &&
			Pack_SetTime(data, "lastUpdateText", last) && ValueSetText(data, "cachePolicy", "revisioned") &&
			ValueSetText(data, "cacheFile", "sitemap/cache.json") && ValueSetText(data, "dirtyFile", "sitemap/dirty.json") &&
			ValueSetBool(data, "cacheDirty", dirty) && ValueSetText(data, "dirtyReason", dirty ? state.reason : "") &&
			ValueSetInt(data, "dirtyContentId", dirty ? state.dirtyContent : 0) &&
			ValueSetInt(data, "dirtyUpdateTime", dirty ? state.dirtyTime : 0) &&
			Pack_SetTime(data, "dirtyUpdateTimeText", dirty ? state.dirtyTime : 0) &&
			ValueSetInt(data, "cacheEntryCount", sqlite3_column_int64(stmt, 3)) && ValueSetInt(data, "cacheTtlSeconds", Sitemap.ttl) &&
			ValueSetInt(data, "cacheExpiresAt", expires) && ValueSetBool(data, "cacheExpired", expires > 0 && xrtNow() > expires) &&
			ValueSetInt(data, "generatedAt", state.generatedAt) && ValueSetBool(data, "accessFiltered", Sitemap.access);
	}
	Pack_Reset(stmt);
	ok = ok && Sitemap_FileDiagnostics(data, state.generatedAt);
	Sitemap_ReplyData(resp, data, ok, "could not read sitemap statistics");
}

void Sitemap_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			SitemapWorkbench, strlen(SitemapWorkbench));
}
