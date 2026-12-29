/* 计划任务管理路由：任务 CRUD/批量/启停/立即运行/复制/示例/预览、
 * 仪表盘、运行日志（查询/清空/导出）、任务导入导出 + 视图页。 */

static void Sched_ReplyTask(XS_ResponseObject objResp, bool ok, str message, int64 taskId)
{
	xvalue* ret = xrtValueObject();
	ValueSetBool(ret, "result", ok);
	ValueSetText(ret, "message", message ? message : "");
	if (ok && taskId > 0) ValueSetInt(ret, "id", taskId);
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, ret);
	xrtFree(message);
}

static void Sched_ReplyMessage(XS_ResponseObject resp, bool ok, str message)
{
	Sched_ReplyTask(resp, ok, message, 0);
}

/* 单条详情和导出共享配置列。导出不包含运行状态、系统任务及站点内 ID。 */
#define SCHED_CONFIG_COLUMNS \
	"name,scheduleType,execType,shellType,codeText,customText,cronExpr,onceAt,intervalValue," \
	"intervalUnit,startAt,timeoutSec,overlapPolicy,misfirePolicy,workDir,parallelLimit,retryCount,retryDelaySec"
#define SCHED_NAME_FILTER " AND name LIKE '%' || ? || '%'"
typedef struct {
	const char* key;
	enum { SCHED_TEXT, SCHED_INT, SCHED_INT32, SCHED_LOG } type;
} SchedColumn;

static const SchedColumn Sched_ConfigColumns[] = {
	{"name"}, {"scheduleType"}, {"execType"}, {"shellType"}, {"codeText"}, {"customText"}, {"cronExpr"},
	{"onceAt", SCHED_INT}, {"intervalValue", SCHED_INT}, {"intervalUnit"}, {"startAt", SCHED_INT}, {"timeoutSec", SCHED_INT},
	{"overlapPolicy"}, {"misfirePolicy"}, {"workDir"},
	{"parallelLimit", SCHED_INT}, {"retryCount", SCHED_INT}, {"retryDelaySec", SCHED_INT}
};
#define SCHED_CONFIG_COUNT ((int)(sizeof(Sched_ConfigColumns) / sizeof(Sched_ConfigColumns[0])))

static xvalue* Sched_ConfigRow(sqlite3_stmt* stmt, size_t remaining)
{
	xvalue* row = ValueObject();
	for (int i = 0; row && i < SCHED_CONFIG_COUNT; ++i) {
		const SchedColumn* col = Sched_ConfigColumns + i;
		xstrview value;
		if (col->type == SCHED_INT ? ValueSetInt(row, col->key, sqlite3_column_int64(stmt, i)) :
			Table_ReadText(stmt, i, &remaining, &value, NULL) && ValueSetOwn(row, col->key, xrtValueString(value))) continue;
		xrtValueRelease(row);
		return NULL;
	}
	return row;
}

static bool Sched_ReadSearch(XS_RequestObject req, char* text, size_t capacity)
{
	int n = xsReqQueryValue(req, "search", text, capacity);
	return n < 0 || ((size_t)n < capacity - 1 && (size_t)n == strlen(text));
}

typedef union {
	int64 number;
	struct { uint32 size; bool base64; } text;
} SchedCell;

/* 每行一次分配。先取得 SQLite 借用视图，再把文本依次写入字段表后面。 */
static SchedCell* Sched_CopyRow(sqlite3_stmt* stmt, const SchedColumn* columns, int count, size_t* remaining)
{
	xstrview raw[SCHED_CONFIG_COUNT];
	SchedCell fields[SCHED_CONFIG_COUNT] = {0};
	size_t header = count * sizeof(SchedCell), bytes = 0;
	for (int i = 0; i < count; ++i) {
		if (columns[i].type == SCHED_INT) fields[i].number = sqlite3_column_int64(stmt, i);
		else if (columns[i].type == SCHED_INT32) fields[i].number = sqlite3_column_int(stmt, i);
		else {
			size_t encoded = 0;
			if (!Table_ReadText(stmt, i, remaining, &raw[i], columns[i].type == SCHED_LOG ? &encoded : NULL)) return NULL;
			fields[i].text.base64 = encoded != 0;
			fields[i].text.size = (uint32)(encoded ? encoded : raw[i].Size);
			bytes += fields[i].text.size;
		}
	}
	/* Base64 写入器需要一个额外的终止字节，后续字段可覆盖它。 */
	SchedCell* row = xrtMalloc(header + bytes + 1);
	if (!row) return NULL;
	memcpy(row, fields, header);
	char* out = (char*)row + header;
	for (int i = 0; i < count; ++i) {
		if (columns[i].type != SCHED_TEXT && columns[i].type != SCHED_LOG) continue;
		size_t size = row[i].text.size;
		if (row[i].text.base64) {
			size_t written;
			if (!xrtBase64Encode(raw[i].Data, raw[i].Size, out, size + 1, &written, NULL) || written != size) {
				xrtFree(row);
				return NULL;
			}
		} else if (size) memcpy(out, raw[i].Data, size);
		out += size;
	}
	return row;
}

static bool Sched_WriteRow(xjsonwriter* writer, const SchedColumn* columns, int count, const SchedCell* row)
{
	if (!xrtJsonWriterObject(writer)) return false;
	const char* data = (const char*)(row + count);
	for (int i = 0; i < count; ++i) {
		const char* key = columns[i].key;
		if (columns[i].type == SCHED_INT || columns[i].type == SCHED_INT32) {
			if (!xrtJsonWriterName(writer, xrtStrView(key)) || !xrtJsonWriterInt(writer, row[i].number)) return false;
			continue;
		}
		if (row[i].text.base64) {
			char* field = xrtFormat("%sEncoding", key);
			bool ok = field && xrtJsonWriterName(writer, xrtStrView(field)) && xrtJsonWriterString(writer, xrtStrView("base64"));
			xrtFree(field);
			if (!ok) return false;
		}
		if (!xrtJsonWriterName(writer, xrtStrView(key)) || !xrtJsonWriterString(writer, xrtStrViewN(data, row[i].text.size))) return false;
		data += row[i].text.size;
	}
	return xrtJsonWriterEnd(writer);
}

/* 先读完快照并释放游标，避免 JSON 编码阻塞写入。编码逐行释放，失败时不发送残缺附件。 */
static void Sched_SendExport(XS_ResponseObject resp, sqlite3_stmt* stmt, const char* headers,
	const SchedColumn* columns, int count)
{
	xjsonwriteconfig config = Http_JsonConfig(resp);
	size_t remaining = config.MaxOutputBytes;
	/* 每列至少一个逗号或左括号、键名及引号、冒号、最短的字段值。 */
	size_t rowMin = 1;
	for (int i = 0; i < count; ++i)
		rowMin += strlen(columns[i].key) + (columns[i].type == SCHED_TEXT || columns[i].type == SCHED_LOG ? 6 : 5);
	xptrarray rows = {0};
	bool ok = stmt && count <= SCHED_CONFIG_COUNT && sqlite3_column_count(stmt) == count && xrtPtrArrayInit(&rows);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (remaining < rowMin) break;
		remaining -= rowMin;
		SchedCell* row = Sched_CopyRow(stmt, columns, count, &remaining);
		ok = row && xrtPtrArrayPush(&rows, row);
		if (!ok) xrtFree(row);
	}
	sqlite3_finalize(stmt);

	xjsonwriter* writer = ok && rc == SQLITE_DONE ? xrtJsonWriterCreate(&config) : NULL;
	ok = writer && xrtJsonWriterArray(writer);
	for (size_t i = 0; i < rows.Count; ++i) {
		SchedCell* row = xrtPtrArrayGet(&rows, i);
		ok = ok && Sched_WriteRow(writer, columns, count, row);
		xrtFree(row);
	}
	xrtPtrArrayUnit(&rows);
	size_t size = 0;
	char* json = ok && xrtJsonWriterEnd(writer) && xrtJsonWriterFinish(writer) ?
		xrtJsonWriterTake(writer, &size) : NULL;
	xrtJsonWriterFree(writer);
	if (!json) { Table_Error(resp); return; }
	xsHttpReplyAuto(resp, 200, headers, json, size);
	xrtFree(json);
}

static void Sched_ExportCommon(XS_RequestObject req, XS_ResponseObject resp, bool selected)
{
	sqlite3_stmt* stmt = NULL;
	char search[514] = {0}, idText[24] = {0};
	int64 id = 0;
	if (!selected && req->query_size) {
		int n = xsReqQueryValue(req, "id", idText, sizeof(idText));
		if (memchr(req->query, '&', req->query_size) || (n >= 0 ?
			(n >= (int)sizeof(idText)-1 || (size_t)n != strlen(idText) || !xrtIntParse(xrtStrView(idText), 10, 0, &id) || id <= 0) :
			(!Sched_ReadSearch(req, search, sizeof(search)) || !*search))) {
			Sched_ReplyMessage(resp, false, xrtStrDup("无效的任务导出条件"));
			return;
		}
	}
#define SCHED_EXPORT_SQL "SELECT " SCHED_CONFIG_COLUMNS " FROM sched_task WHERE isDelete=0 AND systemKey IS NULL "
	const char* sql = selected
		? SCHED_EXPORT_SQL "AND id IN (SELECT value FROM json_each(?1,'$.ids') "
			"WHERE type='integer' AND json_type(?1,'$.ids')='array') ORDER BY id"
		: id ? SCHED_EXPORT_SQL "AND id=?"
		: *search ? SCHED_EXPORT_SQL SCHED_NAME_FILTER " ORDER BY id" : SCHED_EXPORT_SQL "ORDER BY id";
#undef SCHED_EXPORT_SQL
	bool ok = sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK;
	if (ok && selected) ok = sqlite3_bind_text(stmt, 1, XAdmin_ReqBody(req), (int)XAdmin_ReqBodyLen(req), SQLITE_STATIC) == SQLITE_OK;
	else if (ok && id) ok = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK;
	else if (ok && *search) ok = sqlite3_bind_text(stmt, 1, search, -1, SQLITE_STATIC) == SQLITE_OK;
	if (!ok) { sqlite3_finalize(stmt); Table_Error(resp); return; }
	Sched_SendExport(resp, stmt, "Content-Type: application/json; charset=utf-8\r\n"
		"Content-Disposition: attachment; filename=\"sched_tasks.json\"\r\n", Sched_ConfigColumns, SCHED_CONFIG_COUNT);
}

static bool Sched_SetTimeText(xvalue* row, const char* key, int64 us)
{
	return us > 0 ? DB_SetTimeText(row, key, us) : ValueSetText(row, key, "");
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
	Sched_SetTimeText(row, "nextRunText", sqlite3_column_int64(stmt, 9));
	Sched_SetTimeText(row, "lastRunText", sqlite3_column_int64(stmt, 10));
	Sched_SetTimeText(row, "lastFinishText", sqlite3_column_int64(stmt, 11));
	int64 onceAt = sqlite3_column_int64(stmt, 19), startAt = sqlite3_column_int64(stmt, 20);
	if (onceAt > 0) DB_SetTimeText(row, "onceAtText", onceAt);
	if (startAt > 0) DB_SetTimeText(row, "startAtText", startAt);
	ValueSetInt(row, "intervalValue", sqlite3_column_int64(stmt, 21));
	ValueSetText(row, "intervalUnit", Sched_SQLiteTextOrEmpty(stmt, 22));
	ValueSetText(row, "cronExpr", Sched_SQLiteTextOrEmpty(stmt, 23));
	ValueSetBool(row, "isRunning", sqlite3_column_int(stmt, 25) != 0);
	ValueSetInt(row, "parallelLimit", sqlite3_column_int(stmt, 26));
	ValueSetText(row, "workDir", Sched_SQLiteTextOrEmpty(stmt, 27));
}

// 任务列表
void Request_Sched_Tasks(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char search[514] = {0};
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	if (!Sched_ReadSearch(objReq, search, sizeof(search))) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("无效的任务搜索条件"));
		return;
	}
	TableQuery query = {
		"id, name, enabled, scheduleType, execType, shellType, overlapPolicy, misfirePolicy, timeoutSec, "
		"nextRunAt, lastRunAt, lastFinishAt, runningCount, pendingRun, retryCount, retryState, lastStatus, "
		"lastMessage, lastExitCode, onceAt, startAt, intervalValue, intervalUnit, cronExpr, systemKey, "
		"isRunning OR runningCount>0, parallelLimit, workDir",
		*search ? "sched_task WHERE isDelete = 0" SCHED_NAME_FILTER : "sched_task WHERE isDelete = 0",
		"id DESC", Sched_FillTaskRow, 0, {search}};
	Table_Page(objReq, objResp, &query);
}

// 任务详情
void Request_Sched_Task(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	sqlite3_stmt* stmt = NULL;
	xvalue* row;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_GET) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	int64 id = XA_QueryInteger(objReq, "id");
	if (id <= 0 || sqlite3_prepare_v2(G_DB, "SELECT " SCHED_CONFIG_COLUMNS
		",enabled FROM sched_task WHERE id=? AND isDelete=0", -1, &stmt, NULL) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 1, id) != SQLITE_OK || sqlite3_step(stmt) != SQLITE_ROW) {
		sqlite3_finalize(stmt);
		Sched_ReplyMessage(objResp, false, xrtStrDup("任务不存在"));
		return;
	}
	row = Sched_ConfigRow(stmt, Http_JsonConfig(objResp).MaxOutputBytes);
	bool ok = row && ValueSetInt(row, "id", id) && ValueSetBool(row, "enabled", sqlite3_column_int(stmt, SCHED_CONFIG_COUNT) != 0);
	sqlite3_finalize(stmt);
	if (!ok) { xrtValueRelease(row); Table_Error(objResp); return; }
	int64 once = ValueInt(row, "onceAt"), start = ValueInt(row, "startAt");
	if (once > 0) DB_SetTimeText(row, "onceAtText", once);
	if (start > 0) DB_SetTimeText(row, "startAtText", start);
	xvalue* ret = ValueObject();
	ValueSetBool(ret, "result", true);
	ValueSetOwn(ret, "data", row);
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, ret);
}
#undef SCHED_CONFIG_COLUMNS
#undef SCHED_CONFIG_COUNT
#undef SCHED_NAME_FILTER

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
	Sched_ReplyTask(objResp, ok, message, taskId);
}

// 任务删除
void Request_Sched_Task_Delete(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_DELETE && xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	bool ok = Sched_ChangeTasks(XA_QueryInteger(objReq, "id"), NULL, true, false, &message);
	Sched_ReplyMessage(objResp, ok, message);
}

// 任务启用/停用
void Request_Sched_Task_Enable(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char on[8] = {0};
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	xsReqQueryValue(objReq, "enabled", on, sizeof(on));
	if (strcmp(on, "0") && strcmp(on, "1")) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("无效的任务启用状态"));
		return;
	}
	bool ok = Sched_ChangeTasks(XA_QueryInteger(objReq, "id"), NULL, false, on[0] == '1', &message);
	Sched_ReplyMessage(objResp, ok, message);
}

// 立即运行
void Request_Sched_Task_Run(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	bool ok = Sched_RunNow(XA_QueryInteger(objReq, "id"), &message);
	Sched_ReplyMessage(objResp, ok, message);
}

// 复制任务
void Request_Sched_Task_Copy(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	str message = NULL;
	int64 taskId = 0;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	bool ok = Sched_CopyTask(XA_QueryInteger(objReq, "id"), &message, &taskId);
	Sched_ReplyTask(objResp, ok, message, taskId);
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
	bool ok = Sched_CreateExampleTask(kind[0] == 'c' ? "c" : "shell", &message, &taskId);
	Sched_ReplyTask(objResp, ok, message, taskId);
}

// 批量：启用/停用/删除/运行
void Request_Sched_Task_Batch(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	str message = NULL;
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
	const char* op = XA_Text(form, "op", INT_MAX);
	xvalue* ids = ValueGet(form, "ids");
	if (!op && ValueHas(form, "op")) op = "";
	if (!strcmp(objReq->path, "/admin/sched/task/batch_run") && (!op || !strcmp(op, "run"))) {
		ok = Sched_RunNowBatch(ids, &message);
	} else if (!strcmp(objReq->path, "/admin/sched/task/batch_delete") && (!op || !strcmp(op, "delete"))) {
		ok = Sched_ChangeTasks(0, ids, true, false, &message);
	} else if (!strcmp(objReq->path, "/admin/sched/task/batch_enable")) {
		xvalue* flag = ValueGet(form, "enabled");
		int64 on = Sched_TextEquals(op, "enable") ? 1 : Sched_TextEquals(op, "disable") ? 0 : -1;
		if (flag) {
			int64 value = xrtValueType(flag) == XVALUE_BOOL ? ValueBool(form, "enabled") :
				xrtValueType(flag) == XVALUE_INT ? ValueInt(form, "enabled") : -1;
			if (op && value != on) value = -1;
			on = value;
		}
		if (on == 0 || on == 1) ok = Sched_ChangeTasks(0, ids, false, on == 1, &message);
	}
	if (!message) message = xrtStrDup("无效的批量操作");
	xrtValueRelease(form);
	Sched_ReplyMessage(objResp, ok, message);
}

// 触发预览（未来 N 次）
void Request_Sched_Preview(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* form;
	SchedTaskSnapshot task = {0};
	str message = NULL;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	if (form && xrtValueType(form) == XVALUE_OBJECT)
		Sched_BorrowSchedule(form, &task);
	if (!Sched_ScheduleValid(&task, &message)) {
		xrtValueRelease(form);
		Sched_ReplyMessage(objResp, false, message);
		return;
	}
	xvalue* list = ValueArray();
	int64 cursor = XAdmin_UnixNowUs();
	for (int i = 0; i < 5; i++) {
		int64 next = Sched_CalcNextTime(&task, cursor);
		if (next <= 0) break;
		xvalue* item = ValueObject();
		ValueSetInt(item, "at", next);
		DB_SetTimeText(item, "text", next);
		ValueArrayOwn(list, item);
		if (Sched_TextEquals(task.sScheduleType, "once")) break;
		cursor = next;
	}
	xrtValueRelease(form);
	xvalue* ret = ValueObject();
	ValueSetBool(ret, "result", true);
	ValueSetOwn(ret, "data", list);
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, ret);
}

#define SCHED_LOG_COLUMNS "id,taskId,taskName,triggerSource,startTime,finishTime,durationMs,status,exitCode"

static bool Sched_FillLogRow(xvalue* row, sqlite3_stmt* stmt, size_t* remaining)
{
	int64 start = sqlite3_column_int64(stmt, 4), finish = sqlite3_column_int64(stmt, 5);
	return ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetInt(row, "taskId", sqlite3_column_int64(stmt, 1)) &&
		Table_LogText(row, "taskName", stmt, 2, remaining) &&
		Table_LogText(row, "triggerSource", stmt, 3, remaining) &&
		Sched_SetTimeText(row, "startTimeText", start) && Sched_SetTimeText(row, "finishTimeText", finish) &&
		ValueSetInt(row, "durationMs", sqlite3_column_int64(stmt, 6)) &&
		Table_LogText(row, "status", stmt, 7, remaining) &&
		ValueSetInt(row, "exitCode", sqlite3_column_int(stmt, 8)) &&
		Table_LogText(row, "message", stmt, 9, remaining);
}

static void Sched_FillUpcoming(xvalue* row, sqlite3_stmt* stmt)
{
	ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0));
	ValueSetText(row, "name", Sched_SQLiteTextOrEmpty(stmt, 1));
	ValueSetText(row, "scheduleType", Sched_SQLiteTextOrEmpty(stmt, 2));
	ValueSetText(row, "execType", Sched_SQLiteTextOrEmpty(stmt, 3));
	ValueSetInt(row, "runningCount", sqlite3_column_int(stmt, 4));
	DB_SetTimeText(row, "nextRunText", sqlite3_column_int64(stmt, 5));
	ValueSetBool(row, "enabled", true);
}

/* 沿时间索引扫描一次，每种状态只保留两个计数，避免为全部运行记录排序。
 * 夏令时结束时本地当天可能超过 24 小时，取两个窗口中较早的起点。 */
static bool Sched_DashboardRuns(xvalue* data, xvalue* stats)
{
	typedef struct { int64 recent, today; } RunCounts;
	xtime now = xrtNow(), midnight;
	xdatetime date;
	if (!xrtTimeLocal(now, &date)) return false;
	date.Hour = date.Minute = date.Second = date.Millisecond = 0;
	if (!xrtTimeFromLocal(&date, XTIME_FOLD_EARLIER, &midnight)) return false;
	int64 since = XAdmin_UnixUsFromTime(now - XRT_TIME_DAY), start = XAdmin_UnixUsFromTime(midnight);
	sqlite3_stmt* stmt = NULL;
	xmap* counts = xrtMapCreate(sizeof(RunCounts));
	xvalue* last = ValueObject(), *today = ValueObject(), *health = ValueObject();
	int64 runs = 0, recent = 0;
	bool ok = counts && last && today && health && sqlite3_prepare_v2(G_DB,
		"SELECT status,startTime FROM sched_run_log WHERE startTime BETWEEN ? AND ?", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, since < start ? since : start) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, XAdmin_UnixUsFromTime(now)) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* status = (const char*)sqlite3_column_text(stmt, 0);
		if (!status && sqlite3_column_type(stmt, 0) != SQLITE_NULL) break;
		if (!status) status = "";
		/* 空状态也需要非空的映射键，输出时仅去掉末尾的终止符。 */
		RunCounts* count = xrtMapGetOrAdd(counts, KeyViewN(status, (size_t)sqlite3_column_bytes(stmt, 0) + 1), NULL);
		if (!count) break;
		int64 at = sqlite3_column_int64(stmt, 1);
		count->recent += at > since;
		count->today += at >= start;
	}
	sqlite3_finalize(stmt);
	xmapiter it = {0};
	ok = ok && rc == SQLITE_DONE && xrtMapIterBegin(counts, &it);
	if (ok) {
		xbytesview key;
		RunCounts* count;
		while (ok && (count = xrtMapIterNext(&it, &key))) {
			xstrview status = xrtStrViewN((const char*)key.Data, key.Size - 1);
			recent += count->recent;
			runs += count->today;
			ok = (!count->recent || xrtValueObjectSetNew(last, status, xrtValueInt(count->recent))) &&
				xrtValueObjectSetNew(today, status, xrtValueInt(count->today));
		}
		xrtMapIterEnd(&it);
	}
	if (counts) xrtMapDestroy(counts);
	ok = ok &&
		ValueSetInt(stats, "todayRuns", runs) && ValueSetInt(stats, "todaySuccess", ValueInt(today, "success")) &&
		ValueSetInt(stats, "todayFailed", ValueInt(today, "failed")) && ValueSetInt(stats, "todayTimeout", ValueInt(today, "timeout")) &&
		ValueSetInt(health, "runCount24h", recent) && ValueSetInt(health, "success24h", ValueInt(last, "success")) &&
		ValueSetInt(health, "failed24h", ValueInt(last, "failed")) && ValueSetInt(health, "timeout24h", ValueInt(last, "timeout"));
	xrtValueRelease(today);
	ok = ValueSetOwn(data, "lastDayStatus", last) && ok;
	return ValueSetOwn(data, "health", health) && ok;
}

void Request_Sched_Dashboard(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	static const char* const flat[] = {"total", "enabled", "disabled", "running", "pending"};
	TableQuery upcoming = {"id,name,scheduleType,execType,runningCount,nextRunAt",
		"sched_task WHERE enabled=1 AND isDelete=0 AND nextRunAt>0", "nextRunAt,id", Sched_FillUpcoming};
	TableQuery logs = {SCHED_LOG_COLUMNS ",message", "sched_run_log", "id DESC", .readLargeRow=Sched_FillLogRow};
	xvalue* data = ValueObject(), *stats = ValueObject();
	sqlite3_stmt* stmt = NULL;
	/* Keep the task cursor open so both lists and the counts share its snapshot. */
	bool ok = data && stats && sqlite3_prepare_v2(G_DB,
		"SELECT count(*) totalTasks,sum(enabled=1) enabledTasks,sum(enabled=0) disabledTasks,"
		"sum(runningCount) runningInstances,sum(pendingRun) pendingRuns,sum(execType='shell') shellTasks,"
		"sum(execType='c') cTasks,sum(overlapPolicy='parallel') parallelTasks,sum(overlapPolicy='queue_one') queueTasks,"
		"sum(retryCount>0) retryTasks FROM sched_task WHERE isDelete=0", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW;
	for (int i = 0; ok && i < sqlite3_column_count(stmt); i++) {
		int64 count = sqlite3_column_int64(stmt, i);
		ok = ValueSetInt(stats, sqlite3_column_name(stmt, i), count) &&
			(i >= (int)(sizeof(flat)/sizeof(flat[0])) || ValueSetInt(data, flat[i], count));
	}
	ok = ok && Sched_DashboardRuns(data, stats) && ValueSetOwn(data, "upcoming", Table_Rows(objReq, &upcoming, 6, 0)) &&
		ValueSetOwn(data, "recentRuns", Table_Rows(objReq, &logs, 8, 0));
	sqlite3_finalize(stmt);
	ok = ValueSetOwn(data, "stats", stats) && ok;
	Table_ReplyData(objResp, ok ? data : NULL, "{\"result\":false,\"message\":\"仪表盘读取失败\"}");
	xrtValueRelease(data);
}

typedef struct {
	TableQuery query;
	char source[512], task[24], status[32], from[24], to[24], keyword[514], logId[24];
} SchedLogFilter;

/* The page reads with query parameters and clears with a JSON object. Do not
 * silently drop a malformed, duplicate or unknown condition on a delete. */
static bool Sched_LogQuery(XS_RequestObject req, SchedLogFilter* f, bool clear, xvalue* body)
{
	const char* keys[] = {"taskId", "status", "startFrom", "startTo", "keyword", "logId"};
	char* values[] = {f->task, f->status, f->from, f->to, f->keyword, f->logId};
	size_t capacity[] = {sizeof(f->task), sizeof(f->status), sizeof(f->from), sizeof(f->to), sizeof(f->keyword), sizeof(f->logId)};
	size_t fields = 0, params = 0;
	if (clear && xsReqBodyLen(req) && (!body || xrtValueType(body) != XVALUE_OBJECT)) return false;
	for (size_t i = 0; i < sizeof(keys)/sizeof(keys[0]); i++) {
		int n = xsReqQueryValue(req, keys[i], values[i], capacity[i]);
		if (n >= 0) {
			if ((size_t)n >= capacity[i] - 1 || (clear && !n)) return false;
			params++;
		}
		xvalue* value = body ? ValueGet(body, keys[i]) : NULL;
		if (!value) continue;
		if (n >= 0) return false;
		fields++;
		bool id = values[i] == f->task || values[i] == f->logId;
		if (id && xrtValueType(value) == XVALUE_INT) {
			snprintf(values[i], capacity[i], "%lld", (long long)ValueIntOf(value));
		} else {
			xstrview text;
			if (!xrtValueGetString(value, &text) || text.Size >= capacity[i] - 1 ||
				(text.Size && memchr(text.Data, 0, text.Size)) || (id && !text.Size)) return false;
			if (text.Size) memcpy(values[i], text.Data, text.Size);
			values[i][text.Size] = 0;
		}
	}
	if (clear) {
		size_t expected = req->query_size ? 1 : 0;
		for (size_t i = 0; i < req->query_size; i++) if (req->query[i] == '&') expected++;
		if (params != expected || (body && fields != ValueCount(body))) return false;
	}
	TableQuery* q = &f->query;
	if (*f->task && !xrtIntParse(xrtStrView(f->task), 10, 0, &q->id)) return false;
	if (clear && q->id < 0) return false;
	if (!strcmp(f->status, "all")) f->status[0] = 0;
	int64 from = Sched_LocalTime(f->from), to = Sched_LocalTime(f->to);
	if (from < 0 || to < 0 || (*f->from && *f->to && from > to)) return false;
	if (*f->from) snprintf(f->from, sizeof(f->from), "%lld", (long long)from);
	if (*f->to) snprintf(f->to, sizeof(f->to), "%lld", (long long)to + 1000000);
	q->filters[0] = f->status;
	q->filters[1] = f->from;
	q->filters[2] = f->to;
	q->filters[3] = f->keyword;
	int64 logId;
	if (*f->logId && (!xrtIntParse(xrtStrView(f->logId), 10, 0, &logId) || logId <= 0)) return false;
	q->filters[4] = f->logId;
	q->order = "id DESC";
	q->source = "sched_run_log";
	/* 双边时间范围可在 (startTime,status) 索引中完成筛选，只排序 ID。 */
	if (*f->from && *f->to && q->id <= 0 && !*f->keyword && !*f->logId)
		q->lookupTable = q->source;
	if (q->id <= 0 && !*f->status && !*f->from && !*f->to && !*f->keyword && !*f->logId) return true;
	/* 仅全局状态筛选匹配部分索引，避免挤掉任务或时间范围索引。 */
	const char* status = *f->status ? " AND status=?" : "";
	if (*f->status && q->id <= 0 && !*f->from && !*f->to && !*f->logId &&
		strcmp(f->status, "success") && strcmp(f->status, "running"))
		status = " AND status=? AND status<>'success' AND status<>'running'";
	int size = snprintf(f->source, sizeof(f->source), "sched_run_log WHERE 1%s%s%s%s%s%s",
		q->id > 0 ? " AND taskId=?" : "", status,
		*f->from ? " AND startTime>=?" : "", *f->to ? " AND startTime<?" : "",
		*f->keyword ? " AND (instr(lower(taskName),lower(:kw)) OR instr(lower(message),lower(:kw))"
			" OR instr(lower(stdoutText),lower(:kw)) OR instr(lower(stderrText),lower(:kw)))" : "", *f->logId ? " AND id=?" : "");
	q->source = f->source;
	return size > 0 && size < (int)sizeof(f->source);
}

void Request_Sched_Logs(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	SchedLogFilter f = {0};
	(void)objServer; (void)objHost; (void)objSession;
	if (!Sched_LogQuery(objReq, &f, false, NULL)) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("日志筛选条件无效"));
		return;
	}
	f.query.columns = SCHED_LOG_COLUMNS ",message";
	f.query.readLargeRow = Sched_FillLogRow;
	Table_Page(objReq, objResp, &f.query);
}

void Request_Sched_Logs_Clear(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	SchedLogFilter f = {0};
	xvalue* body = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	bool ok = Sched_LogQuery(objReq, &f, true, body);
	xrtValueRelease(body);
	if (!ok) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("日志筛选条件无效"));
		return;
	}
	char sql[sizeof(f.source) + 16];
	snprintf(sql, sizeof(sql), "DELETE FROM %s", f.query.source);
	sqlite3_stmt* stmt = NULL;
	int affected = 0;
	ok = DB_BeginWrite();
	if (ok) {
		ok = sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK &&
			Table_Bind(stmt, &f.query, 0, 0) && sqlite3_step(stmt) == SQLITE_DONE;
		affected = sqlite3_changes(G_DB);
		sqlite3_finalize(stmt);
		/* RAISE(IGNORE) can skip rows without a SQLite error. */
		stmt = ok ? Table_Prepare(&f.query, 0, 0) : NULL;
		ok = stmt && sqlite3_step(stmt) == SQLITE_ROW && !sqlite3_column_int64(stmt, 0);
		sqlite3_finalize(stmt);
		ok = DB_EndWrite(ok);
	}
	Sched_ReplyMessage(objResp, ok, ok ? xrtFormat("已清空 %d 条运行日志", affected) : xrtStrDup("清空失败"));
}

static const SchedColumn Sched_LogColumns[] = {
	{"id", SCHED_INT}, {"taskId", SCHED_INT}, {"taskName", SCHED_LOG}, {"triggerSource", SCHED_LOG},
	{"startTime", SCHED_INT}, {"finishTime", SCHED_INT}, {"durationMs", SCHED_INT}, {"status", SCHED_LOG}, {"exitCode", SCHED_INT32},
	{"stdout", SCHED_LOG}, {"stderr", SCHED_LOG}, {"message", SCHED_LOG}
};

// 日志导出（JSON 附件）
void Request_Sched_Logs_Export(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objSession;
	SchedLogFilter f = {0};
	if (!Sched_LogQuery(objReq, &f, false, NULL)) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("日志筛选条件无效"));
		return;
	}
	f.query.columns = SCHED_LOG_COLUMNS ",stdoutText,stderrText,message";
	Sched_SendExport(objResp, Table_Prepare(&f.query, 5000, 0), "Content-Type: application/json; charset=utf-8\r\n"
		"Content-Disposition: attachment; filename=\"sched_logs.json\"\r\n",
		Sched_LogColumns, sizeof(Sched_LogColumns) / sizeof(Sched_LogColumns[0]));
}

#undef SCHED_LOG_COLUMNS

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
	int64 imported = 0, skipped = 0, failed = 0;

	(void)objServer; (void)objHost; (void)objSession;
	if (xsReqMethodID(objReq) != XHTTP_METHOD_POST) {
		LoadPage(objResp, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	form = JsonParseN(XAdmin_ReqBody(objReq), XAdmin_ReqBodyLen(objReq));
	bool object = form && xrtValueType(form) == XVALUE_OBJECT;
	bool wrapper = object && ValueHas(form, "tasks");
	xvalue* tasks = wrapper ? ValueGet(form, "tasks") : form;
	const char* policy = object && ValueHas(form, "conflictPolicy") ? XA_Text(form, "conflictPolicy", INT_MAX) : "skip";
	bool single = object && !wrapper && ValueHas(form, "name");
	if ((!single && (!tasks || xrtValueType(tasks) != XVALUE_ARRAY || !ValueCount(tasks))) ||
		(!Sched_TextEquals(policy, "skip") && !Sched_TextEquals(policy, "overwrite") && !Sched_TextEquals(policy, "rename"))) {
		xrtValueRelease(form);
		Sched_ReplyMessage(objResp, false, xrtStrDup("无效的导入数据或冲突处理方式"));
		return;
	}
	bool ok = Sched_ImportTasks(tasks, policy, &imported, &skipped, &failed);
	xrtValueRelease(form);
	if (!ok) {
		Sched_ReplyMessage(objResp, false, xrtStrDup("任务写入失败，未提交本批次"));
		return;
	}
	xvalue* ret = ValueObject();
	ValueSetBool(ret, "result", failed == 0);
	ValueSetInt(ret, "count", imported);
	ValueSetInt(ret, "skipped", skipped);
	ValueSetInt(ret, "failed", failed);
	ValueSetOwnedText(ret, "message", xrtFormat("导入 %lld，跳过 %lld，失败 %lld",
		(long long)imported, (long long)skipped, (long long)failed));
	Http_ReplyJsonOwn(objResp, HTTP_CT_JSON, ret);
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
