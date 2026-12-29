#include "../modules/content_history.h"
static void Content_SendData(XS_ResponseObject objResp, bool result, const char* message, xvalue* data)
{
	xvalue* ret = ValueObject();
	bool ok = ret && ValueSetBool(ret, "result", result) && (!message || ValueSetText(ret, "message", message));
	if (data) ok = ValueSetOwn(ret, "data", data) && ok;
	else if (result) ok = false;
	if (!ok) { xrtValueRelease(ret); ret = NULL; }
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, ret);
}

/* An exhausted output budget is an encoding failure, separate from a failed query. */
static void Content_SendList(XS_ResponseObject resp, xvalue* data, size_t remaining, const char* error)
{
	if (!data && !remaining) Http_ReplyJsonOwn(resp, HTTP_CT_JSON, NULL);
	else Content_SendData(resp, data != NULL, data ? NULL : error, data);
}

static xvalue* Content_ReadBodyJson(XS_RequestObject objReq)
{
	return JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
}

void Request_View_Content_Index(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) LoadPage(objResp, 200, HTTP_CT_HTML, "content/index.html");
	else LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

void Request_View_Content_Editor(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) LoadPage(objResp, 200, HTTP_CT_HTML, "content/editor.html");
	else LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

void Request_View_Content_Packs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) LoadPage(objResp, 200, HTTP_CT_HTML, "content/packs.html");
	else LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

void Request_View_Content_PackStore(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) LoadPage(objResp, 200, HTTP_CT_HTML, "content/pack_store.html");
	else LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

void Request_Content_Types(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	xvalue* data = Content_ListModels(XA_QueryInteger(objReq, "page"), XA_QueryInteger(objReq, "limit"),
		XA_QueryInteger(objReq, "overview") == 1, &remaining);
	Content_SendList(objResp, data, remaining, "读取模型列表失败");
}

void Request_Content_Type(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char xid[128] = {0};
	xvalue* model;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	xsReqQueryValue(objReq, "xid", xid, sizeof(xid));
	bool ok = Content_ReadModel(xid, &model);
	Content_SendData(objResp, model != NULL, model ? NULL : ok ? "模型不存在" : "读取模型失败", model);
}

void Request_Content_Save(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* spec; xvalue* data; str error = NULL;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	spec = Content_ReadBodyJson(objReq);
	if (!spec || xrtValueType(spec) != XVALUE_OBJECT) {
		xrtValueRelease(spec);
		PluginRoute_SendResult(objResp, false, "请求体不是有效的 JSON 对象");
		return;
	}
	if (ValueHas(spec, "undeleteRevision")) {
		data = Content_Undelete(ValueText(spec, "xid"), ValueInt(spec, "undeleteRevision"), &error);
		xrtValueRelease(spec);
		Content_SendData(objResp, data != NULL, data ? "模型已恢复" : error ? error : "修订无效或目标插件已占用", data);
		xrtFree(error);
		return;
	}
	xvalue* input = ValueHas(spec, "expectedRevision") ? ValueGet(spec, "spec") : spec;
	const char* xid = ValueText(input, "xid");
	if (!Content_RevisionMatches(xid, spec)) {
		xrtValueRelease(spec);
		PluginRoute_SendResult(objResp, false, "模型修订已变化，请重新加载后再保存");
		return;
	}
	xvalue* prior = NULL;
	if (ValueHas(spec, "restoreRevision")) {
		if (ValueHas(spec, "expectedRevision")) prior = Content_RevisionSpec(xid, ValueInt(spec, "restoreRevision"), false);
		if (!prior) {
			xrtValueRelease(spec);
			PluginRoute_SendResult(objResp, false, "找不到指定修订");
			return;
		}
		char* note = xrtFormat("恢复修订 %lld", (long long)ValueInt(spec, "restoreRevision"));
		ValueSetText(prior, "note", note ? note : "恢复历史修订");
		xrtFree(note);
		input = prior;
	}
	data = Content_SaveModelSpec(input, ValueHas(spec, "expectedRevision") ? ValueInt(spec, "expectedRevision") : -1, &error);
	xrtValueRelease(prior);
	xrtValueRelease(spec);
	if (!data) { PluginRoute_SendResult(objResp, false, error ? error : "保存失败"); xrtFree(error); return; }
	xrtFree(error);
	Content_SendData(objResp, true, "模型已保存", data);
}

void Request_Content_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* body; str xid; str error = NULL; bool ok;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	body = Content_ReadBodyJson(objReq);
	xid = ValueText(body, "xid");
	ok = Content_DeleteModelByXid(xid, ValueInt(body, "expectedRevision"), &error);
	xrtValueRelease(body);
	if (!ok) { PluginRoute_SendResult(objResp, false, error ? error : "删除失败"); xrtFree(error); return; }
	xrtFree(error);
	PluginRoute_SendResult(objResp, true, "模型已删除");
}

static void Content_SendHistory(XS_ResponseObject resp, const char* sql, const int64* modelId,
	const TableColumn* columns, int count, const char* error)
{
	sqlite3_stmt* stmt = XA_SQL(sql);
	if (stmt && modelId && sqlite3_bind_int64(stmt, 1, *modelId) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		stmt = NULL;
	}
	size_t size = 0;
	bool queryError;
	const TableFormat format = {columns, count, .dataOnly = true};
	char* json = Table_JsonRows(resp, stmt, &format, false, &size, &queryError);
	if (json) xsHttpReplyAuto(resp, 200, HTTP_CT_JSON, json, size);
	else if (queryError) Content_SendData(resp, false, error, NULL);
	else Http_ReplyJsonOwn(resp, HTTP_CT_JSON, NULL);
	xrtFree(json);
}

void Request_Content_Revisions(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char xid[128] = {0};
	int64 modelId = 0;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	char deleted[8] = {0};
	xsReqQueryValue(objReq, "deleted", deleted, sizeof(deleted));
	if (!strcmp(deleted, "1")) {
		static const TableColumn fields[] = {{"xid", TABLE_TEXT}, {"revision", TABLE_INT32}};
		Content_SendHistory(objResp, "SELECT xid,current_revision FROM content_model WHERE status='deleted' ORDER BY update_time DESC",
			NULL, TABLE_FIELDS(fields), "读取已删除模型失败");
		return;
	}
	xsReqQueryValue(objReq, "xid", xid, sizeof(xid));
	if (!Content_FindModelIdAndRevision(xid, &modelId, NULL)) {
		PluginRoute_SendResult(objResp, false, "模型不存在");
		return;
	}
	int64 requested;
	if (XA_ReadQueryInteger(objReq, "revision", &requested)) {
		xvalue* spec = Content_RevisionSpec(xid, requested, false);
		Content_SendList(objResp, spec, Http_JsonConfig(objResp).MaxOutputBytes, "找不到指定修订");
		return;
	}
	static const TableColumn fields[] = {
		{"revision", TABLE_INT32}, {"note", TABLE_REQUIRED_TEXT}, {"generatorVersion", TABLE_REQUIRED_TEXT}, {"createTime", TABLE_TIME}
	};
	Content_SendHistory(objResp, "SELECT revision,note,generator_version,create_time FROM content_model_revision "
		"WHERE model_id=? ORDER BY revision DESC", &modelId, TABLE_FIELDS(fields), "读取修订历史失败");
}

void Request_Content_Generations(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char xid[128] = {0};
	int64 modelId = 0;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	xsReqQueryValue(objReq, "xid", xid, sizeof(xid));
	if (!Content_FindModelIdAndRevision(xid, &modelId, NULL)) {
		PluginRoute_SendResult(objResp, false, "模型不存在");
		return;
	}
	static const TableColumn fields[] = {
		{"targetRevision", TABLE_INT32}, {"pluginXid", TABLE_REQUIRED_TEXT}, {"status", TABLE_REQUIRED_TEXT},
		{"outputJson", TABLE_REQUIRED_TEXT}, {"errorMessage", TABLE_REQUIRED_TEXT}, {"createTime", TABLE_TIME}, {"finishTime", TABLE_TIME}
	};
	Content_SendHistory(objResp, "SELECT target_revision,plugin_xid,status,output_json,error_message,create_time,finish_time "
		"FROM content_generation WHERE model_id=? ORDER BY create_time DESC,id DESC LIMIT 20",
		&modelId, TABLE_FIELDS(fields), "读取生成记录失败");
}

void Request_Content_Advisor(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* spec; xvalue* advisor;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	spec = Content_ReadBodyJson(objReq);
	advisor = Content_BuildAdvisor(spec);
	Content_PreviewModel(spec, advisor);
	xrtValueRelease(spec);
	Content_SendData(objResp, true, NULL, advisor);
}

void Request_Content_Generate(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST && xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	{
		char xid[128] = {0};
		xvalue* body = NULL;
		str sXid = NULL;
		xvalue* data; str error = NULL;
		if (xsReqMethodID(objReq) == XHTTP_METHOD_POST) {
			body = Content_ReadBodyJson(objReq);
			sXid = ValueText(body, "xid");
		}
		if (!sXid) xsReqQueryValue(objReq, "xid", xid, sizeof(xid));
		if (body && !Content_RevisionMatches(sXid ? sXid : xid, body)) {
			xrtValueRelease(body);
			PluginRoute_SendResult(objResp, false, "模型修订已变化，请重新预检");
			return;
		}
		data = Content_GeneratePluginForModel(sXid ? sXid : xid, &error);
		xrtValueRelease(body);
		if (!data) {
			char msg[256];
			snprintf(msg, sizeof(msg), "%s", error ? error : "生成失败");
			xrtFree(error);
			PluginRoute_SendResult(objResp, false, msg);
			return;
		}
		xrtFree(error);
		Content_SendData(objResp, true, "插件已生成，请在插件管理中启用", data);
	}
}

void Request_Content_Catalog(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	xvalue* catalog = ContentCatalog_Read();
	Content_SendData(objResp, catalog != NULL, catalog ? NULL : "无法读取已核验目录", catalog);
}

void Request_Content_CatalogInstall(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	xvalue* body = Content_ReadBodyJson(objReq);
	bool ok = body && ContentCatalog_Register(body);
	xrtValueRelease(body);
	PluginRoute_SendResult(objResp, ok, ok ? "能力包已登记" : "目录已变化、依赖缺失或与本机包冲突，请重新同步并检查依赖");
}

void Request_Content_Packs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	xvalue* rows = ContentPack_ListAll(&remaining);
	Content_SendList(objResp, rows, remaining, "读取能力包列表失败");
}

void Request_Content_Pack(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char local[128];
	xvalue* detail;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	char* packId = Table_Filter(objReq, "packId", local, sizeof(local));
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	bool ok = ContentPack_ReadDetail(packId, &remaining, &detail);
	if (packId != local) xrtFree(packId);
	Content_SendList(objResp, detail, remaining, ok ? "能力包不存在" : "读取能力包失败");
}

/* 能力包属性面板：服务端把 instanceForm 渲染为自包含 HTML（标准属性接口，
 * 内联样式无外部依赖）；附字段默认值，客户端叠加当前配置并负责收集。 */
void Request_Content_Pack_Form(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char local[128];
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	char* packId = Table_Filter(objReq, "packId", local, sizeof(local));
	sqlite3_stmt* stmt = XA_SQL("SELECT pack_id,title,instance_form_json FROM content_pack WHERE pack_id=? LIMIT 1");
	int rc = !packId || !*packId ? SQLITE_DONE :
		stmt && sqlite3_bind_text(stmt, 1, packId, -1, SQLITE_STATIC) == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	static const TableColumn fields[] = {{"packId", TABLE_REQUIRED_TEXT}, {"title", TABLE_REQUIRED_TEXT}};
	xvalue* data = rc == SQLITE_ROW ? Table_ReadColumns(stmt, TABLE_FIELDS(fields), &remaining) : NULL;
	const char* text = data ? (const char*)sqlite3_column_text(stmt, 2) : NULL;
	xvalue* schema = text && *text ? JsonParseN(text, sqlite3_column_bytes(stmt, 2)) : NULL;
	bool ok = text && (!*text || schema || xrtErrorKind(xrtGetError()) != XERR_MEMORY);
	sqlite3_finalize(stmt);
	if (packId != local) xrtFree(packId);
	if (ok) {
		str error = NULL;
		char* html = NULL;
		xvalue* defaults = ContentPack_FormDefaults(schema);
		if (schema && xrtValueType(schema) == XVALUE_OBJECT) {
			ok = defaults && ValueSetRef(schema, "values", defaults);
			if (ok) html = Form_RenderTemplateBlockHTML(schema, &error);
		}
		ok = ok && ValueSetText(data, "html", html ? html : "") && ValueSetRef(data, "defaults", defaults);
		xrtValueRelease(defaults);
		xrtFree(html);
		xrtFree(error);
	}
	xrtValueRelease(schema);
	if (!ok) { xrtValueRelease(data); data = NULL; }
	Content_SendList(objResp, data, remaining, rc == SQLITE_DONE ? "能力包不存在" : "读取能力包失败");
}

void Request_Content_Pack_Options(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	xvalue* body = Content_ReadBodyJson(objReq);
	const char* packId = XA_Text(body, "packId", INT_MAX);
	xvalue* options = ValueGet(body, "options");
	bool valid = packId && *packId && options;
	bool ok = valid && ContentPack_SaveOptions(packId, options);
	xrtValueRelease(body);
	PluginRoute_SendResult(objResp, ok, ok ? "能力包选项已保存" : valid ? "保存能力包选项失败" : "缺少 packId 或 options");
}

static void Request_Content_Presets(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)req; (void)session;
	char* source = Content_LoadGeneratorTemplate("../presets/catalog.json");
	xvalue* presets = source ? xrtJsonParse(xrtStrView(source)) : NULL;
	xrtFree(source);
	bool ok = xrtValueType(presets) == XVALUE_ARRAY;
	Content_SendData(resp, ok, ok ? NULL : "站点方案目录不可用", presets);
}

void Request_Content_Templates(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	static const char* names[] = {"plugin.admin.html.tpl", "plugin.contracts.json.tpl", "plugin.main.c.tpl", "plugin.managed.json.tpl", "plugin.public.html.tpl"};
	xvalue* arr = ValueArray();
	int i;
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) { LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html"); return; }
	/* v1 装饰性接口：返回固定模板名清单，保持编辑器页兼容 */
	for (i = 0; i < 5; i++) {
		xvalue* item = ValueObject();
		ValueSetText(item, "name", names[i]);
		ValueSetBool(item, "builtin", true);
		ValueArrayOwn(arr, item);
	}
	Content_SendData(objResp, true, NULL, arr);
}
