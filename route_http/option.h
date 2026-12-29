/* v1 配置编辑视图与数据接口（正式切换为动态表单版本）。
 * 视图 302 到表单页；GET 返回配置转成的 schema/values；POST 经
 * Option_SaveFile 落盘并重建缓存（含 cp_url 安全入口校验）。 */
// 获取配置页面视图
void Request_View_Option(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( (xsReqMethodID(objReq) == XHTTP_METHOD_GET) ) {
		char local[128], *file = Table_Filter(objReq, "file", local, sizeof(local));
		str sHeader = file && (!*file || Option_IsValidFileName(file)) ?
			xrtFormat("Content-Type: text/plain\r\nLocation: /admin/view/form?source=option&file=%s\r\n",
				*file ? file : "global.json") : NULL;
		if (file != local) xrtFree(file);
		if (!sHeader) {
			LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
			return;
		}
		xsHttpReplyAuto(objResp, 302, sHeader, "", 0);
		xrtFree(sHeader);
	} else {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
	}
}

/* 此入口始终操作配置，即使旧客户端省略 source 或传入其他值。 */
void Request_Option(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost;
	Form_HandleRequest(objReq, objResp, objSession, true);
}
