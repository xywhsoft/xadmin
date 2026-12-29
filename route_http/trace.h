/* 调试跟踪接口，纯 JSON 输出。会话诊断仅返回前后台缓存的存在状态与数量；
 * 权限筛选参数沿用 v1，路由诊断包含动态 pattern 条目。 */
static bool TraceMethodGet(XS_RequestObject objReq)
{
	return xsReqMethodID(objReq) == XHTTP_METHOD_GET;
}

/* 会话标识可能出现在键和值中；摘要不遍历或复制任何会话条目。 */
static xvalue* Trace_SessionSummary(const xvalue* sessions)
{
	xvalue* summary = ValueObject();
	ValueSetBool(summary, "exists", sessions != NULL);
	ValueSetInt(summary, "count", sessions ? ValueCount(sessions) : 0);
	return summary;
}

/* 按完整键名匹配。兼容旧实现将 cp_url 后的零字节视为键名结束。 */
static bool Trace_ShouldMask(xstrview name)
{
	return xrtStrCaseContains(name, XRT_STR_LITERAL("pass")) ||
		xrtStrCaseContains(name, XRT_STR_LITERAL("pwd")) ||
		xrtStrCaseContains(name, XRT_STR_LITERAL("secret")) ||
		xrtStrCaseContains(name, XRT_STR_LITERAL("token")) ||
		xrtStrCaseEqual(name, XRT_STR_LITERAL("cp_url")) ||
		xrtStrCaseStarts(name, XRT_STR_LITERAL("cp_url\0"));
}

static bool Trace_WriteMask(xjsonwriter* writer, const xvalue* value)
{
	xstrview text;
	if (!xrtValueGetString(value, &text)) return false;
	/* 可见前缀不超过六个字节，不能切断 UTF-8 字符。 */
	size_t keep = text.Size > 6 ? 6 : 0;
	if (keep && memchr(text.Data, 0, keep)) keep = 0;
	while (keep && ((unsigned char)text.Data[keep] & 0xc0) == 0x80) --keep;
	size_t hidden = text.Size - keep;
	if (hidden > 24) hidden = 24;
	char buf[30];
	if (keep) memcpy(buf, text.Data, keep);
	memset(buf + keep, '*', hidden);
	return xrtJsonWriterString(writer, xrtStrViewN(buf, keep + hidden));
}

/* 在请求锁内只读遍历配置，直接写入带上限的响应，失败时丢弃整页。 */
static bool Trace_WriteOption(xjsonwriter* writer, const xvalue* value)
{
	xvaluetype type = xrtValueType(value);
	bool object = type == XVALUE_OBJECT;
	if (!object && type != XVALUE_ARRAY) return xrtJsonWriterValue(writer, value);
	if (!(object ? xrtJsonWriterObject(writer) : xrtJsonWriterArray(writer))) return false;
	xvalueiter it = {0};
	if (!xrtValueIterBegin(value, &it)) return false;
	xvaluekey key;
	xvalue* child;
	size_t count = 0;
	while ((child = xrtValueIterNext(&it, &key)) != NULL) {
		if (object && !xrtJsonWriterName(writer, key.String)) break;
		bool mask = object && xrtValueType(child) == XVALUE_STRING && Trace_ShouldMask(key.String);
		if (!(mask ? Trace_WriteMask(writer, child) : Trace_WriteOption(writer, child))) break;
		++count;
	}
	xrtValueIterEnd(&it);
	return count == ValueCount(value) && xrtJsonWriterEnd(writer);
}

// 获取全局缓存概览
void Request_Trace_Overview(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( !TraceMethodGet(objReq) ) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	xvalue* tblRet = ValueObject();
	ValueSetBool(tblRet, "result", true);

	xvalue* tblData = ValueObject();

	// Session 缓存摘要 - 前后台各一份
	ValueSetOwn(tblData, "adminSession", Trace_SessionSummary(G_AdminSessions));
	ValueSetOwn(tblData, "memberSession", Trace_SessionSummary(G_MemberSessions));

	// Option 缓存信息
	xvalue* tblOption = ValueObject();
	ValueSetBool(tblOption, "exists", G_Option != NULL);
	if ( G_Option != NULL ) {
		ValueSetInt(tblOption, "count", ValueCount(G_Option));
	}
	ValueSetOwn(tblData, "option", tblOption);

	// 权限缓存信息
	Auth_LoadCatalog(&G_AdminCatalog, true);
	xvalue* tblAuth = ValueObject();
	ValueSetBool(tblAuth, "roleAuth_exists", G_AdminRoles.grants != NULL);
	ValueSetBool(tblAuth, "auth_exists", G_AdminCatalog.items != NULL);
	ValueSetBool(tblAuth, "group_exists", G_AdminCatalog.groups != NULL);
	ValueSetBool(tblAuth, "role_exists", G_AdminRoles.grants != NULL);
	if (G_AdminRoles.grants) ValueSetInt(tblAuth, "roleAuth_count", G_AdminRoles.count);
	if ( G_AdminCatalog.items != NULL ) {
		ValueSetInt(tblAuth, "auth_count", ValueCount(G_AdminCatalog.items));
	}
	if ( G_AdminCatalog.groups != NULL ) {
		ValueSetInt(tblAuth, "group_count", ValueCount(G_AdminCatalog.groups));
	}
	if (G_AdminRoles.grants) ValueSetInt(tblAuth, "role_count", G_AdminRoles.count);
	ValueSetOwn(tblData, "auth", tblAuth);

	// 路由表信息
	xvalue* tblRoute = ValueObject();
	ValueSetBool(tblRoute, "exists", G_StaticRouteTableHTTP != NULL);
	if ( G_StaticRouteTableHTTP != NULL ) {
		ValueSetInt(tblRoute, "count", xrtMapCount(G_StaticRouteTableHTTP));
	}
	ValueSetOwn(tblData, "route", tblRoute);

	// 数据库连接信息
	xvalue* tblDB = ValueObject();
	ValueSetBool(tblDB, "connected", G_DB != NULL);
	ValueSetOwn(tblData, "database", tblDB);

	// 安装状态（本代无向导；G_Ready 在业务层初始化完成后才置位，等价于已安装）
	ValueSetBool(tblData, "installed", G_Ready);

	ValueSetOwn(tblRet, "data", tblData);
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, tblRet);
}

// 获取前后台 Session 缓存摘要
void Request_Trace_Session(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( !TraceMethodGet(objReq) ) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	xvalue* tblRet = ValueObject();
	xvalue* tblData = ValueObject();
	ValueSetBool(tblRet, "result", true);
	ValueSetOwn(tblData, "admin", Trace_SessionSummary(G_AdminSessions));
	ValueSetOwn(tblData, "member", Trace_SessionSummary(G_MemberSessions));
	ValueSetOwn(tblRet, "data", tblData);
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, tblRet);
}

// 获取 Option 缓存数据
void Request_Trace_Option(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( !TraceMethodGet(objReq) ) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	if (!G_Option) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Option 缓存不存在\"}", 0);
		return;
	}
	xjsonwriteconfig config = Http_JsonConfig(objResp);
	xjsonwriter* writer = xrtJsonWriterCreate(&config);
	size_t size = 0;
	bool ok = writer && xrtJsonWriterObject(writer) &&
		xrtJsonWriterName(writer, XRT_STR_LITERAL("result")) && xrtJsonWriterBool(writer, true) &&
		xrtJsonWriterName(writer, XRT_STR_LITERAL("data")) && Trace_WriteOption(writer, G_Option) &&
		xrtJsonWriterEnd(writer) && xrtJsonWriterFinish(writer);
	char* json = ok ? xrtJsonWriterTake(writer, &size) : NULL;
	xrtJsonWriterFree(writer);
	if (json) xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, json, size);
	else Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, NULL);
	xrtFree(json);
}

// 获取权限相关缓存数据
void Request_Trace_Auth(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( !TraceMethodGet(objReq) ) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	// 获取类型参数
	char sType[32];
	int iSize = xsReqQueryValue(objReq, "type", sType, sizeof(sType));
	if ( iSize <= 0 ) {
		strcpy(sType, "all");
	}

	bool all = !strcmp(sType, "all");
	bool items = all || !strcmp(sType, "auth"), groups = all || !strcmp(sType, "group");
	bool roles = all || !strcmp(sType, "role"), grants = all || !strcmp(sType, "roleAuth");
	if (((items || groups) && !Auth_LoadCatalog(&G_AdminCatalog, true)) ||
		((roles || grants) && !Auth_SubjectChoices(&G_AdminRoles))) {
		xsHttpReplyAuto(objResp, 500, HTTP_CT_JSON, "{\"result\":false,\"message\":\"读取权限列表失败\"}", 0);
		return;
	}
	xvalue* tblRet = ValueObject();
	ValueSetBool(tblRet, "result", true);

	xvalue* tblData = ValueObject();

	if (grants) {
		/* 诊断接口沿用角色列表的顺序和元数据，不暴露内部授权集合。 */
		if (G_AdminRoles.grants) {
			xvalue* tblRoleAuth = ValueObject();
			xvalue* objRole1 = NULL;
			xvalue* objRole2 = NULL;
			size_t count = ValueCount(G_AdminRoles.choices);
			for (size_t i = 0; i < count && (!objRole1 || !objRole2); i++) {
				xvalue* row = xrtValueArrayGet(G_AdminRoles.choices, i);
				int64 id = ValueInt(row, "id");
				if (id == 1) objRole1 = row;
				if (id == 2) objRole2 = row;
			}
			xvalue* objItem0 = count ? xrtValueArrayGet(G_AdminRoles.choices, 0) : NULL;
			xvalue* objItem1 = count > 1 ? xrtValueArrayGet(G_AdminRoles.choices, 1) : NULL;
			ValueSetInt(tblRoleAuth, "cacheType", xrtValueType(G_AdminRoles.choices));
			ValueSetInt(tblRoleAuth, "count", count);
			ValueSetBool(tblRoleAuth, "role1_exists", objRole1 != NULL);
			ValueSetBool(tblRoleAuth, "item0_exists", objItem0 != NULL);
			ValueSetBool(tblRoleAuth, "item1_exists", objItem1 != NULL);
			ValueSetBool(tblRoleAuth, "role2_exists", objRole2 != NULL);
			if ( objRole1 != NULL ) {
				ValueSetInt(tblRoleAuth, "role1_type", xrtValueType(objRole1));
				if ( xrtValueType(objRole1) == XVALUE_OBJECT ) {
					ValueSetInt(tblRoleAuth, "role1_id", ValueInt(objRole1, "id"));
				}
			}
			if ( objRole2 != NULL ) {
				ValueSetInt(tblRoleAuth, "role2_type", xrtValueType(objRole2));
				if ( xrtValueType(objRole2) == XVALUE_OBJECT ) {
					ValueSetInt(tblRoleAuth, "role2_id", ValueInt(objRole2, "id"));
				}
			}
			if ( objItem0 != NULL ) {
				ValueSetInt(tblRoleAuth, "item0_type", xrtValueType(objItem0));
				if ( xrtValueType(objItem0) == XVALUE_OBJECT ) {
					ValueSetInt(tblRoleAuth, "item0_id", ValueInt(objItem0, "id"));
				}
			}
			if ( objItem1 != NULL ) {
				ValueSetInt(tblRoleAuth, "item1_type", xrtValueType(objItem1));
				if ( xrtValueType(objItem1) == XVALUE_OBJECT ) {
					ValueSetInt(tblRoleAuth, "item1_id", ValueInt(objItem1, "id"));
				}
			}
			ValueSetOwn(tblData, "roleAuth", tblRoleAuth);
		}
	}

	if (items) ValueSetRef(tblData, "auth", G_AdminCatalog.items);
	if (groups) ValueSetRef(tblData, "group", G_AdminCatalog.groups);
	if (roles) ValueSetRef(tblData, "role", G_AdminRoles.choices);

	ValueSetOwn(tblRet, "data", tblData);
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, tblRet);
}

// 路由表遍历回调函数
static bool TraceRouteWalkProc(xbytesview key, RouteInfo* pInfo, void* pArg)
{
	xvalue* arrRoutes = (xvalue*)pArg;
	if ( pInfo ) {
		xvalue* tblRoute = ValueObject();
		xrtValueObjectSetNew(tblRoute, xrtStrView("uri"), xrtValueString(xrtStrViewN((const char*)key.Data, key.Size)));
		ValueSetBool(tblRoute, "log", pInfo->bPutLog);
		ValueSetBool(tblRoute, "auth", pInfo->bAuth);
		ValueSetInt(tblRoute, "authId", pInfo->AuthID);
		ValueArrayOwn(arrRoutes, tblRoute);
	}
	return false;
}

// 获取路由表数据（静态表 + 本代动态 pattern）
void Request_Trace_Route(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer;
	(void)objHost;
	(void)objSession;

	if ( !TraceMethodGet(objReq) ) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}

	xvalue* tblRet = ValueObject();

	if ( G_StaticRouteTableHTTP == NULL ) {
		ValueSetBool(tblRet, "result", false);
		ValueSetText(tblRet, "message", "路由表不存在");
	} else {
		ValueSetBool(tblRet, "result", true);

		xvalue* arrRoutes = ValueArray();
		MapWalk(G_StaticRouteTableHTTP, (MapWalkProc)TraceRouteWalkProc, arrRoutes);
		for ( size_t i = 0; i < G_DynamicCount; i++ ) {
			xvalue* tblRoute = ValueObject();
			ValueSetText(tblRoute, "uri", (str)G_DynamicRoutes[i].Path);
			ValueSetBool(tblRoute, "log", G_DynamicRoutes[i].bPutLog);
			ValueSetBool(tblRoute, "auth", G_DynamicRoutes[i].bAuth);
			ValueSetInt(tblRoute, "authId", G_DynamicRoutes[i].AuthID);
			ValueArrayOwn(arrRoutes, tblRoute);
		}
		ValueSetOwn(tblRet, "data", arrRoutes);
	}
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, tblRet);
}
