#include "redirect_internal.h"
#ifdef XADMIN_CAP_CONTENT_SLUG
#include "packs/content.slug/native/slug.h"
#endif

static const char* const RedirectColumns[] = {
	"id", "sourcePath", "targetUrl", "statusCode", "hitCount", "lastHitTime", "status", "createTime", "updateTime"
};

typedef struct RedirectHit {
	bool http;
	bool found;
	bool invalid;
	int status;
	char* headers;
	xvalue* data;
} RedirectHit;

static bool Redirect_ReadHit(sqlite3_stmt* stmt, void* opaque)
{
	RedirectHit* hit = opaque;
	int rc = sqlite3_step(stmt);
	if (rc == SQLITE_DONE) return true;
	if (rc != SQLITE_ROW) return false;
	hit->found = true;
	bool ok;
	if (hit->http) {
		const char* url = (const char*)sqlite3_column_text(stmt, 2);
		hit->invalid = !Redirect_SafeTarget(url, (size_t)sqlite3_column_bytes(stmt, 2));
		hit->status = sqlite3_column_int(stmt, 3) == 301 ? 301 : 302;
		if (!hit->invalid) hit->headers = xrtFormat("Location: %s\r\nContent-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n", url);
		ok = hit->invalid || hit->headers != NULL;
	} else {
		hit->data = ValueObject();
		ok = hit->data && Pack_ReadColumns(hit->data, stmt, RedirectColumns, 6, (1u << 1) | (1u << 2)) &&
			ValueSetBool(hit->data, "hitRecorded", true);
	}
	return sqlite3_step(stmt) == SQLITE_DONE && ok;
}

static bool Redirect_RunHit(const char* path, int64 now, XS_RequestObject req, xvalue* session, RedirectHit* hit)
{
	sqlite3_stmt* stmt = Redirect.hit.statement;
	bool bound = Pack_BindText(stmt, Redirect.hitPath, path) && Pack_BindInt(stmt, Redirect.hitTime, now);
	if (!bound) Pack_Reset(stmt);
	return bound && Content_RunPublicQuery(&Redirect.hit, req, session, Redirect_ReadHit, hit);
}

static bool Redirect_ReplyHit(const char* path, bool http, bool allowMiss, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	RedirectHit hit = {.http = http};
	bool ok = Redirect_RunHit(path, xrtNow(), req, session, &hit);
	if (ok && !hit.found && allowMiss) return false;
	if (ok && hit.headers) xsHttpReplyAuto(resp, hit.status, hit.headers, "Redirecting", 0);
	else {
		xvalue* reply = hit.data ? ValueObject() : NULL;
		if (hit.data) ok = ok && reply && ValueSetRef(reply, "data", hit.data);
		const char* error = !ok ? "redirect lookup failed" : !hit.found ? "redirect rule not found" :
			hit.invalid ? "invalid redirect target" : NULL;
		Pack_Reply(resp, ok ? 200 : 500, reply, error == NULL, error);
	}
	xrtFree(hit.headers);
	xrtValueRelease(hit.data);
	return true;
}

void Redirect_Resolve(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char input[REDIRECT_PATH_CAPACITY], path[REDIRECT_PATH_CAPACITY], flag[16];
	int length = xsReqQueryValue(req, "path", input, sizeof(input));
	if (length <= 0 || strspn(input, " ") == (size_t)length) length = xsReqQueryValue(req, "url", input, sizeof(input));
	if (xsReqQueryValue(req, "redirect", flag, sizeof(flag)) <= 0) xsReqQueryValue(req, "go", flag, sizeof(flag));
	bool requestPath = length <= 0 || strspn(input, " ") == (size_t)length;
	if (length >= (int)sizeof(input) - 1 || !Redirect_NormalizePath(requestPath ? XAdmin_ReqPath(req) : input, path)) {
		Pack_Reply(resp, 200, NULL, false, "path is required");
		return;
	}
	Redirect_ReplyHit(path, requestPath || !strcmp(flag, "1") || !strcmp(flag, "true"), false, req, resp, session);
}

bool Redirect_TryMissingDetail(const char* key, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_SLUG
	char* path = Slug_PublicUrl(key);
	bool handled = path && *path && Redirect_ReplyHit(path, true, true, req, resp, session);
	xrtFree(path);
	return handled;
#else
	(void)key; (void)req; (void)resp; (void)session;
	return false;
#endif
}

static bool Redirect_BindFilter(sqlite3_stmt* stmt, const char* source, const char* target, int status)
{
	return Pack_BindText(stmt, 1, source) && Pack_BindText(stmt, 2, target) && Pack_BindInt(stmt, 3, status);
}

static bool Redirect_ReadList(sqlite3_stmt* stmt, xvalue* rows)
{
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		bool ok = row && Pack_ReadColumns(row, stmt, RedirectColumns, sizeof(RedirectColumns) / sizeof(*RedirectColumns), 6u) &&
			Pack_SetTime(row, "lastHitTimeText", sqlite3_column_int64(stmt, 5)) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 7)) &&
			Pack_SetTime(row, "updateTimeText", sqlite3_column_int64(stmt, 8)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

void Redirect_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char source[160], target[160];
	xsReqQueryValue(req, "sourcePath", source, sizeof(source));
	xsReqQueryValue(req, "targetUrl", target, sizeof(target));
	int page = Pack_Limit(Pack_Query(req, "page", 1), 1, INT32_MAX);
	int limit = Pack_Limit(Pack_Query(req, "limit", Redirect.maxList), Redirect.maxList, Redirect.maxList);
	int64 filter = Pack_Query(req, "status", 999);
	int status = filter == 0 || filter == 1 ? (int)filter : 999;
	xvalue* reply = ValueObject(), *rows = ValueArray();
	sqlite3_stmt* count = Redirect.stmt[REDIRECT_LIST_COUNT];
	sqlite3_stmt* list = Redirect.stmt[REDIRECT_LIST_ROWS];
	bool ok = reply && rows && Redirect_BindFilter(count, source, target, status) && sqlite3_step(count) == SQLITE_ROW &&
		Redirect_BindFilter(list, source, target, status) && Pack_BindInt(list, 4, limit) &&
		Pack_BindInt(list, 5, ((int64)page - 1) * limit) && Redirect_ReadList(list, rows) &&
		ValueSetRef(reply, "data", rows) && ValueSetInt(reply, "count", sqlite3_column_int64(count, 0)) &&
		ValueSetInt(reply, "page", page) && ValueSetInt(reply, "pageSize", limit) &&
		ValueSetInt(reply, "maxListRows", Redirect.maxList) && ValueSetText(reply, "sourcePathFilter", source) &&
		ValueSetText(reply, "targetUrlFilter", target) && (status == 999 || ValueSetInt(reply, "statusFilter", status));
	Pack_Reset(list);
	Pack_Reset(count);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, reply, ok, ok ? NULL : "could not list redirects");
}
