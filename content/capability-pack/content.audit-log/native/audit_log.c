#include "audit_log.h"
#include "util.h"
#include "value_util.h"
#include <string.h>

#define AUDIT_ROW "SELECT id,target_type,target_id,action,summary,detail_json,operator_type,operator_id,ip,create_time FROM content_audit_log"

#define AUDIT_PAGE " ORDER BY create_time DESC,id DESC LIMIT ?4"
/* Filter and limit on the covering target index before loading large details.
 * IN does not preserve the page order, so repeat it on the selected rows. */
#define AUDIT_BY_TARGET(key) AUDIT_ROW " WHERE id IN (SELECT id FROM content_audit_log " \
	"INDEXED BY idx_content_audit_log_target WHERE " key AUDIT_PAGE ")" AUDIT_PAGE

enum AuditStatement {
	AUDIT_INSERT, AUDIT_LIST, AUDIT_TARGET, AUDIT_TYPE, AUDIT_ID, AUDIT_ACTION, AUDIT_MIXED,
	AUDIT_DETAIL, AUDIT_TOTAL, AUDIT_ACTIONS, AUDIT_TARGETS, AUDIT_OPERATORS, AUDIT_CLEANUP, AUDIT_STATEMENT_COUNT
};

static const char* const AUDIT_SQL[AUDIT_STATEMENT_COUNT] = {
	[AUDIT_INSERT] = "INSERT INTO content_audit_log(target_type,target_id,action,summary,detail_json,operator_type,operator_id,ip,create_time) "
		"VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)",
	[AUDIT_LIST] = AUDIT_ROW AUDIT_PAGE,
	[AUDIT_TARGET] = AUDIT_ROW " WHERE target_type=?1 AND target_id=?3 AND (?2='' OR action=?2)" AUDIT_PAGE,
	[AUDIT_TYPE] = AUDIT_BY_TARGET("target_type=?1"),
	[AUDIT_ID] = AUDIT_BY_TARGET("target_id=?3"),
	[AUDIT_ACTION] = AUDIT_ROW " WHERE action=?2" AUDIT_PAGE,
	[AUDIT_MIXED] = AUDIT_ROW " NOT INDEXED WHERE (?1='' OR target_type=?1) AND (?3<=0 OR target_id=?3) AND action=?2" AUDIT_PAGE,
	[AUDIT_DETAIL] = AUDIT_ROW " WHERE id=?1",
	[AUDIT_TOTAL] = "SELECT count(*),coalesce(max(create_time),0),count(DISTINCT operator_type||':'||operator_id),"
		"count(DISTINCT target_type||':'||target_id) FROM content_audit_log",
	[AUDIT_ACTIONS] = "SELECT action,0,count(*),max(create_time) FROM content_audit_log GROUP BY action ORDER BY count(*) DESC,action LIMIT ?1",
	[AUDIT_TARGETS] = "SELECT target_type,0,count(*),max(create_time) FROM content_audit_log GROUP BY target_type ORDER BY count(*) DESC,target_type LIMIT ?1",
	[AUDIT_OPERATORS] = "SELECT operator_type,operator_id,count(*),max(create_time) FROM content_audit_log GROUP BY operator_type,operator_id "
		"ORDER BY count(*) DESC,max(create_time) DESC LIMIT ?1",
	[AUDIT_CLEANUP] = "DELETE FROM content_audit_log WHERE id IN (SELECT id FROM content_audit_log WHERE create_time<?1 "
		"ORDER BY create_time,id LIMIT ?2)"
};
#undef AUDIT_BY_TARGET
#undef AUDIT_PAGE

static struct {
	sqlite3* db;
	sqlite3_stmt* statements[AUDIT_STATEMENT_COUNT];
	char* page;
	size_t pageSize;
	int64 keepDays;
	int64 listRows;
	int64 cleanupRows;
	int64 requestBytes;
} Audit;

extern const char AuditLogPageSource[];

static int64 AuditBound(int64 value, int64 fallback, int64 max)
{
	return value <= 0 ? fallback : value > max ? max : value;
}

bool AuditLog_Configure(const xvalue* options)
{
	Audit.keepDays = AuditBound(ValueInt(options, "defaultKeepDays"), 90, 36500);
	Audit.listRows = AuditBound(ValueInt(options, "maxListRows"), 500, 1000);
	Audit.cleanupRows = AuditBound(ValueInt(options, "maxCleanupRows"), 1000, 10000);
	Audit.requestBytes = AuditBound(ValueInt(options, "maxRequestBytes"), 65536, 262144);
	return true;
}

static bool AuditRegisterPage(XAdminPluginHandle handle, const char* xid)
{
	char* path = xrtFormat("/admin/view/plugin/%s/pack/content_audit_log", xid);
	char* groupName = xrtFormat("%s Audit Log", xid);
	char* viewName = xrtFormat("%s.audit_log.view", xid);
	char* manageName = xrtFormat("%s.audit_log.manage", xid);
	xvalue* data = ValueObject();
	xtemplate* source = XAdmin_CompilePluginTemplate(xrtStrView(AuditLogPageSource));
	if (source && data && ValueSetText(data, "xid", xid)) Audit.page = xrtTemplateRender(source, data, &Audit.pageSize);
	xrtTemplateRelease(source);
	xrtValueRelease(data);
	int groupId = 0, viewId = 0;
	XAdminAuthGroupDecl group = {.scope = XADMIN_AUTH_SCOPE_ADMIN, .name = groupName, .sort = 700000};
	XAdminAuthDecl permission = {.scope = XADMIN_AUTH_SCOPE_ADMIN, .name = viewName, .sort = 700100};
	bool ok = path && groupName && viewName && manageName && Audit.page &&
		XAdmin_RegisterAuthGroup(handle, &group, &groupId, NULL) == 0;
	if (ok) {
		permission.group_id = groupId;
		ok = XAdmin_RegisterAuth(handle, &permission, &viewId, NULL) == 0;
		permission.name = manageName;
		permission.sort++;
		ok = ok && XAdmin_RegisterAuth(handle, &permission, NULL, NULL) == 0;
	}
	XAdminRouteDecl route = {.path = path, .proc = AuditLog_Page, .need_auth = true, .admin_only = true, .auth_id = viewId};
	XAdminMenuDecl menu = {.key = "content.audit-log", .title = "操作审计",
		.type = 1, .open_type = "_component", .href = path, .sort = 320, .visible = true};
	ok = ok && XAdmin_RegisterRoute(handle, &route, NULL) == 0 && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(path);
	xrtFree(groupName);
	xrtFree(viewName);
	xrtFree(manageName);
	return ok;
}

bool AuditLog_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Audit.db = db;
	for (size_t i = 0; i < AUDIT_STATEMENT_COUNT; i++)
		if (sqlite3_prepare_v3(db, AUDIT_SQL[i], -1, SQLITE_PREPARE_PERSISTENT, &Audit.statements[i], NULL) != SQLITE_OK)
			return false;
	return AuditRegisterPage(handle, xid);
}

void AuditLog_Stop(void)
{
	for (size_t i = 0; i < AUDIT_STATEMENT_COUNT; i++) {
		sqlite3_finalize(Audit.statements[i]);
		Audit.statements[i] = NULL;
	}
	Audit.db = NULL;
	xrtFree(Audit.page);
	Audit.page = NULL;
	Audit.pageSize = 0;
}

static bool AuditText(sqlite3_stmt* stmt, int index, const char* value)
{
	return sqlite3_bind_text(stmt, index, value ? value : "", -1, SQLITE_STATIC) == SQLITE_OK;
}

static void AuditReset(sqlite3_stmt* stmt)
{
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}

bool AuditLog_Record(const char* target, int64 id, const char* action, const char* summary, const char* detail,
	XS_RequestObject request, xvalue* session)
{
	const char* ip = request ? XAdmin_ReqRemote(request) : NULL;
	const char* ipKeys[] = {"ip", "clientIp", "remoteAddr"};
	for (size_t i = 0; (!ip || !*ip) && i < sizeof(ipKeys) / sizeof(*ipKeys); i++) ip = ValueText(session, ipKeys[i]);
	int64 member = ValueInt(session, "memberId");
	if (!member) member = ValueInt(session, "memberID");
	int64 operatorId = member > 0 ? member : ValueInt(session, "id");
	const char* operatorType = member > 0 ? "member" : operatorId > 0 ? "admin" : "";
	sqlite3_stmt* stmt = Audit.statements[AUDIT_INSERT];
	if (!stmt || !target || !*target || !action || !*action) return false;
	bool ok = AuditText(stmt, 1, target) && sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
		AuditText(stmt, 3, action) && AuditText(stmt, 4, summary) && AuditText(stmt, 5, detail ? detail : "{}") &&
		AuditText(stmt, 6, operatorType) && sqlite3_bind_int64(stmt, 7, operatorId) == SQLITE_OK && AuditText(stmt, 8, ip) &&
		sqlite3_bind_int64(stmt, 9, xrtNow()) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(Audit.db) == 1;
	AuditReset(stmt);
	return ok;
}

static const char* AuditKind(const xvalue* value)
{
	switch (xrtValueType(value)) {
	case XVALUE_BOOL: return "bool";
	case XVALUE_INT: case XVALUE_FLOAT: return "number";
	case XVALUE_STRING: return "string";
	case XVALUE_ARRAY: return "array";
	case XVALUE_OBJECT: return "object";
	default: return "null";
	}
}

static xvalue* AuditValueText(const xvalue* value)
{
	if (!value || xrtValueType(value) == XVALUE_NULL) return xrtValueString(XRT_STR_LITERAL(""));
	if (xrtValueType(value) == XVALUE_STRING) return xrtValueRetain(value);
	size_t size = 0;
	char* json = xrtJsonStringify(value, false, &size);
	xvalue* text = json ? xrtValueStringTakeTerminated(&json, size) : NULL;
	xrtFree(json);
	return text;
}

static size_t AuditLineCount(xstrview text)
{
	return text.Size ? 1 + xrtStrCount(text, XRT_STR_LITERAL("\n")) : 0;
}

static bool AuditNumber(const xvalue* value, double* number)
{
	if (xrtValueGetFloat(value, number)) return true;
	int64 integer;
	if (!xrtValueGetInt(value, &integer)) return false;
	*number = (double)integer;
	return true;
}

static const char* AuditDiffMode(const char* type, xstrview before, xstrview after, size_t oldLines, size_t newLines,
	bool numeric, bool boolean)
{
	if (!strcmp(type, "category") || !strcmp(type, "relation") || !strcmp(type, "reference")) return "relation";
	if (!strcmp(type, "select") || !strcmp(type, "radio") || !strcmp(type, "combobox")) return "enum";
	if (!strcmp(type, "date") || !strcmp(type, "datetime") || !strcmp(type, "time")) return "datetime";
	if (!strcmp(type, "image") || !strcmp(type, "file")) return "media";
	if (numeric) return "numeric";
	if (boolean) return "boolean";
	return oldLines > 1 || newLines > 1 || before.Size > 160 || after.Size > 160 ? "longText" : "text";
}

static bool AuditAppendChange(xvalue* changes, const ContentFieldInfo* field, const xvalue* before, const xvalue* after)
{
	if (xrtValueEqual(before, after)) return true;
	xvalue* oldLabel = AuditValueText(before), *newLabel = AuditValueText(after);
	xstrview oldText, newText;
	if (!xrtValueGetString(oldLabel, &oldText) || !xrtValueGetString(newLabel, &newText)) {
		xrtValueRelease(oldLabel);
		xrtValueRelease(newLabel);
		return false;
	}
	const char* oldKind = AuditKind(before), *newKind = AuditKind(after);
	const char* changeKind = !strcmp(oldKind, "null") ? "added" : !strcmp(newKind, "null") ? "removed" : "modified";
	double oldNumber = 0, newNumber = 0;
	bool oldNumeric = AuditNumber(before, &oldNumber), newNumeric = AuditNumber(after, &newNumber);
	bool oldBool = false, newBool = false;
	bool oldBoolean = xrtValueGetBool(before, &oldBool), newBoolean = xrtValueGetBool(after, &newBool);
	size_t oldLines = AuditLineCount(oldText), newLines = AuditLineCount(newText);
	const char* mode = AuditDiffMode(field->type, oldText, newText, oldLines, newLines, oldNumeric || newNumeric, oldBoolean || newBoolean);
	xvalue* row = ValueObject();
	bool ok = row && ValueSetText(row, "field", field->name) && ValueSetText(row, "title", field->title) &&
		ValueSetText(row, "fieldType", field->type) && ValueSetText(row, "diffMode", mode) &&
		ValueSetText(row, "beforeKind", oldKind) && ValueSetText(row, "afterKind", newKind) &&
		ValueSetText(row, "changeKind", changeKind) && ValueSetBool(row, "typeChanged", strcmp(oldKind, newKind) != 0) &&
		ValueSetRef(row, "before", oldLabel) && ValueSetRef(row, "after", newLabel) &&
		ValueSetInt(row, "beforeLength", oldText.Size) && ValueSetInt(row, "afterLength", newText.Size) &&
		ValueSetInt(row, "beforeLineCount", oldLines) && ValueSetInt(row, "afterLineCount", newLines) &&
		(!oldNumeric || ValueSetFloat(row, "beforeNumber", oldNumber)) &&
		(!newNumeric || ValueSetFloat(row, "afterNumber", newNumber)) &&
		(!(oldNumeric && newNumeric) || ValueSetFloat(row, "numberDelta", newNumber - oldNumber)) &&
		(!oldBoolean || ValueSetBool(row, "beforeBool", oldBool)) && (!newBoolean || ValueSetBool(row, "afterBool", newBool)) &&
		(before ? ValueSetRef(row, "beforeValue", before) : ValueSetOwn(row, "beforeValue", xrtValueNull())) &&
		(after ? ValueSetRef(row, "afterValue", after) : ValueSetOwn(row, "afterValue", xrtValueNull())) &&
		ValueSetBool(row, "changed", true) && ValueArrayRef(changes, row);
	xrtValueRelease(row);
	xrtValueRelease(oldLabel);
	xrtValueRelease(newLabel);
	return ok;
}

static xvalue* AuditChanges(const ContentMutation* mutation)
{
	static const ContentFieldInfo base[] = {
		{"title", "Title", "text"}, {"status", "Status", "status"},
		{"categoryId", "Category", "category"}, {"isDraft", "Draft", "bool"}
	};
	xvalue* changes = ValueArray();
	bool ok = changes != NULL;
	for (size_t i = 0; ok && i < sizeof(base) / sizeof(*base); i++)
		ok = AuditAppendChange(changes, &base[i], ValueGet(mutation->before, base[i].name), ValueGet(mutation->after, base[i].name));
	const xvalue* previous = ValueGet(mutation->before, "data"), *current = ValueGet(mutation->after, "data");
	for (size_t i = 0; ok && i < mutation->fieldCount; i++) {
		const ContentFieldInfo* field = &mutation->fields[i];
		if (strcmp(field->name, "title") && strcmp(field->name, "status"))
			ok = AuditAppendChange(changes, field, ValueGet(previous, field->name), ValueGet(current, field->name));
	}
	if (ok) return changes;
	xrtValueRelease(changes);
	return NULL;
}

const char* AuditLog_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	(void)db;
	if (mutation->origin == CONTENT_MUTATION_WORKFLOW) return NULL;
	if (mutation->kind == CONTENT_REMOVE_ITEM)
		return AuditLog_Record("content", mutation->id, "content.delete", "delete content", NULL, mutation->request, mutation->session) ?
			NULL : "could not write content audit log";
	const char* title = ValueText(mutation->after, "title");
	if (mutation->origin == CONTENT_MUTATION_IMPORT || mutation->origin == CONTENT_MUTATION_RESTORE) {
		const char* action = mutation->origin == CONTENT_MUTATION_RESTORE ? "content.restore" :
			mutation->created ? "content.import" : "content.import.update";
		char* detail = xrtJsonStringify(ValueGet(mutation->after, "data"), false, NULL);
		bool ok = detail && AuditLog_Record("content", mutation->id, action, title, detail, mutation->request, mutation->session);
		xrtFree(detail);
		return ok ? NULL : "could not write content audit log";
	}
	xvalue* changes = mutation->created ? NULL : AuditChanges(mutation);
	const xvalue* payload = mutation->created ? ValueGet(mutation->after, "data") : changes;
	char* detail = payload ? xrtJsonStringify(payload, false, NULL) : NULL;
	char* summary = mutation->created ? NULL : xrtFormat("%s; changedFields=%zu", title ? title : "", ValueCount(changes));
	bool ok = detail && (mutation->created || summary) && AuditLog_Record("content", mutation->id,
		mutation->created ? "content.create" : "content.update", mutation->created ? title : summary, detail,
		mutation->request, mutation->session);
	if (ok && !mutation->created && mutation->becamePublic)
		ok = AuditLog_Record("content", mutation->id, "content.publish", title, NULL, mutation->request, mutation->session);
	xrtFree(summary);
	xrtFree(detail);
	xrtValueRelease(changes);
	return ok ? NULL : "could not write content audit log";
}

static void AuditReply(XS_ResponseObject resp, int status, const char* error, xvalue* result)
{
	if (!result) result = ValueObject();
	if (result) {
		ValueSetBool(result, "result", !error);
		if (error) ValueSetText(result, "message", error);
	}
	size_t size = 0;
	char* json = result ? xrtJsonStringify(result, false, &size) : NULL;
	xsHttpReplyAuto(resp, json ? status : 500, "Content-Type: application/json; charset=utf-8\r\n",
		json ? json : "{\"result\":false}", json ? size : 0);
	xrtFree(json);
	xrtValueRelease(result);
}

static bool AuditAllow(XS_RequestObject req, XS_ResponseObject resp, int method)
{
	int received = xsReqMethodID(req);
	if (received == method || (method == XHTTP_METHOD_GET && received == XHTTP_METHOD_HEAD)) return true;
	AuditReply(resp, 405, "method not allowed", NULL);
	return false;
}

static bool AuditTimeText(xvalue* row, const char* key, int64 time)
{
	int64 unixMs;
	char* text = time > 0 && xrtTimeToUnixMs(time, &unixMs) && unixMs >= 0 && unixMs <= INT64_MAX / 1000 ?
		TimeText(unixMs * 1000, TIME_TEXT_DATETIME) : NULL;
	return ValueSetOwnedText(row, key, text ? text : xrtStrDup(""));
}

static xvalue* AuditRow(sqlite3_stmt* stmt)
{
	xvalue* row = ValueObject();
	int64 time = sqlite3_column_int64(stmt, 9);
	bool ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		Core_ReadText(row, "targetType", stmt, 1) &&
		ValueSetInt(row, "targetId", sqlite3_column_int64(stmt, 2)) &&
		Core_ReadText(row, "action", stmt, 3) &&
		Core_ReadText(row, "summary", stmt, 4) &&
		Core_ReadText(row, "detailJson", stmt, 5) &&
		Core_ReadText(row, "operatorType", stmt, 6) &&
		ValueSetInt(row, "operatorId", sqlite3_column_int64(stmt, 7)) &&
		Core_ReadText(row, "ip", stmt, 8) && ValueSetInt(row, "createTime", time) &&
		AuditTimeText(row, "createTimeText", time);
	if (ok) return row;
	xrtValueRelease(row);
	return NULL;
}

void AuditLog_List(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!AuditAllow(req, resp, XHTTP_METHOD_GET)) return;
	char targetBuf[64], actionBuf[96];
	char* target = Core_QueryText(req, "targetType", targetBuf, sizeof(targetBuf));
	char* action = Core_QueryText(req, "action", actionBuf, sizeof(actionBuf));
	int64 id = Core_QueryInteger(req, "targetId", 0), limit = AuditBound(Core_QueryInteger(req, "limit", 0), Audit.listRows, Audit.listRows);
	xvalue* rows = ValueArray(), *result = ValueObject();
	enum AuditStatement query = AUDIT_LIST;
	if (target && action) {
		if (*target && id > 0) query = AUDIT_TARGET;
		else if (*action) query = (*target || id > 0) ? AUDIT_MIXED : AUDIT_ACTION;
		else if (*target) query = AUDIT_TYPE;
		else if (id > 0) query = AUDIT_ID;
	}
	sqlite3_stmt* stmt = Audit.statements[query];
	bool ok = target && action && rows && result && AuditText(stmt, 1, target) && AuditText(stmt, 2, action) &&
		sqlite3_bind_int64(stmt, 3, id) == SQLITE_OK && sqlite3_bind_int64(stmt, 4, limit) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = AuditRow(stmt);
		ok = row && ValueArrayOwn(rows, row);
	}
	AuditReset(stmt);
	ok = ok && rc == SQLITE_DONE && ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxListRows", Audit.listRows) &&
		ValueSetText(result, "targetType", target) && ValueSetText(result, "action", action) && ValueSetInt(result, "targetId", id) &&
		ValueSetRef(result, "data", rows);
	if (target != targetBuf) xrtFree(target);
	if (action != actionBuf) xrtFree(action);
	xrtValueRelease(rows);
	AuditReply(resp, 200, ok ? NULL : "could not read audit log", result);
}

void AuditLog_Detail(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!AuditAllow(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Core_QueryInteger(req, "id", 0);
	if (id <= 0) { AuditReply(resp, 200, "id is required", NULL); return; }
	sqlite3_stmt* stmt = Audit.statements[AUDIT_DETAIL];
	xvalue* row = sqlite3_bind_int64(stmt, 1, id) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW ? AuditRow(stmt) : NULL;
	AuditReset(stmt);
	if (!row) { AuditReply(resp, 200, "audit log not found", NULL); return; }
	xstrview json;
	xvalue* detail = xrtValueGetString(ValueGet(row, "detailJson"), &json) ? xrtJsonParse(json) : NULL;
	if (detail) ValueSetOwn(row, "detail", detail);
	xvalue* result = ValueObject();
	bool ok = result && ValueSetRef(result, "data", row);
	xrtValueRelease(row);
	AuditReply(resp, 200, ok ? NULL : "could not read audit detail", result);
}

static bool AuditGroupStats(xvalue* data, enum AuditStatement type, const char* output, const char* label)
{
	xvalue* rows = ValueArray();
	sqlite3_stmt* stmt = Audit.statements[type];
	bool ok = rows && sqlite3_bind_int64(stmt, 1, Audit.listRows) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		int64 time = sqlite3_column_int64(stmt, 3);
		ok = row && Core_ReadText(row, label, stmt, 0) &&
			(type != AUDIT_OPERATORS || ValueSetInt(row, "operatorId", sqlite3_column_int64(stmt, 1))) &&
			ValueSetInt(row, "count", sqlite3_column_int64(stmt, 2)) && ValueSetInt(row, "lastTime", time) &&
			AuditTimeText(row, "lastTimeText", time) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
	}
	AuditReset(stmt);
	if (ok && rc == SQLITE_DONE) ok = ValueSetRef(data, output, rows);
	else ok = false;
	xrtValueRelease(rows);
	return ok;
}

void AuditLog_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!AuditAllow(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* data = ValueObject(), *result = ValueObject();
	sqlite3_stmt* stmt = Audit.statements[AUDIT_TOTAL];
	bool ok = data && result && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		int64 time = sqlite3_column_int64(stmt, 1);
		ok = ValueSetInt(data, "totalCount", sqlite3_column_int64(stmt, 0)) && ValueSetInt(data, "lastTime", time) &&
			AuditTimeText(data, "lastTimeText", time) && ValueSetInt(data, "operatorCount", sqlite3_column_int64(stmt, 2)) &&
			ValueSetInt(data, "targetCount", sqlite3_column_int64(stmt, 3));
	}
	AuditReset(stmt);
	ok = ok && ValueSetInt(data, "statLimit", Audit.listRows) && AuditGroupStats(data, AUDIT_ACTIONS, "actionStats", "action") &&
		AuditGroupStats(data, AUDIT_TARGETS, "targetTypeStats", "targetType") && AuditGroupStats(data, AUDIT_OPERATORS, "operatorStats", "operatorType") &&
		ValueSetRef(result, "data", data);
	xrtValueRelease(data);
	AuditReply(resp, 200, ok ? NULL : "could not read audit statistics", result);
}

static bool AuditExec(const char* sql)
{
	return sqlite3_exec(Audit.db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

void AuditLog_Cleanup(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!AuditAllow(req, resp, XHTTP_METHOD_POST)) return;
	size_t size = XAdmin_ReqBodyLen(req);
	const char* body = XAdmin_ReqBody(req);
	if (size > (size_t)Audit.requestBytes) { AuditReply(resp, 200, "audit-log request body is too large", NULL); return; }
	xvalue* data = body && size ? xrtJsonParse(xrtStrViewN(body, size)) : NULL;
	if (!data || xrtValueType(data) != XVALUE_OBJECT) {
		xrtValueRelease(data);
		AuditReply(resp, 200, "invalid request body", NULL);
		return;
	}
	int64 before = ValueInt(data, "beforeTime"), days = ValueInt(data, "keepDays"), now = xrtNow();
	int64 limit = AuditBound(ValueInt(data, "limit"), Audit.cleanupRows, Audit.cleanupRows);
	xrtValueRelease(data);
	if (before <= 0) {
		days = AuditBound(days, Audit.keepDays, 36500);
		before = now - days * 86400000LL;
	}
	if (before <= 0 || before >= now) { AuditReply(resp, 200, "keepDays or beforeTime is required", NULL); return; }
	if (!AuditExec("BEGIN IMMEDIATE")) { AuditReply(resp, 200, "audit cleanup failed", NULL); return; }
	sqlite3_stmt* stmt = Audit.statements[AUDIT_CLEANUP];
	bool ok = sqlite3_bind_int64(stmt, 1, before) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, limit) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE;
	int deleted = ok ? sqlite3_changes(Audit.db) : 0;
	AuditReset(stmt);
	char* detail = ok ? xrtFormat("{\"deleted\":%d,\"beforeTime\":%lld,\"limit\":%lld}", deleted, (long long)before, (long long)limit) : NULL;
	char* payload = detail ? xrtFormat("{\"keepDays\":%lld,\"beforeTime\":%lld,\"limit\":%lld}", (long long)days,
		(long long)before, (long long)limit) : NULL;
	ok = payload && AuditLog_Record("audit_log", 0, "audit.cleanup", "cleanup audit logs", detail, req, session);
	int64 task = ok ? Content_RecordCompletedTask("content.audit.cleanup", "content_audit_log", 0, payload, detail) : 0;
	ok = ok && task > 0 && AuditExec("COMMIT");
	if (!ok) AuditExec("ROLLBACK");
	xrtFree(detail);
	xrtFree(payload);
	xvalue* result = ok ? ValueObject() : NULL;
	if (result) {
		ValueSetInt(result, "deletedCount", deleted);
		ValueSetInt(result, "keepDays", days);
		ValueSetInt(result, "beforeTime", before);
		ValueSetInt(result, "limit", limit);
		ValueSetInt(result, "maxCleanupRows", Audit.cleanupRows);
		ValueSetInt(result, "backgroundTaskId", task);
		ValueSetBool(result, "queued", true);
	}
	AuditReply(resp, 200, ok ? NULL : "audit cleanup failed", result);
}

void AuditLog_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (AuditAllow(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\n", Audit.page, Audit.pageSize);
}
