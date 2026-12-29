/* 独立页面管理路由（v1 语义：CRUD + 视图）+ 前台站点路由。 */

static void Standalone_EncodeError(XS_ResponseObject resp)
{
	xsHttpReplyAuto(resp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"encode page failed\"}", 0);
}

static void Standalone_Reply(XS_ResponseObject resp, const char* error, xvalue* data)
{
	xvalue* result = ValueObject();
	bool ok = result && ValueSetBool(result, "result", !error);
	if (error) ok = ok && ValueSetText(result, "message", error);
	if (data) ok = ValueSetOwn(result, "data", data) && ok;
	size_t size = 0;
	char* json = ok ? Http_JsonBody(resp, result, &size) : NULL;
	xrtValueRelease(result);
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else Standalone_EncodeError(resp);
	xrtFree(json);
}

/* 默认仍返回完整页面。列表可只取展示字段，编辑时在同一列表权限下按 ID 取一行。 */
static sqlite3_stmt* Standalone_Query(int64 id, bool summary)
{
	/* Imported nullable text used to be returned as empty strings. */
	sqlite3_stmt* stmt = DB_PageSQL(summary ? "id,ifnull(title,''),status,ifnull(uris,''),updateTime" :
		"id,ifnull(title,''),status,ifnull(uris,''),ifnull(header,''),useTemplate,ifnull(content,''),cacheSeconds,createTime,updateTime",
		"standalone_page WHERE status<>'deleted'", id > 0 ? " AND id=?" : " ORDER BY id DESC", NULL, 0);
	if (stmt && id > 0 && sqlite3_bind_int64(stmt, 1, id) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		return NULL;
	}
	return stmt;
}

static xvalue* Standalone_RowToValue(sqlite3_stmt* stmt, bool summary, size_t* remaining)
{
	xvalue* row = ValueObject();
	bool ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		DB_SetColumnText(row, "title", stmt, 1, remaining) &&
		DB_SetColumnText(row, "status", stmt, 2, remaining) &&
		DB_SetColumnText(row, "uris", stmt, 3, remaining);
	if (ok && !summary) {
		ok = DB_SetColumnText(row, "header", stmt, 4, remaining) &&
			ValueSetInt(row, "useTemplate", sqlite3_column_int(stmt, 5)) &&
			DB_SetColumnText(row, "content", stmt, 6, remaining) &&
			ValueSetInt(row, "cacheSeconds", sqlite3_column_int64(stmt, 7)) &&
			DB_SetTimeText(row, "createTime", sqlite3_column_int64(stmt, 8));
	}
	if (ok && DB_SetTimeText(row, "updateTime", sqlite3_column_int64(stmt, summary ? 4 : 9)))
		return row;
	xrtValueRelease(row);
	return NULL;
}

// 独立页面管理列表页
void Request_View_Content_Page(XS_ServerObject s, XS_HostObject h, XS_RequestObject r, XS_ResponseObject w, xvalue* sess)
{
	(void)s; (void)h; (void)r; (void)sess;
	LoadPage(w, 200, HTTP_CT_HTML, "content/page.html");
}

// 独立页面列表 API
void Request_Content_Pages(XS_ServerObject s, XS_HostObject h, XS_RequestObject r, XS_ResponseObject w, xvalue* sess)
{
	int64 id;
	if (XA_ReadQueryInteger(r, "pageId", &id) && id <= 0) {
		Standalone_Reply(w, "invalid page id", NULL);
		return;
	}
	bool summary = XA_QueryInteger(r, "summary") == 1;
	sqlite3_stmt* stmt = Standalone_Query(id, summary);
	size_t remaining = Http_JsonConfig(w).MaxOutputBytes;
	xvalue* data = ValueArray();
	int rc = SQLITE_ERROR;

	(void)s; (void)h; (void)sess;
	while (stmt && data && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = Standalone_RowToValue(stmt, summary, &remaining);
		if (!row || !ValueArrayOwn(data, row)) break;
	}
	if (sqlite3_finalize(stmt) != SQLITE_OK || rc != SQLITE_DONE) {
		xrtValueRelease(data);
		if (remaining) Standalone_Reply(w, "query pages failed", NULL);
		else Standalone_EncodeError(w);
		return;
	}
	Standalone_Reply(w, NULL, data);
}

// 独立页面详情
void Request_Content_Page(XS_ServerObject s, XS_HostObject h, XS_RequestObject r, XS_ResponseObject w, xvalue* sess)
{
	int64 id = XA_QueryInteger(r, "id");
	sqlite3_stmt* stmt = NULL;
	int rc;

	(void)s; (void)h; (void)sess;
	if (id <= 0) {
		Standalone_Reply(w, "invalid page id", NULL);
		return;
	}
	stmt = Standalone_Query(id, false);
	rc = stmt ? sqlite3_step(stmt) : SQLITE_ERROR;
	size_t remaining = Http_JsonConfig(w).MaxOutputBytes;
	xvalue* row = rc == SQLITE_ROW ? Standalone_RowToValue(stmt, false, &remaining) : NULL;
	sqlite3_finalize(stmt);
	if (row) Standalone_Reply(w, NULL, row);
	else if (!remaining) Standalone_EncodeError(w);
	else Standalone_Reply(w, rc == SQLITE_DONE ? "page not found" : "query page failed", NULL);
}

// 独立页面保存（POST）
void Request_Content_Page_Save(XS_ServerObject s, XS_HostObject h, XS_RequestObject r, XS_ResponseObject w, xvalue* sess)
{
	xvalue* body = NULL;
	int64 id;
	const char *status, *uris, *header;
	xstrview title = {0}, content = {0};
	str normalizedHeader = NULL;
	int64 useTemplate, cacheSeconds;
	sqlite3_stmt* stmt = NULL;
	xtime now = XAdmin_UnixNowUs();
	bool begun = false, written = false;
	const char* error = "save page failed";

	(void)s; (void)h; (void)sess;
	if (xsReqMethodID(r) != XHTTP_METHOD_POST) {
		Standalone_Reply(w, "method not allowed", NULL);
		return;
	}
	body = JsonParseN(XAdmin_ReqBody(r), XAdmin_ReqBodyLen(r));
	if (!body || xrtValueType(body) != XVALUE_OBJECT) {
		if (body) xrtValueRelease(body);
		Standalone_Reply(w, "invalid json body", NULL);
		return;
	}
	id = ValueInt(body, "id");
	xrtValueGetString(ValueGet(body, "title"), &title);
	status = XA_Text(body, "status", INT_MAX);
	uris = XA_Text(body, "uris", INT_MAX);
	header = XA_Text(body, "header", INT_MAX);
	if (!xrtValueGetString(ValueGet(body, "content"), &content)) content = xrtStrView("");
	useTemplate = ValueInt(body, "useTemplate");
	cacheSeconds = ValueInt(body, "cacheSeconds");

	if (!title.Size || !title.Data[0]) {
		xrtValueRelease(body);
		Standalone_Reply(w, "title required", NULL);
		return;
	}
	/* Absent fields have defaults. A truncated binding must never go live. */
	if ((!status && ValueText(body, "status")) || (!uris && ValueText(body, "uris")) ||
		(!header && ValueText(body, "header"))) {
		error = "invalid page metadata";
		goto done;
	}
	if (!status || (strcmp(status, "enabled") != 0 && strcmp(status, "draft") != 0))
		status = "draft";

	normalizedHeader = Standalone_NormalizeHeader(header);
	if (!normalizedHeader) {
		error = "header normalize failed";
		goto done;
	}
	begun = DB_BeginImmediate();
	if (!begun) goto done;
	const char* sql = id > 0 ?
		"UPDATE standalone_page SET title=?,status=?,uris=?,header=?,"
		"useTemplate=COALESCE(?,useTemplate),content=?,cacheSeconds=COALESCE(?,cacheSeconds),updateTime=? "
		"WHERE id=? AND status<>'deleted'" :
		"INSERT INTO standalone_page (title,status,uris,header,useTemplate,content,cacheSeconds,createTime,updateTime) "
		"VALUES (?,?,?,?,COALESCE(?,0),?,COALESCE(?,0),?,?)";
	/* Keep form strings and normalizedHeader alive through finalize. */
	if (sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) != SQLITE_OK ||
		title.Size > INT_MAX || sqlite3_bind_text(stmt, 1, title.Data, (int)title.Size, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 2, status, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 3, uris ? uris : "", -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 4, normalizedHeader, -1, SQLITE_STATIC) != SQLITE_OK ||
		(ValueHas(body, "useTemplate") && sqlite3_bind_int(stmt, 5, useTemplate ? 1 : 0) != SQLITE_OK) ||
		/* body 持有正文直到 finalize，显式长度保留内嵌的 NUL。 */
		content.Size > INT_MAX || sqlite3_bind_text(stmt, 6, content.Data ? content.Data : "", (int)content.Size, SQLITE_STATIC) != SQLITE_OK ||
		(ValueHas(body, "cacheSeconds") && sqlite3_bind_int64(stmt, 7, cacheSeconds > 0 ? cacheSeconds : 0) != SQLITE_OK) ||
		sqlite3_bind_int64(stmt, 8, now) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 9, id > 0 ? id : now) != SQLITE_OK ||
		sqlite3_step(stmt) != SQLITE_DONE) goto done;
	written = sqlite3_changes(G_DB) == 1;
	if (written && id <= 0) id = sqlite3_last_insert_rowid(G_DB);

done:
	if (sqlite3_finalize(stmt) != SQLITE_OK) written = false;
	xrtFree(normalizedHeader);
	xrtValueRelease(body);
	if (!begun || !Standalone_FinishWrite(written)) {
		Standalone_Reply(w, error, NULL);
		return;
	}
	xvalue* ret = ValueObject();
	if (ret && ValueSetInt(ret, "id", id)) Standalone_Reply(w, NULL, ret);
	else { xrtValueRelease(ret); Standalone_EncodeError(w); }
}

// 独立页面删除（POST）
void Request_Content_Page_Delete(XS_ServerObject s, XS_HostObject h, XS_RequestObject r, XS_ResponseObject w, xvalue* sess)
{
	xvalue* body = NULL;
	int64 id;
	sqlite3_stmt* stmt = NULL;
	bool written;

	(void)s; (void)h; (void)sess;
	if (xsReqMethodID(r) != XHTTP_METHOD_POST) {
		Standalone_Reply(w, "method not allowed", NULL);
		return;
	}
	body = JsonParseN(XAdmin_ReqBody(r), XAdmin_ReqBodyLen(r));
	if (!body || xrtValueType(body) != XVALUE_OBJECT) {
		if (body) xrtValueRelease(body);
		Standalone_Reply(w, "invalid json body", NULL);
		return;
	}
	id = ValueInt(body, "id");
	xrtValueRelease(body);
	if (id <= 0) {
		Standalone_Reply(w, "invalid page id", NULL);
		return;
	}
	if (!DB_BeginImmediate()) {
		Standalone_Reply(w, "delete page failed", NULL);
		return;
	}
	written = sqlite3_prepare_v2(G_DB,
		"UPDATE standalone_page SET status='deleted', updateTime=? WHERE id=? AND status<>'deleted'",
		-1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_DB) == 1;
	if (sqlite3_finalize(stmt) != SQLITE_OK) written = false;
	if (Standalone_FinishWrite(written)) Standalone_Reply(w, NULL, NULL);
	else Standalone_Reply(w, "delete page failed", NULL);
}

// ---- 前台站点路由 ----

#define SITE_ROUTE(name, page) \
	void name(XS_ServerObject s, XS_HostObject h, XS_RequestObject r, XS_ResponseObject w, xvalue* sess) \
	{ \
		(void)s; (void)h; (void)sess; \
		if (xsReqMethodID(r) == XHTTP_METHOD_GET) \
			Site_LoadPage(w, 200, HTTP_CT_HTML, page); \
		else \
			Site_LoadPage(w, 404, HTTP_CT_HTML, "404.html"); \
	}

SITE_ROUTE(Request_Site_Home, "index.html")
SITE_ROUTE(Request_Site_Features, "features.html")
SITE_ROUTE(Request_Site_Plugins, "plugins.html")
SITE_ROUTE(Request_Site_Capabilities, "capabilities.html")
SITE_ROUTE(Request_Site_ContentSystem, "content-system.html")
SITE_ROUTE(Request_Site_Docs, "docs.html")
SITE_ROUTE(Request_Site_Download, "download.html")
SITE_ROUTE(Request_Site_Demo, "demo.html")
