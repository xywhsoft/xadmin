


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

static const char* Menu_Edit(xvalue* body, bool update)
{
	if (!body) return "请求数据格式错误";
	int64 id = update ? ValueInt(body, "id") : 0;
	if (update && id <= 0) return "菜单ID无效";
	MenuFields item = {ValueInt(body, "parent"), ValueText(body, "title"), ValueText(body, "icon"),
		(int)ValueInt(body, "type"), ValueText(body, "openType"), ValueText(body, "href"),
		(int)ValueInt(body, "sort"), (int)ValueInt(body, "visible"), ValueText(body, "remark")};
	if (!item.title || !*item.title) return "菜单标题不能为空";
	if (update && item.parent > 0) {
		if (item.parent == id) return "不能将菜单设置为自己的子菜单";
		bool allowed = sqlite3_bind_int64(stmt_menu_cycle, 1, item.parent) == SQLITE_OK &&
			sqlite3_bind_int64(stmt_menu_cycle, 2, id) == SQLITE_OK && sqlite3_step(stmt_menu_cycle) == SQLITE_DONE;
		sqlite3_reset(stmt_menu_cycle);
		if (!allowed) return "不能将菜单挂到自己的子菜单下";
	}
	if (Menu_Save(id, &item)) return NULL;
	return update ? "菜单更新失败" : "菜单添加失败";
}

static const char* Menu_Delete(int64 id)
{
	if (!id) return "缺少菜单ID参数";
	bool leaf = sqlite3_bind_int64(stmt_menu_chk, 1, id) == SQLITE_OK && sqlite3_step(stmt_menu_chk) == SQLITE_DONE;
	sqlite3_reset(stmt_menu_chk);
	if (!leaf) return "该菜单下存在子菜单，请先删除子菜单";
	if (sqlite3_bind_int64(stmt_menu_del, 1, XAdmin_UnixNowUs()) != SQLITE_OK ||
		sqlite3_bind_int64(stmt_menu_del, 2, id) != SQLITE_OK) {
		DB_ResetStatement(stmt_menu_del);
		return "菜单删除失败";
	}
	return DB_Write(stmt_menu_del, true) ? NULL : "菜单删除失败";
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


