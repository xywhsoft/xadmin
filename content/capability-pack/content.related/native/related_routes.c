#include "related_internal.h"

void Related_PublicList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 id = Pack_Query(req, "contentId", Pack_Query(req, "id", 0));
	if (id <= 0 || !Content_CanReadPublic(id, req, session)) {
		Pack_Reply(resp, 200, NULL, false, id <= 0 ? "contentId is required" : "content item not found");
		return;
	}
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool ok = rows && result && Related_ReadTargets(id, Related.maxPublic, req, session, false, rows) &&
		ValueSetRef(result, "data", rows) && ValueSetInt(result, "maxPublicRelated", Related.maxPublic);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? NULL : "could not read related contents");
}

static bool Related_ReadAdminRows(sqlite3_stmt* stmt, xvalue* rows)
{
	static const char* const keys[] = {"id", "sourceContentId", "sourceTitle", "relatedContentId", "relatedTitle", "relationType", "weight", "status"};
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		bool ok = row && Pack_ReadColumns(row, stmt, keys, sizeof(keys) / sizeof(*keys), (1u << 2) | (1u << 4) | (1u << 5)) &&
			Pack_SetTime(row, "updateTimeText", sqlite3_column_int64(stmt, 8)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

void Related_AdminList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	int64 source = Pack_Query(req, "sourceContentId", 0), target = Pack_Query(req, "relatedContentId", 0);
	int64 status = Pack_Query(req, "status", INT64_MIN);
	int limit = Pack_Limit(Pack_Query(req, "limit", Related.maxAdmin), Related.maxAdmin, Related.maxAdmin);
	char local[130];
	char* type = Core_QueryText(req, "relationType", local, sizeof(local));
	if (!type) { Pack_Reply(resp, 500, NULL, false, "could not read relation type"); return; }
	xvalue* rows = ValueArray(), *result = ValueObject();
	sqlite3_stmt* stmt = Related.stmt[source > 0 ? RELATED_ADMIN_SOURCE : target > 0 ? RELATED_ADMIN_TARGET : RELATED_ADMIN_LIST];
	bool ok = rows && result && Pack_BindInt(stmt, 1, source) && Pack_BindInt(stmt, 2, target) && Pack_BindText(stmt, 3, type) &&
		(status == INT64_MIN || Pack_BindInt(stmt, 4, status)) && Pack_BindInt(stmt, 5, limit) && Related_ReadAdminRows(stmt, rows);
	Pack_Reset(stmt);
	ok = ok && ValueSetInt(result, "limit", limit) && ValueSetInt(result, "maxAdminListRows", Related.maxAdmin) &&
		ValueSetInt(result, "sourceContentIdFilter", source) && ValueSetInt(result, "relatedContentIdFilter", target) &&
		ValueSetText(result, "relationTypeFilter", type) && (status == INT64_MIN || ValueSetInt(result, "statusFilter", status)) &&
		ValueSetRef(result, "data", rows);
	if (type != local) xrtFree(type);
	xrtValueRelease(rows);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read related relations");
}

static bool Related_ReadStats(sqlite3_stmt* stmt, xvalue* rows, xvalue* data)
{
	static const char* const keys[] = {"relationType", "totalCount", "enabledCount", "disabledCount", "avgWeight", "lastUpdateTime"};
	int64 total = 0, enabled = 0, disabled = 0, manual = 0, rule = 0, latest = 0;
	int rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64 count = sqlite3_column_int64(stmt, 1), updated = sqlite3_column_int64(stmt, 5);
		if (!total || updated > latest) latest = updated;
		total += count;
		enabled += sqlite3_column_int64(stmt, 2);
		disabled += sqlite3_column_int64(stmt, 3);
		if (sqlite3_column_int(stmt, 6)) manual += count;
		if (sqlite3_column_int(stmt, 7)) rule += count;
		xvalue* row = ValueObject();
		bool ok = row && Pack_ReadColumns(row, stmt, keys, sizeof(keys) / sizeof(*keys), 1) &&
			Pack_SetTime(row, "lastUpdateTimeText", updated) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE && ValueSetInt(data, "totalCount", total) && ValueSetInt(data, "enabledCount", enabled) &&
		ValueSetInt(data, "disabledCount", disabled) && ValueSetInt(data, "manualCount", manual) && ValueSetInt(data, "ruleCount", rule) &&
		ValueSetInt(data, "lastUpdateTime", latest) && Pack_SetTime(data, "lastUpdateTimeText", latest);
}

void Related_Stats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	xvalue* result = ValueObject(), *data = ValueObject(), *types = ValueArray(), *rules = ValueObject();
	sqlite3_stmt* byType = Related.stmt[RELATED_TYPES];
	bool ok = result && data && types && rules && Related_ReadStats(byType, types, data) &&
		Related_Weights(rules) && ValueSetInt(rules, "ruleLimit", Related.ruleLimit) && ValueSetInt(rules, "publishRefreshLimit", Related.publishLimit) &&
		ValueSetInt(rules, "maxRebuildSources", Related.maxSources) && ValueSetText(rules, "ruleFormula", RELATED_FORMULA) &&
		ValueSetText(rules, "diagnosticMode", "read-only") && ValueSetRef(data, "typeStats", types) && ValueSetRef(data, "ruleConfig", rules) &&
		ValueSetRef(result, "data", data);
	Pack_Reset(byType);
	xrtValueRelease(types);
	xrtValueRelease(rules);
	xrtValueRelease(data);
	Pack_Reply(resp, ok ? 200 : 500, result, ok, ok ? "ok" : "could not read related statistics");
}

static bool Related_Exists(int64 id)
{
	sqlite3_stmt* stmt = Related.stmt[RELATED_EXISTS];
	bool ok = Pack_BindInt(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW;
	Pack_Reset(stmt);
	return ok;
}

void Related_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, Related.maxBody, "related request body is too large");
	if (!input) return;
	int64 id = 0, weight = 0, status = 0;
	int64 source = ValueInt(input, "sourceContentId"), target = ValueInt(input, "relatedContentId");
	const char* type = ValueHas(input, "relationType") ? XP_Text(input, "relationType", 128) : "";
	if (type && !type[strspn(type, " \t\r\n")]) type = "manual";
	const char* error = source <= 0 || target <= 0 || source == target ? "sourceContentId and relatedContentId must be different" :
		!type ? "invalid relationType" : NULL;
	if (!error && ((ValueHas(input, "id") && !XP_Int(input, "id", 0, INT64_MAX, &id)) ||
		(ValueHas(input, "weight") && !xrtValueGetInt(ValueGet(input, "weight"), &weight)) ||
		(ValueHas(input, "status") && !xrtValueGetInt(ValueGet(input, "status"), &status))))
		error = "invalid related id, weight or status";
	if (!error && !Pack_Exec(Related.db, "BEGIN IMMEDIATE")) error = "could not begin related transaction";
	bool edit = id > 0;
	if (!error) {
		sqlite3_stmt* stmt = Related.stmt[edit ? RELATED_EDIT : RELATED_SAVE];
		bool exists = Related_Exists(source) && Related_Exists(target);
		bool updated = exists && Pack_BindInt(stmt, 1, source) && Pack_BindInt(stmt, 2, target) && Pack_BindText(stmt, 3, type) &&
			Pack_BindInt(stmt, 4, weight) && Pack_BindInt(stmt, 5, status != 0) &&
			Pack_BindInt(stmt, 6, xrtNow()) && (!edit || Pack_BindInt(stmt, 7, id)) && sqlite3_step(stmt) == SQLITE_ROW;
		if (updated) {
			id = sqlite3_column_int64(stmt, 0);
			updated = id > 0 && sqlite3_step(stmt) == SQLITE_DONE;
		}
		Pack_Reset(stmt);
		if (!Pack_Commit(Related.db, updated && Related_Audit(id, edit ? "related.update" : "related.create", type, req, session)))
			error = exists ? "related save failed" : "related content not found";
	}
	xrtValueRelease(input);
	xvalue* result = error ? NULL : ValueObject();
	bool ok = result && ValueSetInt(result, "id", id);
	Pack_Reply(resp, 200, result, ok, error ? error : ok ? "saved" : "could not build response");
}

void Related_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* input = Pack_Body(req, resp, Related.maxBody, "related request body is too large");
	if (!input) return;
	int64 id = ValueInt(input, "id");
	xrtValueRelease(input);
	if (id <= 0) { Pack_Reply(resp, 200, NULL, false, "id is required"); return; }
	if (!Pack_Exec(Related.db, "BEGIN IMMEDIATE")) { Pack_Reply(resp, 200, NULL, false, "could not begin related transaction"); return; }
	sqlite3_stmt* stmt = Related.stmt[RELATED_REMOVE];
	bool ok = Pack_Done(stmt, Pack_BindInt(stmt, 1, id) && Pack_BindInt(stmt, 2, xrtNow())) && sqlite3_changes(Related.db) == 1;
	ok = Pack_Commit(Related.db, ok && Related_Audit(id, "related.delete", "delete relation", req, session));
	Pack_Reply(resp, 200, NULL, ok, ok ? "deleted" : "could not delete related item");
}

void Related_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET)) xsHttpReplyAuto(resp, 200,
		"Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n", RelatedWorkbench, strlen(RelatedWorkbench));
}
