#include "core.h"
#include "content_pack.h"
{{CORE_PACK_MIGRATIONS}}
#ifndef CONTENT_PACK_MIGRATIONS_ENABLED
#define CONTENT_PACK_MIGRATIONS NULL
#endif
{{CORE_INCLUDES}}
{{CORE_PACK_ASSETS}}
#include "model.inc"
#if CONTENT_PACK_ROUTE_RULES
#include "route_rules.h"
#endif
#include "content_api.h"
#include "queries.h"
#include "assets.inc"

static xatomic32 G_PageSize = XRT_ATOMIC32_INIT(CONTENT_PAGE_SIZE);
static int64 G_ContentMenuParent;

bool Content_HasDetailPage(void) { return CONTENT_DETAIL_PAGE_ENABLED; }

#ifdef XADMIN_CAP_CONTENT_WORKFLOW
bool Content_ReviewerAvailable(int64 id)
{
	sqlite3_stmt* s = NULL;
	bool ok = id > 0 && G_ContentHost && G_ContentHost->main_db &&
		sqlite3_prepare_v2(G_ContentHost->main_db, "SELECT 1 FROM user u JOIN role r ON u.role=r.id "
			"JOIN json_each(r.authList) g JOIN auth a ON a.id=g.value WHERE u.id=? AND u.isDelete=0 "
			"AND r.isDelete=0 AND a.isDelete=0 AND a.name IN ('" CONTENT_XID ".workflow.review','"
			CONTENT_XID ".workflow.manage') LIMIT 1", -1, &s, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(s, 1, id) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW;
	sqlite3_finalize(s);
	return ok;
}
#endif
{{CORE_PACK_STATE}}

#include "site_feed.h"
#include "detail.inc"
#include "list.inc"
{{CORE_PACK_WRITES}}
#ifndef CONTENT_PACK_TRANSACTION
#define CONTENT_PACK_TRANSACTION 0
#endif
#ifndef CONTENT_PACK_AFTER_COMMIT
#define CONTENT_PACK_AFTER_COMMIT 0
#endif
#include "mutation.h"
#include "write.inc"
#if CONTENT_PACK_COMPLETED_TASKS
#include "completed_tasks.h"
#endif
#if CONTENT_PACK_TASK_MUTATIONS
#include "job_queue.h"
#include "task_mutations.h"
#endif

static void Content_Asset(XS_ResponseObject resp, const char* type, const char* text)
{
	xsHttpReplyAuto(resp, 200, type, text, strlen(text));
}

#define CONTENT_ASSET_HANDLER(name, type, text) \
	static void name(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, \
		XS_ResponseObject resp, xvalue* session) \
	{ \
		(void)server; (void)host; (void)session; \
		if (xsReqMethodID(req) != XHTTP_METHOD_GET && xsReqMethodID(req) != XHTTP_METHOD_HEAD) { \
			Core_Reply(resp, 405, Core_Result("method not allowed")); \
			return; \
		} \
		Content_Asset(resp, type, text); \
	}

static const char* CONTENT_JSON = "Content-Type: application/json; charset=utf-8\r\n";
CONTENT_ASSET_HANDLER(Content_Meta, CONTENT_JSON, CONTENT_METADATA)
CONTENT_ASSET_HANDLER(Content_PublicMeta, CONTENT_JSON, CONTENT_PUBLIC_METADATA)
CONTENT_ASSET_HANDLER(Content_Contracts, CONTENT_JSON, CONTENT_CONTRACTS)
CONTENT_ASSET_HANDLER(Content_PublicContracts, CONTENT_JSON, CONTENT_PUBLIC_CONTRACTS)
CONTENT_ASSET_HANDLER(Content_Admin, CORE_HTML, CONTENT_ADMIN_PAGE)
CONTENT_ASSET_HANDLER(Content_Drafts, CORE_HTML, CONTENT_DRAFTS_PAGE)
CONTENT_ASSET_HANDLER(Content_Editor, CORE_HTML, CONTENT_EDITOR_PAGE)
#if CONTENT_PACK_COMPLETED_TASKS
CONTENT_ASSET_HANDLER(Content_TasksPage, CORE_HTML, CONTENT_TASKS_PAGE)
#endif
CONTENT_ASSET_HANDLER(Content_Packs, CONTENT_JSON, "{\"result\":true,\"data\":[]}")
#undef CONTENT_ASSET_HANDLER

static void Content_PackList(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	char pack[128];
	xsReqQueryValue(req, "pack", pack, sizeof(pack));
{{CORE_PACK_CATALOG}}
	Content_Packs(server, host, req, resp, session);
}

#define CONTENT_ADMIN_API "/admin/api/plugin/" CONTENT_XID
#define CONTENT_PUBLIC_API "/api/plugin/" CONTENT_XID
#define CONTENT_ADMIN_VIEW "/admin/view/plugin/" CONTENT_XID
#define CONTENT_ROUTE(path, proc) {path, proc, false, false, 0, 0}
#define CONTENT_RESTRICTED(path, proc) {path, proc, true, true, 0, 0}

static void Content_ReaderStats(XS_ServerObject server, XS_HostObject host, XS_RequestObject req,
	XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (xsReqMethodID(req) != XHTTP_METHOD_GET) { Core_Reply(resp, 405, Core_Result("GET required")); return; }
	xvalue* result = Core_Result(NULL);
	ValueSetInt(result, "poolSize", CONTENT_PARALLEL_LIST ? CONTENT_READER_POOL_SIZE : 0);
#if CONTENT_PARALLEL_LIST
	xrtMutexLock(ContentReaders.mutex);
	ValueSetInt(result, "active", ContentReaders.active);
	ValueSetInt(result, "peak", ContentReaders.peak);
	ValueSetInt(result, "borrowed", ContentReaders.borrowed);
	ValueSetInt(result, "waits", ContentReaders.waits);
	ValueSetInt(result, "waitMs", ContentReaders.waitMs);
	xrtMutexUnlock(ContentReaders.mutex);
#endif
	Core_Reply(resp, 200, result);
}

static const XAdminRouteDecl CONTENT_ROUTES[] = {
	CONTENT_ROUTE(CONTENT_PUBLIC_API "/meta", Content_PublicMeta),
	CONTENT_ROUTE(CONTENT_PUBLIC_API "/contracts", Content_PublicContracts),
	CONTENT_ROUTE(CONTENT_PUBLIC_API "/list", Content_PublicList),
	CONTENT_ROUTE(CONTENT_PUBLIC_API "/detail", Content_PublicDetail),
#if CONTENT_INDEX_PAGE
	CONTENT_ROUTE("/plugin/" CONTENT_XID, Content_IndexPage),
#endif
#if CONTENT_DETAIL_PAGE_ENABLED
	CONTENT_ROUTE("/plugin/" CONTENT_XID "/detail", Content_DetailPage),
#endif
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/reader-stats", Content_ReaderStats),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/list", Content_AdminList),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/drafts", Content_AdminDrafts),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/contracts", Content_Contracts),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/form-meta", Content_Meta),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/pack/meta", Content_Packs),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/pack/list", Content_PackList),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/get", Content_AdminDetail),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/save", Content_Save),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/delete", Content_Delete),
#if CONTENT_PACK_COMPLETED_TASKS
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/task/list", Content_TaskList),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/task/detail", Content_TaskDetail),
#if CONTENT_ADMIN_PAGES
	CONTENT_RESTRICTED(CONTENT_ADMIN_VIEW "/tasks", Content_TasksPage),
#endif
#endif
#if CONTENT_PACK_TASK_MUTATIONS
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/task/create", Content_TaskCreate),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/task/cancel", Content_TaskCancel),
	CONTENT_RESTRICTED(CONTENT_ADMIN_API "/task/retry", Content_TaskRetry),
#endif
#if CONTENT_ADMIN_PAGES
	CONTENT_RESTRICTED(CONTENT_ADMIN_VIEW, Content_Admin),
	CONTENT_RESTRICTED(CONTENT_ADMIN_VIEW "/articles", Content_Admin),
	CONTENT_RESTRICTED(CONTENT_ADMIN_VIEW "/drafts", Content_Drafts),
	CONTENT_RESTRICTED(CONTENT_ADMIN_VIEW "/editor", Content_Editor),
#endif
{{CORE_ROUTES}}
};
{{CORE_PACK_NAMED_ROUTES}}
#undef CONTENT_ROUTE
#undef CONTENT_RESTRICTED

#if CONTENT_PACK_NAMED_ROUTES
static int G_ContentPackAuthIds[sizeof(CONTENT_PACK_PERMISSIONS) / sizeof(*CONTENT_PACK_PERMISSIONS)];

bool Content_PackHasPermission(xvalue* session, const char* permission)
{
	for (size_t i = 0; i < sizeof(G_ContentPackAuthIds) / sizeof(*G_ContentPackAuthIds); i++)
		if (!strcmp(CONTENT_PACK_PERMISSIONS[i] + sizeof(CONTENT_XID), permission))
			return XAdmin_AdminSessionHasGrant(session, G_ContentPackAuthIds[i]);
	return false;
}

static bool Content_RegisterNamedRoutes(XAdminPluginHandle handle)
{
	int groupId;
	XAdminAuthGroupDecl group = {.scope = XADMIN_AUTH_SCOPE_ADMIN, .name = CONTENT_TITLE " Ability Packs",
		.description = "Generated content ability pack permissions", .sort = 700000};
	if (XAdmin_RegisterAuthGroup(handle, &group, &groupId, NULL) != 0) return false;
	for (size_t i = 0; i < sizeof(G_ContentPackAuthIds) / sizeof(*G_ContentPackAuthIds); i++) {
		XAdminAuthDecl auth = {.scope = XADMIN_AUTH_SCOPE_ADMIN, .group_id = groupId, .name = CONTENT_PACK_PERMISSIONS[i],
			.sort = 700100 + (int)i};
		if (XAdmin_RegisterAuth(handle, &auth, &G_ContentPackAuthIds[i], NULL) != 0) return false;
	}
	for (size_t i = 0; i < sizeof(CONTENT_NAMED_ROUTES) / sizeof(*CONTENT_NAMED_ROUTES); i++) {
		XAdminRouteDecl route = CONTENT_NAMED_ROUTES[i].route;
		route.auth_id = G_ContentPackAuthIds[CONTENT_NAMED_ROUTES[i].permission];
		if (XAdmin_RegisterRoute(handle, &route, NULL) != 0) return false;
	}
	return true;
}
#endif

static bool Content_Register(XAdminPluginHandle handle)
{
	for (size_t i = 0; i < sizeof(CONTENT_ROUTES) / sizeof(CONTENT_ROUTES[0]); i++) {
		const XAdminRouteDecl* route = &CONTENT_ROUTES[i];
		bool parallel = (CONTENT_PARALLEL_LIST && route->proc == Content_PublicList) ||
			(CONTENT_PARALLEL_DETAIL && route->proc == Content_PublicDetail) ||
			route->proc == Content_PublicMeta || route->proc == Content_PublicContracts;
		bool isolated = CONTENT_ISOLATED_WRITES && (route->proc == Content_Save || route->proc == Content_Delete);
		int registered = parallel ? XAdmin_RegisterParallelReadRoute(handle, route) :
			isolated ? XAdmin_RegisterIsolatedWriteRoute(handle, route) : XAdmin_RegisterRoute(handle, route, NULL);
		if (registered != 0) {
			printf("[content] could not register %s\n", CONTENT_ROUTES[i].path);
			return false;
		}
	}
#if CONTENT_PACK_NAMED_ROUTES
	if (!Content_RegisterNamedRoutes(handle)) return false;
#endif
#if CONTENT_ADMIN_PAGES
	XAdminMenuDecl root = {0};
	root.key = CONTENT_XID ".root";
	root.title = CONTENT_MENU_TITLE;
	root.icon = "layui-icon layui-icon-file";
	root.type = 0;
	root.sort = 300;
	root.visible = true;
	if (XAdmin_RegisterMenu64(handle, &root, 0, &G_ContentMenuParent, NULL) != 0) return false;
	XAdminMenuDecl menu = {0};
	menu.key = CONTENT_XID ".articles";
	menu.title = "内容列表";
	menu.type = 1;
	menu.open_type = "_component";
	menu.href = CONTENT_ADMIN_VIEW "/articles";
	menu.sort = 20;
	menu.visible = true;
	if (Content_RegisterPackMenu(handle, &menu) != 0) return false;
	menu.key = CONTENT_XID ".drafts";
	menu.title = "草稿箱";
	menu.href = CONTENT_ADMIN_VIEW "/drafts";
	menu.sort = 30;
	if (Content_RegisterPackMenu(handle, &menu) != 0) return false;
#if CONTENT_PACK_COMPLETED_TASKS
	menu.key = CONTENT_XID ".tasks";
	menu.title = "后台任务";
	menu.href = CONTENT_ADMIN_VIEW "/tasks";
	menu.sort = 40;
	if (Content_RegisterPackMenu(handle, &menu) != 0) return false;
#endif
#endif
	return true;
}

int Content_RegisterPackMenu(XAdminPluginHandle handle, const XAdminMenuDecl* menu)
{
	return XAdmin_RegisterMenu64(handle, menu, G_ContentMenuParent, NULL, NULL);
}

int Content_PackMenuParent(void)
{
	return G_ContentMenuParent <= INT_MAX ? (int)G_ContentMenuParent : -1;
}

const char* Content_PluginDataPath(void)
{
	return G_ContentHost ? G_ContentHost->plugin_data_path : NULL;
}

const char* Content_ModelMetadata(void)
{
	return CONTENT_METADATA;
}

const char* Content_ModelTitleField(void)
{
	return CONTENT_TITLE_FIELD;
}

XADMIN_EXPORT void XAdmin_PluginSetGlobalData(int slot, void* value)
{
	if (slot == XADMIN_GLOBAL_HOST_CONTEXT) G_ContentHost = (const XAdminHostContext*)value;
}

static int Content_OnStart(XAdminPluginHandle handle)
{
	G_Content.detailPage = XAdmin_CompilePluginTemplate(xrtStrView(CONTENT_DETAIL_PAGE));
	G_Content.indexPage = XAdmin_CompilePluginTemplate(xrtStrView(CONTENT_PUBLIC_PAGE));
	if (!G_ContentHost || !G_Content.detailPage || !G_Content.indexPage ||
		!Content_OpenRuntime(G_ContentHost->plugin_private_db_path, CONTENT_COLUMNS, CONTENT_PACK_MIGRATIONS, CONTENT_PUBLISH_STATUS)) goto failed;
#if CONTENT_POLICY_ENABLED
	if (!ContentPolicy_Prepare(G_Content.db)) goto failed;
#endif
	if (!Core_InitFieldValidation(CONTENT_VALIDATORS) || !Content_PrepareQueries(G_Content.db)) goto failed;
#if CONTENT_PACK_COMPLETED_TASKS
	if (!Content_StartCompletedTasks(G_Content.db)) goto failed;
#endif
#if CONTENT_PACK_TASK_MUTATIONS
	if (!Content_StartTaskMutations(G_Content.db) || !Content_StartJobs(G_Content.db)) goto failed;
#endif
	if (!Content_Register(handle)) goto failed;
#if CONTENT_INDEX_PAGE
	if (!Content_StartFeed(handle)) goto failed;
#endif
{{CORE_START}}
#if CONTENT_PACK_TASK_MUTATIONS
	if (!Content_EnableJobs(handle)) goto failed;
#endif
#if CONTENT_PACK_ROUTE_RULES
	if (!RouteRules_Start(G_Content.db, handle, CONTENT_XID)) goto failed;
#endif
	if (!Core_Exec(G_Content.db, "COMMIT")) goto failed;
	return 0;

failed:
	if (G_Content.db && !sqlite3_get_autocommit(G_Content.db)) Core_Exec(G_Content.db, "ROLLBACK");
	printf("[content] compiled core startup failed: %s\n", CONTENT_XID);
	/* The host calls OnStop after a rejected start. */
	return -1;
}

XADMIN_EXPORT void XAdmin_ContentActivated(void)
{
{{CORE_READY}}
}

static int Content_OnConfigChanged(XAdminPluginHandle handle, xvalue* config)
{
	(void)handle;
	int64 size = ValueInt(config, "pageSize");
	xrtAtomic32Store(&G_PageSize, CONTENT_CUSTOM_PAGE_SIZE ? CONTENT_PAGE_SIZE : size > 0 && size <= 200 ? (int)size : CONTENT_PAGE_SIZE,
		XMEMORY_RELAXED);
	return 0;
}

static void Content_OnStop(XAdminPluginHandle handle)
{
	(void)handle;
#if CONTENT_PACK_ROUTE_RULES
	RouteRules_Stop();
#endif
{{CORE_STOP}}
#if CONTENT_PACK_TASK_MUTATIONS
	Content_StopJobs();
	Content_StopTaskMutations();
#endif
#if CONTENT_PACK_COMPLETED_TASKS
	Content_StopCompletedTasks();
#endif
#if CONTENT_INDEX_PAGE
	sqlite3_finalize(ContentFeedQuery.statement);
	memset(&ContentFeedQuery, 0, sizeof(ContentFeedQuery));
#endif
	G_ContentMenuParent = 0;
	Core_FreeFieldValidation(CONTENT_VALIDATORS);
#if CONTENT_PARALLEL_LIST
	Content_CloseReaders();
#endif
	Content_ReleaseRuntime();
}

static const XAdminPluginDescriptor CONTENT_PLUGIN = {
	XADMIN_ABI_VERSION, sizeof(XAdminPluginDescriptor), CONTENT_XID, "1.0.0", CONTENT_TITLE,
	NULL, NULL, Content_OnStart, Content_OnConfigChanged, NULL, Content_OnStop, NULL
};

XADMIN_DECLARE_PLUGIN(CONTENT_PLUGIN)
