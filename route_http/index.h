


// 框架主页
void Request_Index(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		
		// 后台主页
		LoadPage(objResp, 200, HTTP_CT_HTML, "admin/index.html");
		
	} else {
		
		// 其他请求方法返回 404 页面
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



// 主页视图
void Request_View_Home(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		
		// 加载主页页面
		LoadPage(objResp, 200, HTTP_CT_HTML, "admin/home.html");
		
	} else {
		
		// 其他请求方法返回 404 页面
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



// 动态菜单接口（L8 契约标注：返回全量菜单树、不按角色过滤——v1 语义；
// 无权限者可见入口名，点入由路由层 403 拦截）
void Request_Menu(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	/* 先读版本再构树，避免给旧树标上并发提交后的版本。请求锁保护缓存至响应复制完毕。 */
	sqlite3_stmt* stmt = stmt_menu_version;
	int64 version[3];
	bool cache = !objResp->deferred && stmt && sqlite3_get_autocommit(G_DB) && sqlite3_step(stmt) == SQLITE_ROW;
	if (cache) {
		for (int i = 0; i < 3; i++) version[i] = sqlite3_column_int64(stmt, i);
	}
	if (stmt) sqlite3_reset(stmt);
	if (cache && menuCache.json && !memcmp(version, menuCache.version, sizeof(version)) &&
		menuCache.size <= Http_JsonConfig(objResp).MaxOutputBytes) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, menuCache.json, menuCache.size);
		return;
	}
	xvalue* tree = Menu_BuildTree();
	size_t size = 0;
	char* json = Http_JsonBody(objResp, tree, &size);
	xrtValueRelease(tree);
	if (json) xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, json, size);
	else xsHttpReplyAuto(objResp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Menu unavailable\"}", 0);
	if (cache && json && size <= 1024u * 1024u) {
		xrtFree(menuCache.json);
		menuCache.json = json;
		menuCache.size = size;
		memcpy(menuCache.version, version, sizeof(version));
	} else xrtFree(json);
}


