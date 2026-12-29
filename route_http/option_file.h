/* v1 设置文件管理：列表/结构编辑/删除/加入菜单。
 * 模块层 Option_ListFiles/SaveDefinition/DeleteFile 已随配置模块迁入；
 * 本文件是路由接线与菜单联动。v1 的逐请求调试 printf 不随迁移。
 * 菜单写入复用菜单编辑器的绑定和校验。 */
static void OptionFile_ReplyMessage(XS_ResponseObject objResp, bool bResult, str sMessage)
{
	Form_Reply(objResp, bResult, sMessage ? sMessage : bResult ? "操作成功" : "操作失败", NULL);
}

static void OptionFile_ReplyData(XS_ResponseObject objResp, xvalue* objData, str sMessage)
{
	if (objData) Form_ReplySuccess(objResp, sMessage ? sMessage : "获取成功", objData);
	else Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, NULL);
}

/* 一次查询只探测在目录中出现的文件，重复挂载取 sort、id 最小的有效记录。 */
static bool OptionFile_AttachMenuInfo(xvalue* files, size_t remaining)
{
	if (!files) return false;
	size_t count = ValueCount(files);
	if (!count) return true;
	xjsonwriteconfig config;
	xrtJsonWriteConfigInit(&config);
	config.MaxOutputBytes = remaining;
	xjsonwriter* writer = xrtJsonWriterCreate(&config);
	bool ok = writer && xrtJsonWriterArray(writer);
	for (size_t i = 0; ok && i < count; ++i) {
		xstrview name;
		ok = xrtValueGetString(ValueGet(xrtValueArrayGet(files, i), "file"), &name) &&
			xrtJsonWriterString(writer, name);
	}
	size_t size = 0;
	char* names = ok && xrtJsonWriterEnd(writer) && xrtJsonWriterFinish(writer) ? xrtJsonWriterTake(writer, &size) : NULL;
	xrtJsonWriterFree(writer);

	sqlite3_stmt* stmt = NULL;
	ok = names && sqlite3_prepare_v2(G_DB,
		"SELECT f.key,m.id,m.parent,m.sort,m.visible,m.title FROM json_each(?) f "
		"LEFT JOIN menu m ON m.id=(SELECT id FROM menu WHERE " MENU_OPTION_LINKS
		" AND href='" MENU_OPTION_HREF "'||f.value ORDER BY sort,id LIMIT 1)", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 1, names, (int)size, SQLITE_STATIC) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	size_t seen = 0;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = xrtValueArrayGet(files, sqlite3_column_int64(stmt, 0));
		bool linked = sqlite3_column_type(stmt, 1) != SQLITE_NULL;
		xstrview title;
		ok = row && ValueSetBool(row, "inMenu", linked);
		if (ok && linked) ok = Table_ReadText(stmt, 5, &remaining, &title, NULL) &&
			ValueSetInt(row, "menuId", sqlite3_column_int64(stmt, 1)) &&
			ValueSetInt(row, "menuParent", sqlite3_column_int64(stmt, 2)) &&
			ValueSetInt(row, "menuSort", sqlite3_column_int(stmt, 3)) &&
			ValueSetInt(row, "menuVisible", sqlite3_column_int(stmt, 4)) &&
			ValueSetOwn(row, "menuTitle", xrtValueString(title));
		++seen;
	}
	sqlite3_finalize(stmt);
	xrtFree(names);
	return ok && rc == SQLITE_DONE && seen == count;
}

/* 新配置页接在同组的配置链接后面。与下一个固定菜单不足一个步长时追加到末尾。 */
static bool OptionFile_MenuPosition(MenuFields* item)
{
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT parent,sort FROM menu WHERE href='" MENU_OPTION_HREF "global.json' "
		"AND isDelete=0 ORDER BY id LIMIT 1", -1, &stmt, NULL) != SQLITE_OK) return false;
	int rc = sqlite3_step(stmt);
	item->parent = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	int64 after = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 1) : 600300;
	sqlite3_finalize(stmt);
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
	if (item->parent <= 0) {
		if (sqlite3_prepare_v2(G_DB, "SELECT id FROM menu WHERE title='设置' AND type=0 AND isDelete=0 ORDER BY sort,id LIMIT 1",
			-1, &stmt, NULL) != SQLITE_OK) return false;
		rc = sqlite3_step(stmt);
		item->parent = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
		sqlite3_finalize(stmt);
		if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
	}
	const char* bounds = "SELECT min(sort),max(sort),min(sort) FILTER (WHERE href IS NULL OR href NOT LIKE '" MENU_OPTION_HREF "%.json') "
		"FROM menu WHERE parent=? AND isDelete=0 AND sort>?";
	if (sqlite3_prepare_v2(G_DB, bounds, -1, &stmt, NULL) != SQLITE_OK) return false;
	bool ok = sqlite3_bind_int64(stmt, 1, item->parent) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, after) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW;
	if (!ok) { sqlite3_finalize(stmt); return false; }
	int64 first = sqlite3_column_int64(stmt, 0);
	int64 tail = sqlite3_column_type(stmt, 1) == SQLITE_NULL ? after : sqlite3_column_int64(stmt, 1);
	bool fixed = sqlite3_column_type(stmt, 2) != SQLITE_NULL;
	int64 stop = sqlite3_column_int64(stmt, 2);
	sqlite3_finalize(stmt);
	if (fixed && first < stop) {
		if (sqlite3_prepare_v2(G_DB, "SELECT max(sort) FROM menu WHERE parent=? AND isDelete=0 AND sort>? AND sort<?",
			-1, &stmt, NULL) != SQLITE_OK) return false;
		ok = sqlite3_bind_int64(stmt, 1, item->parent) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, after) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 3, stop) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
		if (ok) after = sqlite3_column_int64(stmt, 0);
		sqlite3_finalize(stmt);
	}
	if (!fixed || after > INT_MAX-10 || after+10 >= stop) after = tail;
	if (!ok || after > INT_MAX-10 || after < INT_MIN) return false;
	item->sort = (int)after + 10;
	return true;
}

static bool OptionFile_AddMenu(str name, str* error)
{
	if (!Option_IsValidFileName(name)) {
		if (error) *error = xrtStrDup("非法的文件名");
		return false;
	}
	xvalue* config = Option_LoadFile(name);
	if (!config) {
		if (error) *error = xrtStrDup("配置文件不存在或解析失败");
		return false;
	}
	char* href = Option_BuildViewHref(name);
	int linked = Option_MenuLinked(href);
	bool ok = false;
	if (linked == 0) {
		const char* title = ValueText(config, "title");
		const char* desc = ValueText(config, "desc");
		MenuFields item = {0, title && *title ? title : name, "layui-icon layui-icon-set",
			1, "_iframe", href, 0, 1, desc && *desc ? desc : "自定义配置页面"};
		ok = OptionFile_MenuPosition(&item) && Menu_Save(0, &item, true) != 0;
	}
	xrtFree(href);
	xrtValueRelease(config);
	if (!ok && error) *error = xrtStrDup(linked == 1 ? "该配置已添加到菜单中" : "添加菜单失败");
	return ok;
}

// 设置文件管理列表页面
void Request_View_Option_Files(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		LoadPage(objResp, 200, HTTP_CT_HTML, "option/files.html");
	} else {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
	}
}

// 设置文件编辑页面
void Request_View_Option_File(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		LoadPage(objResp, 200, HTTP_CT_HTML, "option/file_edit.html");
	} else {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
	}
}

// 设置文件列表接口
void Request_Option_Files(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		xvalue* arrData = Option_ListFiles();
		if (!OptionFile_AttachMenuInfo(arrData, Http_JsonConfig(objResp).MaxOutputBytes)) {
			xrtValueRelease(arrData);
			arrData = NULL;
		}
		OptionFile_ReplyData(objResp, arrData, "设置文件列表获取成功");
	} else {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
	}
}

// 设置文件 CRUD 接口
/* authLevel 门槛（H2）：/admin/option 的 Request_Option 一直有此校验，本结构化
 * 接口此前漏配——低权"设置管理"可读改高权配置（global.json 含 cp_url/口令）。 */
static bool OptionFile_CheckAuthLevel(XS_RequestObject objReq, xvalue* objSession, const char* sFileName)
{
	xvalue* tblConfig;
	int64 iRequired = 0, iUser = 0;
	(void)objReq;
	tblConfig = Option_LoadFile((str)sFileName);
	if ( tblConfig == NULL ) return true; /* 不存在交给后续保存流程判定 */
	iRequired = ValueInt(tblConfig, "authLevel");
	xrtValueRelease(tblConfig);
	if ( (objSession != NULL) && (xrtValueType(objSession) == XVALUE_OBJECT) ) {
		iUser = ValueInt(objSession, "authLevel");
	}
	return !((iRequired > 0) && (iUser < iRequired));
}

void Request_Option_File(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;

	int method = xsReqMethodID(objReq);
	if (method == XHTTP_METHOD_GET || method == XHTTP_METHOD_DELETE) {
		char local[128], *file = Table_Filter(objReq, "file", local, sizeof(local));
		if (!file || !*file) OptionFile_ReplyMessage(objResp, false, "缺少 file 参数");
		else if (!Option_IsValidFileName(file)) OptionFile_ReplyMessage(objResp, false, "非法的文件名");
		else if (method == XHTTP_METHOD_GET) {
			xvalue* config = Form_LoadOption(file, objSession, objResp);
			if (config) OptionFile_ReplyData(objResp, config, "设置文件获取成功");
		} else if (!OptionFile_CheckAuthLevel(objReq, objSession, file)) {
			OptionFile_ReplyMessage(objResp, false, "权限不足");
		} else {
			str error = NULL;
			bool ok = Option_DeleteFile(file, &error);
			OptionFile_ReplyMessage(objResp, ok, ok ? "设置文件删除成功" : error ? error : "删除失败");
			xrtFree(error);
		}
		if (file != local) xrtFree(file);
		return;
	}

	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_POST) || (xsReqMethodID(objReq) == XHTTP_METHOD_PUT) ) {
		xvalue* tblBody = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
		xvalue* tblData;
		str sFileName;
		str sError = NULL;
		bool bCreate = (xsReqMethodID(objReq) == XHTTP_METHOD_POST);
		bool bOK;

		if ( (tblBody == NULL) || (xrtValueType(tblBody) != XVALUE_OBJECT) ) {
			xrtValueRelease(tblBody);
			OptionFile_ReplyMessage(objResp, false, "请求数据格式错误");
			return;
		}

		sFileName = (str)XA_Text(tblBody, "file", INT_MAX);
		tblData = ValueGet(tblBody, "data");
		if ( (sFileName == NULL) || (sFileName[0] == '\0') ) {
			xrtValueRelease(tblBody);
			OptionFile_ReplyMessage(objResp, false, "缺少 file 参数");
			return;
		}
		if ( (tblData == NULL) || (xrtValueType(tblData) != XVALUE_OBJECT) ) {
			xrtValueRelease(tblBody);
			OptionFile_ReplyMessage(objResp, false, "缺少 data 参数");
			return;
		}
		if ( !Option_IsValidFileName(sFileName) ) {
			xrtValueRelease(tblBody);
			OptionFile_ReplyMessage(objResp, false, "非法的文件名");
			return;
		}
		if ( !OptionFile_CheckAuthLevel(objReq, objSession, sFileName) ) {
			xrtValueRelease(tblBody);
			OptionFile_ReplyMessage(objResp, false, "权限不足");
			return;
		}

		bOK = Option_SaveDefinition(sFileName, tblData, bCreate, &sError);
		xrtValueRelease(tblBody);
		if ( !bOK ) {
			OptionFile_ReplyMessage(objResp, false, sError ? sError : (str)"保存失败");
			if ( sError ) xrtFree(sError);
			return;
		}

		if ( sError ) xrtFree(sError);
		OptionFile_ReplyMessage(objResp, true, bCreate ? "设置文件创建成功" : "设置文件保存成功");
		return;
	}

	LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

// 将设置文件加入菜单
void Request_Option_File_Menu(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( !(xsReqMethodID(objReq) == XHTTP_METHOD_POST) ) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	xvalue* tblBody = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
	str sFileName;
	str sError = NULL;

	if ( (tblBody == NULL) || (xrtValueType(tblBody) != XVALUE_OBJECT) ) {
		xrtValueRelease(tblBody);
		OptionFile_ReplyMessage(objResp, false, "请求数据格式错误");
		return;
	}

	sFileName = (str)XA_Text(tblBody, "file", INT_MAX);
	if ( (sFileName == NULL) || (sFileName[0] == '\0') ) {
		xrtValueRelease(tblBody);
		OptionFile_ReplyMessage(objResp, false, "缺少 file 参数");
		return;
	}

	if ( !OptionFile_AddMenu(sFileName, &sError) ) {
		xrtValueRelease(tblBody);
		OptionFile_ReplyMessage(objResp, false, sError ? sError : (str)"添加菜单失败");
		if ( sError ) xrtFree(sError);
		return;
	}

	xrtValueRelease(tblBody);
	if ( sError ) xrtFree(sError);
	OptionFile_ReplyMessage(objResp, true, "已加入菜单");
}
