#include "seo_internal.h"

void Seo_PublicMeta(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char slug[512] = {0};
	int slugLength = xsReqQueryValue(req, "slug", slug, sizeof(slug));
	bool hasSlug = slugLength > 0;
#ifndef XADMIN_CAP_CONTENT_SLUG
	if (hasSlug) {
		Pack_Reply(resp, 200, NULL, false, "slug capability is not enabled");
		return;
	}
#endif
	int64 id = Pack_Query(req, "id", 0);
	int status;
	xvalue* item;
#ifdef XADMIN_CAP_CONTENT_SLUG
	if (id <= 0 && hasSlug)
		item = Content_ReadPublicDetailKey((size_t)slugLength < sizeof(slug) - 1 ? slug : NULL, req, session, &status);
	else
#endif
		item = Content_ReadPublicDetail(id, req, session, &status);
	xvalue* result = item ? ValueObject() : NULL;
	bool ok = result && ValueSetRef(result, "data", ValueGet(item, "seoMeta"));
	xrtValueRelease(item);
	if (status == 200 && !ok) status = 500;
	const char* error = status == 400 ? "id or slug is required" : status == 404 ? "content item not found" :
		status == 500 ? "could not read seo meta" : NULL;
	Pack_Reply(resp, status == 500 ? 500 : 200, result, ok, error);
}

void Seo_AdminList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int limit = Pack_Limit(Pack_Query(req, "limit", Seo.maxList), Seo.maxList, Seo.maxList);
	static const char* const keys[] = {"id", "contentId", "contentTitle", "seoTitle", "seoKeywords", "seoDescription",
		"canonical", "status", "updateTime"};
	const unsigned textColumns = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6);
	sqlite3_stmt* stmt = Seo.stmt[SEO_LIST];
	xvalue* result = ValueObject(), *rows = ValueArray();
	bool ok = result && rows && Pack_BindInt(stmt, 1, limit);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		ok = row && Pack_ReadColumns(row, stmt, keys, sizeof(keys) / sizeof(*keys), textColumns) &&
			Pack_SetTime(row, "updateTimeText", sqlite3_column_int64(stmt, 8)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxListRows", Seo.maxList) &&
		ValueSetRef(result, "data", rows);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not list seo meta");
}

void Seo_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* form = Pack_Body(req, resp, Seo.maxBody, "seo request body is too large");
	if (!form) return;
	int64 id = ValueInt(form, "id"), contentId = ValueInt(form, "contentId");
	const char* fields[] = {Seo_Text(form, "seoTitle"), Seo_Text(form, "seoKeywords"), Seo_Text(form, "seoDescription"),
		Seo_Text(form, "canonical")};
	const char* error = NULL;
	if (contentId <= 0) error = "contentId is required";
	else if (strlen(fields[SEO_TITLE]) > 160) error = "seoTitle is too long";
	else if (strlen(fields[SEO_KEYWORDS]) > 255) error = "seoKeywords is too long";
	else if (strlen(fields[SEO_DESCRIPTION]) > 320) error = "seoDescription is too long";
	else if (!Seo_CanonicalSafe(fields[SEO_CANONICAL])) error = "canonical must be relative, http, or https";
	else if (!Seo_Store(id, contentId, fields, ValueInt(form, "status") != 0)) error = "seo meta save failed";
	xrtValueRelease(form);
	Pack_Reply(resp, 200, NULL, !error, error ? error : "saved");
}

void Seo_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* form = Pack_Body(req, resp, Seo.maxBody, "seo request body is too large");
	if (!form) return;
	int64 id = ValueInt(form, "id");
	xrtValueRelease(form);
	if (id <= 0) {
		Pack_Reply(resp, 200, NULL, false, "id is required");
		return;
	}
	sqlite3_stmt* stmt = Seo.stmt[SEO_REMOVE];
	bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, xrtNow())) && sqlite3_changes(Seo.db) == 1;
	Pack_Reply(resp, 200, NULL, ok, ok ? "deleted" : "seo meta not found");
}

void Seo_Workbench(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			SeoWorkbench, strlen(SeoWorkbench));
}
