#include "slug_internal.h"
#include "route_rules.h"

static const char SlugSegment[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-~";

const char* Slug_RoutePrefix(void)
{
	return Slug.prefix;
}

char* Slug_PublicUrl(const char* slug)
{
	if (!slug || !*slug) return xrtStrDup("");
	if (Slug.pretty && strspn(slug, SlugSegment) == strlen(slug) && strcmp(slug, ".") && strcmp(slug, ".."))
		return xrtFormat("%s/%s", Slug.prefix, slug);
	char* encoded = xrtPercentEncodeNew(slug, strlen(slug), xrtStrView(""), NULL);
	char* url = encoded ? xrtFormat("/plugin/%s/detail?slug=%s", Slug.xid, encoded) : NULL;
	xrtFree(encoded);
	return url;
}

static const char* Slug_CaptureKey(char pathKey[SLUG_BUFFER], char** decoded)
{
	*decoded = NULL;
	if (XAdmin_RouteParam(0, pathKey, SLUG_BUFFER) != 0 || strlen(pathKey) >= SLUG_BUFFER - 1) return NULL;
	if (strchr(pathKey, '%')) {
		size_t size = 0;
		*decoded = (char*)xrtPercentDecodeNew(xrtStrView(pathKey), &size);
		if (*decoded && strlen(*decoded) != size) { xrtFree(*decoded); *decoded = NULL; return NULL; }
	}
	return *decoded ? *decoded : pathKey;
}

static void Slug_Pretty(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	char pathKey[SLUG_BUFFER], *decoded;
	const char* key = Slug_CaptureKey(pathKey, &decoded);
	if (key) Content_RenderDetailKey(key, req, resp, session);
	else xsHttpReplyAuto(resp, 404, "Content-Type: text/plain; charset=utf-8\r\n", "content item not found", 0);
	xrtFree(decoded);
}

bool Slug_AddRouteProvider(void)
{
	Slug.prefix = RouteRules_Prefix(Slug.prefixOption, Slug.xid, "");
	if (!Slug.prefix) return false;
	ContentRouteRuleProvider provider = {.package = "content.slug", .type = "slug", .prefix = Slug.prefix,
		.capture = "slug", .description = "content.slug canonical URL", .warning = Slug_Warning(""),
		.handler = Slug_ResolveAlias, .defaultHandler = Slug_Pretty, .priority = 900, .enabled = Slug.pretty};
	return RouteRules_AddProvider(&provider);
}

static bool Slug_ReadInfo(sqlite3_stmt* stmt, void* opaque)
{
	xvalue* data = opaque;
	int rc = sqlite3_step(stmt);
	if (rc == SQLITE_DONE) return true;
	if (rc != SQLITE_ROW) return false;
	const char* key = (const char*)sqlite3_column_text(stmt, 2);
	char* url = Slug_PublicUrl(key);
	bool ok = url && ValueSetInt(data, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetText(data, "title", (const char*)sqlite3_column_text(stmt, 1)) && ValueSetText(data, "slug", key) &&
		ValueSetText(data, "url", url);
	xrtFree(url);
	return ok;
}

static bool Slug_ReadQueryKey(XS_RequestObject req, char key[SLUG_BUFFER])
{
	key[0] = '\0';
	int length = xsReqQueryValue(req, "slug", key, SLUG_BUFFER);
	return length > 0 && strlen(key) < SLUG_BUFFER - 1 && key[strspn(key, " \t\r\n")];
}

static void Slug_ResolveKey(const char* key, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	if (!key) {
		Pack_Reply(resp, 200, NULL, false, "slug is required");
		return;
	}
	xvalue* data = ValueObject(), *result = ValueObject();
	sqlite3_stmt* stmt = Slug.resolve.statement;
	bool bound = data && result && Pack_BindText(stmt, Slug.lookupParameter, key);
	bool ok = bound && Content_RunPublicQuery(&Slug.resolve, req, session, Slug_ReadInfo, data);
	if (!bound) Pack_Reset(stmt);
	bool found = ok && ValueInt(data, "id") > 0;
	if (found) ok = ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, result, ok && found, !ok ? "slug lookup failed" : !found ? "slug not found" : NULL);
}

void Slug_Resolve(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char key[SLUG_BUFFER];
	Slug_ResolveKey(Slug_ReadQueryKey(req, key) ? key : NULL, req, resp, session);
}

void Slug_ResolveAlias(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char pathKey[SLUG_BUFFER], *decoded;
	const char* key = Slug_CaptureKey(pathKey, &decoded);
	if (!key && Slug_ReadQueryKey(req, pathKey)) key = pathKey;
	Slug_ResolveKey(key, req, resp, session);
	xrtFree(decoded);
}

const char* Slug_Warning(const char* slug)
{
	static const char* const reserved[] = {"admin", "api", "css", "js", "img", "res", "static", "uploads", "plugin-static"};
	const char* prefix = Slug.prefix + 1;
	for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++) {
		size_t len = strlen(reserved[i]);
		if ((!strncmp(slug, reserved[i], len) && (!slug[len] || slug[len] == '/')) ||
			(!strncmp(prefix, reserved[i], len) && (!prefix[len] || prefix[len] == '/')))
			return i < 2 ? "slug overlaps admin/API prefix" : "slug overlaps a static resource path";
	}
	return NULL;
}

static void Slug_CheckRoute(XS_RequestObject req, XS_ResponseObject resp, bool preview)
{
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char key[SLUG_BUFFER];
	if (!Slug_ReadQueryKey(req, key)) {
		Pack_Reply(resp, 200, NULL, false, "slug is required");
		return;
	}
	int64 conflict;
	const char* warning = Slug_Warning(key);
	xvalue* data = ValueObject(), *result = ValueObject();
	bool ok = data && result && Slug_Conflict(key, Pack_Query(req, "id", 0), &conflict) &&
		ValueSetText(data, "slug", key) && ValueSetBool(data, "available", !conflict) && ValueSetInt(data, "conflictId", conflict) &&
		(!warning || ValueSetText(data, "warning", warning));
	if (ok && preview) {
		char* encoded = xrtPercentEncodeNew(key, strlen(key), xrtStrView(""), NULL);
		ok = encoded && ValueSetOwnedText(data, "canonicalUrl", Slug_PublicUrl(key)) &&
			ValueSetOwnedText(data, "resolveApi", xrtFormat("/api/plugin/%s/slug/resolve?slug=%s", Slug.xid, encoded));
		xrtFree(encoded);
	}
	ok = ok && ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? NULL : "slug check failed");
}

void Slug_Check(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Slug_CheckRoute(req, resp, false);
}

void Slug_Preview(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	Slug_CheckRoute(req, resp, true);
}

void Slug_History(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char oldKey[SLUG_BUFFER], newKey[SLUG_BUFFER];
	xsReqQueryValue(req, "oldSlug", oldKey, sizeof(oldKey));
	xsReqQueryValue(req, "newSlug", newKey, sizeof(newKey));
	int64 id = Pack_Query(req, "contentId", 0);
	int64 status = Pack_Query(req, "status", 999);
	if (status < 0 || status > 1) status = 999;
	int limit = Pack_Limit(Pack_Query(req, "limit", Slug.maxHistory), Slug.maxHistory, Slug.maxHistory);
	const char* const keys[] = {"id", "contentId", "oldSlug", "newSlug", "status", "createTime"};
	sqlite3_stmt* stmt = Slug.stmt[SLUG_HISTORY_ROWS];
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool ok = rows && result && Pack_BindInt(stmt, 1, id) && Pack_BindText(stmt, 2, oldKey) && Pack_BindText(stmt, 3, newKey) &&
		Pack_BindInt(stmt, 4, status) && Pack_BindInt(stmt, 5, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, keys, sizeof(keys) / sizeof(*keys), (1u << 2) | (1u << 3)) &&
			Pack_SetTime(row, "createTimeText", sqlite3_column_int64(stmt, 5)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetRef(result, "data", rows) && ValueSetInt(result, "limit", limit) &&
		ValueSetInt(result, "maxHistoryRows", Slug.maxHistory) && ValueSetInt(result, "contentIdFilter", id) &&
		ValueSetText(result, "oldSlugFilter", oldKey) && ValueSetText(result, "newSlugFilter", newKey) &&
		(status == 999 || ValueSetInt(result, "statusFilter", status));
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? NULL : "slug history failed");
}

void Slug_Workbench(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			SlugWorkbench, strlen(SlugWorkbench));
}
