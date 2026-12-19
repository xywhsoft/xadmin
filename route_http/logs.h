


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



static void Logs_FillRow(xvalue* row, sqlite3_stmt* stmt)
{
	ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0));
	ValueSetText(row, "user", (str)sqlite3_column_text(stmt, 1));
	ValueSetText(row, "ip", (str)sqlite3_column_text(stmt, 2));
	ValueSetText(row, "uri", (str)sqlite3_column_text(stmt, 3));
	ValueSetText(row, "method", (str)sqlite3_column_text(stmt, 4));
	ValueSetText(row, "param", (str)sqlite3_column_text(stmt, 5));
	ValueSetText(row, "body", (str)sqlite3_column_text(stmt, 6));
	xtime iTime = sqlite3_column_int64(stmt, 7);
	ValueSetOwnedText(row, "createTime", TimeText(iTime, TIME_TEXT_DATETIME));
}

static bool Logs_ListInfo(xvalue* result)
{
	return ValueSetInt(result, "retentionDays", Global_Int("admin_log_retention_days"));
}

// logs 主接口
void Request_Logs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		Table_List(objReq, objResp, &logList, "日志数据获取成功！", Logs_FillRow, NULL, Logs_ListInfo);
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
		sqlite3_bind_int64(stmt_logs_clear, 1, Logs_ExpiryCutoff(days));
		if (ReplyIfWriteFailed(objResp, DB_Write(stmt_logs_clear, false))) return;
		
		// 返回结果
		xsHttpReplyFormat(objResp, 200, HTTP_CT_JSON, "{\"result\":true,\"message\":\"%d天前的日志已清理！\",\"retentionDays\":%d}", days, days);
		
	} else {
		
		// 其他请求方法返回 404 页面
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		
	}
}

