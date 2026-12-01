#include "slug_internal.h"
#include "route_rules.h"
#ifdef XADMIN_CAP_CONTENT_SITEMAP
#include "packs/content.sitemap/native/sitemap.h"
#endif
#ifdef XADMIN_CAP_CONTENT_SEARCH
#include "packs/content.search/native/search.h"
#endif
#include <stdio.h>

static void Slug_RepairBase(const char* old, int64 id, char* base, size_t capacity)
{
	size_t used = 0;
	for (; *old && used < capacity - 1; old++) {
		unsigned char c = (unsigned char)*old;
		if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') base[used++] = (char)c;
		else if ((c == '-' || c == ' ' || c == '.' || c == '/' || c == '\\') && used && base[used - 1] != '-')
			base[used++] = '-';
	}
	while (used && base[used - 1] == '-') used--;
	base[used] = '\0';
	if (!used) snprintf(base, capacity, "item-%lld", (long long)id);
}

static bool Slug_RepairName(const char* old, int64 id, bool duplicate, xvalue* selected, char name[SLUG_BUFFER])
{
	char base[192];
	Slug_RepairBase(old, id, base, sizeof(base));
	for (int suffix = duplicate ? 2 : 1; suffix <= 10000; suffix++) {
		if (suffix == 1) snprintf(name, SLUG_BUFFER, "%s", base);
		else snprintf(name, SLUG_BUFFER, "%s-%d", base, suffix);
		int64 conflict;
		if (!Slug_Conflict(name, id, &conflict)) return false;
		if (!conflict && !ValueHas(selected, name)) return ValueSetBool(selected, name, true);
	}
	return false;
}

static bool Slug_LoadRepairRows(xvalue* rows, int64 after, int limit)
{
	static const char* const keys[] = {"contentId", "title", "oldSlug"};
	sqlite3_stmt* stmt = Slug.stmt[SLUG_REPAIR_ROWS];
	bool ok = Pack_BindInt(stmt, 1, after) && Pack_BindInt(stmt, 2, limit) && Pack_ReadRows(stmt, rows, keys, 3, 6u);
	Pack_Reset(stmt);
	return ok;
}

static bool Slug_PlanRepair(xvalue* rows, int* changed)
{
	xvalue* selected = ValueObject();
	bool ok = selected != NULL;
	for (size_t i = 0; ok && i < ValueCount(rows); i++) {
		xvalue* row = xrtValueArrayGet(rows, i);
		const char* old = ValueText(row, "oldSlug");
		int64 id = ValueInt(row, "contentId"), conflict;
		if (!old || !Slug_Conflict(old, id, &conflict)) { ok = false; break; }
		bool missing = !old[strspn(old, " \t\r\n")], duplicate = !missing && conflict > 0 && conflict < id;
		bool edit = missing || duplicate;
		char candidate[SLUG_BUFFER];
		ok = !edit || Slug_RepairName(missing ? "" : old, id, duplicate, selected, candidate);
		const char* next = edit ? candidate : old;
		const char* warning = ok ? Slug_Warning(next) : NULL;
		ok = ok && ValueSetText(row, "newSlug", next) && ValueSetText(row, "action", missing ? "fill" : duplicate ? "dedupe" : "keep") &&
			ValueSetBool(row, "changed", edit) && ValueSetBool(row, "saved", false) && ValueSetInt(row, "conflictId", conflict) &&
			(!warning || ValueSetText(row, "warning", warning));
		if (ok && edit) (*changed)++;
	}
	xrtValueRelease(selected);
	return ok;
}

static bool Slug_ApplyRepair(xvalue* rows)
{
	int64 now = XAdmin_UnixNowUs();
	sqlite3_stmt* stmt = Slug.stmt[SLUG_REPAIR_KEY];
	for (size_t i = 0; i < ValueCount(rows); i++) {
		xvalue* row = xrtValueArrayGet(rows, i);
		if (!ValueBool(row, "changed")) continue;
		int64 id = ValueInt(row, "contentId");
		const char* previous = ValueText(row, "oldSlug"), *next = ValueText(row, "newSlug");
		if (!Pack_Done(stmt, Pack_BindText(stmt, 1, next) && Pack_BindInt(stmt, 2, now) && Pack_BindInt(stmt, 3, id) &&
				Pack_BindText(stmt, 4, previous)) || sqlite3_changes(Slug.db) != 1 || !Slug_RecordHistory(id, previous, next)) return false;
#ifdef XADMIN_CAP_CONTENT_SITEMAP
		if (!Sitemap_SyncItem(Slug.db, id, false)) return false;
#endif
#ifdef XADMIN_CAP_CONTENT_SEARCH
		if (!Search_SyncItem(Slug.db, id)) return false;
#endif
		if (!ValueSetBool(row, "saved", true)) return false;
	}
	return true;
}

void Slug_Repair(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	xvalue* input = Pack_Body(req, resp, Slug.maxBody, "slug request body is too large");
	if (!input) return;
	bool confirm = ValueBool(input, "confirm");
	int limit = Pack_Limit(ValueInt(input, "limit"), Slug.maxRepair, Slug.maxRepair);
	int64 after = ValueInt(input, "afterId");
	xrtValueRelease(input);
	if (!Pack_Exec(Slug.db, confirm ? "BEGIN IMMEDIATE" : "BEGIN")) {
		Pack_Reply(resp, 200, NULL, false, "slug repair transaction failed");
		return;
	}
	int changed = 0;
	xvalue* rows = ValueArray(), *data = ValueObject(), *result = ValueObject();
	bool ok = rows && data && result && Slug_LoadRepairRows(rows, after, limit) && Slug_PlanRepair(rows, &changed);
	size_t count = ValueCount(rows);
	ok = ok && (!confirm || Slug_ApplyRepair(rows));
	int64 last = count ? ValueInt(xrtValueArrayGet(rows, count - 1), "contentId") : after, taskId = 0;
	int syncedRules = 0, activeRules = 0;
	XAdminDynamicRoutePlan routePlan = NULL;
	if (ok && confirm) {
		ok = RouteRules_Sync(&syncedRules);
		if (ok) routePlan = RouteRules_Prepare(false, &activeRules);
		ok = routePlan != NULL;
	}
	if (ok && confirm) {
		char payload[96], summary[128];
		snprintf(payload, sizeof(payload), "{\"afterId\":%lld,\"limit\":%d}", (long long)after, limit);
		snprintf(summary, sizeof(summary), "{\"total\":%zu,\"changed\":%d,\"saved\":%d}", count, changed, changed);
		taskId = Content_RecordCompletedTask("slug.repair", "content", 0, payload, summary);
		ok = taskId > 0;
	}
	ok = ok && ValueSetBool(data, "confirm", confirm) && ValueSetInt(data, "total", count) &&
		ValueSetInt(data, "changed", changed) && ValueSetInt(data, "saved", confirm ? changed : 0) &&
		ValueSetInt(data, "limit", limit) && ValueSetInt(data, "maxRepairRows", Slug.maxRepair) &&
		ValueSetInt(data, "lastContentId", last) && ValueSetInt(data, "taskId", taskId) &&
		ValueSetInt(data, "syncedRouteRules", syncedRules) && ValueSetBool(data, "runtimeRefreshed", confirm) &&
		ValueSetInt(data, "runtimeRouteCount", activeRules) && ValueSetRef(data, "rows", rows) && ValueSetRef(result, "data", data);
	ok = Pack_Commit(Slug.db, ok);
	if (ok && routePlan) ok = RouteRules_Publish(routePlan, activeRules);
	XAdmin_ReleaseDynamicRouteGroup(routePlan);
	xrtValueRelease(rows);
	xrtValueRelease(data);
	if (!ok) { xrtValueRelease(result); result = NULL; }
	Pack_Reply(resp, 200, result, ok, ok ? NULL : "slug repair failed");
}
