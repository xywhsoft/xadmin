#include "content_pack.h"
#include "pack_http.h"
#include "value_util.h" /* also included by pack_http.h through plugin_support.h */
#include "util.h"
#include "util.h"

static XAdminPluginHandle Owner;
static XAdminRouteToken ExactToken, SingleToken;

#define GROUP_HANDLER(name, label) \
	static void name(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session) \
	{ \
		(void)server; (void)host; (void)req; (void)session; \
		xsHttpReplyAuto(resp, 200, "Content-Type: text/plain\r\n", label, 0); \
	}

GROUP_HANDLER(Old, "old")
GROUP_HANDLER(New, "new")
GROUP_HANDLER(Stable, "stable")
GROUP_HANDLER(Exact, "exact")
#undef GROUP_HANDLER

static const XAdminDynamicRouteDecl Original[] = {
	{.pattern = "/group-test/old/{item}", .proc = Old},
	{.pattern = "/group-test/exact/{item}", .proc = Old}
};
static const XAdminDynamicRouteDecl Replacement[] = {
	{.pattern = "/group-test/new/{item}", .proc = New},
	{.pattern = "/group-test/exact/{item}", .proc = New}
};
static const XAdminDynamicRouteDecl StableRoutes[] = {
	{.pattern = "/group-test/keep/{item}", .proc = Stable}
};

static bool Publish(const char* group, const XAdminDynamicRouteDecl* routes, size_t count)
{
	XAdminDynamicRoutePlan plan = XAdmin_PrepareDynamicRouteGroup(Owner, group, routes, count);
	bool published = plan && XAdmin_CommitDynamicRouteGroup(plan) == 0;
	XAdmin_ReleaseDynamicRouteGroup(plan);
	return published;
}

bool GroupTest_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	(void)db;
	Owner = handle;
	if (!strcmp(xid, "qa.group_contender"))
		return Publish("fixed", StableRoutes, sizeof(StableRoutes) / sizeof(*StableRoutes));
	const XAdminRouteDecl exact = {.path = "/group-test/exact/static", .proc = Exact};
	const XAdminDynamicRouteDecl single = {.pattern = "/group-test/single/{item}", .proc = Stable};
	return XAdmin_RegisterRoute(handle, &exact, &ExactToken) == 0 &&
		Publish("fixed", StableRoutes, sizeof(StableRoutes) / sizeof(*StableRoutes)) &&
		Publish("editable", Original, sizeof(Original) / sizeof(*Original)) &&
		XAdmin_RegisterDynamicRoute(handle, &single, &SingleToken) == 0;
}

void GroupTest_Change(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (!Pack_Method(req, resp, XHTTP_METHOD_GET)) return;
	char op[32];
	xsReqQueryValue(req, "op", op, sizeof(op));
	bool ok = false;
	if (!strcmp(op, "drop-single")) {
		ok = XAdmin_UnregisterRoute(SingleToken) == 0;
	} else if (!strcmp(op, "drop-static")) {
		ok = XAdmin_UnregisterRoute(ExactToken) == 0;
	} else if (!strcmp(op, "restore")) {
		const XAdminRouteDecl exact = {.path = "/group-test/exact/static", .proc = Exact};
		const XAdminDynamicRouteDecl single = {.pattern = "/group-test/single/{item}", .proc = New};
		ok = XAdmin_RegisterRoute(Owner, &exact, NULL) == 0 &&
			XAdmin_RegisterDynamicRoute(Owner, &single, NULL) == 0;
	} else if (!strcmp(op, "bad-pattern")) {
		const XAdminDynamicRouteDecl invalid[] = {
			{.pattern = "/group-test/leak/{item}", .proc = New},
			{.pattern = "/group-test/invalid/{", .proc = New}
		};
		ok = !Publish("editable", invalid, sizeof(invalid) / sizeof(*invalid));
	} else if (!strcmp(op, "collision")) {
		ok = !Publish("editable", StableRoutes, sizeof(StableRoutes) / sizeof(*StableRoutes));
	} else if (!strcmp(op, "discard")) {
		XAdminDynamicRoutePlan plan = XAdmin_PrepareDynamicRouteGroup(Owner, "editable", Replacement,
			sizeof(Replacement) / sizeof(*Replacement));
		ok = plan != NULL;
		XAdmin_ReleaseDynamicRouteGroup(plan);
	} else if (!strcmp(op, "private-failure")) {
		sqlite3* db = NULL;
		XAdminDynamicRoutePlan plan = XAdmin_PrepareDynamicRouteGroup(Owner, "editable", Replacement,
			sizeof(Replacement) / sizeof(*Replacement));
		ok = plan && sqlite3_open(":memory:", &db) == SQLITE_OK &&
			sqlite3_exec(db, "PRAGMA foreign_keys=ON; CREATE TABLE parent(id INTEGER PRIMARY KEY);"
				"CREATE TABLE child(id INTEGER REFERENCES parent DEFERRABLE INITIALLY DEFERRED);"
				"BEGIN; INSERT INTO child VALUES(1);", NULL, NULL, NULL) == SQLITE_OK &&
			XAdmin_CommitDynamicRouteGroupWithDB(plan, db) != 0 && sqlite3_errcode(db) == SQLITE_CONSTRAINT;
		sqlite3_close(db);
		XAdmin_ReleaseDynamicRouteGroup(plan);
	} else if (!strcmp(op, "swap-and-reject-stale")) {
		XAdminDynamicRoutePlan plan = XAdmin_PrepareDynamicRouteGroup(Owner, "editable", Original,
			sizeof(Original) / sizeof(*Original));
		ok = plan && Publish("editable", Replacement, sizeof(Replacement) / sizeof(*Replacement)) &&
			XAdmin_CommitDynamicRouteGroup(plan) != 0;
		XAdmin_ReleaseDynamicRouteGroup(plan);
	} else if (!strcmp(op, "priority")) {
		const XAdminDynamicRouteDecl overlapping[] = {
			{.pattern = "/group-test/priority/{low}", .proc = Old, .priority = 20},
			{.pattern = "/group-test/priority/{high}", .proc = New, .priority = -1}
		};
		ok = Publish("editable", overlapping, sizeof(overlapping) / sizeof(*overlapping));
	} else if (!strcmp(op, "clear")) {
		ok = Publish("editable", NULL, 0);
	}
	Pack_Reply(resp, 200, NULL, ok, ok ? NULL : "unexpected route group operation result");
}
