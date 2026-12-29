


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



static const TableColumn Logs_Columns[] = {
	{"id", TABLE_INT}, {"user", TABLE_LOG}, {"ip", TABLE_LOG}, {"uri", TABLE_LOG},
	{"method", TABLE_LOG}, {"param", TABLE_LOG}, {"body", TABLE_LOG}, {"createTime", TABLE_TIME}
};

static bool Logs_ListInfo(xjsonwriter* writer)
{
	return xrtJsonWriterName(writer, xrtStrView("retentionDays")) && xrtJsonWriterInt(writer, Global_Int("admin_log_retention_days"));
}

// logs 主接口
void Request_Logs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		Table_List(objReq, objResp, &logList, (TableQuery){
			.format={TABLE_FIELDS(Logs_Columns), "日志数据获取成功！", Logs_ListInfo}});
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

