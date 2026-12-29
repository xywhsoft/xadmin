


// 菜单管理页面视图
void Request_View_Option_Menu(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		
		LoadPage(objResp, 200, HTTP_CT_HTML, "option/menu.html");
		
	} else {
		
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



// 添加分类页面视图
void Request_View_Option_Menu_Add_Category(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		
		LoadPage(objResp, 200, HTTP_CT_HTML, "option/menu_add_category.html");
		
	} else {
		
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



// 添加菜单页面视图
void Request_View_Option_Menu_Add(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		
		LoadPage(objResp, 200, HTTP_CT_HTML, "option/menu_add.html");
		
	} else {
		
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



static int64 Menu_QueryID(XS_RequestObject req)
{
	char text[32];
	int n = xsReqQueryValue(req, "id", text, sizeof(text));
	int64 id = 0;
	return n > 0 && n < (int)sizeof(text)-1 && xrtIntParse(xrtStrViewN(text, n), 10, 0, &id) && id > 0 ? id : 0;
}

static xvalue* Menu_EditorRow(sqlite3_stmt* stmt)
{
	xvalue* row = ValueObject();
	if (row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetInt(row, "parent", sqlite3_column_int64(stmt, 1)) &&
		ValueSetText(row, "title", (const char*)sqlite3_column_text(stmt, 2)) &&
		ValueSetText(row, "icon", (const char*)sqlite3_column_text(stmt, 3)) &&
		ValueSetInt(row, "type", sqlite3_column_int(stmt, 4)) &&
		ValueSetText(row, "openType", (const char*)sqlite3_column_text(stmt, 5)) &&
		ValueSetText(row, "href", (const char*)sqlite3_column_text(stmt, 6)) &&
		ValueSetInt(row, "sort", sqlite3_column_int(stmt, 7)) &&
		ValueSetInt(row, "visible", sqlite3_column_int(stmt, 8)) &&
		ValueSetText(row, "remark", (const char*)sqlite3_column_text(stmt, 9))) return row;
	xrtValueRelease(row);
	return NULL;
}

void Request_View_Option_Menu_Edit(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	int64 id = xsReqMethodID(objReq) == XHTTP_METHOD_GET ? Menu_QueryID(objReq) : 0;
	xvalue* row = NULL;
	if (id && sqlite3_bind_int64(stmt_menu_get, 1, id) == SQLITE_OK && sqlite3_step(stmt_menu_get) == SQLITE_ROW)
		row = Menu_EditorRow(stmt_menu_get);
	sqlite3_reset(stmt_menu_get);
	if (!row) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	str path = ValueInt(row, "type") == 0 ? "option/menu_edit_category.html" : "option/menu_edit.html";
	size_t size = 0;
	str page = MakePageWithTemplate(path, row, &size);
	xrtValueRelease(row);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_HTML, page, size);
	xrtFree(page);
}

static void Menu_ReplyList(XS_ResponseObject resp)
{
	xvalue* data = ValueArray();
	xvalue* result = ValueObject();
	bool ok = data && result;
	int rc = SQLITE_DONE;
	while (ok && (rc = sqlite3_step(stmt_menu_all)) == SQLITE_ROW) {
		xvalue* row = Menu_EditorRow(stmt_menu_all);
		ok = row && ValueArrayOwn(data, row);
	}
	sqlite3_reset(stmt_menu_all);
	ok = ok && rc == SQLITE_DONE && ValueSetBool(result, "result", true) &&
		ValueSetText(result, "message", "菜单数据获取成功") && ValueSetInt(result, "count", ValueCount(data));
	if (ok) ok = ValueSetOwn(result, "data", data);
	else xrtValueRelease(data);
	size_t size = 0;
	char* json = ok ? xrtJsonStringify(result, false, &size) : NULL;
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else xsHttpReplyAuto(resp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"菜单数据获取失败\"}", 0);
	xrtFree(json);
	xrtValueRelease(result);
}

/* 缺省字段保持原默认值。显式提供的字段不能截短或溢出后再保存。 */
static bool Menu_ReadText(xvalue* body, const char* key, const char** out)
{
	xvalue* value = ValueGet(body, key);
	if (!value || xrtValueType(value) == XVALUE_NULL) return true;
	xstrview text;
	if (!xrtValueGetString(value, &text) || memchr(text.Data, 0, text.Size)) return false;
	*out = text.Data;
	return true;
}

static bool Menu_ReadInt(xvalue* body, const char* key, int* out)
{
	xvalue* value = ValueGet(body, key);
	int64 n;
	if (!value) return true;
	if (!xrtValueGetInt(value, &n) || n < INT_MIN || n > INT_MAX) return false;
	*out = (int)n;
	return true;
}

static const char* Menu_Edit(xvalue* body, bool update)
{
	if (!body) return "请求数据格式错误";
	int64 id = update ? ValueInt(body, "id") : 0;
	if (update && id <= 0) return "菜单ID无效";
	MenuFields item = {0};
	xvalue* parent = ValueGet(body, "parent");
	if ((parent && !xrtValueGetInt(parent, &item.parent)) ||
		!Menu_ReadInt(body, "type", &item.type) || !Menu_ReadInt(body, "sort", &item.sort) ||
		!Menu_ReadInt(body, "visible", &item.visible) || !Menu_ReadText(body, "title", &item.title) ||
		!Menu_ReadText(body, "icon", &item.icon) || !Menu_ReadText(body, "openType", &item.openType) ||
		!Menu_ReadText(body, "href", &item.href) || !Menu_ReadText(body, "remark", &item.remark))
		return "菜单字段无效";
	if (!item.title || !*item.title) return "菜单标题不能为空";
	if (update && item.parent == id) return "不能将菜单设置为自己的子菜单";
	if (Menu_Save(id, &item, false)) return NULL;
	if (item.parent) return "菜单保存失败，请检查父菜单是否存在或形成循环";
	return update ? "菜单更新失败" : "菜单添加失败";
}

static const char* Menu_Delete(int64 id)
{
	if (!id) return "缺少菜单ID参数";
	if (sqlite3_bind_int64(stmt_menu_del, 1, XAdmin_UnixNowUs()) != SQLITE_OK ||
		sqlite3_bind_int64(stmt_menu_del, 2, id) != SQLITE_OK) {
		DB_ResetStatement(stmt_menu_del);
		return "菜单删除失败";
	}
	if (DB_Write(stmt_menu_del, true)) return NULL;
	/* 失败后只为提示查询子节点，能否删除由 UPDATE 本身判断。 */
	return DB_ProbeID(stmt_menu_chk, id) == SQLITE_ROW ? "该菜单下存在子菜单，请先删除子菜单" : "菜单删除失败";
}

void Request_Option_Menu(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	int method = xsReqMethodID(objReq);
	const char *error, *success;
	if (method == XHTTP_METHOD_GET) {
		Menu_ReplyList(objResp);
		return;
	} else if (method == XHTTP_METHOD_POST || method == XHTTP_METHOD_PUT) {
		xvalue* body = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
		error = Menu_Edit(body, method == XHTTP_METHOD_PUT);
		xrtValueRelease(body);
		success = method == XHTTP_METHOD_PUT ? "菜单更新成功" : "菜单添加成功";
	} else if (method == XHTTP_METHOD_DELETE) {
		error = Menu_Delete(Menu_QueryID(objReq));
		success = "菜单删除成功";
	} else {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"result\": %s, \"message\": \"%s\"}",
		error ? "false" : "true", error ? error : success);
}


