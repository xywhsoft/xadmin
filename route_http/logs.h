


// 获取 logs 管理页面视图
void Request_View_Logs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		
		// 日志页面
		LoadPage(objResp, 200, HTTP_CT_HTML, "logs.html");
		
	} else {
		
		// 其他请求方法返回 404 页面
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



static bool Logs_FillRow(xvalue* row, sqlite3_stmt* stmt, size_t* remaining)
{
	/* 转义或 Base64 只会增加正文长度，实际输出上限仍由 JSON 编码器检查。 */
	size_t bytes = sqlite3_column_bytes(stmt, 6);
	if (bytes >= *remaining) return false;
	*remaining -= bytes;
	return ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetText(row, "user", (str)sqlite3_column_text(stmt, 1)) &&
		ValueSetText(row, "ip", (str)sqlite3_column_text(stmt, 2)) &&
		ValueSetText(row, "uri", (str)sqlite3_column_text(stmt, 3)) &&
		ValueSetText(row, "method", (str)sqlite3_column_text(stmt, 4)) &&
		ValueSetText(row, "param", (str)sqlite3_column_text(stmt, 5)) &&
		Table_LogText(row, "body", stmt, 6) &&
		ValueSetOwnedText(row, "createTime", TimeText(sqlite3_column_int64(stmt, 7), TIME_TEXT_DATETIME));
}

static bool Logs_ListInfo(xvalue* result)
{
	return ValueSetInt(result, "retentionDays", Global_Int("admin_log_retention_days"));
}

// logs 主接口
void Request_Logs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		Table_List(objReq, objResp, &logList, (TableQuery){.readLargeRow=Logs_FillRow,
			.message="日志数据获取成功！", .extra=Logs_ListInfo});
	} else {
		
		// 其他请求方法返回 404 页面
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}



// 手动清理与计划任务共用保留期限
void Request_Logs_Clear(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_POST) ) {
		
		// 清理数据库
		int days = Global_Int("admin_log_retention_days");
		if (ReplyIfWriteFailed(objResp, Logs_ClearExpired(G_DB, days, NULL))) return;
		
		// 返回结果
		xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"result\":true,\"message\":\"%d天前的日志已清理！\",\"retentionDays\":%d}", days, days);
		
	} else {
		
		// 其他请求方法返回 404 页面
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}

