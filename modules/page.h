/* 受控页面不进 wwwroot；404 例外，xs 和应用从静态根内的同一文件读取。 */
static xroot G_PageRoot;
static xroot G_ErrorPageRoot;
static void LoadPage(XS_ResponseObject response, int code, const char* head, const char* page)
{
	size_t size = 0;
	/* Match host_default.static.error_pages in xs.json and tools/xs.release.json. */
	bool shared404 = code == 404 && page && !strcmp(page, "status/404.html");
	bytes data = shared404 ? RootFileReadAll(G_ErrorPageRoot, ".errors/404.html", &size) : NULL;
	if (!data) data = RootFileReadAll(G_PageRoot, page, &size);
	if (!data) { xsHttpReplyAuto(response, 404, HTTP_CT_HTML, "<h1>404</h1>", 0); return; }
	/* 组件页禁缓存：页面热更新后浏览器 iframe 常驻旧副本（普通 F5 不刷新
	 * 子 frame 缓存），附 no-cache 头让浏览器每次回源校验 */
	char* headers=xrtFormat("%sCache-Control: no-cache\r\n",head?head:HTTP_CT_HTML);
	if(headers)xsHttpReplyAuto(response,code,headers,data,size);
	else xsHttpReplyAuto(response,500,HTTP_CT_TEXT,"page response unavailable",0);
	xrtFree(headers);
	xrtFree(data);
}
