/* xAdmin / xs3 —— 应用入口。
 * dev/v1 是只读基线；原有业务处理代码放在 route_http，界面原样复用。
 * 目前接入：前后台身份、权限管理、菜单、日志、配置读取/编辑与设置文件管理，表单引擎，重载工具、调试跟踪与入口生成。
 * 完整迁移范围与未接入项见 docs/migration.md。
 */
#define XADMIN_WITH_SMTP 1
#include <xsbase.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "modules/value_util.h"
#include "modules/util.h"
#include "modules/multipart.h" /* http.h 的 multipart ABI 包装依赖，须在前 */
static xstrview XA_CORSOrigin(XS_HttpReq* raw);
#include "modules/http_io.h"
#include "modules/http.h"
#include "modules/define.h"
#include "modules/global_config.h"
#include "modules/router.h"
#include "modules/state.h"
#include "modules/resource.h"
#include "modules/database.h"
#include "src/identity/identifier.c"
#include "src/storage/identity_migration.c"
#include "modules/page.h"
#include "modules/template.h"
static bool XA_SessionRevokeAccount(int64 account,const char* keep_sid);
static void PluginChannel_Revoke(const char* sid,int64 account,const char* keep_sid);
static void XA_SessionMaintenance(void);
static bool XA_MFAValidSession(bool admin,int64 owner,int64 version,int64 verified);
static bool XA_MFARecent(const char* realm,xvalue* session);
#include "modules/session.h"
#include "modules/guard.h"
#include "modules/auth.h"
#include "modules/member.h"
#include "modules/member_auth.h"
#include "src/identity/common.c"
#include "src/sms/registry.c"
#include "src/identity/config.c"
#include "src/sms/config.c"
#include "src/net/https.c"
#include "src/sms/http.c"
#include "src/sms/service.c"
#include "src/sms/providers.c"
#include "src/storage/identity_auth.c"
static bool XA_SecurityClose(int64 owner,const char* resolution,const char* admin,const char* reason);
#include "src/identity/password.c"
#include "src/identity/mfa.c"
#include "src/identity/session.c"
#include "modules/notify.h"
#include "modules/attachment.h"
static bool Logs_RunScheduledCleanup(sqlite3* db, str* message);
#include "modules/sched.h"
#include "modules/standalone_page.h"
#if XADMIN_WITH_SMTP
#include "modules/mail.h"
#endif
#include "modules/menu.h"
#include "modules/logs.h"
#include "modules/option.h"
#include "modules/form.h"
#include "modules/plugin_host.h"
#include "src/storage/balance_service.c"
#include "src/storage/attachment_purchase.c"
#include "modules/content.h"
#include "modules/content_generator.h"
#include "modules/install.h"
#include "src/identity/delivery.c"
#include "src/identity/challenge.c"
#include "src/identity/security_questions.c"
#include "src/api/v1/challenge.c"
#include "src/identity/oauth.c"
#include "src/api/v1/oauth.c"
#include "src/identity/application.c"
#include "src/api/v1/application.c"
#include "src/site/assetlinks.c"
#include "src/api/v1/mfa.c"
enum XAdminStartupPhase {
	XA_START_NONE, XA_START_SESSION, XA_START_AUTH, XA_START_STANDALONE,
	XA_START_MENU, XA_START_LOGS, XA_START_FORM, XA_START_PLUGINS
};
static enum XAdminStartupPhase G_StartupPhase;
#include "route_http/index.h"
#include "route_http/login.h"
#include "route_http/table.h"
#include "route_http/auth.h"
#include "route_http/member.h"
#include "route_http/api.h"
#include "src/api/v1/identity_admin.c"
#include "src/api/v1/security_questions.c"
#include "route_http/notify.h"
#include "route_http/attachment.h"
#include "route_http/attachment_api.h"
#include "route_http/sched.h"
#include "route_http/standalone_page.h"
#if XADMIN_WITH_SMTP
#include "route_http/mail.h"
#endif
#include "route_http/menu.h"
#include "route_http/logs.h"
#include "route_http/tool_reload.h"
#include "route_http/trace.h"
#include "route_http/option_tool.h"
#include "route_http/form.h"
#include "route_http/option.h"
#include "route_http/option_file.h"
#include "route_http/plugin.h"
#include "route_http/content.h"
#include "route_http/brand.h"
#include "route.h"
#include "modules/protocol.h"


/* 必需扩展库探测（xs 契约 API xsExtensionEnabled，注册名=构建参数名）：
 * 缺失即拒启，报错到日志——避免运行中期才在功能点炸出难定位的符号错误。 */
static bool XAdmin_RequireExtensions(void)
{
	static const char* required[] = {
		"sqlite",                    /* 主库 */
		"xjwt", "xoauth2",           /* 通用会员身份服务 */
#if XADMIN_WITH_SMTP
		"xsmtp",                     /* 邮件发送/队列 */
#endif
		"md4c",                      /* 内容系统 markdown 渲染 */
	};
	size_t i;
	for (i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
		if (!xsExtensionEnabled(required[i])) {
			printf("[xadmin][error] required xs extension missing: %s\n", required[i]);
			return false;
		}
	}
	return true;
}

/* 业务段启动：DB 打开/迁移 + 会话/路由/模块/插件全链。正常启动与安装向导
 * 完成后共用（向导在请求线程内调用，G_RequestLock 已序列化）。 */
static bool XAdmin_BusinessStart(const XS_HostInfo* host)
{
	if (!XAdmin_RequireExtensions()) return false;
	if (!DB_Init()) { printf("[xadmin][error] business start: DB_Init failed\n"); return false; }
	if (!DB_MigrateTimeUnits()) { printf("[xadmin][error] business start: DB_MigrateTimeUnits failed\n"); return false; }
	{
		char* backup = xrtPathJoin(DBPath, "identity-before-v1.db");
		bool migrated = backup && XA_IdentityMigrate(G_DB, backup);
		xrtFree(backup);
		if (!migrated) { printf("[xadmin][error] business start: identity migration failed\n"); return false; }
	}
	if (!DB_EnsureUrisColumns()) return false;
	if (!DB_EnsurePluginResourceIndex()) { printf("[xadmin][error] business start: plugin resource index failed\n"); return false; }
	if (!XA_ConfigInit() || !XA_MigrateComponent("auth",XA_AuthSchema1) || !XA_KeyInit()) {
		printf("[xadmin][error] identity configuration or auth storage initialization failed\n"); return false;
	}
	if (!XA_MigrateComponent("mfa",XA_MFASchema1) || !XA_MFAKeyInit()) return false;
	if (!XA_MigrateComponent("session-mode",XA_SessionModeSchema1)) return false;
	if (!XA_MigrateComponent("challenge",XA_ChallengeSchema1)) {
		printf("[xadmin][error] identity challenge storage initialization failed\n"); return false;
	}
	if (!XA_MigrateComponent("oauth",XA_OAuthSchema1) || !XA_Random(G_OAuthGeneration)) {
		printf("[xadmin][error] OAuth storage initialization failed\n"); return false;
	}
	if (!XA_MigrateComponent("security",XA_SecuritySchema1)) {
		printf("[xadmin][error] security question storage initialization failed\n"); return false;
	}
	if (!XA_MigrateComponent("application", XA_ApplicationSchema1)) {
		printf("[xadmin][error] application authorization storage initialization failed\n"); return false;
	}
	G_StartupPhase = XA_START_SESSION;
	if (!Session_Init()) { printf("[xadmin][error] business start: Session_Init failed\n"); return false; }
	Guard_Init(); RouteHTTP_Init();
	if (!RouteHTTP_Compile()) { printf("[xadmin][error] business start: RouteHTTP_Compile failed\n"); return false; }
	/* SQL 与业务缓存复用 v1。这里不执行历史数据修复/重新安装。 */
	G_StartupPhase = XA_START_AUTH;
	if (!Auth_CompileSQL()) return false;
	Member_Init(); Attachment_Init();
	G_StartupPhase = XA_START_STANDALONE;
	if (!Sched_Init()) { printf("[sched][error] initialization or recovery failed\n"); return false; }
	if (!StandalonePage_Init()) return false;
	G_StartupPhase = XA_START_MENU;
	if (!Menu_Init()) return false;
	G_StartupPhase = XA_START_LOGS;
	if (!Logs_Init()) return false;
	G_StartupPhase = XA_START_FORM;
	if (!Option_RebuildCache(NULL)) return false;
	Form_Init();
	Form_TemplateRegistryInit(); /* {{#form}} 扩展注册表，晚于全部模板编译点声明 */
	if (!Content_Init()) return false;
	if (!DB_BeginWrite()) return false;
	bool ready = Notify_Init();
#if XADMIN_WITH_SMTP
	ready = ready && Mail_Init();
#endif
	ready = ready && Menu_EnsureBuiltins();
	if (!ready) printf("[xadmin][error] notification, mail or menu init failed: %s\n", sqlite3_errmsg(G_DB));
	if (!DB_EndWrite(ready)) return false;
	G_StartupPhase = XA_START_PLUGINS;
	PluginHost_ContextInit(host);
	if (!PluginHost_Init()) return false;
	if (!Auth_SyncURIS()) return false;
	Auth_ReloadAll();
	if (!Plugin_StartPeriodic()) return false;
	if (!Sched_Start()) { printf("[sched][error] could not start scheduler\n"); return false; }
	G_Ready = true;
#if XADMIN_WITH_SMTP
	Mail_Start();
#endif
	Session_StartTimer(host);
	printf("[xadmin] ready; database=%s/main.db\n", DBPath);
	return true;
}

/* Do not enter installation mode or create new private state beside an
 * unmigrated deployment. Existing directories must be moved offline as a set. */
static bool XAdmin_CheckDataLayout(void)
{
	static const char* const legacy[] = {".xadmin-data-layout-migration.lock", "db", "forms", "install", "options", "plugin_data"};
	for (size_t i = 0; i < sizeof(legacy) / sizeof(*legacy); i++) {
		char* path = xrtPathJoin(AppPath, legacy[i]);
		if (!path) return false;
		xfileinfo info;
		bool found = xrtPathStat(path, false, &info);
		bool absent = !found && xrtErrorKind(xrtGetError()) == XERR_NOT_FOUND;
		if (!absent) printf("[xadmin][error] data layout not ready (%s); stop xs and check tools/migrate_data_layout.py\n", path);
		xrtFree(path);
		if (!absent) return false;
	}
	return true;
}

bool ServiceSwap(XS_HostInfo* host, xvalue** shared)
{
	(void)host;
	if (!G_RequestLock) return false;
	/* 安装向导可能仍在请求线程中启动调度器。 */
	xrtMutexLock(G_RequestLock);
	*shared = G_SchedHandoff ? xrtValueRetain(G_SchedHandoff) : NULL;
	xrtMutexUnlock(G_RequestLock);
	return *shared != NULL;
}

void ServiceInit(XS_HostInfo* host)
{
	char* path;
	if (!XA_SmsRegisterBuiltins()) { printf("[xadmin][error] SMS provider registration failed\n"); return; }
	G_SmsFrozen = true;
	G_RequestLock = xrtMutexCreate();
	AppPath = xrtPathParent(host->Path);
	if (!AppPath) return;
	DataPath = xrtPathJoin(AppPath, "data");
	if (!DataPath || !XAdmin_CheckDataLayout()) return;
	DBPath = AppDataPath("db");
	OptionPath = AppDataPath("options");
	if (!DBPath || !OptionPath) return;
	xvalue* shared = xsSwapTake(host);
	if (shared && ValueInt(shared, DBPath) > 0) G_SchedHandoff = shared;
	else xrtValueRelease(shared);
	path = xrtPathJoin(AppPath, "page"); G_PageRoot = xrtRootOpen(path); xrtFree(path);
	G_ErrorPageRoot = xrtRootOpen(host->Path);
	path = xrtPathJoin(AppPath, "template"); G_TemplateRoot = xrtRootOpen(path); xrtFree(path);
	G_Templates = xrtMapCreate(sizeof(xtemplate*));
	if (!G_RequestLock || !G_PageRoot || !G_TemplateRoot || !G_Templates) {
		printf("[xadmin][error] initialization failed; page/template resource missing\n");
		return;
	}
	Install_Init();
	if (G_InstallMode) {
		/* 未安装：业务段延后到向导 POST 完成（建库后在本进程内拉起） */
		printf("[xadmin] install mode; wizard serves all requests until installed\n");
		return;
	}
	if (!XAdmin_BusinessStart(host))
		printf("[xadmin][error] initialization failed; check migrated resources and data/db/main.db\n");
}

void ServiceUnit(XS_HostInfo* host)
{
	(void)host;
	G_Ready = false;
	if (G_StartupPhase >= XA_START_PLUGINS) Plugin_StopPeriodic();
#if XADMIN_WITH_SMTP
	if (G_StartupPhase >= XA_START_PLUGINS) Mail_Unit();
#endif
	if (G_StartupPhase >= XA_START_STANDALONE) Sched_Unit();
	xrtValueRelease(G_SchedHandoff);
	if (G_StartupPhase >= XA_START_PLUGINS) PluginHost_Unit();
	if (G_StartupPhase >= XA_START_FORM) { Form_Unit(); Option_Unit(); }
	if (G_StartupPhase >= XA_START_LOGS) Logs_Unit();
	if (G_StartupPhase >= XA_START_MENU) Menu_Unit();
	if (G_StartupPhase >= XA_START_STANDALONE) {
		StandalonePage_Unit(); Attachment_Unit(); Notify_Unit(); MemberAuth_Unit(); Member_Unit();
	}
	if (G_StartupPhase >= XA_START_AUTH) Auth_Unit();
	XA_OAuthUnit();
	XA_MFAKeyUnit();
	xrtSecureZero(&G_Identity,sizeof(G_Identity));
	Guard_Unit();
	if (G_StartupPhase >= XA_START_SESSION) Session_Unit();
	CacheRetireSweep();
	Template_Unit();
	Form_TemplateRegistryUnit(); /* 编译产物全部释放后再回收扩展注册表 */
	if (G_PageRoot) xrtRootClose(G_PageRoot);
	G_PageRoot = NULL;
	if (G_ErrorPageRoot) xrtRootClose(G_ErrorPageRoot);
	G_ErrorPageRoot = NULL;
	RouteHTTP_Unit();
	DB_Unit();
	xrtFree(AppPath); xrtFree(DataPath); xrtFree(DBPath); xrtFree(OptionPath);
	if (G_RequestLock) xrtMutexDestroy(G_RequestLock);
}
