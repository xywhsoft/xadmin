/* 插件管理路由（v1 契约照搬；import/export 为 P3 批次占位）。 */
static void PluginRoute_Reply(XS_ResponseObject resp, xvalue* result, bool ok)
{
	if (!ok) { xrtValueRelease(result); result = NULL; }
	Http_ReplyJsonOwn(resp, HTTP_CT_JSON, result);
}

static void PluginRoute_SendResult(XS_ResponseObject resp, bool success, const char* message)
{
	xvalue* result = ValueObject();
	PluginRoute_Reply(resp, result, result && ValueSetBool(result, "result", success) && ValueSetText(result, "message", message));
}

static xvalue* PluginRoute_Manifest(PluginInstance* inst)
{
	/* 清单在请求锁内只读。直接引用字符串，缺失或非文本字段沿用空串。 */
	static const char* const fields[][2] = {
		{"title", "title"}, {"description", "desc"}, {"author", "author"}, {"version", "version"}, {"kind", "kind"}
	};
	xvalue* row = ValueObject();
	bool ok = row && ValueSetText(row, "name", inst->xid);
	for (size_t i = 0; ok && i < sizeof(fields) / sizeof(*fields); ++i) {
		const char* key = fields[i][1];
		xvalue* value = ValueGet(inst->manifest, fields[i][0]);
		ok = xrtValueType(value) == XVALUE_STRING ? ValueSetRef(row, key, value) : ValueSetText(row, key, "");
	}
	if (ok) return row;
	xrtValueRelease(row);
	return NULL;
}

static xvalue* PluginRoute_ListRow(PluginInstance* inst, sqlite3_stmt* stmt, size_t* remaining)
{
	xvalue* row = PluginRoute_Manifest(inst);
	bool hasStatus = stmt && sqlite3_column_type(stmt, 3) != SQLITE_NULL;
	if (row && (hasStatus ? Table_SetText(row, "status", stmt, 3, remaining) : ValueSetText(row, "status", "discovered")) &&
		ValueSetBool(row, "enabled", stmt && sqlite3_column_int(stmt, 1)) &&
		ValueSetBool(row, "loaded", inst->started) && ValueSetBool(row, "installed", stmt && sqlite3_column_int(stmt, 2)) &&
		ValueSetInt(row, "generation", stmt ? sqlite3_column_int64(stmt, 4) : 0) &&
		ValueSetText(row, "dataPath", inst->dataPath) && ValueSetText(row, "path", inst->rootPath)) return row;
	xrtValueRelease(row);
	return NULL;
}

void Request_Plugin_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* rows[PLUGIN_MAX] = {0};
	size_t remaining = Http_JsonConfig(objResp).MaxOutputBytes;
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;

	/* 一次读取同一快照，保留宿主扫描顺序；忽略未扫描的旧记录。 */
	sqlite3_stmt* stmt = XA_SQL("SELECT xid, enabled, installed, status, active_generation FROM plugin_runtime");
	int rc = SQLITE_ERROR;
	size_t found = 0;
	bool ok = true;
	while (stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		char xid[PLUGIN_NAME_MAX];
		if (!XA_CopyColumn(stmt, 0, xid, sizeof(xid))) continue;
		PluginInstance* inst = Plugin_Find(xid);
		if (!inst) continue;
		size_t i = inst - G_Plugins;
		if (rows[i]) continue;
		rows[i] = PluginRoute_ListRow(inst, stmt, &remaining);
		if (!rows[i]) { ok = false; break; }
		if (++found == G_PluginCount) { rc = SQLITE_DONE; break; }
	}
	sqlite3_finalize(stmt);
	xvalue* list = ValueArray();
	ok = ok && list;
	for (size_t i = 0; i < G_PluginCount; ++i) {
		if (ok && rc == SQLITE_DONE) {
			xvalue* row = rows[i] ? rows[i] : PluginRoute_ListRow(&G_Plugins[i], NULL, &remaining);
			ok = row && ValueArrayOwn(list, row);
		} else xrtValueRelease(rows[i]);
	}
	xvalue* result = ValueObject();
	ok = ok && result && ValueSetInt(result, "code", rc == SQLITE_DONE ? 0 : 1) &&
		ValueSetText(result, "msg", rc == SQLITE_DONE ? "" : "读取插件状态失败") &&
		ValueSetInt(result, "count", ValueCount(list)) && ValueSetRef(result, "data", list);
	xrtValueRelease(list);
	PluginRoute_Reply(objResp, result, ok);
}

static PluginInstance* PluginRoute_Query(XS_RequestObject req)
{
	char name[PLUGIN_NAME_MAX + 1]; /* 多读一个字节，避免把长名称截成有效 xid。 */
	int size = xsReqQueryValue(req, "name", name, sizeof(name));
	return size > 0 && size < PLUGIN_NAME_MAX ? Plugin_Find(name) : NULL;
}

void Request_Plugin_Get(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	PluginInstance* inst = PluginRoute_Query(objReq);
	(void)objServer; (void)objHost; (void)objSession;

	if (!inst) {
		xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, "{\"result\":false,\"message\":\"Plugin not found\"}", 0);
		return;
	}
	xvalue* data = PluginRoute_Manifest(inst);
	xvalue* result = ValueObject();
	bool ok = data && result && ValueSetText(data, "rootPath", inst->rootPath) &&
		ValueSetText(data, "dataPath", inst->dataPath) && ValueSetText(data, "dbPath", inst->dbPath) &&
		(!inst->config || ValueSetRef(data, "config", inst->config)) &&
		ValueSetBool(result, "result", true) && ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	PluginRoute_Reply(objResp, result, ok);
}

static PluginInstance* PluginRoute_Target(XS_RequestObject req, XS_ResponseObject resp)
{
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) {
		PluginRoute_SendResult(resp, false, "请求方法不允许");
		return NULL;
	}
	/* 只有省略或留空的查询参数才允许回退到正文。 */
	char local[PLUGIN_NAME_MAX], *query = Table_Filter(req, "name", local, sizeof(local));
	xvalue* body = query && !*query ? JsonParseN((str)xsReqBody(req), xsReqBodyLen(req)) : NULL;
	const char* name = body ? XA_Text(body, "name", PLUGIN_NAME_MAX - 1) : query;
	bool valid = Plugin_XidValid(name);
	PluginInstance* inst = valid ? Plugin_Find(name) : NULL;
	if (query != local) xrtFree(query);
	xrtValueRelease(body);
	if (inst && !inst->compiling) return inst;
	PluginRoute_SendResult(resp, false, !valid ? "缺少插件 xid" :
		inst ? "插件正在编译，请稍后重试" : "插件不存在");
	return NULL;
}

static void PluginRoute_Enable(PluginInstance* inst, XS_ResponseObject objResp)
{
	bool ok = PluginHost_SetEnabled(inst, true, true);
	PluginRoute_SendResult(objResp, ok, ok ? "插件已启用" : "插件启用失败（详见服务端日志）");
}

static void PluginRoute_Reload(PluginInstance* inst, XS_ResponseObject objResp)
{
	bool ok = Plugin_WaitPeriodicForReload(inst) && PluginHost_Reload(inst, true);
	PluginRoute_SendResult(objResp, ok, ok ? "插件已重载" :
		inst->activeIo ? "插件仍有请求执行中，请稍后重试" : "插件重载失败（详见服务端日志）");
}

/* XS 的网络线程也负责接收连接。只把需要编译的内容操作交给有界工作线程。 */
static void PluginRoute_Compile(XS_RequestObject req, XS_ResponseObject resp, PluginCompileProc run)
{
	PluginInstance* inst = PluginRoute_Target(req, resp);
	if (!inst) return;
	if (!PluginContent_IsManaged(inst->manifest) || (run == PluginRoute_Enable && inst->started)) {
		run(inst, resp);
		return;
	}
	int slot = PluginAsync_Slot();
	PluginAsyncJob* job = slot < 0 ? NULL : xrtCalloc(1, sizeof(*job));
	if (job) {
		job->plugin = inst;
		job->compile = run;
		if (!PluginAsync_Start(job, req, slot)) return;
	}
	PluginRoute_SendResult(resp, false, "暂时无法编译插件，请稍后重试");
}

void Request_Plugin_Enable(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	PluginRoute_Compile(objReq, objResp, PluginRoute_Enable);
}

void Request_Plugin_Disable(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	PluginInstance* inst = PluginRoute_Target(objReq, objResp);
	if (!inst) return;
	bool ok = PluginHost_SetEnabled(inst, false, true);
	PluginRoute_SendResult(objResp, ok, ok ? "插件已禁用" :
		inst->activeIo ? "插件仍有请求执行中，请稍后重试" : "插件禁用失败");
}

void Request_Plugin_Reload(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	PluginRoute_Compile(objReq, objResp, PluginRoute_Reload);
}

void Request_Plugin_Settings(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* tblBody;
	PluginInstance* inst;
	(void)objServer; (void)objHost; (void)objSession;

	if (xsReqMethodID(objReq) == XHTTP_METHOD_GET) {
		/* v1 契约补齐：返回当前生效配置 */
		inst = PluginRoute_Query(objReq);
		if (!inst) { PluginRoute_SendResult(objResp, false, "插件不存在"); return; }
		xvalue* result = ValueObject();
		bool ok = result && ValueSetBool(result, "result", true) &&
			(inst->config ? ValueSetRef(result, "config", inst->config) : ValueSetOwn(result, "config", Plugin_LoadConfig(inst)));
		PluginRoute_Reply(objResp, result, ok);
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
	inst = Plugin_Find(XA_Text(tblBody, "name", PLUGIN_NAME_MAX - 1));
	if (!inst) {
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
		if (inst->stopping || inst->compiling || inst->activeIo || inst->periodicPaused) {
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
