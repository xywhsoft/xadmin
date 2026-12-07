#include "media_internal.h"

bool Media_PreparePublic(void)
{
	/* Limit the ordered references first. The core supplies publication and
	 * access conditions for the matching content rows. */
	const char* referenced = "FROM (SELECT content_id FROM content_media_ref INDEXED BY idx_media_ref_public WHERE media_id=m.id "
		"AND content_id>0 ORDER BY id LIMIT :refs) r CROSS JOIN content_item ON content_item.id=r.content_id";
	const char* where = Content_PublicWhere();
	char* allowed = xrtFormat("FROM content_media m WHERE m.status=1 AND m.delete_time=0 "
		"AND (NOT EXISTS(SELECT 1 FROM content_media_ref WHERE media_id=m.id AND content_id>0) OR EXISTS(SELECT 1 %s%s))",
		referenced, where);
	char* list = allowed ? xrtFormat("SELECT %s,(SELECT COUNT(*) %s%s) %s ORDER BY m.id DESC LIMIT :limit",
		MEDIA_ROW, referenced, where, allowed) : NULL;
	char* detail = allowed ? xrtFormat("SELECT %s %s AND m.id=:id", MEDIA_ROW, allowed) : NULL;
	bool ok = list && detail && Content_PrepareReaderQuery(&Media.publicList, list) &&
		Content_PrepareReaderQuery(&Media.publicDetail, detail);
	if (ok) {
		Media.listRefParam = sqlite3_bind_parameter_index(Media.publicList.statement, ":refs");
		Media.listLimitParam = sqlite3_bind_parameter_index(Media.publicList.statement, ":limit");
		Media.detailRefParam = sqlite3_bind_parameter_index(Media.publicDetail.statement, ":refs");
		Media.detailIdParam = sqlite3_bind_parameter_index(Media.publicDetail.statement, ":id");
		ok = Media.listRefParam > 0 && Media.listLimitParam > 0 && Media.detailRefParam > 0 && Media.detailIdParam > 0;
	}
	xrtFree(allowed);
	xrtFree(list);
	xrtFree(detail);
	return ok;
}

static bool Media_ReadAsset(xvalue* asset, sqlite3_stmt* row)
{
	static const char* const names[] = {
		"id", "attachmentXid", "title", "url", "mime", "ext", "size", "width", "height", "status", "createTime", "updateTime"
	};
	return Pack_ReadColumns(asset, row, names, 12, 0x3e) &&
		Pack_SetTime(asset, "createTimeText", sqlite3_column_int64(row, 10)) &&
		Pack_SetTime(asset, "updateTimeText", sqlite3_column_int64(row, 11)) &&
		(sqlite3_column_count(row) == 12 || ValueSetInt(asset, "refCount", sqlite3_column_int64(row, 12)));
}

static bool Media_ReadList(sqlite3_stmt* stmt, void* target)
{
	xvalue* rows = target;
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* asset = ValueObject();
		bool ok = asset && Media_ReadAsset(asset, stmt) && ValueArrayRef(rows, asset);
		xrtValueRelease(asset);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

static void Media_ReplyList(XS_ResponseObject resp, xvalue* rows, int limit, const char* mime, int64 status, bool ok)
{
	xvalue* reply = ValueObject();
	ok = ok && reply && ValueSetInt(reply, "limit", limit) && ValueSetInt(reply, "maxListRows", Media.listMax) &&
		(!mime || ValueSetText(reply, "mimeFilter", mime)) && (status == INT32_MAX || ValueSetInt(reply, "statusFilter", status)) &&
		ValueSetRef(reply, "data", rows);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read media");
}

void Media_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	sqlite3_stmt* stmt = Media.publicList.statement;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Media.listMax, Media.listMax);
	xvalue* rows = ValueArray();
	bool bound = rows && Pack_BindInt(stmt, Media.listRefParam, Media.publicRefMax) && Pack_BindInt(stmt, Media.listLimitParam, limit);
	bool ok = bound && Content_RunPublicQuery(&Media.publicList, req, session, Media_ReadList, rows);
	if (!bound) Pack_Reset(stmt);
	Media_ReplyList(resp, rows, limit, NULL, INT32_MAX, ok);
}

static bool Media_ReadOne(sqlite3_stmt* stmt, void* capture)
{
	xvalue** data = capture;
	int rc = sqlite3_step(stmt);
	if (rc == SQLITE_DONE) return true;
	if (rc != SQLITE_ROW) return false;
	*data = ValueObject();
	return *data && Media_ReadAsset(*data, stmt);
}

void Media_Detail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "id", 0);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "missing media id"); return; }
	sqlite3_stmt* stmt = Media.publicDetail.statement;
	xvalue* data = NULL, *reply = ValueObject();
	bool bound = reply && Pack_BindInt(stmt, Media.detailRefParam, Media.publicRefMax) && Pack_BindInt(stmt, Media.detailIdParam, id);
	bool ok = bound && Content_RunPublicQuery(&Media.publicDetail, req, session, Media_ReadOne, &data);
	if (!bound) Pack_Reset(stmt);
	const char* failure = !ok ? "could not read media" : !data ? "media not found" : NULL;
	if (!failure && !ValueSetRef(reply, "data", data)) failure = "could not read media";
	xrtValueRelease(data);
	if (failure) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, !failure, failure);
}

void Media_AdminList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Media.listMax, Media.listMax);
	int64 status = Pack_Query(req, "status", INT32_MAX);
	char mime[96] = {0};
	xsReqQueryValue(req, "mime", mime, sizeof(mime));
	bool filtered = status != INT32_MAX;
	MediaQuery query = filtered ? (*mime ? MEDIA_ADMIN_MIME_STATUS : MEDIA_ADMIN_STATUS) : (*mime ? MEDIA_ADMIN_MIME : MEDIA_ADMIN_ALL);
	sqlite3_stmt* stmt = Media.sql[query];
	xvalue* rows = ValueArray();
	bool ok = rows && Pack_BindInt(stmt, 1, limit) && (!*mime || Pack_BindText(stmt, 2, mime)) &&
		(!filtered || Pack_BindInt(stmt, *mime ? 3 : 2, status)) && Media_ReadList(stmt, rows);
	Pack_Reset(stmt);
	Media_ReplyList(resp, rows, limit, mime, status, ok);
}

void Media_RefList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	static const char* const keys[] = {"id", "mediaId", "mediaTitle", "mediaUrl", "contentId", "contentTitle", "refType", "createTime"};
	int64 id = Pack_Query(req, "mediaId", 0);
	int limit = Pack_Limit(Pack_Query(req, "limit", 0), Media.refMax, Media.refMax);
	sqlite3_stmt* stmt = Media.sql[id > 0 ? MEDIA_REF_ONE : MEDIA_REF_ALL];
	xvalue* rows = ValueArray(), *reply = ValueObject();
	bool ok = rows && reply && Pack_BindInt(stmt, 1, limit) && (id <= 0 || Pack_BindInt(stmt, 2, id));
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, keys, 8, 0x6c) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 7)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(reply, "limit", limit) &&
		ValueSetInt(reply, "maxRefListRows", Media.refMax) && ValueSetRef(reply, "data", rows);
	xrtValueRelease(rows);
	if (!ok) { xrtValueRelease(reply); reply = NULL; }
	Pack_Reply(resp, 200, reply, ok, ok ? NULL : "could not read media references");
}

bool Media_ReadProjection(xvalue* item, sqlite3_stmt* row, int offset, bool admin)
{
	xvalue* rows = ValueArray();
	if (!rows) return false;
	bool ok = true;
	if (sqlite3_column_int(row, offset)) {
		static const char* const keys[] = {"id", "title", "url", "mime", "size", "refType"};
		sqlite3_stmt* stmt = Media.sql[admin ? MEDIA_DETAILS_ADMIN : MEDIA_DETAILS_PUBLIC];
		ok = Pack_BindInt(stmt, 1, sqlite3_column_int64(row, 0)) && Pack_BindInt(stmt, 2, Media.detailMax);
		int rc = SQLITE_ERROR;
		while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			const char* type = (const char*)sqlite3_column_text(stmt, 5);
			const char* url = (const char*)sqlite3_column_text(stmt, 2);
			if (!admin && !Media_UrlSafe(url)) continue;
			xvalue* entry = ValueObject();
			ok = entry && Pack_ReadColumns(entry, stmt, keys, 6, 0x2e) && ValueArrayRef(rows, entry) &&
				(strcmp(type, "cover") || (ValueSetInt(item, "coverMediaId", sqlite3_column_int64(stmt, 0)) &&
					ValueSetText(item, "coverMediaUrl", url)));
			xrtValueRelease(entry);
		}
		Pack_Reset(stmt);
		ok = ok && rc == SQLITE_DONE;
	}
	ok = ok && ValueSetRef(item, "mediaList", rows);
	xrtValueRelease(rows);
	return ok;
}
