#include "media_internal.h"

static xvalue* Media_Body(XS_RequestObject req, XS_ResponseObject resp)
{
	return Pack_Body(req, resp, Media.requestMax, "media request body is too large");
}

static bool Media_WriteAsset(MediaAsset* asset, XS_RequestObject req, xvalue* session)
{
	bool create = asset->id <= 0;
	sqlite3_stmt* stmt = Media.sql[create ? MEDIA_INSERT : MEDIA_UPDATE];
	bool ok = Pack_Done(stmt, Pack_BindText(stmt, 1, asset->attachment) && Pack_BindText(stmt, 2, asset->title) &&
		Pack_BindText(stmt, 3, asset->url) && Pack_BindText(stmt, 4, asset->mime) && Pack_BindText(stmt, 5, asset->ext) &&
		Pack_BindInt(stmt, 6, asset->size) && Pack_BindInt(stmt, 7, asset->width) && Pack_BindInt(stmt, 8, asset->height) &&
		Pack_BindInt(stmt, 9, asset->status) && Pack_BindInt(stmt, 10, xrtNow()) &&
		(create || Pack_BindInt(stmt, 11, asset->id))) && sqlite3_changes(Media.db) == 1;
	if (ok && create) asset->id = sqlite3_last_insert_rowid(Media.db);
	return ok && Media_Audit(asset->id, create ? "media.create" : "media.update", asset->title, asset->url, req, session);
}

void Media_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Media_Body(req, resp);
	if (!body) return;
	MediaAsset asset = {0};
	char error[160];
	const char* failure = Media_ValidateAsset(body, &asset, error);
	xvalue* reply = NULL;
	if (!failure) {
		reply = ValueObject();
		bool ok = reply && Pack_Exec(Media.db, "BEGIN IMMEDIATE");
		if (ok) ok = Pack_Commit(Media.db, Media_WriteAsset(&asset, req, session) && ValueSetInt(reply, "id", asset.id));
		if (!ok) { xrtValueRelease(reply); reply = NULL; failure = "media save failed"; }
	}
	xrtValueRelease(body);
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : "ok");
}

typedef enum MediaAction { MEDIA_REMOVE, MEDIA_ENABLE, MEDIA_DISABLE } MediaAction;
typedef enum MediaChange { MEDIA_DONE, MEDIA_MISSING, MEDIA_REFERENCED, MEDIA_INVALID, MEDIA_FAILED } MediaChange;

static MediaChange Media_Change(int64 id, MediaAction action, int64 now)
{
	if (id <= 0) return MEDIA_INVALID;
	sqlite3_stmt* stmt = Media.sql[action == MEDIA_REMOVE ? MEDIA_DELETE : MEDIA_STATUS];
	bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, now) && Pack_BindInt(stmt, 2, id) &&
		(action == MEDIA_REMOVE || Pack_BindInt(stmt, 3, action == MEDIA_ENABLE)));
	if (!ok) return MEDIA_FAILED;
	if (sqlite3_changes(Media.db) == 1) return MEDIA_DONE;
	if (action != MEDIA_REMOVE) return MEDIA_MISSING;
	stmt = Media.sql[MEDIA_HAS_REFS];
	int rc = Pack_BindInt(stmt, 1, id) ? sqlite3_step(stmt) : SQLITE_ERROR;
	Pack_Reset(stmt);
	return rc == SQLITE_ROW ? MEDIA_REFERENCED : rc == SQLITE_DONE ? MEDIA_MISSING : MEDIA_FAILED;
}

static const char* Media_ChangeMessage(MediaChange result, MediaAction action)
{
	switch (result) {
	case MEDIA_DONE: return action == MEDIA_REMOVE ? "deleted" : "updated";
	case MEDIA_MISSING: return "media not found";
	case MEDIA_REFERENCED: return "media is still referenced";
	case MEDIA_INVALID: return "invalid media id";
	default: return "media change failed";
	}
}

void Media_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Media_Body(req, resp);
	if (!body) return;
	int64 id = ValueInt(body, "id");
	xrtValueRelease(body);
	MediaChange result = MEDIA_INVALID;
	if (id > 0) {
		result = MEDIA_FAILED;
		if (Pack_Exec(Media.db, "BEGIN IMMEDIATE")) {
			result = Media_Change(id, MEDIA_REMOVE, xrtNow());
			bool ok = result == MEDIA_DONE && Media_Audit(id, "media.delete", "delete media", NULL, req, session);
			if (!Pack_Commit(Media.db, ok) && result == MEDIA_DONE) result = MEDIA_FAILED;
		}
	}
	Pack_Reply(resp, 200, NULL, result == MEDIA_DONE, Media_ChangeMessage(result, MEDIA_REMOVE));
}

static bool Media_RunBatch(const xvalue* ids, const char* name, MediaAction action, xvalue* reply,
	XS_RequestObject req, xvalue* session)
{
	xvalue* report = ValueArray();
	int64 now = xrtNow();
	size_t total = ValueCount(ids), changed = 0;
	bool ok = report != NULL;
	for (size_t i = 0; ok && i < total; i++) {
		int64 id = ValueIntOf(xrtValueArrayGet(ids, i));
		MediaChange result = Media_Change(id, action, now);
		bool success = result == MEDIA_DONE;
		if (success) changed++;
		xvalue* row = ValueObject();
		ok = result != MEDIA_FAILED && row && ValueSetInt(row, "id", id) && ValueSetBool(row, "ok", success) &&
			ValueSetText(row, "message", Media_ChangeMessage(result, action)) && ValueArrayRef(report, row);
		xrtValueRelease(row);
	}
	char summary[160];
	snprintf(summary, sizeof(summary), "{\"action\":\"%s\",\"total\":%zu,\"success\":%zu,\"failed\":%zu}", name, total, changed, total - changed);
	ok = ok && Media_Audit(0, "media.batch", name, summary, req, session) && ValueSetInt(reply, "totalCount", total) &&
		ValueSetInt(reply, "successCount", changed) && ValueSetInt(reply, "failCount", total - changed) && ValueSetRef(reply, "data", report);
	xrtValueRelease(report);
	return ok;
}

void Media_Batch(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* body = Media_Body(req, resp);
	if (!body) return;
	const xvalue* ids = ValueGet(body, "ids");
	const char* name = ValueText(body, "action");
	const char* failure = xrtValueType(ids) != XVALUE_ARRAY || Media_Blank(name) ? "ids array and action are required" : NULL;
	MediaAction action = MEDIA_REMOVE;
	if (!failure) {
		if (ValueCount(ids) > (size_t)Media.batchMax) failure = "media batch rows exceeded configured limit";
		else if (!strcmp(name, "enable")) action = MEDIA_ENABLE;
		else if (!strcmp(name, "disable")) action = MEDIA_DISABLE;
		else if (strcmp(name, "delete")) failure = "unsupported media batch action";
	}
	xvalue* reply = NULL;
	if (!failure) {
		reply = ValueObject();
		bool ok = reply && Pack_Exec(Media.db, "BEGIN IMMEDIATE");
		if (ok) ok = Pack_Commit(Media.db, Media_RunBatch(ids, name, action, reply, req, session));
		if (!ok) { xrtValueRelease(reply); reply = NULL; failure = "media batch rolled back"; }
	}
	xrtValueRelease(body);
	Pack_Reply(resp, 200, reply, !failure, failure ? failure : "batch finished");
}

/* Inspect references without deleting assets. An unreferenced public file may
 * still be used by an external site or by an older HTML body. */
void Media_Health(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	sqlite3_stmt* s = NULL;
	xvalue* out = ValueObject(), *items = ValueArray();
	bool ok = out && items && sqlite3_prepare_v2(Media.db,
		"WITH active AS (SELECT * FROM content_media WHERE delete_time=0), "
		"unused AS (SELECT m.id,m.title,m.size FROM active m WHERE NOT EXISTS (SELECT 1 FROM content_media_ref r "
		"JOIN content_item c ON c.id=r.content_id AND c.delete_time=0 WHERE r.media_id=m.id)), "
		"copies AS (SELECT count(*)-1 n FROM active WHERE attachment_xid<>'' OR url<>'' "
		"GROUP BY CASE WHEN attachment_xid<>'' THEN 'a:'||attachment_xid ELSE 'u:'||url END HAVING count(*)>1) "
		"SELECT (SELECT count(*) FROM active),(SELECT count(*) FROM unused),(SELECT coalesce(sum(size),0) FROM unused),"
		"(SELECT coalesce(sum(n),0) FROM copies),(SELECT count(*) FROM content_media_ref r WHERE NOT EXISTS "
		"(SELECT 1 FROM content_media m WHERE m.id=r.media_id AND m.delete_time=0)),u.id,u.title,u.size "
		"FROM (SELECT 1) LEFT JOIN unused u ON 1 ORDER BY u.id DESC LIMIT 50", -1, &s, NULL) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	bool first = true;
	while (ok && (rc = sqlite3_step(s)) == SQLITE_ROW) {
		if (first) {
			const char* keys[] = {"total","unreferenced","unreferencedBytes","duplicateSources","brokenMediaRefs"};
			for (int i = 0; ok && i < 5; i++) ok = ValueSetInt(out, keys[i], sqlite3_column_int64(s, i));
			first = false;
		}
		if (sqlite3_column_type(s, 5) == SQLITE_NULL) continue;
		xvalue* item = ValueObject();
		ok = ok && item && ValueSetInt(item, "id", sqlite3_column_int64(s, 5)) &&
			ValueSetText(item, "title", (const char*)sqlite3_column_text(s, 6)) &&
			ValueSetInt(item, "size", sqlite3_column_int64(s, 7)) && ValueArrayRef(items, item);
		xrtValueRelease(item);
	}
	sqlite3_finalize(s);
	ok = ok && !first && rc == SQLITE_DONE && ValueSetRef(out, "data", items);
	xrtValueRelease(items);
	Pack_Reply(resp, ok ? 200 : 500, out, ok, ok ? NULL : "media health query failed");
}
