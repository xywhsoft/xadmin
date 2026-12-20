/* 插件管理路由（v1 契约照搬；import/export 为 P3 批次占位）。 */
static void PluginRoute_SendJson(XS_ResponseObject objResp, xvalue* tblRet)
{
	size_t iSize = 0;
	char* sJson = xrtJsonStringify(tblRet, false, &iSize);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, sJson, iSize);
	xrtFree(sJson);
}

static void PluginRoute_SendResult(XS_ResponseObject objResp, bool bResult, const char* sMessage)
{
	xvalue* tblRet = ValueObject();
	ValueSetBool(tblRet, "result", bResult);
	ValueSetText(tblRet, "message", (str)(sMessage ? sMessage : ""));
	PluginRoute_SendJson(objResp, tblRet);
	xrtValueRelease(tblRet);
}

static xvalue* PluginRoute_Manifest(PluginInstance* inst)
{
	xvalue* row = ValueObject();
	ValueSetText(row, "name", inst->xid);
	ValueSetText(row, "title", ValueText(inst->manifest, "title"));
	ValueSetText(row, "desc", ValueText(inst->manifest, "description"));
	ValueSetText(row, "author", ValueText(inst->manifest, "author"));
	ValueSetText(row, "version", ValueText(inst->manifest, "version"));
	ValueSetText(row, "kind", ValueText(inst->manifest, "kind"));
	return row;
}

static xvalue* PluginRoute_ListRow(PluginInstance* inst, sqlite3_stmt* stmt)
{
	xvalue* row = PluginRoute_Manifest(inst);
	const char* status = stmt ? (const char*)sqlite3_column_text(stmt, 3) : NULL;
	ValueSetText(row, "status", status ? status : "discovered");
	ValueSetBool(row, "enabled", stmt && sqlite3_column_int(stmt, 1));
	ValueSetBool(row, "loaded", inst->started); /* 运行态以本进程为准。 */
	ValueSetBool(row, "installed", stmt && sqlite3_column_int(stmt, 2));
	ValueSetInt(row, "generation", stmt ? sqlite3_column_int64(stmt, 4) : 0);
	ValueSetText(row, "dataPath", inst->dataPath);
	ValueSetText(row, "path", inst->rootPath);
	return row;
}

void Request_Plugin_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* rows[PLUGIN_MAX] = {0};
	xvalue* arrList = ValueArray();
	xvalue* tblRet;
	sqlite3_stmt* stmt = NULL;
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;

	/* 一次读取同一快照，保留宿主扫描顺序；忽略未扫描的旧记录。 */
	int rc = sqlite3_prepare_v2(G_DB, "SELECT xid, enabled, installed, status, active_generation FROM plugin_runtime", -1, &stmt, NULL);
	if (rc == SQLITE_OK) {
		size_t found = 0;
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			PluginInstance* inst = Plugin_Find((const char*)sqlite3_column_text(stmt, 0));
			if (!inst) continue;
			size_t i = inst - G_Plugins;
			if (rows[i]) continue;
			rows[i] = PluginRoute_ListRow(inst, stmt);
			if (++found == G_PluginCount) { rc = SQLITE_DONE; break; }
		}
	}
	sqlite3_finalize(stmt);
	for (size_t i = 0; i < G_PluginCount; ++i) {
		if (rc == SQLITE_DONE) ValueArrayOwn(arrList, rows[i] ? rows[i] : PluginRoute_ListRow(&G_Plugins[i], NULL));
		else xrtValueRelease(rows[i]);
	}

	tblRet = ValueObject();
	ValueSetInt(tblRet, "code", rc == SQLITE_DONE ? 0 : 1);
	ValueSetText(tblRet, "msg", rc == SQLITE_DONE ? "" : "读取插件状态失败");
	ValueSetInt(tblRet, "count", ValueCount(arrList));
	ValueSetOwn(tblRet, "data", arrList);
	PluginRoute_SendJson(objResp, tblRet);
	xrtValueRelease(tblRet);
}

void Request_Plugin_Get(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char sName[PLUGIN_NAME_MAX] = {0};
	PluginInstance* inst;
	xvalue* tblData;
	xvalue* tblRet;
	(void)objServer; (void)objHost; (void)objSession;

	xsReqQueryValue(objReq, "name", sName, sizeof(sName));
	inst = Plugin_Find(sName);
	if (!inst) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Plugin not found\"}", 0);
		return;
	}
	tblData = PluginRoute_Manifest(inst);
	ValueSetText(tblData, "rootPath", inst->rootPath);
	ValueSetText(tblData, "dataPath", inst->dataPath);
	ValueSetText(tblData, "dbPath", inst->dbPath);
	if (inst->config) {
		xrtValueRetain(inst->config);
		ValueSetOwn(tblData, "config", inst->config);
	}
	tblRet = ValueObject();
	ValueSetBool(tblRet, "result", true);
	ValueSetOwn(tblRet, "data", tblData);
	PluginRoute_SendJson(objResp, tblRet);
	xrtValueRelease(tblRet);
}

void Request_Plugin_Enable(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char sName[PLUGIN_NAME_MAX] = {0};
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		PluginRoute_SendResult(objResp, false, "请求方法不允许");
		return;
	}
	xsReqQueryValue(objReq, "name", sName, sizeof(sName));
	if (sName[0] == '\0') {
		xvalue* tblBody = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
		str s = ValueText(tblBody, "name");
		if (s) snprintf(sName, sizeof(sName), "%s", s);
		xrtValueRelease(tblBody);
	}
	if (!Plugin_XidValid(sName)) {
		PluginRoute_SendResult(objResp, false, "缺少插件 xid");
		return;
	}
	{ /* 启用含编译+启动，失败原因已打到服务端日志；消息须与结果一致 */
		bool bOk = PluginHost_SetEnabled(sName, true);
		PluginRoute_SendResult(objResp, bOk, bOk ? "插件已启用" : "插件启用失败（详见服务端日志）");
	}
}

void Request_Plugin_Disable(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char sName[PLUGIN_NAME_MAX] = {0};
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		PluginRoute_SendResult(objResp, false, "请求方法不允许");
		return;
	}
	xsReqQueryValue(objReq, "name", sName, sizeof(sName));
	if (sName[0] == '\0') {
		xvalue* tblBody = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
		str s = ValueText(tblBody, "name");
		if (s) snprintf(sName, sizeof(sName), "%s", s);
		xrtValueRelease(tblBody);
	}
	if (!Plugin_XidValid(sName)) {
		PluginRoute_SendResult(objResp, false, "缺少插件 xid");
		return;
	}
	{ /* 禁用失败（插件不存在/启动窗口）时消息须与结果一致 */
		bool bOk = PluginHost_SetEnabled(sName, false);
		PluginInstance* inst = Plugin_Find(sName);
		PluginRoute_SendResult(objResp, bOk, bOk ? "插件已禁用" :
			inst && inst->activeIo ? "插件仍有请求执行中，请稍后重试" : "插件禁用失败");
	}
}

void Request_Plugin_Reload(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char sName[PLUGIN_NAME_MAX] = {0};
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		PluginRoute_SendResult(objResp, false, "请求方法不允许");
		return;
	}
	xsReqQueryValue(objReq, "name", sName, sizeof(sName));
	if (sName[0] == '\0') {
		xvalue* tblBody = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
		str s = ValueText(tblBody, "name");
		if (s) snprintf(sName, sizeof(sName), "%s", s);
		xrtValueRelease(tblBody);
	}
	if (!Plugin_XidValid(sName)) {
		PluginRoute_SendResult(objResp, false, "缺少插件 xid");
		return;
	}
	{
		PluginInstance* inst = Plugin_Find(sName);
		bool ok = Plugin_WaitPeriodicForReload(inst) && PluginHost_Reload(sName);
		PluginRoute_SendResult(objResp, ok, ok ? "插件已重载" :
			inst && inst->activeIo ? "插件仍有请求执行中，请稍后重试" : "插件重载失败（详见服务端日志）");
	}
}

void Request_Plugin_Settings(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char sName[PLUGIN_NAME_MAX] = {0};
	xvalue* tblBody;
	str sNameValue;
	PluginInstance* inst;
	(void)objServer; (void)objHost; (void)objSession;

	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) {
		/* v1 契约补齐：返回当前生效配置 */
		xsReqQueryValue(objReq, "name", sName, sizeof(sName));
		inst = sName[0] ? Plugin_Find(sName) : NULL;
		if (!inst) { PluginRoute_SendResult(objResp, false, "插件不存在"); return; }
		{
			xvalue* tblRet = ValueObject();
			xvalue* tblData = inst->config ? xrtValueClone(inst->config) : Plugin_LoadConfig(inst);
			ValueSetBool(tblRet, "result", true);
			ValueSetOwn(tblRet, "config", tblData);
			PluginRoute_SendJson(objResp, tblRet);
			xrtValueRelease(tblRet);
		}
		return;
	}
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		PluginRoute_SendResult(objResp, false, "请求方法不允许");
		return;
	}
	tblBody = JsonParseN((str)xsReqBody(objReq), xsReqBodyLen(objReq));
	if (xrtValueType(tblBody) != XVALUE_OBJECT) {
		PluginRoute_SendResult(objResp, false, "请求数据格式错误");
		xrtValueRelease(tblBody);
		return;
	}
	sNameValue = ValueText(tblBody, "name");
	inst = Plugin_Find(sNameValue);
	if (!inst || !sNameValue || !Plugin_XidValid(sNameValue)) {
		PluginRoute_SendResult(objResp, false, "插件不存在");
		xrtValueRelease(tblBody);
		return;
	}
	{
		xvalue* tblConfig = ValueGet(tblBody, "config");
		if (!tblConfig || xrtValueType(tblConfig) != XVALUE_OBJECT) {
			PluginRoute_SendResult(objResp, false, "缺少 config 参数");
			xrtValueRelease(tblBody);
			return;
		}
		/* configSchema 校验（v1 SaveSettings 入口闸） */
		{
			xvalue* schema = Plugin_LoadConfigSchema(inst);
			if (schema) {
				char sErr[192] = {0};
				bool valid = Plugin_ValidateConfigSchemaValue(schema, tblConfig, "config", sErr, sizeof(sErr));
				xrtValueRelease(schema);
				if (!valid) {
					PluginRoute_SendResult(objResp, false, sErr[0] ? sErr : "配置校验失败");
					xrtValueRelease(tblBody);
					return;
				}
			}
		}
		if (inst->stopping || inst->activeIo || inst->periodicPaused) {
			PluginRoute_SendResult(objResp, false, "插件正在处理请求或换代，请稍后重试");
			xrtValueRelease(tblBody);
			return;
		}
		char* path = Plugin_ConfigPath(inst, true);
		xvalue* previous = inst->config;
		xvalue* next = inst->started ? Plugin_MergeConfig(inst, tblConfig) : NULL;
		const char* error = "配置写入失败";
		bool live = inst->started && next;
		bool accepted = false, saved = false;
		if (path && (!inst->started || live)) {
			/* Validate live configuration before replacing the persisted override. */
			if (live) Plugin_SetLiveConfig(inst, next);
			accepted = !live || !inst->desc->OnConfigChanged || inst->desc->OnConfigChanged(inst, next) == 0;
			if (accepted) saved = JsonWriteFile(path, tblConfig, true);
			else error = "插件拒绝新配置";
		}
		if (live && saved) CacheRetire(previous);
		else if (live && path) {
			Plugin_SetLiveConfig(inst, previous);
			/* Do not assume a callback left plugin state unchanged on failure. */
			if (inst->desc->OnConfigChanged && inst->desc->OnConfigChanged(inst, previous) != 0) {
				printf("[plugin][error] configuration rollback callback failed for %s\n", inst->xid);
				error = "插件未能恢复原配置，请重载插件";
			}
			CacheRetire(next);
		} else xrtValueRelease(next);
		xrtFree(path);
		xrtValueRelease(tblBody);
		PluginRoute_SendResult(objResp, saved, saved ? "配置已保存" : error);
	}
}

void Request_Plugin_Export(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	PluginRoute_SendResult(objResp, false, "导入导出于后续批次接入");
}

void Request_Plugin_Import(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	PluginRoute_SendResult(objResp, false, "导入导出于后续批次接入");
}

void Request_View_Plugin_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) LoadPage(objResp, 200, HTTP_CT_HTML, "plugin/list.html");
	else LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}

void Request_View_Plugin_Store(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) LoadPage(objResp, 200, HTTP_CT_HTML, "plugin/store.html");
	else LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
}


// 表单演示页
void Request_View_Template_FormDemo(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	size_t size = 0;
	char* html;
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	/* v1 语义恢复：真渲染 template/form/block_demo.html，{{#form}} 块产出表单 HTML */
	html = MakePageWithTemplate("form/block_demo.html", NULL, &size);
	if (html && size) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_HTML, html, size);
		xrtFree(html);
	} else {
		xrtFree(html);
		LoadPage(objResp, 200, HTTP_CT_HTML, "template/form_demo.html");
	}
}
