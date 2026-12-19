/* 计划任务管理路由：任务 CRUD/批量/启停/立即运行/复制/示例/预览、
 * 仪表盘、运行日志（查询/清空/导出）、任务导入导出 + 视图页。 */

/* 导出公共：selected 时按 ids 过滤 */
static void Sched_ExportCommon(XS_RequestObject objReq, XS_ResponseObject objResp, bool selected)
{
	sqlite3_stmt* stmt = NULL;
	xvalue* data = xrtValueArray();
	size_t size = 0;
	char* json;

#define SCHED_EXPORT_SQL \
	"SELECT name, scheduleType, execType, shellType, codeText, customText, cronExpr, onceAt, " \
	"intervalValue, intervalUnit, startAt, timeoutSec, overlapPolicy, misfirePolicy, workDir, " \
	"parallelLimit, retryCount, retryDelaySec FROM sched_task WHERE isDelete = 0 AND systemKey IS NULL "
	const char* sql = selected
		? SCHED_EXPORT_SQL "AND id IN (SELECT value FROM json_each(?1,'$.ids') "
			"WHERE type='integer' AND json_type(?1,'$.ids')='array') ORDER BY id"
		: SCHED_EXPORT_SQL "ORDER BY id";
#undef SCHED_EXPORT_SQL
	if (sqlite3_prepare_v3(G_DB, sql, -1, 0, &stmt, NULL) == SQLITE_OK) {
		if (selected) sqlite3_bind_text(stmt, 1, XAdmin_ReqBody(objReq), (int)XAdmin_ReqBodyLen(objReq), SQLITE_STATIC);
		while (sqlite3_step(stmt) == SQLITE_ROW) {
			xvalue* row = xrtValueObject();
			ValueSetText(row, "name", Sched_SQLiteTextOrEmpty(stmt, 0));
			ValueSetText(row, "scheduleType", Sched_SQLiteTextOrEmpty(stmt, 1));
			ValueSetText(row, "execType", Sched_SQLiteTextOrEmpty(stmt, 2));
			ValueSetText(row, "shellType", Sched_SQLiteTextOrEmpty(stmt, 3));
			ValueSetText(row, "codeText", Sched_SQLiteTextOrEmpty(stmt, 4));
			ValueSetText(row, "customText", Sched_SQLiteTextOrEmpty(stmt, 5));
			ValueSetText(row, "cronExpr", Sched_SQLiteTextOrEmpty(stmt, 6));
			ValueSetInt(row, "onceAt", sqlite3_column_int64(stmt, 7));
			ValueSetInt(row, "intervalValue", sqlite3_column_int64(stmt, 8));
			ValueSetText(row, "intervalUnit", Sched_SQLiteTextOrEmpty(stmt, 9));
			ValueSetInt(row, "startAt", sqlite3_column_int64(stmt, 10));
			ValueSetInt(row, "timeoutSec", sqlite3_column_int(stmt, 11));
			ValueSetText(row, "overlapPolicy", Sched_SQLiteTextOrEmpty(stmt, 12));
			ValueSetText(row, "misfirePolicy", Sched_SQLiteTextOrEmpty(stmt, 13));
			ValueSetText(row, "workDir", Sched_SQLiteTextOrEmpty(stmt, 14));
			ValueSetInt(row, "parallelLimit", sqlite3_column_int(stmt, 15));
			ValueSetInt(row, "retryCount", sqlite3_column_int(stmt, 16));
			ValueSetInt(row, "retryDelaySec", sqlite3_column_int(stmt, 17));
			xrtValueArrayAppendNew(data, row);
		}
		sqlite3_finalize(stmt);
	}
	json = xrtJsonStringify(data, false, &size);
	xrtValueRelease(data);
	xsHttpReplyAuto(objResp, 200, "Content-Type: application/json; charset=utf-8\r\n"
		"Content-Disposition: attachment; filename=\"sched_tasks.json\"\r\n", json, size);
	xrtFree(json);
}

static void Sched_Reply(XS_ResponseObject objResp, xvalue* ret)
{
	size_t size = 0;
	char* json = xrtJsonStringify(ret, false, &size);
	xsHttpReplyAuto(objResp, 200, HTTP_CT_JSON, json, 0);
	xrtFree(json);
	xrtValueRelease(ret);
}

static void Sched_ReplyMessage(XS_ResponseObject objResp, bool ok, str message)
{
	xvalue* ret = xrtValueObject();
	ValueSetBool(ret, "result", ok);
	ValueSetText(ret, "message", message ? message : "");
	Sched_Reply(objResp, ret);
	xrtFree(message);
}

static void Sched_FillTaskRow(xvalue* row, sqlite3_stmt* stmt)
{
	ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0));
	ValueSetText(row, "name", Sched_SQLiteTextOrEmpty(stmt, 1));
	ValueSetBool(row, "enabled", sqlite3_column_int(stmt, 2) != 0);
	ValueSetText(row, "scheduleType", Sched_SQLiteTextOrEmpty(stmt, 3));
	ValueSetText(row, "execType", Sched_SQLiteTextOrEmpty(stmt, 4));
	ValueSetBool(row, "managed", sqlite3_column_type(stmt, 24) != SQLITE_NULL);
	ValueSetText(row, "shellType", Sched_SQLiteTextOrEmpty(stmt, 5));
	ValueSetText(row, "overlapPolicy", Sched_SQLiteTextOrEmpty(stmt, 6));
	ValueSetText(row, "misfirePolicy", Sched_SQLiteTextOrEmpty(stmt, 7));
	ValueSetInt(row, "timeoutSec", sqlite3_column_int(stmt, 8));
	ValueSetInt(row, "nextRunAt", sqlite3_column_int64(stmt, 9));
	ValueSetInt(row, "lastRunAt", sqlite3_column_int64(stmt, 10));
	ValueSetInt(row, "lastFinishAt", sqlite3_column_int64(stmt, 11));
	ValueSetInt(row, "runningCount", sqlite3_column_int(stmt, 12));
	ValueSetBool(row, "pendingRun", sqlite3_column_int(stmt, 13) != 0);
	ValueSetInt(row, "retryCount", sqlite3_column_int(stmt, 14));
	ValueSetInt(row, "retryState", sqlite3_column_int(stmt, 15));
	ValueSetText(row, "lastStatus", Sched_SQLiteTextOrEmpty(stmt, 16));
	ValueSetText(row, "lastMessage", Sched_SQLiteTextOrEmpty(stmt, 17));
	ValueSetInt(row, "lastExitCode", sqlite3_column_int(stmt, 18));
	ValueSetOwnedText(row, "nextRunText", TimeText(sqlite3_column_int64(stmt, 9), TIME_TEXT_DATETIME));
	ValueSetOwnedText(row, "lastRunText", TimeText(sqlite3_column_int64(stmt, 10), TIME_TEXT_DATETIME));
	int64 onceAt = sqlite3_column_int64(stmt, 19), startAt = sqlite3_column_int64(stmt, 20);
	if (onceAt > 0) ValueSetOwnedText(row, "onceAtText", TimeText(onceAt, TIME_TEXT_DATETIME));
	if (startAt > 0) ValueSetOwnedText(row, "startAtText", TimeText(startAt, TIME_TEXT_DATETIME));
	ValueSetInt(row, "intervalValue", sqlite3_column_int64(stmt, 21));
	ValueSetText(row, "intervalUnit", Sched_SQLiteTextOrEmpty(stmt, 22));
	ValueSetText(row, "cronExpr", Sched_SQLiteTextOrEmpty(stmt, 23));
}

/* 列和来源均为固定 SQL，前两个参数位留给可选筛选条件。 */
static sqlite3_stmt* Sched_PageQuery(const char* columns, const char* source, int64 taskId, const char* filter)
{
	char sql[512];
	sqlite3_stmt* stmt = NULL;
	int n = snprintf(sql, sizeof(sql), "SELECT %s FROM %s%s", columns ? columns : "COUNT(*)", source,
		columns ? " ORDER BY id DESC LIMIT ?3 OFFSET ?4" : "");
	if (n < 0 || n >= (int)sizeof(sql) || sqlite3_prepare_v3(G_DB, sql, -1, 0, &stmt, NULL) != SQLITE_OK) return NULL;
	if (taskId > 0) sqlite3_bind_int64(stmt, 1, taskId);
	if (*filter) sqlite3_bind_text(stmt, taskId > 0 ? 2 : 1, filter, -1, SQLITE_STATIC);
	return stmt;
}

static void Sched_Page(XS_RequestObject req, XS_ResponseObject resp, const char* columns, const char* source,
	int64 taskId, const char* filter, void (*fill)(xvalue*, sqlite3_stmt*))
{
	char pageText[24] = {0}, limitText[24] = {0};
	xsReqQueryValue(req, "page", pageText, sizeof(pageText));
	xsReqQueryValue(req, "limit", limitText, sizeof(limitText));
	int64 page = Util_ParseI64(pageText), limit = Util_ParseI64(limitText);
	if (page < 1) page = 1;
	if (limit < 1) limit = 20;
	if (limit > 100) limit = 100;

	/* 保留计数语句的读快照，先判断页码范围再乘，避免偏移溢出。 */
	xvalue* data = xrtValueArray();
	sqlite3_stmt* total = Sched_PageQuery(NULL, source, taskId, filter);
	sqlite3_stmt* stmt = NULL;
	if (!data || !total || sqlite3_step(total) != SQLITE_ROW) goto failed;
	int64 count = sqlite3_column_int64(total, 0);
	if (count && page - 1 <= (count - 1) / limit) {
		stmt = Sched_PageQuery(columns, source, taskId, filter);
		if (!stmt) goto failed;
		sqlite3_bind_int64(stmt, 3, limit);
		sqlite3_bind_int64(stmt, 4, (page - 1) * limit);
		int rc;
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			xvalue* row = xrtValueObject();
			if (!row) goto failed;
			fill(row, stmt);
			if (!ValueArrayOwn(data, row)) goto failed;
		}
		if (rc != SQLITE_DONE) goto failed;
		sqlite3_finalize(stmt);
	}
	sqlite3_finalize(total);
	NotifyReplyAdminTable(resp, data, count);
	return;
failed:
	sqlite3_finalize(stmt);
	sqlite3_finalize(total);
	xrtValueRelease(data);
	Sched_ReplyMessage(resp, false, xrtStrDup("计划任务分页查询失败"));
}

// 任务列表
void Request_Sched_Tasks(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char search[64] = {0};
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "search", search, sizeof(search));
	Sched_Page(objReq, objResp,
		"id, name, enabled, scheduleType, execType, shellType, overlapPolicy, misfirePolicy, timeoutSec, "
		"nextRunAt, lastRunAt, lastFinishAt, runningCount, pendingRun, retryCount, retryState, lastStatus, "
		"lastMessage, lastExitCode, onceAt, startAt, intervalValue, intervalUnit, cronExpr, systemKey",
		*search ? "sched_task WHERE isDelete = 0 AND name LIKE ?" : "sched_task WHERE isDelete = 0",
		0, search, Sched_FillTaskRow);
}

// 任务详情
void Request_Sched_Task(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char idText[24] = {0};
	int64 id;
	SchedTaskSnapshot task;
	sqlite3_stmt* stmt = NULL;
	xvalue* row;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "id", idText, sizeof(idText));
	id = Util_ParseI64(idText);
	memset(&task, 0, sizeof(task));
	if (id <= 0 || !Sched_LoadTaskSnapshotById(G_DB, id, &task)) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("任务不存在"));
		Sched_FreeTaskSnapshot(&task);
		return;
	}
	row = xrtValueObject();
	ValueSetInt(row, "id", task.id);
	ValueSetText(row, "name", task.sName);
	ValueSetBool(row, "enabled", task.enabled);
	ValueSetText(row, "scheduleType", task.sScheduleType);
	ValueSetText(row, "execType", task.sExecType);
	ValueSetText(row, "shellType", task.sShellType);
	ValueSetText(row, "codeText", task.sCodeText);
	ValueSetText(row, "customText", task.sCustomText);
	ValueSetText(row, "cronExpr", task.sCronExpr);
	ValueSetInt(row, "onceAt", task.onceAt);
	ValueSetInt(row, "intervalValue", task.intervalValue);
	ValueSetText(row, "intervalUnit", task.sIntervalUnit);
	ValueSetInt(row, "startAt", task.startAt);
	if (task.onceAt > 0) ValueSetOwnedText(row, "onceAtText", TimeText(task.onceAt, TIME_TEXT_DATETIME));
	if (task.startAt > 0) ValueSetOwnedText(row, "startAtText", TimeText(task.startAt, TIME_TEXT_DATETIME));
	ValueSetInt(row, "timeoutSec", task.timeoutSec);
	ValueSetText(row, "overlapPolicy", task.sOverlapPolicy);
	ValueSetText(row, "misfirePolicy", task.sMisfirePolicy);
	ValueSetText(row, "workDir", task.sWorkDir);
	ValueSetInt(row, "parallelLimit", task.parallelLimit);
	ValueSetInt(row, "retryCount", task.retryCount);
	ValueSetInt(row, "retryDelaySec", task.retryDelaySec);
	{
		xvalue* ret = xrtValueObject();
		ValueSetBool(ret, "result", true);
		ValueSetOwn(ret, "data", row);
		Sched_Reply(objResp, ret);
	}
	Sched_FreeTaskSnapshot(&task);
	(void)stmt;
}

// 任务保存（POST 新建 / PUT 更新）
void Request_Sched_Task_Save(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	bool update;
	str message = NULL;
	int64 taskId = 0;
	bool ok;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST && xsReqMethodID(objReq) != XHTTP_METHOD_PUT) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	update = xsReqMethodID(objReq) == XHTTP_METHOD_PUT;
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	ok = Sched_SaveTaskRequest(form, update, &message, &taskId);
	if (form) xrtValueRelease(form);
	if (ok) {
		xvalue* ret = xrtValueObject();
		ValueSetBool(ret, "result", true);
		ValueSetText(ret, "message", message ? message : "");
		ValueSetInt(ret, "id", taskId);
		Sched_Reply(objResp, ret);
		xrtFree(message);
		return;
	}
	Sched_ReplyMessage(objResp, false, message);
}

// 任务删除
void Request_Sched_Task_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char idText[24] = {0};
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_DELETE && xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "id", idText, sizeof(idText));
	if (Sched_DeleteTask(Util_ParseI64(idText), &message))
		Sched_ReplyMessage(objResp, true, message);
	else
		Sched_ReplyMessage(objResp, false, message);
}

// 任务启用/停用
void Request_Sched_Task_Enable(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char idText[24] = {0}, on[8] = {0};
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "id", idText, sizeof(idText));
	xsReqQueryValue(objReq, "enabled", on, sizeof(on));
	if (Sched_SetEnabled(Util_ParseI64(idText), on[0] == '1', &message))
		Sched_ReplyMessage(objResp, true, message);
	else
		Sched_ReplyMessage(objResp, false, message);
}

// 立即运行
void Request_Sched_Task_Run(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char idText[24] = {0};
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "id", idText, sizeof(idText));
	if (Sched_RunNow(Util_ParseI64(idText), &message))
		Sched_ReplyMessage(objResp, true, message);
	else
		Sched_ReplyMessage(objResp, false, message);
}

// 复制任务
void Request_Sched_Task_Copy(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char idText[24] = {0};
	str message = NULL;
	int64 taskId = 0;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "id", idText, sizeof(idText));
	if (Sched_CopyTask(Util_ParseI64(idText), &message, &taskId)) {
		xvalue* ret = xrtValueObject();
		ValueSetBool(ret, "result", true);
		ValueSetText(ret, "message", message ? message : "");
		ValueSetInt(ret, "id", taskId);
		Sched_Reply(objResp, ret);
		xrtFree(message);
		return;
	}
	Sched_ReplyMessage(objResp, false, message);
}

// 示例任务
void Request_Sched_Task_Example(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char kind[8] = {0};
	str message = NULL;
	int64 taskId = 0;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "kind", kind, sizeof(kind));
	if (Sched_CreateExampleTask(kind[0] == 'c' ? "c" : "shell", &message, &taskId)) {
		xvalue* ret = xrtValueObject();
		ValueSetBool(ret, "result", true);
		ValueSetText(ret, "message", message ? message : "");
		ValueSetInt(ret, "id", taskId);
		Sched_Reply(objResp, ret);
		xrtFree(message);
		return;
	}
	Sched_ReplyMessage(objResp, false, message);
}

// 批量：启用/停用/删除/运行
void Request_Sched_Task_Batch(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	str op, message = NULL;
	bool ok = false;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	if (!form || xrtValueType(form) != XVALUE_OBJECT) {
		if (form) xrtValueRelease(form);
		Sched_ReplyMessage(objResp, false, xrtStrDup("无效的请求数据"));
		return;
	}
	op = ValueText(form, "op");
	if (!op && !strcmp(objReq->path, "/admin/sched/task/batch_run")) op = "run";
	if (!op && !strcmp(objReq->path, "/admin/sched/task/batch_delete")) op = "delete";
	if (!op && !strcmp(objReq->path, "/admin/sched/task/batch_enable") && ValueHas(form, "enabled"))
		op = ValueBool(form, "enabled") || ValueInt(form, "enabled") == 1 ? "enable" : "disable";
	{
		xvalue* ids = ValueGet(form, "ids");
		int64 affected = 0, queued = 0, skipped = 0, failed = 0;
		if (Sched_TextEquals(op, "enable")) ok = Sched_SetEnabledBatch(ids, true, &affected, &message);
		else if (Sched_TextEquals(op, "disable")) ok = Sched_SetEnabledBatch(ids, false, &affected, &message);
		else if (Sched_TextEquals(op, "delete")) ok = Sched_DeleteTaskBatch(ids, &affected, &message);
		else if (Sched_TextEquals(op, "run")) ok = Sched_RunNowBatch(ids, &queued, &skipped, &failed, &message);
		else message = xrtStrDup("未知批量操作");
	}
	xrtValueRelease(form);
	Sched_ReplyMessage(objResp, ok, message);
}

// 触发预览（未来 N 次）
void Request_Sched_Preview(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	SchedTaskSnapshot task;
	xvalue* list = xrtValueArray();
	int64 cursor;
	int i;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	memset(&task, 0, sizeof(task));
	if (form && xrtValueType(form) == XVALUE_OBJECT)
		Sched_ReadTaskFieldFromBody(form, &task);
	if (form) xrtValueRelease(form);
	if (!Sched_TaskIsValidForSave(&task, NULL)) {
		Sched_FreeTaskSnapshot(&task);
		Sched_ReplyMessage(objResp, false, xrtStrDup("任务参数无效，无法预览"));
		return;
	}
	cursor = XAdmin_UnixNowUs();
	for (i = 0; i < 5; i++) {
		int64 next = Sched_CalcNextTime(&task, cursor);
		if (next <= 0) break;
		{
			xvalue* item = xrtValueObject();
			ValueSetInt(item, "at", next);
			ValueSetOwnedText(item, "text", TimeText(next, TIME_TEXT_DATETIME));
			xrtValueArrayAppendNew(list, item);
		}
		if (Sched_TextEquals(task.sScheduleType, "once")) break;
		cursor = next + 1;   /* 开区间：下一次计算严格晚于本次触发点 */
	}
	Sched_FreeTaskSnapshot(&task);
	{
		xvalue* ret = xrtValueObject();
		ValueSetBool(ret, "result", true);
		ValueSetOwn(ret, "data", list);
		Sched_Reply(objResp, ret);
	}
}

// 仪表盘
void Request_Sched_Dashboard(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	sqlite3_stmt* stmt = NULL;
	xvalue* ret = xrtValueObject();
	xvalue* data = xrtValueObject();

	(void)objServer; (void)objHost; (void)objSession;
	if (sqlite3_prepare_v3(G_DB,
		"SELECT COUNT(*), SUM(CASE WHEN enabled = 1 THEN 1 ELSE 0 END), SUM(CASE WHEN enabled = 0 THEN 1 ELSE 0 END), "
		"SUM(runningCount), SUM(pendingRun) FROM sched_task WHERE isDelete = 0",
		-1, 0, &stmt, NULL) == SQLITE_OK) {
		if (sqlite3_step(stmt) == SQLITE_ROW) {
			ValueSetInt(data, "total", sqlite3_column_int64(stmt, 0));
			ValueSetInt(data, "enabled", sqlite3_column_int64(stmt, 1));
			ValueSetInt(data, "disabled", sqlite3_column_int64(stmt, 2));
			ValueSetInt(data, "running", sqlite3_column_int64(stmt, 3));
			ValueSetInt(data, "pending", sqlite3_column_int64(stmt, 4));
		}
		sqlite3_finalize(stmt);
	}
	if (sqlite3_prepare_v3(G_DB,
		"SELECT status, COUNT(*) FROM sched_run_log WHERE startTime > ? GROUP BY status",
		-1, 0, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs() - 86400LL * 1000000);
		{
			xvalue* byStatus = xrtValueObject();
			while (sqlite3_step(stmt) == SQLITE_ROW)
				ValueSetInt(byStatus, Sched_SQLiteTextOrEmpty(stmt, 0), sqlite3_column_int64(stmt, 1));
			sqlite3_finalize(stmt);
			ValueSetOwn(data, "lastDayStatus", byStatus);
		}
	}
	ValueSetBool(ret, "result", true);
	ValueSetOwn(ret, "data", data);
	Sched_Reply(objResp, ret);
}

static void Sched_FillLogRow(xvalue* row, sqlite3_stmt* stmt)
{
	ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0));
	ValueSetInt(row, "taskId", sqlite3_column_int64(stmt, 1));
	ValueSetText(row, "taskName", Sched_SQLiteTextOrEmpty(stmt, 2));
	ValueSetText(row, "triggerSource", Sched_SQLiteTextOrEmpty(stmt, 3));
	ValueSetOwnedText(row, "startTimeText", TimeText(sqlite3_column_int64(stmt, 4), TIME_TEXT_DATETIME));
	ValueSetOwnedText(row, "finishTimeText", TimeText(sqlite3_column_int64(stmt, 5), TIME_TEXT_DATETIME));
	ValueSetInt(row, "durationMs", sqlite3_column_int64(stmt, 6));
	ValueSetText(row, "status", Sched_SQLiteTextOrEmpty(stmt, 7));
	ValueSetInt(row, "exitCode", sqlite3_column_int(stmt, 8));
	ValueSetText(row, "message", Sched_SQLiteTextOrEmpty(stmt, 9));
}

// 运行日志
void Request_Sched_Logs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char task[24] = {0}, status[16] = {0};
	(void)objServer; (void)objHost; (void)objSession;
	xsReqQueryValue(objReq, "taskId", task, sizeof(task));
	xsReqQueryValue(objReq, "status", status, sizeof(status));
	int64 taskId = Util_ParseI64(task);
	const char* source;
	if (taskId > 0)
		source = *status ? "sched_run_log WHERE taskId = ? AND status = ?" : "sched_run_log WHERE taskId = ?";
	else
		source = *status ? "sched_run_log WHERE status = ?" : "sched_run_log";
	Sched_Page(objReq, objResp,
		"id, taskId, taskName, triggerSource, startTime, finishTime, durationMs, status, exitCode, message",
		source, taskId, status, Sched_FillLogRow);
}

// 日志清空
void Request_Sched_Logs_Clear(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char task[24] = {0};
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "taskId", task, sizeof(task));
	Sched_ClearLogs(Util_ParseI64(task), &message);
	Sched_ReplyMessage(objResp, true, message);
}

// 日志导出（JSON 附件）
void Request_Sched_Logs_Export(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	sqlite3_stmt* stmt = NULL;
	xvalue* data = xrtValueArray();
	size_t size = 0;
	char* json;
	str header;

	(void)objServer; (void)objHost; (void)objSession;
	if (sqlite3_prepare_v3(G_DB,
		"SELECT id, taskId, taskName, triggerSource, startTime, finishTime, durationMs, status, exitCode, stdoutText, stderrText, message "
		"FROM sched_run_log ORDER BY id DESC LIMIT 5000",
		-1, 0, &stmt, NULL) == SQLITE_OK) {
		while (sqlite3_step(stmt) == SQLITE_ROW) {
			xvalue* row = xrtValueObject();
			ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0));
			ValueSetInt(row, "taskId", sqlite3_column_int64(stmt, 1));
			ValueSetText(row, "taskName", Sched_SQLiteTextOrEmpty(stmt, 2));
			ValueSetText(row, "triggerSource", Sched_SQLiteTextOrEmpty(stmt, 3));
			ValueSetInt(row, "startTime", sqlite3_column_int64(stmt, 4));
			ValueSetInt(row, "finishTime", sqlite3_column_int64(stmt, 5));
			ValueSetInt(row, "durationMs", sqlite3_column_int64(stmt, 6));
			ValueSetText(row, "status", Sched_SQLiteTextOrEmpty(stmt, 7));
			ValueSetInt(row, "exitCode", sqlite3_column_int(stmt, 8));
			ValueSetText(row, "stdout", Sched_SQLiteTextOrEmpty(stmt, 9));
			ValueSetText(row, "stderr", Sched_SQLiteTextOrEmpty(stmt, 10));
			ValueSetText(row, "message", Sched_SQLiteTextOrEmpty(stmt, 11));
			xrtValueArrayAppendNew(data, row);
		}
		sqlite3_finalize(stmt);
	}
	json = xrtJsonStringify(data, false, &size);
	xrtValueRelease(data);
	header = xrtFormat("Content-Type: application/json; charset=utf-8\r\nContent-Disposition: attachment; filename=\"sched_logs.json\"\r\n");
	xsHttpReplyAuto(objResp, 200, header, json, 0);
	xrtFree(header);
	xrtFree(json);
}

// 任务导出（全量 JSON 附件）
void Request_Sched_Export(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	Sched_ExportCommon(objReq, objResp, false);
}

void Request_Sched_Export_Selected(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	Sched_ExportCommon(objReq, objResp, true);
}

// 任务导入
void Request_Sched_Import(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	str message = NULL;
	int64 imported = 0, skipped = 0, failed = 0;
	size_t i, count;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	if (!form || xrtValueType(form) != XVALUE_ARRAY) {
		if (form) xrtValueRelease(form);
		Sched_ReplyMessage(objResp, false, xrtStrDup("无效的导入数据（需要任务数组）"));
		return;
	}
	count = xrtValueCount(form);
	for (i = 0; i < count; i++) {
		xvalue* item = xrtValueArrayGet(form, i);
		str message2 = NULL;
		int64 tid = 0;
		if (!item || xrtValueType(item) != XVALUE_OBJECT) { failed++; continue; }
		{
			str name = ValueText(item, "name");
			if (!name || !name[0] || Sched_FindTaskIdByName(name) > 0) { skipped++; continue; }
		}
		if (Sched_SaveTaskRequest(item, false, &message2, &tid)) imported++;
		else failed++;
		xrtFree(message2);
	}
	xrtValueRelease(form);
	message = xrtFormat("导入 %lld，跳过 %lld，失败 %lld",
		(long long)imported, (long long)skipped, (long long)failed);
	Sched_ReplyMessage(objResp, true, message);
}

// ---- 视图页 ----

void Request_View_Sched_List(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "sched/list.html");
}

void Request_View_Sched_Edit(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "sched/edit.html");
}

void Request_View_Sched_Dashboard(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "sched/dashboard.html");
}

void Request_View_Sched_Log(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	LoadPage(objResp, 200, HTTP_CT_HTML, "sched/log.html");
}
