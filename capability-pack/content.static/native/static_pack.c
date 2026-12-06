#include "static_internal.h"
#include "static_legacy.h"
#include "route_rules.h"
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

StaticPublisher StaticPack;
static char* StaticRoutePrefix;

bool StaticPack_Configure(const xvalue* config)
{
	return StaticPublisher_Configure(&StaticPack, config);
}

bool StaticPack_Audit(const char* target, int64 id, const char* action, const char* summary,
	XS_RequestObject request, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record(target, id, action, summary, NULL, request, session);
#else
	(void)target; (void)id; (void)action; (void)summary; (void)request; (void)session;
	return true;
#endif
}

bool StaticPack_Authorized(XS_ResponseObject resp, xvalue* session, const char* grant)
{
	if (Content_PackHasPermission(session, grant) ||
		(strcmp(grant, "static.manage") && Content_PackHasPermission(session, "static.manage"))) return true;
	Pack_Reply(resp, 403, NULL, false, "static permission denied");
	return false;
}

static bool StaticPack_Respond(const char* path, XS_RequestObject req, XS_ResponseObject resp)
{
	return StaticArtifacts_Respond(&StaticPack.artifacts, path, req, resp);
}

static const char* StaticPack_RunJob(int64 target, const char* payload)
{
	return StaticPublisher_RunJob(&StaticPack, target, payload);
}

static bool StaticPack_ControlJob(xvalue* session)
{
	return Content_PackHasPermission(session, "static.generate") || Content_PackHasPermission(session, "static.manage");
}

#ifdef XADMIN_CAP_CONTENT_ACCESS
bool StaticPack_QueueAccess(sqlite3* db, int64 target)
{
	return db == StaticPack.db && StaticPublisher_QueueAccess(&StaticPack, target);
}

static void StaticPack_RefreshAccess(int64 now)
{
	StaticPublisher_RefreshAccess(&StaticPack, now);
}
#endif

bool StaticPack_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	if (!StaticPublisher_Start(&StaticPack, db, handle, xid) || !StaticRules_Start(db) || !StaticJobs_Start(db) ||
		!StaticLegacy_Start(db, handle, StaticPack.artifacts.urlPrefix) || !StaticPublisher_Backfill(&StaticPack) ||
		!Content_RegisterJob("content.static.publish", StaticPack_RunJob, StaticPack_ControlJob) ||
		XAdmin_RegisterStaticResponder(handle, StaticPack_Respond) != 0) return false;
#ifdef XADMIN_CAP_CONTENT_ACCESS
	if (XAdmin_RegisterIsolatedPeriodicTask(handle, 1, StaticPack_RefreshAccess) != 0) return false;
#endif
	StaticRoutePrefix = xrtFormat("%s%s", StaticPack.artifacts.urlPrefix, StaticPack.options.outputDir);
	ContentRouteRuleProvider rules = {.package = "content.static", .type = "static", .prefix = StaticRoutePrefix,
		.capture = "id", .description = "content.static static_rule.pathPattern", .handler = StaticPack_PublicPreview,
		.snapshot = StaticRules_Snapshots, .list = StaticRules_Collect};
	if (!StaticRoutePrefix || !RouteRules_AddProvider(&rules)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_static", xid);
	XAdminMenuDecl menu = {.key = "content.static", .parent_id = Content_PackMenuParent(), .title = "静态化管理",
		.type = 1, .open_type = "_component", .href = href, .sort = 500, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void StaticPack_Ready(void)
{
	StaticLegacy_Retire();
}

void StaticPack_Stop(void)
{
	StaticLegacy_Stop();
	StaticJobs_Stop();
	StaticRules_Stop();
	StaticPublisher_Stop(&StaticPack);
	xrtFree(StaticRoutePrefix);
	StaticRoutePrefix = NULL;
}

const char* StaticPack_AfterWrite(sqlite3* db, const ContentMutation* mutation)
{
	if (db != StaticPack.db || !StaticPublisher_Invalidate(&StaticPack, mutation)) return "could not retire static artifact";
	return StaticPublisher_Enqueue(&StaticPack, mutation) ? NULL : "could not queue static publication";
}

void StaticPack_AfterCommit(sqlite3* db, const ContentMutation* mutation)
{
	if (db == StaticPack.db) StaticPublisher_AfterCommit(&StaticPack, mutation);
}

void StaticPack_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET) && StaticPack_Authorized(resp, session, "static.view"))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			StaticWorkbench, strlen(StaticWorkbench));
}

static void StaticPack_GenerateResponse(XS_RequestObject req, XS_ResponseObject resp, xvalue* session, bool admin)
{
	xvalue* input = Pack_Body(req, resp, StaticPack.options.generateBytes, "static generate request body is too large");
	if (!input) return;
	StaticPublication task = {.ruleId = ValueInt(input, "ruleId"), .targetId = ValueInt(input, "targetId"),
		.explicitPath = ValueText(input, "path"), .request = req, .session = session, .backgroundTask = true,
		.allowRestricted = admin};
	/* Anonymous generation only accepts the configured rule and public data.
	 * It cannot override the URL or create history for unknown targets. */
	if (!admin && ((task.explicitPath && *task.explicitPath) || !Content_CanReadPublic(task.targetId, NULL, NULL))) {
		xrtValueRelease(input);
		Pack_Reply(resp, 200, NULL, false, "content item not found or not publishable");
		return;
	}
	StaticPublicationResult result;
	bool ok = StaticPublisher_Generate(&StaticPack, &task, &result);
	xvalue* reply = ValueObject();
	bool fields = reply && ValueSetInt(reply, "taskId", result.taskId) && ValueSetInt(reply, "backgroundTaskId", result.backgroundTaskId) &&
		ValueSetBool(reply, "queued", result.backgroundTaskId > 0) && (!ok || ValueSetText(reply, "path", result.path));
	xrtFree(result.path);
	xrtValueRelease(input);
	Pack_Reply(resp, 200, reply, ok && fields, ok && fields ? "generated" : result.error ? result.error : "static generation failed");
}

void StaticPack_Generate(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	if (StaticPack_Authorized(resp, session, "static.generate")) StaticPack_GenerateResponse(req, resp, session, true);
}

void StaticPack_PublicGenerate(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	StaticPack_GenerateResponse(req, resp, NULL, false);
}
