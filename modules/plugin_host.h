/* 插件宿主内核（xs3 重写，参考 v1 ps_* 语义；ABI v4 冻结）。
 * 职责：扫描/路径转换/manifest 校验/配置装载、TCC 编译与代际生命周期、
 * 27 个 XAdmin_* 宿主函数（路由/菜单/权限/URI/事件/钩子/服务）、
 * plugin_resource 台账登记与回收。DB 为唯一事实源：TCC 状态随主脚本
 * 代际销毁，启动时按 plugin_runtime.enabled 重建。
 * 管理路由和 OnStart 持有 G_RequestLock。隔离周期回调仅持有实例锁。 */

#include <ctype.h>
#include <limits.h>
#define XS_PLUGIN_HOST_SIDE
#include "../plugin_sdk/xs_plugin.h"

/* multipart ABI 出口（modules/multipart.h 的插件侧包装）：
 * 视图借用请求正文缓冲，原地解码与宿主附件上传同一实现；
 * 逐字段拷贝避免 SDK 结构与内部结构布局耦合。 */
static bool XAdmin_MultipartBoundary(const char* sContentType, char* sOut, size_t iCap)
{
	return MultipartBoundary(sContentType, sOut, iCap);
}

static bool XAdmin_MultipartNext(const char* sBody, size_t iBodySize, const char* sBoundary,
	size_t iBoundaryLen, size_t* pOffset, XAdminMultipartPart* pOut)
{
	MultipartPart part;
	if (!MultipartNext(sBody, iBodySize, sBoundary, iBoundaryLen, pOffset, &part))
		return false;
	if (pOut) {
		pOut->name = part.name;
		pOut->nameLen = part.nameLen;
		pOut->filename = part.filename;
		pOut->filenameLen = part.filenameLen;
		pOut->data = part.data;
		pOut->size = part.size;
	}
	return true;
}

#define PLUGIN_MAX        32
#define PLUGIN_NAME_MAX   64
#define PLUGIN_PATH_MAX   420
#define PLUGIN_ROUTES_MAX 256 /* 生成插件（cms.article）注册 220+ 路由 */
#define PLUGIN_DYN_MAX    XADMIN_PLUGIN_DYNAMIC_ROUTE_LIMIT
#define PLUGIN_HOST_VERSION "4.6.0" /* additive SDK APIs; ABI layout stays v4 */
#define PLUGIN_EVT_MAX    128
#define PLUGIN_HOOK_MAX   128
#define PLUGIN_SVC_MAX    (32 + PLUGIN_MAX) /* reserve one feed per content model */
#define PLUGIN_HOOK_CHAIN 16
#define PLUGIN_PERIODIC_TASKS_MAX 8

typedef struct PluginPeriodicTask {
	XAdminPeriodicTaskProc proc;
	int64 interval, next;
	bool isolated;
} PluginPeriodicTask;

typedef struct PluginInstance {
	char xid[PLUGIN_NAME_MAX];
	char rootPath[PLUGIN_PATH_MAX];   /* package root of the loaded image */
	char dataPath[PLUGIN_PATH_MAX];   /* DataPath/plugin_data/<xid> */
	char dbPath[PLUGIN_PATH_MAX];     /* DBPath/plugin/<xid>/plugin.db */
	char pageDir[32];                 /* manifest resources.page，缺省 page */
	char templateDir[32];             /* manifest resources.template，缺省 template */
	char optionDir[32];               /* manifest resources.option，缺省 option */
	char staticDir[32];               /* manifest resources.static，缺省 static */
	bool allowSourceMap;              /* resources.allowSourceMap / staticAllowSourceMap */
	xvalue* manifest;                 /* plugin.json（扫描时装载，实例存续期持有） */
	xvalue* config;                   /* 扁平配置表（GLOBAL_OPTION_TABLE 借出） */
	TCCState* tcc;
	const XAdminPluginDescriptor* desc;
	void (*setGlobal)(int idx, void* ptr);
	sqlite3_int64 genRowId;
	int generation;
	int contentImage;
	int activeLeases; /* 未归还的服务租借数：>0 时代际停用不得销毁代码镜像 */
	int activeIo; /* callbacks or gate waiters pinning this generation outside the request lock */
	bool started;
	bool deferAuth, authDirty; /* 原生内容包在启动事务提交后统一刷新权限 */
	bool compiling; /* 正在编译私有候选镜像，旧版仍可处理请求 */
	bool stopping; /* unlocked channel join: reject concurrent restart/unload */
	RouteInfo* routes[PLUGIN_ROUTES_MAX]; /* xmap 扩容保持值地址稳定，删除前取出 Path */
	size_t routeCount;
	PluginPeriodicTask periodic[PLUGIN_PERIODIC_TASKS_MAX];
	size_t periodicCount;
	xmutex* periodicGate;
	int periodicPins;
	bool periodicPaused;
	XAdminStaticResponder staticResponder;
	XAdminHostContext hostContext;     /* 聚合宿主上下文（注入槽位 7；实例存续期有效） */
} PluginInstance;

static bool PluginHost_SetEnabled(PluginInstance* inst, bool bEnable, bool adminRequest);
static bool PluginHost_Reload(PluginInstance* inst, bool adminRequest);

static XAdminHostContext G_PluginHostContextTemplate; /* 宿主公共段，业务启动时填充一次 */
static xcond* G_PluginPeriodicIdle;
static xthread* G_PluginPeriodicThread;
static bool G_PluginPeriodicStop;

static PluginInstance G_Plugins[PLUGIN_MAX];
static size_t G_PluginCount;
static int G_PluginRegIdx = -1; /* 正在执行 OnStart 的实例下标，注册函数归属判定 */

typedef struct {
	char name[PLUGIN_NAME_MAX];
	XAdminEventProc proc;
	int pluginIdx; /* -1 = 空槽 */
	bool used;
} PluginEventSlot;
static PluginEventSlot G_PluginEvents[PLUGIN_EVT_MAX];

typedef struct {
	char name[PLUGIN_NAME_MAX];
	XAdminHookProc proc;
	int sort;
	int pluginIdx;
	bool used;
} PluginHookSlot;
static PluginHookSlot G_PluginHooks[PLUGIN_HOOK_MAX];

typedef struct {
	char name[PLUGIN_NAME_MAX + 16];
	int major, minor;
	int pluginIdx;
	const void* vtable;
	bool used;
} PluginServiceSlot;
static PluginServiceSlot G_PluginServices[PLUGIN_SVC_MAX];

/* GR1：租借改为堆单元——记录获取时的提供方代码镜像。
 * 提供方换代/停用后 ReleaseService 按 tcc 指针路由到退役队列，
 * 最后一个租借归还时才真正销毁镜像（v1 lease/DRAINING 语义的对齐实现）。 */
typedef struct PluginServiceLeaseCell {
	TCCState* tcc;
	struct PluginInstance* provider;
} PluginServiceLeaseCell;

#define PLUGIN_TCC_RETIRE_MAX 16
typedef struct {
	TCCState* tcc;
	int leases;
	bool used;
} PluginTccRetire;
static PluginTccRetire G_PluginTccRetired[PLUGIN_TCC_RETIRE_MAX];

/* ==================== 路径与 DB 基础 ==================== */

static PluginInstance* Plugin_Find(const char* sXid)
{
	size_t i;
	if (!sXid) return NULL;
	for (i = 0; i < G_PluginCount; i++)
		if (!strcmp(G_Plugins[i].xid, sXid)) return &G_Plugins[i];
	return NULL;
}

/* Only application composition (e.g. tests) may inject a transport. No HTTP
 * route can set an upstream URL, private CA or callback. */
typedef bool (*XAPluginHttpTransport)(void* engine, const XAHttpRequest* request,
    unsigned timeout_ms, size_t max_body, int* status, char** response);
static XAPluginHttpTransport G_PluginHttpTransport;
static int XAdmin_HttpPostJson(XAdminPluginHandle handle, XS_RequestObject req,
    const char* url, const char* bearer, const char* json, unsigned timeout_ms,
    size_t max_response, int* status, char** response)
{
    PluginInstance* inst = NULL; size_t i;
    if (!status || !response) return -1;
    *status = 0; *response = NULL;
    for (i = 0; i < G_PluginCount; i++) if (handle == &G_Plugins[i]) inst = &G_Plugins[i];
    if (!inst || !inst->started || G_PluginRegIdx >= 0 || !req || !req->raw ||
        timeout_ms < 100 || timeout_ms > 60000 || !max_response || max_response > 1048576 ||
        !bearer || !*bearer || strlen(bearer) > 1000) return -1;
    XAHttpRequest request = {0}; char authorization[1025];
    snprintf(authorization, sizeof(authorization), "Bearer %s", bearer);
    bool ok = XA_HttpsHttpBody(&request, url, "application/json", json) &&
        XA_HttpsHttpHeader(&request, "Authorization", authorization);
    xrtSecureZero(authorization, sizeof(authorization));
    if (!ok) { XA_HttpsHttpUnit(&request); return -1; }
    void* engine = req->raw->server->Engine;
    XAPluginHttpTransport transport = G_PluginHttpTransport;
    XAdminDeadline deadline = XAdmin_DeadlineAfterMs(timeout_ms);
    inst->activeIo++;
    xrtMutexUnlock(G_RequestLock);
    ok = transport ? transport(engine, &request, timeout_ms, max_response, status, response) :
        XA_HttpsHttp(engine, NULL, &request, timeout_ms, max_response, status, response);
    xrtMutexLock(G_RequestLock);
    inst->activeIo--;
    XA_HttpsHttpUnit(&request);
    if (!ok || !*response || strlen(*response) > max_response) {
        if (*response) xrtSecureZero(*response, strlen(*response));
        xrtFree(*response); *response = NULL; *status = 0;
        return !XAdmin_DeadlineRemainingMs(deadline) ? -2 : -1;
    }
    return 0;
}
static int XAdmin_MemberContactStatus(xvalue* session)
{
    sqlite3_stmt* stmt = NULL; int result = -1;
    if (!session || ValueInt(session, "id") <= 0) return -1;
    if (sqlite3_prepare_v2(G_DB, "SELECT phone_verified_at,email_verified_at FROM member WHERE id=? AND status=1 AND isDelete=0", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, ValueInt(session, "id"));
        if (sqlite3_step(stmt) == SQLITE_ROW) result =
            (sqlite3_column_int64(stmt, 0) > 0 ? 1 : 0) | (sqlite3_column_int64(stmt, 1) > 0 ? 2 : 0);
    }
    sqlite3_finalize(stmt); return result;
}
static const char* XAdmin_AdminCSRFToken(xvalue* session)
{
    if (!session || ValueInt(session, "id") <= 0) return NULL;
    const char* token = ValueText(session, "_pluginCSRF");
    if (!XA_IsHex(token, 64)) {
        char value[65];
        if (!XA_Random(value) || !ValueSetText(session, "_pluginCSRF", value)) return NULL;
        token = ValueText(session, "_pluginCSRF");
    }
    return token;
}
static bool XAdmin_CheckAdminCSRF(XS_RequestObject req, xvalue* session)
{
    if (!req || !req->raw || !req->raw->head || !session) return false;
    bool bad = false; const xhttpfield* field = XA_Header(req, "X-CSRF-Token", &bad);
    const char* token = ValueText(session, "_pluginCSRF");
    return req && XA_SameOrigin(req) && !bad && field && field->Value.Size == 64 &&
        XA_IsHex(token, 64) && xrtConstTimeEqual(field->Value.Data, token, 64);
}

bool XAdmin_AdminSessionHasGrant(xvalue* session, int auth_id)
{
	return auth_id > 0 && xrtValueType(session) == XVALUE_OBJECT &&
		Auth_DBRoleGetAccess(ValueInt(session, "roleID"), auth_id, NULL);
}

#include "../src/net/plugin_async.c"
#include "../src/net/plugin_stream.c"
#include "../src/net/plugin_channel.c"

static bool Plugin_XidValid(const char* sXid)
{
	size_t i, len;
	if (!sXid || !(len = strlen(sXid)) || len >= PLUGIN_NAME_MAX) return false;
	if (!(isalnum((unsigned char)sXid[0]))) return false;
	for (i = 0; i < len; i++)
		if (!(isalnum((unsigned char)sXid[i]) || sXid[i] == '-' || sXid[i] == '_' || sXid[i] == '.'))
			return false;
	return true;
}

/* ==================== 插件资源体系（v1 ps_resource 对齐） ==================== */

static bool PluginContent_IsManaged(const xvalue* manifest);
static PluginInstance* Plugin_Caller(void); /* 定义在本文件后段（注册归属判定） */

#define PLUGIN_STATIC_PREFIX "/plugin-static/"
#define PLUGIN_STATIC_MAX_FILE_SIZE (16u * 1024u * 1024u)

/* 相对资源路径安全检查：拒绝绝对路径、盘符冒号、..、百分号、反斜杠与控制字符。 */
static bool Plugin_ResourceIsSafeRelativePath(const char* sRelPath)
{
	const char* p;
	if (!sRelPath || !sRelPath[0]) return false;
	if (sRelPath[0] == '/' || sRelPath[0] == '\\') return false;
	if (strchr(sRelPath, ':')) return false;
	if (strstr(sRelPath, "..")) return false;
	if (strchr(sRelPath, '%')) return false;
	for (p = sRelPath; *p; p++)
		if (*p == '\\' || ((unsigned char)*p) < 32) return false;
	return true;
}

/* manifest resources.<dir> 装载校验：不合法配置回退约定目录名。 */
static const char* Plugin_ResourceDirName(const xvalue* resources, const char* name)
{
	const char* dir = XA_Text(resources, name, 31);
	return Plugin_ResourceIsSafeRelativePath(dir) ? dir : name;
}

static int Plugin_AsciiLower(int ch)
{
	if (ch >= 'A' && ch <= 'Z') return ch + ('a' - 'A');
	return ch;
}

static bool Plugin_ExtEquals(const char* sLeft, const char* sRight)
{
	if (!sLeft || !sRight) return false;
	while (*sLeft && *sRight) {
		if (Plugin_AsciiLower((unsigned char)*sLeft) != Plugin_AsciiLower((unsigned char)*sRight)) return false;
		sLeft++; sRight++;
	}
	return (*sLeft == '\0') && (*sRight == '\0');
}

/* /plugin-static/ MIME 白名单（与 v1 一致的 17 类扩展名）。 */
static const char* Plugin_StaticMimeByPath(const char* sPath)
{
	const char* sExt;
	if (!sPath) return NULL;
	sExt = strrchr(sPath, '.');
	if (!sExt) return NULL;
	if (Plugin_ExtEquals(sExt, ".css")) return "text/css; charset=utf-8";
	if (Plugin_ExtEquals(sExt, ".html") || Plugin_ExtEquals(sExt, ".htm")) return "text/html; charset=utf-8";
	if (Plugin_ExtEquals(sExt, ".js") || Plugin_ExtEquals(sExt, ".mjs")) return "application/javascript; charset=utf-8";
	if (Plugin_ExtEquals(sExt, ".svg")) return "image/svg+xml";
	if (Plugin_ExtEquals(sExt, ".png")) return "image/png";
	if (Plugin_ExtEquals(sExt, ".jpg") || Plugin_ExtEquals(sExt, ".jpeg")) return "image/jpeg";
	if (Plugin_ExtEquals(sExt, ".gif")) return "image/gif";
	if (Plugin_ExtEquals(sExt, ".webp")) return "image/webp";
	if (Plugin_ExtEquals(sExt, ".ico")) return "image/x-icon";
	if (Plugin_ExtEquals(sExt, ".woff")) return "font/woff";
	if (Plugin_ExtEquals(sExt, ".woff2")) return "font/woff2";
	if (Plugin_ExtEquals(sExt, ".ttf")) return "font/ttf";
	if (Plugin_ExtEquals(sExt, ".eot")) return "application/vnd.ms-fontobject";
	if (Plugin_ExtEquals(sExt, ".map")) return "application/json; charset=utf-8";
	return NULL;
}

static bool Plugin_IsSourceMapPath(const char* sPath)
{
	const char* sExt = sPath ? strrchr(sPath, '.') : NULL;
	return Plugin_ExtEquals(sExt, ".map");
}

/* 文件名段含 >=8 位连续十六进制（可被 .-_ 分隔）视为内容寻址版本文件，
 * 可用 immutable 长缓存；否则 no-cache。 */
static bool Plugin_StaticLooksVersioned(const char* sRelPath)
{
	const char* sExt; const char* sDot; const char* p; int iHex = 0;
	if (!sRelPath) return false;
	sExt = strrchr(sRelPath, '.');
	if (!sExt) return false;
	sDot = sExt;
	while (sDot > sRelPath && sDot[-1] != '/') sDot--;
	for (p = sDot; p < sExt; p++) {
		if (*p == '.' || *p == '-' || *p == '_') { iHex = 0; continue; }
		if (((*p >= '0') && (*p <= '9')) || ((*p >= 'a') && (*p <= 'f')) || ((*p >= 'A') && (*p <= 'F'))) {
			if (++iHex >= 8) return true;
		} else {
			iHex = 0;
		}
	}
	return false;
}

/* ETag/Last-Modified/Cache-Control 响应头（v1 "p-mtime-size" 语义）。 */
static char* Plugin_StaticBuildHeader(const char* sContentType, const xfileinfo* info, const char* sRelPath)
{
	char modified[32];
	const char* modifiedText = "Thu, 01 Jan 1970 00:00:00 GMT";
	if (info->Modified > 0 && xrtTimeWriteHTTPDate(modified, sizeof(modified), info->Modified) < sizeof(modified))
		modifiedText = modified;
	const char* sCacheControl = Plugin_StaticLooksVersioned(sRelPath)
		? "public, max-age=31536000, immutable"
		: "no-cache";
	return xrtFormat(
		"Content-Type: %s\r\nCache-Control: %s\r\nETag: \"p-%lld-%llu\"\r\nLast-Modified: %s\r\n",
		sContentType ? sContentType : "application/octet-stream",
		sCacheControl,
		(long long)info->Changed,
		(unsigned long long)info->Size,
		modifiedText);
}

static void Plugin_ReplyStatic404(XS_ResponseObject objResp)
{
	xsHttpReplyAuto(objResp, 404, HTTP_CT_HTML, "<h1>404</h1>", 0);
}

static bool Plugin_StaticCanonicalSegments(const char* path)
{
	for (const char* segment = path; *segment;) {
		const char* end = strchr(segment, '/');
		if (!end) end = segment + strlen(segment);
		if (end == segment || end[-1] == '.' || end[-1] == ' ') return false;
		if (!*end) return true;
		segment = end + 1;
	}
	return false;
}

/* Pin the running generation while waiting for its private state. Callers
 * enter and leave with G_RequestLock held so host SDK state stays serialized. */
static void Plugin_LockPeriodicGate(PluginInstance* inst)
{
	inst->activeIo++;
	inst->periodicPins++;
	if (xrtMutexTryLock(inst->periodicGate)) return;
	xrtMutexUnlock(G_RequestLock);
	xrtMutexLock(inst->periodicGate);
	xrtMutexLock(G_RequestLock);
}

static void Plugin_UnlockPeriodicGate(PluginInstance* inst)
{
	xrtMutexUnlock(inst->periodicGate);
	inst->activeIo--;
	inst->periodicPins--;
	if (inst->periodicPaused) xrtCondBroadcast(G_PluginPeriodicIdle);
}

/* /plugin-static/<xid>/<相对路径> 静态文件服务：仅 GET/HEAD，仅已启动插件，
 * MIME 白名单，sourcemap 门控，16MB 上限；前缀命中后一律自行应答。 */
static bool Plugin_TryServeStatic(const char* sPath, XAdminRequest* req)
{
	const char* sCursor; const char* sSlash; const char* sRelPath; const char* sMime;
	char sXid[PLUGIN_NAME_MAX]; size_t iXidLen; PluginInstance* inst;
	char* sFilePath;
	if (!sPath || strncmp(sPath, PLUGIN_STATIC_PREFIX, strlen(PLUGIN_STATIC_PREFIX)) != 0) return false;
	if (xsReqMethodID(req) != XHTTP_METHOD_GET && xsReqMethodID(req) != XHTTP_METHOD_HEAD) {
		Plugin_ReplyStatic404(req);
		return true;
	}
	sCursor = sPath + strlen(PLUGIN_STATIC_PREFIX);
	sSlash = strchr(sCursor, '/');
	if (!sSlash) { Plugin_ReplyStatic404(req); return true; }
	iXidLen = (size_t)(sSlash - sCursor);
	if (iXidLen == 0 || iXidLen >= sizeof(sXid)) { Plugin_ReplyStatic404(req); return true; }
	memcpy(sXid, sCursor, iXidLen);
	sXid[iXidLen] = '\0';
	sRelPath = sSlash + 1;
	if (!Plugin_ResourceIsSafeRelativePath(sXid) || !Plugin_ResourceIsSafeRelativePath(sRelPath)) {
		Plugin_ReplyStatic404(req);
		return true;
	}
	bool retry = false;
	inst = Plugin_Find(sXid);
resolve:
	if (!inst || !inst->started) { Plugin_ReplyStatic404(req); return true; }
	if (inst->staticResponder) {
		/* A second spelling that resolves to the same disk file must not
		 * miss the plugin's URL lookup and then fall through to that file. */
		if (!Plugin_StaticCanonicalSegments(sRelPath)) {
			Plugin_ReplyStatic404(req);
			return true;
		}
		if (inst->periodicGate) Plugin_LockPeriodicGate(inst);
		bool handled = inst->staticResponder(sRelPath, req, req);
		if (inst->periodicGate) Plugin_UnlockPeriodicGate(inst);
		if (handled) return true;
	}
	char* directory = xrtPathJoin(inst->rootPath, inst->staticDir);
	sFilePath = directory ? xrtPathJoin(directory, sRelPath) : NULL;
	xrtFree(directory);
	if (!sFilePath) { Plugin_ReplyStatic404(req); return true; }
	sMime = Plugin_StaticMimeByPath(sFilePath);
	if (!sMime || (Plugin_IsSourceMapPath(sFilePath) && !inst->allowSourceMap)) {
		xrtFree(sFilePath);
		Plugin_ReplyStatic404(req);
		return true;
	}
	const xfileoptions options = {.Flags = XFILE_READ, .Share = XFILE_SHARE_READ | XFILE_SHARE_DELETE};
	/* 仅普通静态文件可并行打开。自定义响应器不能重放，私有内容镜像需要防止换代清理。 */
	bool parallel = !retry && !inst->staticResponder && !inst->contentImage;
	sqlite3_int64 generation = inst->genRowId;
	if (parallel) xrtMutexUnlock(G_RequestLock);
	xfile file = xrtFileOpen(sFilePath, &options);
	xrtFree(sFilePath);
	xfileinfo info;
	char* header = file && xrtFileStat(file, &info) && info.Type == XFILE_TYPE_FILE &&
		info.Size <= PLUGIN_STATIC_MAX_FILE_SIZE ? Plugin_StaticBuildHeader(sMime, &info, sRelPath) : NULL;
	if (parallel) {
		xrtMutexLock(G_RequestLock);
		/* 换代后丢弃旧文件，在锁内按当前目录和清单重新解析一次。 */
		inst = Plugin_Find(sXid);
		if (!inst || !inst->started || inst->genRowId != generation) {
			if (file) xrtClose(file);
			xrtFree(header);
			retry = true;
			goto resolve;
		}
	}
	bool queued = header && XAdmin_ReplyStaticFile(req, file, (size_t)info.Size, header) == 0;
	xrtFree(header);
	if (!queued) {
		if (file) xrtClose(file);
		Plugin_ReplyStatic404(req);
	}
	return true;
}

/* ---- 资源 ABI（插件侧 SDK 函数） ---- */

static PluginInstance* Plugin_ResourceResolve(XAdminPluginHandle plugin_handle)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	return (inst && inst->started) ? inst : NULL;
}

int XAdmin_LoadPluginPage(XAdminPluginHandle plugin_handle, XS_ResponseObject objResp, int iCode, const char* sHeader, const char* sPage)
{
	PluginInstance* inst = Plugin_ResourceResolve(plugin_handle);
	size_t iSize = 0;
	if (!inst || !objResp || !sPage) return 0;
	if (!Plugin_ResourceIsSafeRelativePath(sPage)) {
		Plugin_ReplyStatic404(objResp);
		return 1;
	}
	xstrview parts[] = {xrtStrView(inst->rootPath), xrtStrView(inst->pageDir), xrtStrView(sPage)};
	char* path = xrtPathBuild(parts, 3, XPATH_NATIVE);
	bytes data = path ? xrtFileReadAllLimit(path, PLUGIN_STATIC_MAX_FILE_SIZE, &iSize) : NULL;
	xrtFree(path);
	if (!data) {
		Plugin_ReplyStatic404(objResp);
		return 1;
	}
	xsHttpReplyAuto(objResp, iCode, sHeader ? sHeader : HTTP_CT_HTML, data, iSize);
	xrtFree(data);
	return 1;
}

xtemplate* XAdmin_CompilePluginTemplate(xstrview source)
{
	return Template_CompileSource(source);
}

xtemplate* XAdmin_CompilePluginTemplateWith(xstrview source, const xtemplateextension* extension)
{
	if (!extension || extension->Drop) return NULL;
	xtemplateextension extensions[] = {G_FormTemplateExtension, *extension};
	xtemplateregistry* registry = xrtTemplateRegistryCreate(extensions, 2);
	if (!registry) return NULL;
	xtemplateconfig config;
	xrtTemplateConfigInit(&config);
	config.Open = XRT_STR_LITERAL("{{");
	config.Close = XRT_STR_LITERAL("}}");
	config.Registry = registry;
	xtemplate* page = xrtTemplateCompileConfig(source, &config);
	xrtTemplateRegistryRelease(registry);
	return page;
}

char* XAdmin_RenderPluginTemplate(XAdminPluginHandle plugin_handle, const char* sTemplate, xvalue* tblData, size_t* pRetSize, char** psError)
{
	PluginInstance* inst = Plugin_ResourceResolve(plugin_handle);
	char* sDir; char* sFilePath; char* sSource; size_t iLen = 0; char* sOutput;
	xtemplate* compiled;
	if (psError) *psError = NULL;
	if (pRetSize) *pRetSize = 0;
	if (!inst || !sTemplate || !sTemplate[0] || !Plugin_ResourceIsSafeRelativePath(sTemplate)) {
		if (psError) *psError = xrtStrDup("template name required");
		return NULL;
	}
	sDir = xrtPathJoin(inst->rootPath, inst->templateDir);
	sFilePath = sDir ? xrtPathJoin(sDir, sTemplate) : NULL;
	sSource = sFilePath ? (char*)xrtFileReadAll(sFilePath, &iLen) : NULL;
	if (sSource) {
		compiled = XAdmin_CompilePluginTemplate(xrtStrViewN(sSource, iLen));
		xrtFree(sSource);
		if (!compiled) {
			if (psError) *psError = xrtFormat("plugin template parse failed: %s", sTemplate);
			xrtFree(sFilePath); xrtFree(sDir);
			return NULL;
		}
		sOutput = xrtTemplateRender(compiled, tblData, pRetSize);
		xrtTemplateRelease(compiled);
		xrtFree(sFilePath); xrtFree(sDir);
		if (!sOutput && psError) *psError = xrtFormat("plugin template render failed: %s", sTemplate);
		return sOutput;
	}
	xrtFree(sFilePath); xrtFree(sDir);
	/* v1 回退：插件目录无此模板时走全局模板引擎 */
	sOutput = MakePageWithTemplate(sTemplate, tblData, pRetSize);
	if (!sOutput && psError) *psError = xrtStrDup("template render failed");
	return sOutput;
}

/* 选项装载：数据目录覆盖（data/plugin_data/<xid>/option/）优先，其次包内 option 目录。 */
static xvalue* Plugin_OptionLoad(PluginInstance* inst, const char* sFileName)
{
	char* sDir; char* sPath; xvalue* tbl;
	sDir = xrtPathJoin(inst->dataPath, "option");
	sPath = sDir ? xrtPathJoin(sDir, sFileName) : NULL;
	if (sPath && xrtPathExists(sPath)) {
		tbl = JsonParseFile(sPath);
		xrtFree(sPath); xrtFree(sDir);
		return tbl;
	}
	xrtFree(sPath); xrtFree(sDir);
	sDir = xrtPathJoin(inst->rootPath, inst->optionDir);
	sPath = sDir ? xrtPathJoin(sDir, sFileName) : NULL;
	tbl = sPath ? JsonParseFile(sPath) : NULL;
	xrtFree(sPath); xrtFree(sDir);
	return tbl;
}

xvalue* XAdmin_PluginOptionLoad(XAdminPluginHandle plugin_handle, const char* sFileName)
{
	PluginInstance* inst = Plugin_ResourceResolve(plugin_handle);
	if (!inst || !Plugin_ResourceIsSafeRelativePath(sFileName)) return NULL;
	return Plugin_OptionLoad(inst, sFileName);
}

/* 选项保存：读现有结构（含数据目录覆盖），按 name 合并表单值进 classList[].options[].value，
 * 原子写入数据目录覆盖文件。 */
int XAdmin_PluginOptionSave(XAdminPluginHandle plugin_handle, const char* sFileName, xvalue* tblForm)
{
	PluginInstance* inst = Plugin_ResourceResolve(plugin_handle);
	xvalue* tblConfig; xvalue* arrClassList; char* sDir; char* sPath; bool bOk;
	if (!inst || !tblForm || !Plugin_ResourceIsSafeRelativePath(sFileName)) return -1;
	tblConfig = Plugin_OptionLoad(inst, sFileName);
	if (!tblConfig) return -1;
	arrClassList = ValueGet(tblConfig, "classList");
	if (arrClassList && xrtValueType(arrClassList) == XVALUE_ARRAY) {
		uint32 i, j;
		for (i = 0; i < ValueCount(arrClassList); i++) {
			xvalue* tblClass = xrtValueArrayGet(arrClassList, i);
			xvalue* arrOptions;
			if (!tblClass || xrtValueType(tblClass) != XVALUE_OBJECT) continue;
			arrOptions = ValueGet(tblClass, "options");
			if (!arrOptions || xrtValueType(arrOptions) != XVALUE_ARRAY) continue;
			for (j = 0; j < ValueCount(arrOptions); j++) {
				xvalue* tblOpt = xrtValueArrayGet(arrOptions, j);
				str sName; xvalue* varNew;
				if (!tblOpt || xrtValueType(tblOpt) != XVALUE_OBJECT) continue;
				sName = ValueText(tblOpt, "name");
				if (!sName) continue;
				varNew = ValueGet(tblForm, sName);
				if (varNew) ValueSetRef(tblOpt, "value", varNew);
			}
		}
	}
	sDir = xrtPathJoin(inst->dataPath, "option");
	sPath = sDir ? xrtPathJoin(sDir, sFileName) : NULL;
	if (!sDir || !sPath) { xrtFree(sDir); xrtFree(sPath); xrtValueRelease(tblConfig); return -1; }
	xrtDirCreateAll(sDir);
	bOk = JsonWriteFile(sPath, tblConfig, true);
	xrtFree(sPath); xrtFree(sDir);
	xrtValueRelease(tblConfig);
	return bOk ? 0 : -1;
}

char* XAdmin_PluginResourcePath(XAdminPluginHandle plugin_handle, const char* sResourceDir, const char* sRelPath)
{
	PluginInstance* inst = Plugin_ResourceResolve(plugin_handle);
	if (!inst || !Plugin_ResourceIsSafeRelativePath(sResourceDir) || !Plugin_ResourceIsSafeRelativePath(sRelPath))
		return NULL;
	char* directory = xrtPathJoin(inst->rootPath, sResourceDir);
	char* path = directory ? xrtPathJoin(directory, sRelPath) : NULL;
	xrtFree(directory);
	return path;
}

char* XAdmin_ContentLegacyStaticPath(XAdminPluginHandle handle, const char* path)
{
	PluginInstance* inst = Plugin_ResourceResolve(handle);
	return inst && PluginContent_IsManaged(inst->manifest) && Plugin_ResourceIsSafeRelativePath(path) ?
		xrtFormat("%s/plugin/%s/%s/%s", AppPath, inst->xid, inst->staticDir, path) : NULL;
}

/* ---- configSchema 校验器（v1 PS_ManagerValidateConfigSchemaValue 子集：
 * type/required/properties/items/additionalProperties 递归） ---- */

static bool Plugin_ValidateConfigSchemaValue(const xvalue* schema, const xvalue* value, const char* sPath, char* err, size_t errSize);

static bool Plugin_CheckSchemaType(const xvalue* value, const char* sType, const char* sPath, char* err, size_t errSize)
{
	if (!strcmp(sType, "object")) {
		if (value && xrtValueType(value) != XVALUE_OBJECT) {
			snprintf(err, errSize, "%s: expected object", sPath);
			return false;
		}
	} else if (!strcmp(sType, "array")) {
		if (value && xrtValueType(value) != XVALUE_ARRAY) {
			snprintf(err, errSize, "%s: expected array", sPath);
			return false;
		}
	} else if (!strcmp(sType, "string")) {
		if (value && xrtValueType(value) != XVALUE_STRING) {
			snprintf(err, errSize, "%s: expected string", sPath);
			return false;
		}
	} else if (!strcmp(sType, "boolean")) {
		if (value && xrtValueType(value) != XVALUE_BOOL) {
			snprintf(err, errSize, "%s: expected boolean", sPath);
			return false;
		}
	} else if (!strcmp(sType, "number")) {
		if (value && xrtValueType(value) != XVALUE_INT && xrtValueType(value) != XVALUE_FLOAT) {
			snprintf(err, errSize, "%s: expected number", sPath);
			return false;
		}
	} else if (!strcmp(sType, "integer")) {
		if (value && xrtValueType(value) != XVALUE_INT) {
			snprintf(err, errSize, "%s: expected integer", sPath);
			return false;
		}
	} else if (!strcmp(sType, "null")) {
		if (value && xrtValueType(value) != XVALUE_NULL) {
			snprintf(err, errSize, "%s: expected null", sPath);
			return false;
		}
	}
	return true;
}

static bool Plugin_ValidateConfigSchemaValue(const xvalue* schema, const xvalue* value, const char* sPath, char* err, size_t errSize)
{
	xvalue* type; xvalue* properties; xvalue* required; xvalue* items; xvalue* additional;
	if (!schema || xrtValueType(schema) != XVALUE_OBJECT) return true;
	type = ValueGet(schema, "type");
	if (type && xrtValueType(type) == XVALUE_STRING) {
		if (!Plugin_CheckSchemaType(value, ValueTextOf(type), sPath, err, errSize)) return false;
	}
	if (value && xrtValueType(value) == XVALUE_OBJECT) {
		properties = ValueGet(schema, "properties");
		required = ValueGet(schema, "required");
		additional = ValueGet(schema, "additionalProperties");
		if (properties && xrtValueType(properties) == XVALUE_OBJECT) {
			xvalueiter it = {0}; xvaluekey key;
			if (required && xrtValueType(required) == XVALUE_ARRAY) {
				uint32 i;
				for (i = 0; i < ValueCount(required); i++) {
					str need = ValueTextOf(xrtValueArrayGet(required, i));
					if (need && !ValueGet(value, need)) {
						snprintf(err, errSize, "%s.%s: required", sPath, need);
						return false;
					}
				}
			}
			if (additional && xrtValueType(additional) == XVALUE_BOOL && !ValueBoolOf(additional)) {
				if (xrtValueIterBegin((xvalue*)value, &it)) {
					while (xrtValueIterNext(&it, &key) != NULL) {
						if (key.Type == XVALUE_KEY_STRING && !ValueGet(properties, key.String.Data)) {
							snprintf(err, errSize, "%s.%s: additional property not allowed", sPath, key.String.Data);
							xrtValueIterEnd(&it);
							return false;
						}
					}
					xrtValueIterEnd(&it);
				}
			}
			if (xrtValueIterBegin((xvalue*)value, &it)) {
				while (xrtValueIterNext(&it, &key) != NULL) {
					if (key.Type == XVALUE_KEY_STRING) {
						xvalue* sub = ValueGet(properties, key.String.Data);
						char subPath[160];
						if (sub) {
							snprintf(subPath, sizeof(subPath), "%s.%s", sPath, key.String.Data);
							if (!Plugin_ValidateConfigSchemaValue(sub, ValueGet(value, key.String.Data), subPath, err, errSize)) {
								xrtValueIterEnd(&it);
								return false;
							}
						}
					}
				}
				xrtValueIterEnd(&it);
			}
		}
	}
	if (value && xrtValueType(value) == XVALUE_ARRAY) {
		items = ValueGet(schema, "items");
		if (items && xrtValueType(items) == XVALUE_OBJECT) {
			uint32 i;
			char itemPath[160];
			for (i = 0; i < ValueCount(value); i++) {
				snprintf(itemPath, sizeof(itemPath), "%s[%u]", sPath, i);
				if (!Plugin_ValidateConfigSchemaValue(items, xrtValueArrayGet(value, i), itemPath, err, errSize))
					return false;
			}
		}
	}
	return true;
}

/* 按实例 manifest 的 configSchema 声明装载校验 schema；无文件返回 NULL。 */
static xvalue* Plugin_LoadConfigSchema(PluginInstance* inst)
{
	str sFile = ValueText(inst->manifest, "configSchema");
	char* path;
	xvalue* schema;
	if (!sFile || !sFile[0]) sFile = "config.schema.json";
	if (!Plugin_ResourceIsSafeRelativePath(sFile)) return NULL;
	path = xrtPathJoin(inst->rootPath, sFile);
	schema = path ? JsonParseFile(path) : NULL;
	xrtFree(path);
	return schema;
}

static bool Plugin_Exec(const char* sSql)
{
	return sqlite3_exec(G_DB, sSql, NULL, NULL, NULL) == SQLITE_OK;
}

static void Plugin_BindText(sqlite3_stmt* stmt, int idx, const char* text)
{
	sqlite3_bind_text(stmt, idx, text ? text : "", -1, SQLITE_STATIC);
}

static sqlite3_int64 Plugin_LastRow(void)
{
	return sqlite3_last_insert_rowid(G_DB);
}

static void Plugin_DataPaths(const char* xid, char** data, char** db)
{
	xstrview parts[] = {xrtStrView(DataPath), XRT_STR_LITERAL("plugin_data"), xrtStrView(xid)};
	*data = xrtPathBuild(parts, 3, XPATH_NATIVE);
	xstrview dbParts[] = {xrtStrView(DBPath), XRT_STR_LITERAL("plugin"), xrtStrView(xid), XRT_STR_LITERAL("plugin.db")};
	*db = xrtPathBuild(dbParts, 4, XPATH_NATIVE);
}

static bool Plugin_InitDataPaths(PluginInstance* inst, const char* xid)
{
	char* data; char* db;
	Plugin_DataPaths(xid, &data, &db);
	bool ok = data && db && strlen(data) < sizeof(inst->dataPath) && strlen(db) < sizeof(inst->dbPath);
	if (ok) {
		strcpy(inst->dataPath, data);
		strcpy(inst->dbPath, db);
	}
	xrtFree(db); xrtFree(data);
	return ok;
}

/* Rebind catalog paths after moving a deployment; do not alter plugin state. */
static void Plugin_ConvertLegacyPaths(void)
{
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT xid FROM plugin_package;", -1, &stmt, NULL) != SQLITE_OK)
		return;
	while (sqlite3_step(stmt) == SQLITE_ROW) {
		const char* sXid = (const char*)sqlite3_column_text(stmt, 0);
		if (!Plugin_XidValid(sXid) || Plugin_Find(sXid)) continue;
		char* sRoot = xrtPathJoin(AppPath, "plugin");
		char* sInstall = xrtPathJoin(sRoot, sXid);
		char* sData; char* sDb;
		Plugin_DataPaths(sXid, &sData, &sDb);
		sqlite3_stmt* update = NULL;
		if (sInstall && sqlite3_prepare_v2(G_DB, "UPDATE plugin_package SET install_path=?1 WHERE xid=?2 AND install_path IS NOT ?1", -1, &update, NULL) == SQLITE_OK) {
			Plugin_BindText(update, 1, sInstall);
			Plugin_BindText(update, 2, sXid);
			sqlite3_step(update);
		}
		sqlite3_finalize(update);
		update = NULL;
		if (sData && sDb && sqlite3_prepare_v2(G_DB, "UPDATE plugin_runtime SET data_path=?1, private_db_path=?2 WHERE xid=?3 AND (data_path IS NOT ?1 OR private_db_path IS NOT ?2)", -1, &update, NULL) == SQLITE_OK) {
			Plugin_BindText(update, 1, sData);
			Plugin_BindText(update, 2, sDb);
			Plugin_BindText(update, 3, sXid);
			sqlite3_step(update);
		}
		sqlite3_finalize(update);
		xrtFree(sDb); xrtFree(sData); xrtFree(sInstall); xrtFree(sRoot);
	}
	sqlite3_finalize(stmt);
}

/* ==================== 台账 ==================== */

static sqlite3_int64 Plugin_LedgerAdd(PluginInstance* inst, const char* sType, const char* sKey, const char* sRef, const char* sPolicy)
{
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB,
		"INSERT INTO plugin_resource (instance_id, generation, owner_scope, resource_type, resource_key, resource_ref, destroy_policy, create_time, status, xid) "
		"VALUES (NULL, ?, 'generation', ?, ?, ?, ?, ?, 'active', ?);", -1, &stmt, NULL) != SQLITE_OK)
		return 0;
	sqlite3_bind_int(stmt, 1, inst->generation);
	Plugin_BindText(stmt, 2, sType);
	Plugin_BindText(stmt, 3, sKey);
	Plugin_BindText(stmt, 4, sRef);
	Plugin_BindText(stmt, 5, sPolicy);
	sqlite3_bind_int64(stmt, 6, XAdmin_UnixNowUs());
	Plugin_BindText(stmt, 7, inst->xid);
	bool ok = DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	return ok ? Plugin_LastRow() : 0;
}

static bool Plugin_LedgerRemove(PluginInstance* inst, const char* type, const char* ref, sqlite3_int64 registration)
{
	/* 路由按登记主键注销。菜单和权限复用同一业务行时一并撤销该行的登记。 */
	const char* sql = registration
		? "UPDATE plugin_resource SET status='removed' WHERE xid=? AND generation=? AND resource_type=? AND id=? AND status='active'"
		: "UPDATE plugin_resource SET status='removed' WHERE xid=? AND generation=? AND resource_type=? AND resource_ref=? AND status='active'";
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
	Plugin_BindText(stmt, 1, inst->xid);
	sqlite3_bind_int(stmt, 2, inst->generation);
	Plugin_BindText(stmt, 3, type);
	if (registration) sqlite3_bind_int64(stmt, 4, registration);
	else Plugin_BindText(stmt, 4, ref);
	bool ok = DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	return ok;
}

static void Plugin_ReloadPermissionCaches(void)
{
	if (!G_Ready) return;
	PluginInstance* inst = Plugin_Caller();
	if (inst && inst->deferAuth) {
		inst->authDirty = true;
		return;
	}
	Auth_UpdateURIS();
	Auth_ReloadAll();
}

/* A successor can reuse a resource row while this XS host is draining.
 * Check the newer generation's ledger in the same write as removal. */
static bool Plugin_RemoveOwnedRow(PluginInstance* inst, const char* type, const char* ref)
{
	static const struct { const char* type; const char* table; } tables[] = {
		{"menu", "menu"}, {"admin_auth", "auth"}, {"member_auth", "memberAuth"},
		{"admin_auth_group", "authGroup"}, {"member_auth_group", "memberAuthGroup"},
		{"admin_uri_auth", "uris"}, {"member_uri_auth", "uris"}
	};
	const char* table = NULL;
	for (size_t i = 0; i < sizeof(tables) / sizeof(*tables); i++)
		if (!strcmp(type, tables[i].type)) { table = tables[i].table; break; }
	if (!table) return true;
	bool uri = !strcmp(table, "uris");
	/* 零行可能是新代接管，也可能是触发器跳过写入。仅在零行时复核是否仍有本代记录。 */
	for (int check = 0; check <= 1; check++) {
		char* sql = xrtFormat("%s \"%s\" %s WHERE id=CAST(?1 AS INTEGER) AND plugin_xid=?2 "
			"AND NOT EXISTS(SELECT 1 FROM plugin_resource WHERE xid=?2 AND generation>?3 "
			"AND (resource_type=?4 OR (%d AND resource_type IN('admin_uri_auth','member_uri_auth'))) "
			"AND resource_ref=?1 AND status='active')", check ? "SELECT 1 FROM" : (uri ? "DELETE FROM" : "UPDATE"), table,
			uri || check ? "" : "SET isDelete=1, updateTime=?5", uri ? 1 : 0);
		sqlite3_stmt* stmt = NULL;
		bool ok = sql && sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK;
		xrtFree(sql);
		if (!ok) return false;
		Plugin_BindText(stmt, 1, ref);
		Plugin_BindText(stmt, 2, inst->xid);
		sqlite3_bind_int(stmt, 3, inst->generation);
		Plugin_BindText(stmt, 4, type);
		if (!uri && !check) sqlite3_bind_int64(stmt, 5, XAdmin_UnixNowUs());
		ok = sqlite3_step(stmt) == SQLITE_DONE;
		sqlite3_finalize(stmt);
		if (!ok || check || sqlite3_changes(G_DB)) return ok;
	}
	return false;
}

/* 一次扫描并批量结清本代台账，路由内存只由 Plugin_RemoveRoutes 按归属释放。 */
static bool Plugin_RetireResources(PluginInstance* inst)
{
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT resource_type,resource_ref FROM plugin_resource "
		"WHERE xid=? AND generation=? AND status='active'", -1, &stmt, NULL) != SQLITE_OK) return false;
	Plugin_BindText(stmt, 1, inst->xid);
	sqlite3_bind_int(stmt, 2, inst->generation);
	int rc, count = 0;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* type = (const char*)sqlite3_column_text(stmt, 0);
		const char* ref = (const char*)sqlite3_column_text(stmt, 1);
		if (!type || !ref || (strcmp(type, "route") && !Plugin_RemoveOwnedRow(inst, type, ref))) break;
		count++;
	}
	sqlite3_finalize(stmt);
	if (rc != SQLITE_DONE || !count) return rc == SQLITE_DONE;
	if (sqlite3_prepare_v2(G_DB, "UPDATE plugin_resource SET status='removed' "
		"WHERE xid=? AND generation=? AND status='active'", -1, &stmt, NULL) != SQLITE_OK) return false;
	Plugin_BindText(stmt, 1, inst->xid);
	sqlite3_bind_int(stmt, 2, inst->generation);
	bool ok = DB_Write(stmt, true) && sqlite3_changes(G_DB) == count;
	sqlite3_finalize(stmt);
	return ok;
}

/* 释放请求锁等待通道前完成数据库操作。旧宿主退出时保留新一代的运行状态。 */
static bool Plugin_RecordStop(PluginInstance* inst, bool disable)
{
	if (!DB_BeginWrite()) return false;
	sqlite3_stmt* stmt = NULL;
	const char* sql = disable
		? "UPDATE plugin_runtime SET enabled=0,status='disabled',active_generation=0,update_time=? "
		  "WHERE xid=? AND (active_generation=0 OR active_generation=?)"
		: "UPDATE plugin_runtime SET status='disabled',active_generation=0,update_time=? WHERE xid=? AND active_generation=?";
	bool ok = sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK;
	if (ok) {
		sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs());
		Plugin_BindText(stmt, 2, inst->xid);
		sqlite3_bind_int(stmt, 3, inst->generation);
		ok = DB_Write(stmt, disable);
		sqlite3_finalize(stmt);
	}
	if (ok && inst->genRowId) {
		ok = sqlite3_prepare_v2(G_DB, "UPDATE plugin_generation SET state='stopped',stop_time=? WHERE id=?",
			-1, &stmt, NULL) == SQLITE_OK;
		if (ok) {
			sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs());
			sqlite3_bind_int64(stmt, 2, inst->genRowId);
			ok = DB_Write(stmt, true);
			sqlite3_finalize(stmt);
		}
	}
	return DB_EndWrite(ok && Plugin_RetireResources(inst));
}

static void Plugin_CleanupResources(PluginInstance* inst)
{
	inst->periodicCount = 0;
	if (inst->periodicGate) xrtMutexDestroy(inst->periodicGate);
	inst->periodicGate = NULL;
	inst->staticResponder = NULL;
	/* 事件/钩子/服务：按归属清空内存槽 */
	{
		int i;
		for (i = 0; i < PLUGIN_EVT_MAX; i++)
			if (G_PluginEvents[i].used && !strcmp(G_Plugins[G_PluginEvents[i].pluginIdx].xid, inst->xid))
				G_PluginEvents[i].used = false;
		for (i = 0; i < PLUGIN_HOOK_MAX; i++)
			if (G_PluginHooks[i].used && !strcmp(G_Plugins[G_PluginHooks[i].pluginIdx].xid, inst->xid))
				G_PluginHooks[i].used = false;
		for (i = 0; i < PLUGIN_SVC_MAX; i++)
			if (G_PluginServices[i].used && !strcmp(G_Plugins[G_PluginServices[i].pluginIdx].xid, inst->xid))
				G_PluginServices[i].used = false;
	}
}

/* ==================== ABI：路由/菜单/权限/URI ==================== */

static PluginInstance* Plugin_Caller(void)
{
	if (G_PluginRegIdx < 0 || (size_t)G_PluginRegIdx >= G_PluginCount) return NULL;
	if (!G_Plugins[G_PluginRegIdx].started) return NULL;
	return &G_Plugins[G_PluginRegIdx];
}

int XAdmin_RegisterStaticResponder(XAdminPluginHandle handle, XAdminStaticResponder respond)
{
	PluginInstance* inst = Plugin_Caller();
	if (!inst || handle != inst || !respond || inst->staticResponder) return -1;
	inst->staticResponder = respond;
	return 0;
}

/* 默认权限只取当前路径。显式配置优先，首次登记写入基础权限。 */
static bool Plugin_DefaultURI(PluginInstance* inst, RouteInfo* route)
{
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, AUTH_URI_SELECT " WHERE uri=?", -1, &stmt, NULL) != SQLITE_OK) return false;
	Plugin_BindText(stmt, 1, route->Path);
	int rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) Auth_ApplyURI(route, stmt);
	sqlite3_finalize(stmt);
	if (rc != SQLITE_DONE) return rc == SQLITE_ROW;
	if (sqlite3_prepare_v2(G_DB,
		"INSERT INTO uris (authID, uri, [desc], sort, isBackend, needAuth, needLog, keepActive, createTime, updateTime, isPersistent, namespace, plugin_xid, plugin_generation) "
		"VALUES (1, ?1, ?2, 0, ?3, 1, 0, 0, ?4, ?4, 0, 'plugin', ?2, ?5)", -1, &stmt, NULL) != SQLITE_OK) return false;
	Plugin_BindText(stmt, 1, route->Path);
	Plugin_BindText(stmt, 2, inst->xid);
	sqlite3_bind_int(stmt, 3, route->bAdmin);
	sqlite3_bind_int64(stmt, 4, XAdmin_UnixNowUs());
	sqlite3_bind_int(stmt, 5, inst->generation);
	bool ok = DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	route->AuthID = 1;
	return ok;
}

static RouteInfo* Plugin_RegisterRoute(XAdminPluginHandle plugin_handle, const XAdminRouteDecl* decl)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	RouteInfo* route;
	bool added = false;
	if (!inst || !inst->started || !decl || !decl->path || decl->path[0] != '/' || !decl->proc)
		return NULL;
	if (inst->routeCount == PLUGIN_ROUTES_MAX)
		return NULL;
	route = xrtMapGetOrAdd(G_StaticRouteTableHTTP, KeyView(decl->path), &added);
	if (!route) return NULL;
	if (!added) {
		printf("[plugin][warn] duplicate route %s from %s\n", decl->path, inst->xid);
		return NULL;
	}
	memset(route, 0, sizeof(*route));
	route->Path = xrtStrDup(decl->path);
	route->bAuth = decl->need_auth;
	route->bAdmin = decl->admin_only;
	route->AuthID = (uint32)decl->auth_id;
	route->AuthLevel = (uint32)decl->auth_level;
	route->bPluginNamedAuth = decl->need_auth && decl->auth_id > 1;
	bool fallback = decl->need_auth && decl->auth_id <= 0;
	bool ok = route->Path && DB_BeginWrite();
	if (ok) {
		if (!fallback || Plugin_DefaultURI(inst, route))
			route->Registration = Plugin_LedgerAdd(inst, "route", decl->path, decl->path, "auto_unload");
		ok = DB_EndWrite(route->Registration != 0);
	}
	if (!ok) {
		xrtFree((void*)route->Path);
		xrtMapRemove(G_StaticRouteTableHTTP, KeyView(decl->path));
		return NULL;
	}
	RouteSetMethods(route, XHTTP_METHOD_ANY, (XAdminRouteProc)decl->proc);
	route->PluginOwner = inst;
	inst->routes[inst->routeCount++] = route;
	return route;
}

int XAdmin_RegisterRoute(XAdminPluginHandle handle, const XAdminRouteDecl* decl, XAdminRouteToken* token)
{
	RouteInfo* route = Plugin_RegisterRoute(handle, decl);
	if (!route) return -1;
	if (token) *token = route->Registration;
	return 0;
}

int XAdmin_RegisterParallelReadRoute(XAdminPluginHandle handle, const XAdminRouteDecl* decl)
{
	if (!decl || !decl->path || decl->admin_only != decl->need_auth) return -1;
	const char* prefix = decl->admin_only ? "/admin/api/plugin/" : "/api/plugin/";
	if (strncmp(decl->path, prefix, strlen(prefix))) return -1;
	RouteInfo* route = Plugin_RegisterRoute(handle, decl);
	if (!route) return -1;
	route->bParallelRead = true;
	return 0;
}

int XAdmin_RegisterIsolatedWriteRoute(XAdminPluginHandle handle, const XAdminRouteDecl* decl)
{
	if (!decl || !decl->path || strncmp(decl->path, "/admin/api/plugin/", sizeof("/admin/api/plugin/") - 1) ||
		!decl->need_auth || !decl->admin_only) return -1;
	RouteInfo* route = Plugin_RegisterRoute(handle, decl);
	if (!route) return -1;
	route->bIsolatedWrite = true;
	return 0;
}

static void Plugin_DropStaticRoute(RouteInfo* route)
{
	const char* path = route->Path;
	xrtMapRemove(G_StaticRouteTableHTTP, KeyView(path));
	xrtFree((void*)path);
}

static bool Plugin_RemoveRouteRow(const RouteInfo* route)
{
	return route->Registration && Plugin_LedgerRemove(route->PluginOwner, "route", NULL, route->Registration);
}

/* ---- 动态（pattern 参数）路由族 ABI：cms.article slug 伪静态等场景 ---- */

int XAdmin_RouteParamCount(void)
{
	return (int)G_PluginRouteParamCount;
}

int XAdmin_RouteParam(int index, char* out_value, size_t out_cap)
{
	size_t n;
	if (index < 0 || (size_t)index >= G_PluginRouteParamCount || !out_value || !out_cap) return -1;
	n = G_PluginRouteParams[index].Size;
	if (n >= out_cap) n = out_cap - 1;
	if (n) memcpy(out_value, G_PluginRouteParams[index].Data, n);
	out_value[n] = '\0';
	return 0;
}

static bool Plugin_ValidDynamicRoute(const XAdminDynamicRouteDecl* decl)
{
	return decl && decl->pattern && decl->pattern[0] == '/' && decl->proc &&
		(!decl->method || RouteMethodsValid((xhttpmethod)decl->method));
}

static void Plugin_SetDynamicRoute(RouteInfo* route, PluginInstance* inst, const XAdminDynamicRouteDecl* decl)
{
	route->bDynamic = true;
	route->bAuth = decl->need_auth;
	route->bAdmin = decl->admin_only;
	route->AuthID = (uint32)decl->auth_id;
	route->AuthLevel = (uint32)decl->auth_level;
	route->bPutLog = decl->need_log;
	route->bActive = decl->keep_active;
	route->PluginOwner = inst;
	route->DynamicPriority = decl->priority;
	xhttpmethod methods = decl->method ? (xhttpmethod)decl->method : XHTTP_METHOD_ANY;
	RouteSetMethods(route, methods, (XAdminRouteProc)decl->proc);
}

static void Plugin_FreeDynamicRoute(const RouteInfo* route)
{
	xrtFree((void*)route->Path);
	xrtFree((void*)route->DynamicGroup);
}

int XAdmin_RegisterDynamicRoute(XAdminPluginHandle plugin_handle, const XAdminDynamicRouteDecl* decl, XAdminRouteToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	if (!inst || !inst->started || !Plugin_ValidDynamicRoute(decl)) return -1;
	size_t count = G_DynamicCount, slot = count, owned = 0;
	for (size_t i = 0; i < count; i++) {
		if (G_DynamicRoutes[i].PluginOwner == inst) owned++;
		if (!strcmp(G_DynamicRoutes[i].Path, decl->pattern)) slot = i;
	}
	bool adding = slot == count;
	if (adding ? count >= ROUTE_DYNAMIC_MAX || owned >= PLUGIN_DYN_MAX :
		G_DynamicRoutes[slot].PluginOwner != inst || G_DynamicRoutes[slot].DynamicGroup) return -1;
	RouteInfo routes[ROUTE_DYNAMIC_MAX];
	memcpy(routes, G_DynamicRoutes, count * sizeof(*routes));
	if (adding) {
		routes[count] = (RouteInfo){0};
		routes[count++].Path = xrtStrDup(decl->pattern);
		if (!routes[slot].Path) return -1;
	}
	Plugin_SetDynamicRoute(&routes[slot], inst, decl);
	xpattern* matcher = NULL;
	bool ok = RouteHTTP_BuildDynamic(routes, count, &matcher);
	if (ok && adding) {
		const char* key = decl->path ? decl->path : decl->pattern;
		ok = DB_BeginWrite();
		if (ok) {
			routes[slot].Registration = Plugin_LedgerAdd(inst, "route", key, decl->pattern, "auto_unload");
			ok = DB_EndWrite(routes[slot].Registration != 0);
		}
	}
	if (!ok) {
		xrtPatternRelease(matcher);
		if (adding) Plugin_FreeDynamicRoute(&routes[slot]);
		return -1;
	}
	RouteHTTP_InstallDynamic(routes, count, matcher);
	if (token) *token = routes[slot].Registration;
	return 0;
}

/* 令牌只用于匹配当前登记。动态路由可能因其他组替换而移动，不能保存槽地址。 */
int XAdmin_UnregisterRoute(XAdminRouteToken token)
{
	if (!token) return -1;
	for (size_t i = 0; i < G_PluginCount; i++) {
		PluginInstance* inst = &G_Plugins[i];
		for (size_t j = 0; j < inst->routeCount; j++) {
			RouteInfo* route = inst->routes[j];
			if (route->Registration != token) continue;
			if (!DB_BeginWrite() || !DB_EndWrite(Plugin_RemoveRouteRow(route))) return -1;
			Plugin_DropStaticRoute(route);
			inst->routes[j] = inst->routes[--inst->routeCount];
			return 0;
		}
	}
	for (size_t i = 0; i < G_DynamicCount; i++) {
		RouteInfo* route = &G_DynamicRoutes[i];
		if (route->Registration != token || route->DynamicGroup) continue;
		RouteInfo routes[ROUTE_DYNAMIC_MAX];
		size_t count = G_DynamicCount - 1;
		memcpy(routes, G_DynamicRoutes, i * sizeof(*routes));
		memcpy(routes + i, route + 1, (count - i) * sizeof(*routes));
		xpattern* matcher = NULL;
		if (!RouteHTTP_BuildDynamic(routes, count, &matcher)) return -1;
		if (!DB_BeginWrite() || !DB_EndWrite(Plugin_RemoveRouteRow(route))) {
			xrtPatternRelease(matcher);
			return -1;
		}
		Plugin_FreeDynamicRoute(route);
		RouteHTTP_InstallDynamic(routes, count, matcher);
		return 0;
	}
	return -1;
}

struct XAdminDynamicRoutePlan {
	PluginInstance* owner;
	int generation;
	uint64 revision;
	char* group;
	xpattern* matcher;
	size_t kept;
	size_t count;
	RouteInfo routes[ROUTE_DYNAMIC_MAX];
	char* keys[PLUGIN_DYN_MAX];
};

static bool Plugin_RouteInGroup(const RouteInfo* route, const PluginInstance* owner, const char* group)
{
	return route->PluginOwner == owner && route->DynamicGroup && !strcmp(route->DynamicGroup, group);
}

void XAdmin_ReleaseDynamicRouteGroup(XAdminDynamicRoutePlan plan)
{
	if (!plan) return;
	xrtPatternRelease(plan->matcher);
	for (size_t i = plan->kept; i < plan->count; i++) Plugin_FreeDynamicRoute(&plan->routes[i]);
	for (size_t i = 0; i < PLUGIN_DYN_MAX; i++) xrtFree(plan->keys[i]);
	xrtFree(plan->group);
	xrtFree(plan);
}

XAdminDynamicRoutePlan XAdmin_PrepareDynamicRouteGroup(XAdminPluginHandle plugin_handle, const char* group,
	const XAdminDynamicRouteDecl* decls, size_t count)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	if (!inst || !inst->started || !group || !*group || count > PLUGIN_DYN_MAX || (count && !decls)) return NULL;
	XAdminDynamicRoutePlan plan = xrtMalloc(sizeof(*plan));
	if (!plan) return NULL;
	memset(plan, 0, sizeof(*plan));
	plan->owner = inst;
	plan->generation = inst->generation;
	plan->revision = G_DynamicRevision;
	plan->group = xrtStrDup(group);
	if (!plan->group) goto failed;
	size_t owned = 0;
	for (size_t i = 0; i < G_DynamicCount; i++) {
		const RouteInfo* route = &G_DynamicRoutes[i];
		if (Plugin_RouteInGroup(route, inst, group)) continue;
		if (route->PluginOwner == inst) owned++;
		plan->routes[plan->kept++] = *route;
	}
	plan->count = plan->kept;
	if (owned + count > PLUGIN_DYN_MAX || plan->kept + count > ROUTE_DYNAMIC_MAX) goto failed;
	for (size_t i = 0; i < count; i++) {
		const XAdminDynamicRouteDecl* decl = &decls[i];
		if (!Plugin_ValidDynamicRoute(decl)) goto failed;
		for (size_t j = 0; j < plan->count; j++)
			if (!strcmp(plan->routes[j].Path, decl->pattern)) goto failed;
		RouteInfo* route = &plan->routes[plan->count++];
		route->Path = xrtStrDup(decl->pattern);
		route->DynamicGroup = xrtStrDup(group);
		plan->keys[i] = xrtStrDup(decl->path ? decl->path : decl->pattern);
		if (!route->Path || !route->DynamicGroup || !plan->keys[i]) goto failed;
		Plugin_SetDynamicRoute(route, inst, decl);
	}
	if (RouteHTTP_BuildDynamic(plan->routes, plan->count, &plan->matcher)) return plan;
failed:
	XAdmin_ReleaseDynamicRouteGroup(plan);
	return NULL;
}

static int Plugin_CommitRouteGroup(XAdminDynamicRoutePlan plan, sqlite3* privateDB)
{
	if (!plan || plan->revision != G_DynamicRevision || !plan->owner->started ||
		plan->owner->generation != plan->generation) return -1;
	PluginInstance* inst = plan->owner;
	/* 旧路径和新匹配器分别由当前路由表和 plan 持有，台账提交后再移交。 */
	if (!DB_BeginWrite()) return -1;
	bool ok = true;
	for (size_t i = 0; ok && i < G_DynamicCount; i++) {
		const RouteInfo* route = &G_DynamicRoutes[i];
		if (Plugin_RouteInGroup(route, inst, plan->group))
			ok = Plugin_RemoveRouteRow(route);
	}
	for (size_t i = plan->kept; ok && i < plan->count; i++) {
		RouteInfo* route = &plan->routes[i];
		route->Registration = Plugin_LedgerAdd(inst, "route", plan->keys[i - plan->kept], route->Path, "auto_unload");
		ok = route->Registration != 0;
	}
	/* 先检查主库台账，私库提交失败时仍可撤回本次登记。 */
	if (ok && privateDB) ok = sqlite3_exec(privateDB, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
	if (!DB_EndWrite(ok)) return -1;
	for (size_t i = 0; i < G_DynamicCount; i++)
		if (Plugin_RouteInGroup(&G_DynamicRoutes[i], inst, plan->group)) Plugin_FreeDynamicRoute(&G_DynamicRoutes[i]);
	RouteHTTP_InstallDynamic(plan->routes, plan->count, plan->matcher);
	plan->matcher = NULL;
	plan->count = plan->kept;
	return 0;
}

int XAdmin_CommitDynamicRouteGroup(XAdminDynamicRoutePlan plan)
{
	return Plugin_CommitRouteGroup(plan, NULL);
}

int XAdmin_CommitDynamicRouteGroupWithDB(XAdminDynamicRoutePlan plan, sqlite3* privateDB)
{
	if (!privateDB || privateDB == G_DB || sqlite3_get_autocommit(privateDB) || !sqlite3_get_autocommit(G_DB)) return -1;
	return Plugin_CommitRouteGroup(plan, privateDB);
}

/* 查找可复用的业务 ID。0 表示未找到，查询失败或 ID 超出 SDK 范围时禁止插入。 */
static int64 Plugin_ResourceId(sqlite3_stmt* stmt, int64 limit)
{
	int rc = sqlite3_step(stmt);
	int64 id = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	sqlite3_finalize(stmt);
	return rc == SQLITE_DONE ? 0 : (id > 0 && id <= limit ? id : -1);
}

/* 同一保存点内写入业务记录和台账。跳过的写入不能复用前一条 INSERT 的 ID。 */
static int64 Plugin_WriteResource(sqlite3_stmt* stmt, int64 id, int64 limit)
{
	bool ok = DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	if (!ok) return 0;
	int64 row = id ? id : Plugin_LastRow();
	return row > 0 && row <= limit ? row : 0;
}

static int64 Plugin_CommitResource(PluginInstance* inst, int64 id, const char* type, const char* key,
	const char* policy, uintptr_t* token)
{
	char ref[24];
	snprintf(ref, sizeof(ref), "%lld", (long long)id);
	sqlite3_int64 registration = id > 0 ? Plugin_LedgerAdd(inst, type, key, ref, policy) : 0;
	if (!DB_EndWrite(registration > 0)) return 0;
	if (token) *token = (uintptr_t)registration;
	return id;
}

static int Plugin_UnregisterResource(uintptr_t token, const char* typeA, const char* typeB, bool reload)
{
	if (!token || !DB_BeginWrite()) return -1;
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(G_DB, "SELECT xid,generation,resource_type,resource_ref FROM plugin_resource "
		"WHERE id=? AND resource_type IN (?,?) AND status='active'", -1, &stmt, NULL) == SQLITE_OK;
	if (ok) {
		sqlite3_bind_int64(stmt, 1, (sqlite3_int64)token);
		Plugin_BindText(stmt, 2, typeA);
		Plugin_BindText(stmt, 3, typeB);
		ok = sqlite3_step(stmt) == SQLITE_ROW;
	}
	if (ok) {
		PluginInstance* inst = Plugin_Find((const char*)sqlite3_column_text(stmt, 0));
		const char* type = (const char*)sqlite3_column_text(stmt, 2);
		const char* ref = (const char*)sqlite3_column_text(stmt, 3);
		ok = inst && inst->generation == sqlite3_column_int(stmt, 1) && type && ref &&
			Plugin_RemoveOwnedRow(inst, type, ref) && sqlite3_changes(G_DB) == 1 &&
			Plugin_LedgerRemove(inst, type, ref, 0);
	}
	sqlite3_finalize(stmt);
	if (!DB_EndWrite(ok)) return -1;
	if (reload) Plugin_ReloadPermissionCaches();
	return 0;
}

static int Plugin_RegisterMenu(XAdminPluginHandle plugin_handle, const XAdminMenuDecl* decl, int64 parent,
	int* out_menu_id, int64* wide_id, XAdminMenuToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	if (!inst || !inst->started || !decl || !decl->title || parent < 0 || !DB_BeginWrite()) return -1;
	/* 同插件按 href 复用菜单。无链接的目录按 parent、title、type 复用。 */
	sqlite3_stmt* stmt = NULL;
	bool link = decl->href && decl->href[0];
	const char* find = link ? "SELECT id FROM menu WHERE plugin_xid=? AND href=? ORDER BY id DESC LIMIT 1"
		: "SELECT id FROM menu WHERE plugin_xid=? AND parent=? AND title=? AND type=? ORDER BY id DESC LIMIT 1";
	/* 只在插件要求返回 int 菜单 ID 时限制范围。台账和注销均支持完整行号。 */
	int64 limit = out_menu_id ? INT_MAX : INT64_MAX;
	int64 id = -1;
	if (sqlite3_prepare_v2(G_DB, find, -1, &stmt, NULL) == SQLITE_OK) {
		Plugin_BindText(stmt, 1, inst->xid);
		if (link) Plugin_BindText(stmt, 2, decl->href);
		else {
			sqlite3_bind_int64(stmt, 2, parent);
			Plugin_BindText(stmt, 3, decl->title);
			sqlite3_bind_int(stmt, 4, decl->type);
		}
		id = Plugin_ResourceId(stmt, limit);
	}
	const char* sql = id
		? "UPDATE menu SET parent=?, title=?, icon=?, type=?, openType=?, href=?, sort=?, visible=?, remark=?, "
		  "updateTime=?, isDelete=0, plugin_xid=?, plugin_generation=? WHERE id=?"
		: "INSERT INTO menu(parent,title,icon,type,openType,href,sort,visible,remark,createTime,updateTime,isDelete,plugin_xid,plugin_generation) "
		  "VALUES(?,?,?,?,?,?,?,?,?,?10,?10,0,?11,?12)";
	if (id >= 0 && sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, parent);
		Plugin_BindText(stmt, 2, decl->title);
		Plugin_BindText(stmt, 3, decl->icon);
		sqlite3_bind_int(stmt, 4, decl->type);
		Plugin_BindText(stmt, 5, decl->open_type);
		Plugin_BindText(stmt, 6, decl->href);
		sqlite3_bind_int(stmt, 7, decl->sort);
		sqlite3_bind_int(stmt, 8, decl->visible ? 1 : 0);
		Plugin_BindText(stmt, 9, decl->remark);
		sqlite3_bind_int64(stmt, 10, XAdmin_UnixNowUs());
		Plugin_BindText(stmt, 11, inst->xid);
		sqlite3_bind_int(stmt, 12, inst->generation);
		if (id) sqlite3_bind_int64(stmt, 13, id);
		id = Plugin_WriteResource(stmt, id, limit);
	} else id = 0;
	id = Plugin_CommitResource(inst, id, "menu", decl->href, "soft_delete", token);
	if (!id) return -1;
	if (out_menu_id) *out_menu_id = (int)id;
	if (wide_id) *wide_id = id;
	return 0;
}

int XAdmin_RegisterMenu(XAdminPluginHandle plugin_handle, const XAdminMenuDecl* decl, int* out_menu_id, XAdminMenuToken* token)
{
	return Plugin_RegisterMenu(plugin_handle, decl, decl ? decl->parent_id : 0, out_menu_id, NULL, token);
}

int XAdmin_RegisterMenu64(XAdminPluginHandle plugin_handle, const XAdminMenuDecl* decl, int64 parent_id, int64* out_menu_id, XAdminMenuToken* token)
{
	return Plugin_RegisterMenu(plugin_handle, decl, parent_id, NULL, out_menu_id, token);
}

int XAdmin_UnregisterMenu(XAdminMenuToken token)
{
	return Plugin_UnregisterResource(token, "menu", "menu", false);
}

/* 默认角色按整数权限 ID 授权。只追加到有效数组，保留已有授权及重载幂等性。 */
static bool Plugin_GrantDefaultRole(int id)
{
	if (Auth_DBRoleGetAccess(1, id, NULL)) return true;
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, "UPDATE role SET authList=json_insert(authList,'$[#]',?1),updateTime=?2 "
		"WHERE id=1 AND isDelete=0 AND json_valid(authList) AND json_type(authList)='array'",
		-1, &stmt, NULL) != SQLITE_OK) return false;
	sqlite3_bind_int(stmt, 1, id);
	sqlite3_bind_int64(stmt, 2, XAdmin_UnixNowUs());
	bool ok = DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	return ok;
}

/* 同插件同名记录复用原 ID。分组没有 groupID 列，其他字段和权限写入一致。 */
static int Plugin_SavePermission(PluginInstance* inst, const XAdminAuthGroupDecl* fields, const int* groupID, uintptr_t* token)
{
	bool member = fields->scope == XADMIN_AUTH_SCOPE_MEMBER;
	const char* table = groupID ? (member ? "memberAuth" : "auth") : (member ? "memberAuthGroup" : "authGroup");
	const char* type = groupID ? (member ? "member_auth" : "admin_auth") : (member ? "member_auth_group" : "admin_auth_group");
	sqlite3_stmt* stmt = NULL;
	if (!inst || !inst->started || !fields->name || !DB_BeginWrite()) return 0;
	char* sql = xrtFormat("SELECT id FROM %s WHERE plugin_xid=? AND name=? ORDER BY id DESC LIMIT 1", table);
	bool ok = sql && sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK;
	xrtFree(sql);
	int id = -1;
	if (ok) {
		Plugin_BindText(stmt, 1, inst->xid);
		Plugin_BindText(stmt, 2, fields->name);
		id = (int)Plugin_ResourceId(stmt, INT_MAX);
	}
	if (id >= 0) {
		sql = id ? xrtFormat("UPDATE %s SET name=?1,[desc]=?2,sort=?3,updateTime=?4,isDelete=0%s WHERE id=?5",
				table, groupID ? ",groupID=?6" : "")
			: xrtFormat("INSERT INTO %s(name,[desc],sort,createTime,updateTime,isDelete,plugin_xid%s) "
				"VALUES(?1,?2,?3,?4,?4,0,?5%s)", table, groupID ? ",groupID" : "", groupID ? ",?6" : "");
		ok = sql && sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK;
		xrtFree(sql);
	}
	if (id >= 0 && ok) {
		Plugin_BindText(stmt, 1, fields->name);
		Plugin_BindText(stmt, 2, fields->description);
		sqlite3_bind_int(stmt, 3, fields->sort);
		sqlite3_bind_int64(stmt, 4, XAdmin_UnixNowUs());
		if (id) sqlite3_bind_int64(stmt, 5, id);
		else Plugin_BindText(stmt, 5, inst->xid);
		if (groupID) sqlite3_bind_int(stmt, 6, *groupID);
		id = (int)Plugin_WriteResource(stmt, id, INT_MAX);
	} else id = 0;
	if (id && groupID && fields->scope == XADMIN_AUTH_SCOPE_ADMIN && !Plugin_GrantDefaultRole(id)) id = 0;
	id = (int)Plugin_CommitResource(inst, id, type, fields->key ? fields->key : fields->name, "soft_delete", token);
	if (id) Plugin_ReloadPermissionCaches();
	return id;
}

int XAdmin_RegisterAuthGroup(XAdminPluginHandle plugin_handle, const XAdminAuthGroupDecl* decl, int* out_group_id, XAdminAuthGroupToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	int id = decl ? Plugin_SavePermission(inst, decl, NULL, token) : 0;
	if (!id) return -1;
	if (out_group_id) *out_group_id = id;
	return 0;
}

int XAdmin_UnregisterAuthGroup(XAdminAuthGroupToken token)
{
	return Plugin_UnregisterResource(token, "admin_auth_group", "member_auth_group", true);
}

int XAdmin_RegisterAuth(XAdminPluginHandle plugin_handle, const XAdminAuthDecl* decl, int* out_auth_id, XAdminAuthToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	if (!decl) return -1;
	XAdminAuthGroupDecl fields = {decl->scope, decl->key, decl->name, decl->description, decl->sort};
	int id = Plugin_SavePermission(inst, &fields, &decl->group_id, token);
	if (!id) return -1;
	if (out_auth_id) *out_auth_id = id;
	return 0;
}

int XAdmin_UnregisterAuth(XAdminAuthToken token)
{
	return Plugin_UnregisterResource(token, "admin_auth", "member_auth", true);
}

int XAdmin_RegisterUriAuth(XAdminPluginHandle plugin_handle, const XAdminUriAuthDecl* decl, int* out_uri_id, XAdminUriAuthToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	sqlite3_stmt* stmt = NULL;
	bool bAdmin = decl ? (decl->scope == XADMIN_AUTH_SCOPE_ADMIN) : true;
	if (!inst || !inst->started || !decl || !decl->uri || decl->uri[0] != '/') return -1;
	if (!DB_BeginWrite()) return -1;
	int id = -1;
	if (sqlite3_prepare_v2(G_DB, "SELECT id FROM uris WHERE uri=? ORDER BY id DESC LIMIT 1", -1, &stmt, NULL) == SQLITE_OK) {
		Plugin_BindText(stmt, 1, decl->uri);
		id = (int)Plugin_ResourceId(stmt, INT_MAX);
	}
	const char* sql = id
		? "UPDATE uris SET authID=?, [desc]=?, sort=?, isBackend=?, needAuth=?, needLog=?, keepActive=?, "
		  "updateTime=?, plugin_xid=?, isPersistent=1 WHERE id=?"
		: "INSERT INTO uris(authID,[desc],sort,isBackend,needAuth,needLog,keepActive,createTime,updateTime,plugin_xid,uri,isPersistent) "
		  "VALUES(?,?,?,?,?,?,?,?8,?8,?9,?10,1)";
	if (id >= 0 && sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int(stmt, 1, decl->auth_id);
		Plugin_BindText(stmt, 2, decl->description);
		sqlite3_bind_int(stmt, 3, decl->sort);
		sqlite3_bind_int(stmt, 4, bAdmin ? 1 : 0);
		sqlite3_bind_int(stmt, 5, decl->need_auth ? 1 : 0);
		sqlite3_bind_int(stmt, 6, decl->need_log ? 1 : 0);
		sqlite3_bind_int(stmt, 7, decl->keep_active ? 1 : 0);
		sqlite3_bind_int64(stmt, 8, XAdmin_UnixNowUs());
		Plugin_BindText(stmt, 9, inst->xid);
		if (id) sqlite3_bind_int(stmt, 10, id);
		else Plugin_BindText(stmt, 10, decl->uri);
		id = (int)Plugin_WriteResource(stmt, id, INT_MAX);
	} else id = 0;
	id = (int)Plugin_CommitResource(inst, id, bAdmin ? "admin_uri_auth" : "member_uri_auth", decl->uri, "delete", token);
	if (!id) return -1;
	if (out_uri_id) *out_uri_id = id;
	/* 已注册的同路径路由同步标志，未注册的路由由 Auth_UpdateURIS 收录 */
	{
		RouteInfo* route = xrtMapGet(G_StaticRouteTableHTTP, KeyView(decl->uri));
		if (route) {
			route->AuthID = (uint32)decl->auth_id;
			route->bAuth = decl->need_auth ? true : false;
			route->bAdmin = bAdmin;
			route->bPutLog = decl->need_log ? true : false;
			route->bActive = decl->keep_active ? true : false;
		}
	}
	return 0;
}

int XAdmin_UnregisterUriAuth(XAdminUriAuthToken token)
{
	return Plugin_UnregisterResource(token, "admin_uri_auth", "member_uri_auth", false);
}

/* ==================== ABI：事件 / 钩子 / 服务 ==================== */

int XAdmin_ListenEvent(XAdminPluginHandle plugin_handle, const XAdminEventDecl* decl, XAdminEventToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	int i;
	if (!inst || !inst->started || !decl || !decl->event_name || !decl->proc) return -1;
	for (i = 0; i < PLUGIN_EVT_MAX; i++) {
		if (!G_PluginEvents[i].used) {
			snprintf(G_PluginEvents[i].name, PLUGIN_NAME_MAX, "%s", decl->event_name);
			G_PluginEvents[i].proc = decl->proc;
			G_PluginEvents[i].pluginIdx = (int)(inst - G_Plugins);
			G_PluginEvents[i].used = true;
			if (token) *token = (XAdminEventToken)(i + 1);
			return 0;
		}
	}
	return -1;
}

int XAdmin_UnlistenEvent(XAdminEventToken token)
{
	if (token == 0 || token > PLUGIN_EVT_MAX) return -1;
	G_PluginEvents[token - 1].used = false;
	return 0;
}

int XAdmin_EmitEvent(XAdminPluginHandle plugin_handle, const char* event_name, void* payload, size_t payload_size)
{
	int i;
	(void)plugin_handle;
	if (!event_name) return -1;
	for (i = 0; i < PLUGIN_EVT_MAX; i++)
		if (G_PluginEvents[i].used && !strcmp(G_PluginEvents[i].name, event_name))
			G_PluginEvents[i].proc(event_name, payload, payload_size);
	return 0;
}

static int32 Plugin_PeriodicProc(ptr param);

/* 启动时统一检查，运行中首次注册时再按需创建。每个宿主代际最多一个线程。 */
static bool Plugin_StartPeriodic(void)
{
	if (G_PluginPeriodicThread) {
		xrtCondBroadcast(G_PluginPeriodicIdle);
		return true;
	}
	for (size_t i = 0; i < G_PluginCount; ++i) {
		if (!G_Plugins[i].periodicCount) continue;
		G_PluginPeriodicThread = xrtThreadCreate(Plugin_PeriodicProc, NULL, 0);
		return G_PluginPeriodicThread != NULL;
	}
	return true;
}

static int Plugin_RegisterPeriodic(XAdminPluginHandle handle, uint32 seconds, XAdminPeriodicTaskProc proc, bool isolated)
{
	PluginInstance* inst = Plugin_Caller();
	if (!inst || inst != handle || !inst->started || !proc || !seconds || seconds > 86400 ||
		inst->periodicCount >= PLUGIN_PERIODIC_TASKS_MAX) return -1;
	for (size_t i = 0; i < inst->periodicCount; i++) if (inst->periodic[i].proc == proc) return -1;
	int64 interval = (int64)seconds * 1000000;
	if (isolated && !inst->periodicGate && !(inst->periodicGate = xrtMutexCreate())) return -1;
	inst->periodic[inst->periodicCount++] = (PluginPeriodicTask){proc, interval, XAdmin_UnixNowUs() + interval, isolated};
	if (G_Ready && !Plugin_StartPeriodic()) { inst->periodicCount--; return -1; }
	return 0;
}

int XAdmin_RegisterPeriodicTask(XAdminPluginHandle handle, uint32 seconds, XAdminPeriodicTaskProc proc)
{
	return Plugin_RegisterPeriodic(handle, seconds, proc, false);
}

int XAdmin_RegisterIsolatedPeriodicTask(XAdminPluginHandle handle, uint32 seconds, XAdminPeriodicTaskProc proc)
{
	return Plugin_RegisterPeriodic(handle, seconds, proc, true);
}

static bool Plugin_RunPeriodicTasks(int64 now)
{
	bool active = false;
	for (size_t i = 0; i < G_PluginCount; i++) {
		PluginInstance* inst = &G_Plugins[i];
		if (!inst->periodicCount) continue;
		active = true;
		if (!inst->started || inst->stopping || inst->periodicPaused) continue;
		for (size_t j = 0; j < inst->periodicCount; j++) {
			PluginPeriodicTask* task = &inst->periodic[j];
			if (task->next > now || (inst->periodicGate && !xrtMutexTryLock(inst->periodicGate))) continue;
			task->next = now + task->interval;
			inst->activeIo++;
			if (inst->periodicGate) inst->periodicPins++;
			if (task->isolated) xrtMutexUnlock(G_RequestLock);
			task->proc(now);
			if (task->isolated) xrtMutexLock(G_RequestLock);
			if (inst->periodicGate) Plugin_UnlockPeriodicGate(inst);
			else inst->activeIo--;
			if (G_PluginPeriodicStop) return false;
			now = XAdmin_UnixNowUs();
			if (inst->periodicPaused) break;
		}
	}
	return active;
}

static int32 Plugin_PeriodicProc(ptr param)
{
	(void)param;
	xrtMutexLock(G_RequestLock);
	while (!G_PluginPeriodicStop) {
		XAdminDeadline tick = XAdmin_DeadlineAfterMs(1000);
		bool active = Plugin_RunPeriodicTasks(XAdmin_UnixNowUs());
		if (G_PluginPeriodicStop) break;
		int64 remaining = XAdmin_DeadlineRemainingMs(tick);
		if (active) xrtCondWaitFor(G_PluginPeriodicIdle, G_RequestLock, remaining > 0 ? remaining : 1);
		else xrtCondWait(G_PluginPeriodicIdle, G_RequestLock);
	}
	xrtMutexUnlock(G_RequestLock);
	return 0;
}

static void Plugin_StopPeriodic(void)
{
	if (!G_PluginPeriodicThread) return;
	xrtMutexLock(G_RequestLock);
	G_PluginPeriodicStop = true;
	xrtCondBroadcast(G_PluginPeriodicIdle);
	xrtMutexUnlock(G_RequestLock);
	xrtThreadWait(G_PluginPeriodicThread);
	xrtThreadDestroy(G_PluginPeriodicThread);
	G_PluginPeriodicThread = NULL;
}

int XAdmin_RegisterHook(XAdminPluginHandle plugin_handle, const XAdminHookDecl* decl, XAdminHookToken* token)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	int i;
	if (!inst || !inst->started || !decl || !decl->hook_name || !decl->proc) return -1;
	for (i = 0; i < PLUGIN_HOOK_MAX; i++) {
		if (!G_PluginHooks[i].used) {
			snprintf(G_PluginHooks[i].name, PLUGIN_NAME_MAX, "%s", decl->hook_name);
			G_PluginHooks[i].proc = decl->proc;
			G_PluginHooks[i].sort = decl->sort;
			G_PluginHooks[i].pluginIdx = (int)(inst - G_Plugins);
			G_PluginHooks[i].used = true;
			if (token) *token = (XAdminHookToken)(i + 1);
			return 0;
		}
	}
	return -1;
}

int XAdmin_UnregisterHook(XAdminHookToken token)
{
	if (token == 0 || token > PLUGIN_HOOK_MAX) return -1;
	G_PluginHooks[token - 1].used = false;
	return 0;
}

int XAdmin_InvokeHook(XAdminPluginHandle plugin_handle, const char* hook_name, void* payload, size_t payload_size)
{
	int order[PLUGIN_HOOK_CHAIN];
	int count = 0, i, j, ret = XADMIN_HOOK_CONTINUE;
	(void)plugin_handle;
	if (!hook_name) return -1;
	for (i = 0; i < PLUGIN_HOOK_MAX && count < PLUGIN_HOOK_CHAIN; i++)
		if (G_PluginHooks[i].used && !strcmp(G_PluginHooks[i].name, hook_name))
			order[count++] = i;
	/* 按 sort 稳定插入排序（小数组） */
	for (i = 1; i < count; i++) {
		int v = order[i];
		for (j = i - 1; j >= 0 && G_PluginHooks[order[j]].sort > G_PluginHooks[v].sort; j--)
			order[j + 1] = order[j];
		order[j + 1] = v;
	}
	for (i = 0; i < count; i++) {
		ret = G_PluginHooks[order[i]].proc(hook_name, payload, payload_size);
		if (ret != XADMIN_HOOK_CONTINUE) break;
	}
	return ret;
}

int XAdmin_RegisterService(XAdminPluginHandle plugin_handle, const XAdminServiceDecl* decl, const void* vtable)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	int i;
	if (!inst || !inst->started || !decl || !decl->service_name || strlen(decl->service_name) >= sizeof(G_PluginServices[0].name) || !vtable) return -1;
	for (i = 0; i < PLUGIN_SVC_MAX; i++) {
		if (G_PluginServices[i].used && !strcmp(G_PluginServices[i].name, decl->service_name))
			return -1; /* 重名服务拒绝 */
	}
	for (i = 0; i < PLUGIN_SVC_MAX; i++) {
		if (!G_PluginServices[i].used) {
			snprintf(G_PluginServices[i].name, sizeof(G_PluginServices[i].name), "%s", decl->service_name);
			G_PluginServices[i].major = decl->major_version;
			G_PluginServices[i].minor = decl->minor_version;
			G_PluginServices[i].pluginIdx = (int)(inst - G_Plugins);
			G_PluginServices[i].vtable = vtable;
			G_PluginServices[i].used = true;
			return 0;
		}
	}
	return -1;
}

int XAdmin_AcquireService(XAdminPluginHandle plugin_handle, const char* name, int major, XAdminServiceLease* out_lease, const void** out_vtable)
{
	int i;
	(void)plugin_handle;
	if (!name || !out_lease || !out_vtable) return -1;
	for (i = 0; i < PLUGIN_SVC_MAX; i++) {
		PluginServiceSlot* svc = &G_PluginServices[i];
		PluginInstance* provider;
		PluginServiceLeaseCell* cell;
		if (!svc->used || strcmp(svc->name, name)) continue;
		if (svc->major != major) continue; /* ABI 仅按主版本协商 */
		provider = &G_Plugins[svc->pluginIdx];
		if (!provider->started || !provider->tcc) return -1;
		cell = xrtMalloc(sizeof(*cell));
		if (!cell) return -1;
		cell->tcc = provider->tcc;
		cell->provider = provider;
		provider->activeLeases++;
		*out_lease = (XAdminServiceLease)cell;
		*out_vtable = svc->vtable;
		return 0;
	}
	return -1;
}

int XAdmin_ReleaseService(XAdminServiceLease lease)
{
	PluginServiceLeaseCell* cell = (PluginServiceLeaseCell*)lease;
	if (!cell) return -1;
	if (cell->provider && cell->provider->tcc == cell->tcc) {
		/* 提供方仍在同一镜像上运行 */
		if (cell->provider->activeLeases > 0) cell->provider->activeLeases--;
	} else {
		/* 提供方已换代/停用：按镜像指针路由到退役队列 */
		int i;
		for (i = 0; i < PLUGIN_TCC_RETIRE_MAX; i++) {
			if (G_PluginTccRetired[i].used && G_PluginTccRetired[i].tcc == cell->tcc) {
				if (--G_PluginTccRetired[i].leases <= 0) {
					xsDestroyTCC(G_PluginTccRetired[i].tcc);
					G_PluginTccRetired[i].used = false;
				}
				break;
			}
		}
	}
	xrtFree(cell);
	return 0;
}

/* ==================== ABI：插件间管理 ==================== */

/* ---- 脚手架生成（v1 PluginSystem_Generate 对齐；内容系统硬依赖） ---- */

static bool Plugin_GeneratedSpecHasFile(const XAdminGeneratedPluginSpec* spec, const char* rel)
{
	size_t i;
	if (!spec || !rel || !spec->files) return false;
	for (i = 0; i < spec->file_count; i++)
		if (spec->files[i].relative_path && !strcmp(spec->files[i].relative_path, rel)) return true;
	return false;
}

static bool Plugin_WriteGeneratedFile(const char* root, const XAdminGeneratedFile* file)
{
	char* full; char* dir; size_t size; bool ok;
	if (!root || !file || !Plugin_ResourceIsSafeRelativePath(file->relative_path) || !file->data)
		return false;
	full = xrtPathJoin((char*)root, (char*)file->relative_path);
	if (!full) return false;
	dir = xrtPathParent(full);
	if (dir) { xrtDirCreateAll(dir); xrtFree(dir); }
	size = file->size ? file->size : strlen((const char*)file->data);
	ok = xrtFileWriteAtomic(full, (xbytesview){(cbytes)file->data, size});
	xrtFree(full);
	return ok;
}

/* 默认 manifest：未随 spec 提供 plugin.json 时生成（v1 PS_ManagerWriteGeneratedManifest 字段集） */
static bool Plugin_WriteGeneratedManifest(const char* root, const XAdminGeneratedPluginSpec* spec)
{
	xvalue* m = ValueObject();
	xvalue* runtime = ValueObject();
	xvalue* build = ValueObject();
	xvalue* compat = ValueObject();
	xvalue* obj;
	const char* entry = (spec->entry && spec->entry[0]) ? spec->entry : "main.c";
	char* path; bool ok;
	ValueSetInt(m, "formatVersion", 4);
	ValueSetText(m, "xid", spec->xid);
	ValueSetText(m, "name", spec->xid);
	ValueSetText(m, "title", (spec->title && spec->title[0]) ? spec->title : spec->xid);
	ValueSetText(m, "description", "");
	ValueSetText(m, "version", (spec->version && spec->version[0]) ? spec->version : "1.0.0");
	ValueSetText(m, "author", "generated");
	ValueSetText(m, "kind", "singleton");
	ValueSetText(runtime, "compiler", "tcc");
	ValueSetText(runtime, "language", "c");
	ValueSetOwn(m, "runtime", runtime);
	ValueSetText(build, "entry", entry);
	{
		xvalue* sources = ValueArray();
		if (!xrtValueArrayAppendNew(sources, xrtValueString(xrtStrView(entry)))) { xrtValueRelease(sources); sources = NULL; }
		if (sources) ValueSetOwn(build, "sources", sources);
		ValueSetOwn(build, "includeDirs", ValueArray());
		ValueSetOwn(build, "libraryDirs", ValueArray());
		ValueSetOwn(build, "libraries", ValueArray());
		{
			xvalue* defines = ValueArray();
			if (!xrtValueArrayAppendNew(defines, xrtValueString(xrtStrView("XADMIN_PLUGIN=1")))) { xrtValueRelease(defines); defines = NULL; }
			if (defines) ValueSetOwn(build, "defines", defines);
		}
	}
	ValueSetOwn(m, "build", build);
	ValueSetText(compat, "minHostVersion", "4.0.0");
	ValueSetText(compat, "maxHostVersion", "5.0.0");
	ValueSetInt(compat, "abiVersion", XADMIN_ABI_VERSION);
	ValueSetOwn(m, "compat", compat);
	ValueSetOwn(m, "capabilities", ValueArray());
	obj = ValueObject();
	ValueSetOwn(obj, "plugins", ValueArray());
	ValueSetOwn(obj, "services", ValueArray());
	ValueSetOwn(obj, "features", ValueArray());
	ValueSetOwn(m, "dependencies", obj);
	obj = ValueObject();
	ValueSetOwn(obj, "menus", ValueArray());
	ValueSetOwn(obj, "routes", ValueArray());
	ValueSetOwn(obj, "hooks", ValueArray());
	ValueSetOwn(obj, "events", ValueArray());
	ValueSetOwn(m, "contributes", obj);
	ValueSetText(m, "defaultConfig", "config.defaults.json");
	path = xrtPathJoin((char*)root, "plugin.json");
	ok = path ? JsonWriteFile(path, m, true) : false;
	xrtFree(path);
	xrtValueRelease(m);
	return ok;
}

typedef struct PluginCatalog {
	sqlite3_stmt *check, *addPackage, *addRuntime, *updatePackage, *updateRuntime;
} PluginCatalog;

static bool Plugin_PrepareCatalog(PluginCatalog* catalog)
{
	return sqlite3_prepare_v2(G_DB,
		"SELECT (SELECT min(install_path IS ?2 AND manifest_json IS ?3) FROM plugin_package WHERE xid=?1),"
		"(SELECT min(data_path IS ?4 AND private_db_path IS ?5) FROM plugin_runtime WHERE xid=?1)",
		-1, &catalog->check, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(G_DB, "INSERT INTO plugin_package(package_id,plugin_id,version,source_type,install_path,"
		"checksum,signature,trust_level,manifest_json,install_time,xid) VALUES(?1,?1,?4,?6,?2,'','','system',?3,?5,?1)",
		-1, &catalog->addPackage, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(G_DB, "INSERT INTO plugin_runtime(package_id,xid,mount_path,data_path,private_db_path,"
		"enabled,installed,config_json,status,active_generation,create_time,update_time) "
		"VALUES(?1,?1,'',?2,?3,0,0,'','discovered',0,?4,?4)", -1, &catalog->addRuntime, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(G_DB, "UPDATE plugin_package SET install_path=?2,manifest_json=?3 WHERE xid=?1",
			-1, &catalog->updatePackage, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(G_DB, "UPDATE plugin_runtime SET data_path=?2,private_db_path=?3 WHERE xid=?1",
			-1, &catalog->updateRuntime, NULL) == SQLITE_OK;
}

static void Plugin_CloseCatalog(PluginCatalog* catalog)
{
	sqlite3_finalize(catalog->check);
	sqlite3_finalize(catalog->addPackage);
	sqlite3_finalize(catalog->addRuntime);
	sqlite3_finalize(catalog->updatePackage);
	sqlite3_finalize(catalog->updateRuntime);
}

/* 按 xid 匹配旧台账，保留原 package_id、启用状态和代际。
 * 两个子查询分别返回 NULL（缺失）、0（需刷新）或 1（全部一致）。 */
static bool Plugin_SyncEntry(PluginCatalog* catalog, const PluginInstance* inst, const char* source, const char* text, size_t size)
{
	if (!text || size > INT_MAX || !DB_BeginWrite()) return false;
	sqlite3_stmt* check = catalog->check;
	Plugin_BindText(check, 1, inst->xid);
	Plugin_BindText(check, 2, inst->rootPath);
	Plugin_BindText(check, 4, inst->dataPath);
	Plugin_BindText(check, 5, inst->dbPath);
	bool saved = sqlite3_bind_text(check, 3, text, (int)size, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_step(check) == SQLITE_ROW;
	sqlite3_stmt *package = NULL, *runtime = NULL;
	if (saved) {
		if (sqlite3_column_type(check, 0) == SQLITE_NULL) package = catalog->addPackage;
		else if (!sqlite3_column_int(check, 0)) package = catalog->updatePackage;
		if (sqlite3_column_type(check, 1) == SQLITE_NULL) runtime = catalog->addRuntime;
		else if (!sqlite3_column_int(check, 1)) runtime = catalog->updateRuntime;
	}
	DB_ResetStatement(check);
	if (package) {
		Plugin_BindText(package, 1, inst->xid);
		Plugin_BindText(package, 2, inst->rootPath);
		sqlite3_bind_text(package, 3, text, (int)size, SQLITE_STATIC);
		if (package == catalog->addPackage) {
			const char* version = ValueText(inst->manifest, "version");
			Plugin_BindText(package, 4, version ? version : "1.0.0");
			sqlite3_bind_int64(package, 5, XAdmin_UnixNowUs());
			Plugin_BindText(package, 6, source);
		}
		saved = DB_Write(package, true);
	}
	if (saved && runtime) {
		Plugin_BindText(runtime, 1, inst->xid);
		Plugin_BindText(runtime, 2, inst->dataPath);
		Plugin_BindText(runtime, 3, inst->dbPath);
		if (runtime == catalog->addRuntime) sqlite3_bind_int64(runtime, 4, XAdmin_UnixNowUs());
		saved = DB_Write(runtime, true);
	}
	return DB_EndWrite(saved);
}

/* 扫描和生成共用同一份资源布局。只有初始化成功后才接管 manifest。 */
static PluginInstance* Plugin_AddInstance(const char* sRootPath, const char* sXid, xvalue* manifest)
{
	PluginInstance* inst = &G_Plugins[G_PluginCount];
	if (strlen(sRootPath) >= sizeof(inst->rootPath)) return NULL;
	memset(inst, 0, sizeof(*inst));
	snprintf(inst->xid, sizeof(inst->xid), "%s", sXid);
	snprintf(inst->rootPath, sizeof(inst->rootPath), "%s", sRootPath);
	if (!Plugin_InitDataPaths(inst, sXid)) return NULL;
	inst->manifest = manifest;
	++G_PluginCount;
	return inst;
}

static char* Plugin_ReadManifest(const char* root, size_t* size)
{
	char* path = xrtPathJoin(root, "plugin.json");
	char* text = path ? (char*)xrtFileReadAll(path, size) : NULL;
	xrtFree(path);
	return text;
}

static PluginInstance* Plugin_RegisterGenerated(const char* root, const char* xid)
{
	if (G_PluginCount >= PLUGIN_MAX) return NULL;
	size_t size = 0;
	char* text = Plugin_ReadManifest(root, &size);
	xvalue* manifest = text ? xrtJsonParse(xrtStrViewN(text, size)) : NULL;
	PluginInstance* inst = manifest && xrtValueType(manifest) == XVALUE_OBJECT ? Plugin_AddInstance(root, xid, manifest) : NULL;
	PluginCatalog catalog = {0};
	bool saved = inst && Plugin_PrepareCatalog(&catalog) && Plugin_SyncEntry(&catalog, inst, "generated", text, size);
	Plugin_CloseCatalog(&catalog);
	xrtFree(text);
	if (!saved) {
		if (inst) { --G_PluginCount; memset(inst, 0, sizeof(*inst)); }
		xrtValueRelease(manifest);
		return NULL;
	}
	printf("[plugin] generated %s registered\n", xid);
	return inst;
}

int XAdmin_GeneratePlugin(XAdminPluginHandle plugin_handle, const XAdminGeneratedPluginSpec* spec)
{
	PluginInstance* inst = plugin_handle ? (PluginInstance*)plugin_handle : Plugin_Caller();
	char* root; char* sub;
	static const char* dirs[] = {"page", "template", "option", "static", "inc", "lib", "src", "data"};
	size_t i;
	if (!inst || !spec || !Plugin_XidValid(spec->xid)) return -1;
	if (Plugin_Find(spec->xid)) return -1; /* 目标已存在：内容系统以换代覆盖，不走本入口 */
	xstrview parts[] = {xrtStrView(AppPath), XRT_STR_LITERAL("plugin"), xrtStrView(spec->xid)};
	root = xrtPathBuild(parts, 3, XPATH_NATIVE);
	if (!root) return -1;
	xrtDirCreateAll(root);
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		sub = xrtPathJoin(root, (char*)dirs[i]);
		if (sub) { xrtDirCreateAll(sub); xrtFree(sub); }
	}
	for (i = 0; i < spec->file_count; i++) {
		if (!Plugin_WriteGeneratedFile(root, &spec->files[i])) {
			printf("[plugin][error] generate %s: write file failed: %s\n", spec->xid, spec->files[i].relative_path);
			xrtFree(root);
			return -1;
		}
	}
	if (!Plugin_GeneratedSpecHasFile(spec, "plugin.json") && !Plugin_WriteGeneratedManifest(root, spec)) {
		printf("[plugin][error] generate %s: write manifest failed\n", spec->xid);
		xrtFree(root);
		return -1;
	}
	if (!Plugin_RegisterGenerated(root, spec->xid)) {
		xrtFree(root);
		return -1;
	}
	xrtFree(root);
	if (spec->auto_enable)
		return PluginHost_SetEnabled(Plugin_Find(spec->xid), true, false) ? 0 : -1;
	return 0;
}

/* v1 便捷 ABI：宿主分配堆的释放入口（xrtFree 别名；v1 生成模板使用）。 */
void XAdmin_Free(void* ptr)
{
	xrtFree(ptr);
}

/* v1 SDK 宏 xsReqRemote 的可注入形态：客户端地址。 */
const char* XAdmin_ReqRemote(XS_RequestObject objReq)
{
	XAdminRequest* req = (XAdminRequest*)objReq;
	return req && req->remote[0] ? req->remote : "";
}

/* v1 SDK 宏 xsReqPath 的可注入形态：取请求路径。 */
const char* XAdmin_ReqPath(XS_RequestObject objReq)
{
	XAdminRequest* req = (XAdminRequest*)objReq;
	return req && req->path ? req->path : "";
}

int XAdmin_ReloadPlugin(XAdminPluginHandle plugin_handle, const char* xid)
{
	(void)plugin_handle;
	return PluginHost_Reload(Plugin_Find(xid), false) ? 0 : -1;
}

int XAdmin_SetPluginEnabled(XAdminPluginHandle plugin_handle, const char* xid, int enabled)
{
	(void)plugin_handle;
	return PluginHost_SetEnabled(Plugin_Find(xid), enabled != 0, false) ? 0 : -1;
}

/* ==================== ABI：HTTP 便捷函数 ==================== */

int HttpReplyFormat(XS_ResponseObject objResp, int iCode, const char* sHead, const char* sFormat, ...)
{
	va_list args;
	char* text;
	int result;
	int count;
	va_start(args, sFormat);
	count = vsnprintf(NULL, 0, sFormat, args);
	va_end(args);
	if (count < 0) return -1;
	text = xrtMalloc((size_t)count + 1);
	if (!text) return -1;
	va_start(args, sFormat);
	vsnprintf(text, (size_t)count + 1, sFormat, args);
	va_end(args);
	result = xsHttpReplyAuto(objResp, iCode, sHead, text, 0);
	xrtFree(text);
	return result;
}

static int XAdmin_PluginMethodID(XS_RequestObject objReq)
{
	return ((XAdminRequest*)objReq)->raw->head->MethodCode;
}

/* ==================== 编译与生命周期 ==================== */

static xvalue* Plugin_LoadFlatJson(const char* sPath)
{
	size_t size = 0;
	bytes data;
	xvalue* tbl;
	data = (bytes)xrtFileReadAll(sPath, &size);
	if (!data) return NULL;
	tbl = xrtJsonParse(xrtStrViewN((const char*)data, size));
	xrtFree(data);
	if (tbl && xrtValueType(tbl) != XVALUE_OBJECT) {
		xrtValueRelease(tbl);
		return NULL;
	}
	return tbl;
}

static char* Plugin_ConfigPath(const PluginInstance* inst, bool createParent)
{
	char* dir = xrtPathJoin(OptionPath, "plugin");
	char* name = xrtFormat("%s.json", inst->xid);
	char* path = dir && name && (!createParent || xrtDirCreateAll(dir)) ? xrtPathJoin(dir, name) : NULL;
	xrtFree(name); xrtFree(dir);
	return path;
}

static xvalue* Plugin_MergeConfig(PluginInstance* inst, const xvalue* over)
{
	xvalue* cfg = NULL;
	char* sDefaults = xrtPathJoin(inst->rootPath, "config.defaults.json");
	if (sDefaults) {
		cfg = Plugin_LoadFlatJson(sDefaults);
		xrtFree(sDefaults);
	}
	if (!cfg) cfg = ValueObject();
	if (cfg && over) {
		xvalueiter it = {0};
		xvaluekey key;
		xvalue* val;
		if (xrtValueIterBegin(over, &it)) {
			bool ok = true;
			while (ok && (val = xrtValueIterNext(&it, &key))) {
				xvalue* copy = xrtValueDeepClone(val);
				ok = copy && xrtValueObjectSetNew(cfg, key.String, copy);
			}
			xrtValueIterEnd(&it);
			if (!ok) { xrtValueRelease(cfg); return NULL; }
		} else { xrtValueRelease(cfg); return NULL; }
	}
	return cfg;
}

static xvalue* Plugin_LoadConfig(PluginInstance* inst)
{
	char* path = Plugin_ConfigPath(inst, false);
	xvalue* over = path ? Plugin_LoadFlatJson(path) : NULL;
	xvalue* cfg = Plugin_MergeConfig(inst, over);
	xrtValueRelease(over);
	xrtFree(path);
	return cfg;
}

static void Plugin_SetLiveConfig(PluginInstance* inst, xvalue* config)
{
	inst->config = config;
	inst->hostContext.option_table = config;
	inst->setGlobal(XADMIN_GLOBAL_OPTION_TABLE, config);
}

/* TCC 诊断多段聚合（v1 PS_TCCGenerationErrorHandler 语义）：日志 + 错误缓冲。 */
static void Plugin_AppendError(char* sError, size_t iErrorSize, const char* msg)
{
	size_t used = sError ? strlen(sError) : 0;
	if (!sError || !msg) return;
	if (used && used + 1 < iErrorSize) { sError[used++] = '\n'; sError[used] = '\0'; }
	if (used < iErrorSize) snprintf(sError + used, iErrorSize - used, "%s", msg);
}

typedef struct PluginCompileDiagnostics {
	char* text;
	size_t capacity;
} PluginCompileDiagnostics;

static void Plugin_TccErrorProc(void* opaque, const char* msg)
{
	const PluginCompileDiagnostics* diagnostics = opaque;
	if (!msg || !*msg) return;
	printf("        [tcc] %s\n", msg);
	if (diagnostics) Plugin_AppendError(diagnostics->text, diagnostics->capacity, msg);
}

/* 只有显式分组的连续源文件共用一个翻译单元。保留原始路径以解析相邻头文件和报告错误。 */
static bool Plugin_CompileSources(TCCState* tcc, PluginInstance* inst, char* error, size_t size)
{
	const xvalue* build = ValueGet(inst->manifest, "build");
	const xvalue* sources = ValueGet(build, "sources");
	const xvalue* groups = ValueGet(build, "sourceGroups");
	size_t count = sources && xrtValueType(sources) == XVALUE_ARRAY ? ValueCount(sources) : 0;
	const char* entry = ValueText(build, "entry");
	xstrbuf unit = {0};
	bool ok = true;
	for (size_t i = 0; i < count || (entry && *entry); i++) {
		const char* src = i < count ? ValueArrayText(sources, i) : entry;
		if (!src || !*src) continue;
		entry = NULL; /* 仅在 sources 没有有效条目时编译 entry。 */
		const char* group = groups ? ValueText(groups, src) : NULL;
		char* path = xrtPathJoin(inst->rootPath, src);
		if (group && *group) {
			ok = path && !strpbrk(path, "\"\r\n") && xrtStrBufAppendFormat(&unit, "#include \"%s\"\n", path);
			const char* next = i + 1 < count ? ValueArrayText(sources, i + 1) : NULL;
			const char* nextGroup = next && *next ? ValueText(groups, next) : NULL;
			if (ok && (!nextGroup || strcmp(group, nextGroup))) {
				ok = tcc_compile_string(tcc, unit.Data) == 0;
				xrtStrBufClear(&unit);
			}
		} else ok = path && tcc_add_file(tcc, path) >= 0;
		xrtFree(path);
		if (!ok) {
			if (!error[0]) snprintf(error, size, "compile failed: %s", src);
			break;
		}
	}
	xrtStrBufFree(&unit);
	return ok;
}

static bool Plugin_Compile(PluginInstance* inst, char* sError, size_t iErrorSize, bool releaseLock)
{
	TCCState* tcc;
	static const char* const appIncludes[] = {"plugin_sdk", "include"};
	xvalue* arr;
	bool bOk = false;

	tcc = xsCreateTCC();
	if (!tcc) {
		snprintf(sError, iErrorSize, "tcc create failed");
		return false;
	}
	PluginCompileDiagnostics diagnostics = {sError, iErrorSize};
	tcc_set_error_func(tcc, &diagnostics, Plugin_TccErrorProc);
	tcc_add_include_path(tcc, inst->rootPath);
	for (size_t i = 0; i < sizeof(appIncludes) / sizeof(appIncludes[0]); i++) {
		char* dir = xrtPathJoin(AppPath, appIncludes[i]);
		bool added = dir && tcc_add_include_path(tcc, dir) >= 0;
		xrtFree(dir);
		if (!added) {
			Plugin_AppendError(sError, iErrorSize, "cannot add application include path");
			goto failed;
		}
	}
	arr = ValueGet(ValueGet(inst->manifest, "build"), "includeDirs");
	if (arr && xrtValueType(arr) == XVALUE_ARRAY)
		for (uint32 i = 0; i < ValueCount(arr); i++) {
			str sRel = ValueArrayText(arr, i);
			if (sRel && sRel[0]) {
				char* sFull = xrtPathJoin(inst->rootPath, sRel);
				if (xrtDirExists(sFull)) tcc_add_include_path(tcc, sFull);
				xrtFree(sFull);
			}
		}
	/* v1 约定目录：inc/include/src 进头文件搜索，lib 进库搜索（存在才生效） */
	{
		static const struct { const char* rel; bool include; } conv[] = {
			{"inc", true}, {"lib", false}, {"src", true}, {"include", true},
		};
		size_t k;
		for (k = 0; k < sizeof(conv) / sizeof(conv[0]); k++) {
			char* sFull = xrtPathJoin(inst->rootPath, (char*)conv[k].rel);
			if (sFull) {
				if (xrtDirExists(sFull)) {
					if (conv[k].include) tcc_add_include_path(tcc, sFull);
					else tcc_add_library_path(tcc, sFull);
				}
				xrtFree(sFull);
			}
		}
	}
	/* build.libraryDirs：相对包根的库搜索路径 */
	arr = ValueGet(ValueGet(inst->manifest, "build"), "libraryDirs");
	if (arr && xrtValueType(arr) == XVALUE_ARRAY)
		for (uint32 i = 0; i < ValueCount(arr); i++) {
			str sRel = ValueArrayText(arr, i);
			if (sRel && sRel[0] && Plugin_ResourceIsSafeRelativePath(sRel)) {
				char* sFull = xrtPathJoin(inst->rootPath, sRel);
				if (sFull) {
					if (xrtDirExists(sFull)) tcc_add_library_path(tcc, sFull);
					xrtFree(sFull);
				}
			}
		}
	arr = ValueGet(ValueGet(inst->manifest, "build"), "defines");
	if (arr && xrtValueType(arr) == XVALUE_ARRAY)
		for (uint32 i = 0; i < ValueCount(arr); i++) {
			str sDef = ValueArrayText(arr, i);
			if (sDef && sDef[0]) {
				str sDefCopy = xrtStrDup(sDef);
				if (sDefCopy) {
					str pEq = strchr(sDefCopy, '=');
					if (pEq) {
						*pEq = 0;
						tcc_define_symbol(tcc, sDefCopy, pEq + 1);
					} else {
						tcc_define_symbol(tcc, sDefCopy, "1");
					}
					xrtFree(sDefCopy);
				}
			}
		}
	/* build.libraries：按名链接库（在上述库搜索路径中解析） */
	arr = ValueGet(ValueGet(inst->manifest, "build"), "libraries");
	if (arr && xrtValueType(arr) == XVALUE_ARRAY)
		for (uint32 i = 0; i < ValueCount(arr); i++) {
			str sLib = ValueArrayText(arr, i);
			if (sLib && sLib[0]) tcc_add_library(tcc, sLib);
		}
	/* 符号注入：32 个 ABI 函数 + 应用级请求/回复原语。
	 * 值/时间/文件等原生 xrt API 已由 xsCreateTCC 预置（全量符号 + /xs 头），
	 * 不在此重复注册；插件侧便捷层见 plugin_sdk/。 */
	{
		static const struct { const char* name; const void* ptr; } symbols[] = {
			{"HttpReplyFormat", (const void*)HttpReplyFormat},
			{"LoadPage", (const void*)LoadPage},
			{"xsHttpReplyAuto", (const void*)xsHttpReplyAuto},
			{"XAdmin_QueueFile", (const void*)XAdmin_QueueFile},
			{"xsHttpReplyFormat", (const void*)xsHttpReplyFormat},
			{"xsReqMethodID", (const void*)XAdmin_PluginMethodID},
			{"xsReqQueryValue", (const void*)xsReqQueryValue},
			{"XAdmin_PluginReqHeader", (const void*)XAdmin_PluginReqHeader},
			{"XAdmin_ReqHeaderCopy", (const void*)XAdmin_ReqHeaderCopy},
			{"XAdmin_ReqBody", (const void*)XAdmin_ReqBody},
			{"XAdmin_ReqBodyLen", (const void*)XAdmin_ReqBodyLen},
			{"XAdmin_HttpPostJson", (const void*)XAdmin_HttpPostJson},
			{"XAdmin_DeferRoute", (const void*)XAdmin_DeferRoute},
			{"XAdmin_ReplyBinary", (const void*)XAdmin_ReplyBinary},
			{"XAdmin_HttpStream", (const void*)XAdmin_HttpStream},
			{"XAdmin_StreamBegin", (const void*)XAdmin_StreamBegin},
			{"XAdmin_StreamWrite", (const void*)XAdmin_StreamWrite},
			{"XAdmin_StreamFinish", (const void*)XAdmin_StreamFinish},
			{"XAdmin_MemberContactStatus", (const void*)XAdmin_MemberContactStatus},
			{"XAdmin_ChannelAccept", (const void*)XAdmin_ChannelAccept},
			{"XAdmin_ChannelSend", (const void*)XAdmin_ChannelSend},
			{"XAdmin_ChannelClose", (const void*)XAdmin_ChannelClose},
			{"XAdmin_AdminCSRFToken", (const void*)XAdmin_AdminCSRFToken},
			{"XAdmin_CheckAdminCSRF", (const void*)XAdmin_CheckAdminCSRF},
			{"XAdmin_MultipartBoundary", (const void*)XAdmin_MultipartBoundary},
			{"XAdmin_MultipartNext", (const void*)XAdmin_MultipartNext},
			{"XAdmin_RegisterRoute", (const void*)XAdmin_RegisterRoute},
			{"XAdmin_RegisterParallelReadRoute", (const void*)XAdmin_RegisterParallelReadRoute},
			{"XAdmin_RegisterIsolatedWriteRoute", (const void*)XAdmin_RegisterIsolatedWriteRoute},
			{"XAdmin_UnregisterRoute", (const void*)XAdmin_UnregisterRoute},
			{"XAdmin_RegisterDynamicRoute", (const void*)XAdmin_RegisterDynamicRoute},
			{"XAdmin_PrepareDynamicRouteGroup", (const void*)XAdmin_PrepareDynamicRouteGroup},
			{"XAdmin_CommitDynamicRouteGroup", (const void*)XAdmin_CommitDynamicRouteGroup},
			{"XAdmin_CommitDynamicRouteGroupWithDB", (const void*)XAdmin_CommitDynamicRouteGroupWithDB},
			{"XAdmin_ReleaseDynamicRouteGroup", (const void*)XAdmin_ReleaseDynamicRouteGroup},
			{"XAdmin_Free", (const void*)XAdmin_Free},
			{"XAdmin_ReqPath", (const void*)XAdmin_ReqPath},
			{"XAdmin_ReqRemote", (const void*)XAdmin_ReqRemote},
			{"ServerHashPassword", (const void*)ServerHashPassword},
			{"XAdmin_RouteParam", (const void*)XAdmin_RouteParam},
			{"XAdmin_RouteParamCount", (const void*)XAdmin_RouteParamCount},
			{"XAdmin_RegisterMenu", (const void*)XAdmin_RegisterMenu},
			{"XAdmin_RegisterMenu64", (const void*)XAdmin_RegisterMenu64},
			{"XAdmin_UnregisterMenu", (const void*)XAdmin_UnregisterMenu},
			{"XAdmin_RegisterAuthGroup", (const void*)XAdmin_RegisterAuthGroup},
			{"XAdmin_UnregisterAuthGroup", (const void*)XAdmin_UnregisterAuthGroup},
			{"XAdmin_RegisterAuth", (const void*)XAdmin_RegisterAuth},
			{"XAdmin_AdminSessionHasGrant", (const void*)XAdmin_AdminSessionHasGrant},
			{"XAdmin_UnregisterAuth", (const void*)XAdmin_UnregisterAuth},
			{"XAdmin_RegisterUriAuth", (const void*)XAdmin_RegisterUriAuth},
			{"XAdmin_UnregisterUriAuth", (const void*)XAdmin_UnregisterUriAuth},
			{"XAdmin_ListenEvent", (const void*)XAdmin_ListenEvent},
			{"XAdmin_UnlistenEvent", (const void*)XAdmin_UnlistenEvent},
			{"XAdmin_EmitEvent", (const void*)XAdmin_EmitEvent},
			{"XAdmin_RegisterPeriodicTask", (const void*)XAdmin_RegisterPeriodicTask},
			{"XAdmin_RegisterIsolatedPeriodicTask", (const void*)XAdmin_RegisterIsolatedPeriodicTask},
			{"XAdmin_RegisterStaticResponder", (const void*)XAdmin_RegisterStaticResponder},
			{"XAdmin_ReplyStaticFile", (const void*)XAdmin_ReplyStaticFile},
			{"XAdmin_RegisterHook", (const void*)XAdmin_RegisterHook},
			{"XAdmin_UnregisterHook", (const void*)XAdmin_UnregisterHook},
			{"XAdmin_InvokeHook", (const void*)XAdmin_InvokeHook},
			{"XAdmin_RegisterService", (const void*)XAdmin_RegisterService},
			{"XAdmin_AcquireService", (const void*)XAdmin_AcquireService},
			{"XAdmin_ReleaseService", (const void*)XAdmin_ReleaseService},
			{"XAdmin_GeneratePlugin", (const void*)XAdmin_GeneratePlugin},
			{"XAdmin_ReloadPlugin", (const void*)XAdmin_ReloadPlugin},
			{"XAdmin_SetPluginEnabled", (const void*)XAdmin_SetPluginEnabled},
			{"XAdmin_LoadPluginPage", (const void*)XAdmin_LoadPluginPage},
			{"XAdmin_RenderPluginTemplate", (const void*)XAdmin_RenderPluginTemplate},
			{"XAdmin_CompilePluginTemplate", (const void*)XAdmin_CompilePluginTemplate},
			{"XAdmin_CompilePluginTemplateWith", (const void*)XAdmin_CompilePluginTemplateWith},
			{"XAdmin_PluginOptionLoad", (const void*)XAdmin_PluginOptionLoad},
			{"XAdmin_PluginOptionSave", (const void*)XAdmin_PluginOptionSave},
			{"XAdmin_PluginResourcePath", (const void*)XAdmin_PluginResourcePath},
			{"XAdmin_ContentLegacyStaticPath", (const void*)XAdmin_ContentLegacyStaticPath},
		};
		size_t i;
		for (i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++)
			tcc_add_symbol(tcc, symbols[i].name, symbols[i].ptr);
	}
	/* 仅后台请求的独立快照可在锁外编译。重定位、插件回调和主库操作仍在请求锁内。 */
	if (releaseLock) xrtMutexUnlock(G_RequestLock);
	bool compiled = Plugin_CompileSources(tcc, inst, sError, iErrorSize);
	if (releaseLock) xrtMutexLock(G_RequestLock);
	if (!compiled) goto failed;
	if (tcc_relocate(tcc) < 0) {
		Plugin_AppendError(sError, iErrorSize, "relocate failed");
		goto failed;
	}
	inst->desc = (const XAdminPluginDescriptor*)tcc_get_symbol(tcc, "XAdmin_GetPluginDescriptor") ? ((const XAdminPluginDescriptor* (*)(void))tcc_get_symbol(tcc, "XAdmin_GetPluginDescriptor"))() : NULL;
	inst->setGlobal = (void (*)(int, void*))tcc_get_symbol(tcc, "XAdmin_PluginSetGlobalData");
	if (!inst->desc || !inst->setGlobal) {
		Plugin_AppendError(sError, iErrorSize, "descriptor symbols missing");
		goto failed;
	}
	if (inst->desc->abi_version != XADMIN_ABI_VERSION) {
		snprintf(sError, iErrorSize, "abi mismatch: %u", inst->desc->abi_version);
		goto failed;
	}
	inst->tcc = tcc;
	bOk = true;
failed:
	if (!bOk) xsDestroyTCC(tcc);
	else tcc_set_error_func(tcc, NULL, Plugin_TccErrorProc);
	return bOk;
}

static int Plugin_NextGeneration(const char* xid)
{
	sqlite3_stmt* stmt = NULL;
	int gen = 1;
	if (sqlite3_prepare_v2(G_DB, "SELECT MAX(generation) FROM plugin_generation WHERE xid=?;", -1, &stmt, NULL) == SQLITE_OK) {
		Plugin_BindText(stmt, 1, xid);
		if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL)
			gen = (int)sqlite3_column_int64(stmt, 0) + 1;
		sqlite3_finalize(stmt);
	}
	return gen;
}

static void Plugin_RecordCompileFailure(PluginInstance* inst, const char* sError)
{
	sqlite3_stmt* stmt = NULL;
	int gen = Plugin_NextGeneration(inst->xid);
	/* v1 语义：编译失败也落代际行（state=failed + 聚合错误详情）供后台展示 */
	if (sqlite3_prepare_v2(G_DB,
		"INSERT INTO plugin_generation (instance_id, generation, package_version, state, compile_hash, load_time, start_time, stop_time, health_status, error_message, xid) "
		"VALUES (NULL, ?, ?, 'failed', '', ?, NULL, ?, '', ?, ?);", -1, &stmt, NULL) == SQLITE_OK) {
		char* sVersion = ValueText(inst->manifest, "version");
		sqlite3_bind_int(stmt, 1, gen);
		Plugin_BindText(stmt, 2, sVersion ? sVersion : "");
		sqlite3_bind_int64(stmt, 3, XAdmin_UnixNowUs());
		sqlite3_bind_int64(stmt, 4, XAdmin_UnixNowUs());
		Plugin_BindText(stmt, 5, sError);
		Plugin_BindText(stmt, 6, inst->xid);
		sqlite3_step(stmt);
		sqlite3_finalize(stmt);
	}
}

static bool Content_ApplyPluginRevision(PluginInstance* inst);
#include "plugin_content_activation.h"

static void Plugin_RemoveRoutes(PluginInstance* inst)
{
	for (size_t i = 0; i < inst->routeCount; i++) Plugin_DropStaticRoute(inst->routes[i]);
	inst->routeCount = 0;
	RouteInfo routes[ROUTE_DYNAMIC_MAX];
	size_t count = 0;
	for (size_t i = 0; i < G_DynamicCount; i++)
		if (G_DynamicRoutes[i].PluginOwner != inst) routes[count++] = G_DynamicRoutes[i];
	if (count != G_DynamicCount) {
		xpattern* matcher = NULL;
		/* A failed rebuild must not retain callbacks from the unloaded image. */
		RouteHTTP_BuildDynamic(routes, count, &matcher);
		for (size_t i = 0; i < G_DynamicCount; i++)
			if (G_DynamicRoutes[i].PluginOwner == inst) Plugin_FreeDynamicRoute(&G_DynamicRoutes[i]);
		RouteHTTP_InstallDynamic(routes, count, matcher);
	}
	/* 退出中的旧宿主不能用旧路由表清理新宿主的记录。 */
	if (!G_PluginChannelsStopping) Plugin_ReloadPermissionCaches();
}

static bool Plugin_RecordActive(PluginInstance* inst)
{
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(G_DB,
		"UPDATE plugin_runtime SET status='running',enabled=1,active_generation=?1,update_time=?2 WHERE xid=?3 AND active_generation<=?1",
		-1, &stmt, NULL) == SQLITE_OK;
	if (ok) {
		sqlite3_bind_int(stmt, 1, inst->generation);
		sqlite3_bind_int64(stmt, 2, XAdmin_UnixNowUs());
		Plugin_BindText(stmt, 3, inst->xid);
		ok = DB_Write(stmt, true);
	}
	sqlite3_finalize(stmt);
	return ok && PluginContent_Approve(inst);
}

static bool Plugin_InstallOnce(PluginInstance* inst, XAdminPluginHandle handle)
{
	if (!inst->desc->OnInstall) return true;
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT installed FROM plugin_runtime WHERE xid=?", -1, &stmt, NULL) != SQLITE_OK)
		return false;
	Plugin_BindText(stmt, 1, inst->xid);
	int rc = sqlite3_step(stmt);
	bool installed = rc == SQLITE_ROW && sqlite3_column_int(stmt, 0);
	sqlite3_finalize(stmt);
	if (installed) return true;
	if (rc != SQLITE_ROW || inst->desc->OnInstall(handle) != 0) return false;
	if (sqlite3_prepare_v2(G_DB, "UPDATE plugin_runtime SET installed=1 WHERE xid=?", -1, &stmt, NULL) != SQLITE_OK)
		return false;
	Plugin_BindText(stmt, 1, inst->xid);
	bool saved = DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	return saved;
}

static bool Plugin_StartCompiled(PluginInstance* inst, xvalue* config, char* sError, size_t iErrorSize)
{
	void* handle = inst;
	sqlite3_stmt* stmt = NULL;
	int gen = 0;

	/* 首次启动、重载和回滚都从本代清单读取资源目录，不能沿用上一次扫描的配置。 */
	const xvalue* resources = ValueGet(inst->manifest, "resources");
	snprintf(inst->pageDir, sizeof(inst->pageDir), "%s", Plugin_ResourceDirName(resources, "page"));
	snprintf(inst->templateDir, sizeof(inst->templateDir), "%s", Plugin_ResourceDirName(resources, "template"));
	snprintf(inst->optionDir, sizeof(inst->optionDir), "%s", Plugin_ResourceDirName(resources, "option"));
	snprintf(inst->staticDir, sizeof(inst->staticDir), "%s", Plugin_ResourceDirName(resources, "static"));
	inst->allowSourceMap = ValueBool(resources, "allowSourceMap") || ValueBool(resources, "staticAllowSourceMap");

	xrtDirCreateAll(inst->dataPath);
	char* sDbDir = xrtPathParent(inst->dbPath);
	if (sDbDir) { xrtDirCreateAll(sDbDir); xrtFree(sDbDir); }
	inst->config = config ? config : Plugin_LoadConfig(inst);
	if (!inst->config) inst->config = ValueObject();
	inst->activeLeases = 0;

	inst->genRowId = 0;
	if (sqlite3_prepare_v2(G_DB,
		"INSERT INTO plugin_generation (instance_id, generation, package_version, state, compile_hash, load_time, start_time, stop_time, health_status, error_message, xid) "
		"SELECT NULL, next, ?1, 'active', ?1 || ':' || next, ?2, ?2, NULL, '', '', ?3 "
		"FROM (SELECT COALESCE(MAX(generation),0)+1 AS next FROM plugin_generation WHERE xid=?3) "
		"WHERE next<=2147483647 RETURNING id,generation", -1, &stmt, NULL) == SQLITE_OK) {
		Plugin_BindText(stmt, 1, ValueText(inst->manifest, "version"));
		sqlite3_bind_int64(stmt, 2, XAdmin_UnixNowUs());
		Plugin_BindText(stmt, 3, inst->xid);
		if (sqlite3_step(stmt) == SQLITE_ROW) {
			int64 id = sqlite3_column_int64(stmt, 0);
			gen = sqlite3_column_int(stmt, 1);
			if (sqlite3_step(stmt) == SQLITE_DONE) inst->genRowId = id;
		}
		sqlite3_finalize(stmt);
	}
	inst->generation = gen;
	if (!inst->genRowId) {
		snprintf(sError, iErrorSize, "could not register plugin generation");
		xsDestroyTCC(inst->tcc);
		inst->tcc = NULL; inst->desc = NULL; inst->setGlobal = NULL;
		xrtValueRelease(inst->config);
		inst->config = NULL;
		return false;
	}

	/* 生命周期：OnLoad → 全局注入 → 首次 OnInstall → OnConfigChanged → OnStart */
	if (!PluginContent_Begin(inst)) {
		snprintf(sError, iErrorSize, "could not protect private database for activation");
		goto rollback;
	}
	inst->started = true; /* 注册函数在此之前须可用 */
	G_PluginRegIdx = (int)(inst - G_Plugins);
	if (inst->desc->OnLoad && inst->desc->OnLoad(&handle) != 0) {
		snprintf(sError, iErrorSize, "OnLoad failed");
		goto rollback;
	}
	/* 聚合上下文（v1 XAdminHostContext）：公共模板 + 插件身份段 */
	inst->hostContext = G_PluginHostContextTemplate;
	inst->hostContext.plugin_xid = inst->xid;
	inst->hostContext.plugin_root_path = inst->rootPath;
	inst->hostContext.plugin_data_path = inst->dataPath;
	inst->hostContext.plugin_private_db_path = inst->dbPath;
	inst->hostContext.main_db = G_DB;
	inst->hostContext.option_table = inst->config;
	inst->setGlobal(XADMIN_GLOBAL_HOST_CONTEXT, &inst->hostContext);
	inst->setGlobal(XADMIN_GLOBAL_MAIN_DB, G_DB);
	inst->setGlobal(XADMIN_GLOBAL_OPTION_TABLE, inst->config);
	inst->setGlobal(XADMIN_GLOBAL_PLUGIN_XID, inst->xid);
	inst->setGlobal(XADMIN_GLOBAL_PLUGIN_ROOT_PATH, inst->rootPath);
	inst->setGlobal(XADMIN_GLOBAL_PLUGIN_DATA_PATH, inst->dataPath);
	inst->setGlobal(XADMIN_GLOBAL_PLUGIN_PRIVATE_DB_PATH, inst->dbPath);
	if (!Plugin_InstallOnce(inst, handle)) {
		snprintf(sError, iErrorSize, "could not install plugin or record installation");
		goto rollback;
	}
	if (inst->desc->OnConfigChanged && inst->desc->OnConfigChanged(handle, inst->config) != 0) {
		snprintf(sError, iErrorSize, "OnConfigChanged rejected initial configuration");
		goto rollback;
	}

	/* 原生内容包只在私库管理自己的事务。主库登记和代际审批一起提交，
	 * 普通插件和兼容引擎仍可在 OnStart 自行开启主库事务。 */
	const char* engine = ValueText(ValueGet(inst->manifest, "runtime"), "contentEngine");
	bool batch = inst->contentImage && engine && !strcmp(engine, "native-core");
	if (batch && (!sqlite3_get_autocommit(G_DB) || !DB_BeginWrite())) {
		snprintf(sError, iErrorSize, "could not begin content registration");
		goto rollback;
	}
	inst->deferAuth = batch;
	inst->authDirty = false;
	bool started = !inst->desc->OnStart || inst->desc->OnStart(handle) == 0;
	inst->deferAuth = false;
	bool writing = batch ? !sqlite3_get_autocommit(G_DB) :
		started && (!inst->contentImage || sqlite3_get_autocommit(G_DB)) && DB_BeginWrite();
	if (!writing || !DB_EndWrite(started && (!inst->authDirty || Auth_UpdateURIS()) && Plugin_RecordActive(inst))) {
		snprintf(sError, iErrorSize, started ? "could not record active plugin generation" : "OnStart failed");
		goto rollback;
	}
	if (inst->authDirty) Auth_ReloadAll();
	if (inst->contentImage) {
		PluginContent_Discard(inst->xid, inst->contentImage, false);
		void (*activated)(void) = (void (*)(void))tcc_get_symbol(inst->tcc, "XAdmin_ContentActivated");
		if (activated) activated();
	}
	G_PluginRegIdx = -1;
	printf("[plugin] started %s (generation %d)\n", inst->xid, gen);
	return true;
rollback:
	G_PluginRegIdx = -1;
	/* GR2 同 Plugin_Stop：回调前关门；GR4 路由兜底出表。 */
	bool entered = inst->started;
	inst->started = false;
	if (entered && inst->desc && inst->desc->OnStop) inst->desc->OnStop(handle);
	if (entered && (!DB_BeginWrite() || !DB_EndWrite(Plugin_RetireResources(inst))))
		printf("[plugin][error] could not roll back resources for %s\n", inst->xid);
	Plugin_CleanupResources(inst);
	if (entered && inst->desc && inst->desc->OnUnload) inst->desc->OnUnload(handle);
	Plugin_RemoveRoutes(inst);
	inst->desc = NULL;
	inst->setGlobal = NULL;
	xsDestroyTCC(inst->tcc);
	inst->tcc = NULL;
	CacheRetire(inst->config);
	inst->config = NULL;
	if (inst->genRowId)
		Plugin_Exec(xrtFormat("UPDATE plugin_generation SET state='stopped', stop_time=%lld, error_message='start failed' WHERE id=%lld;", XAdmin_UnixNowUs(), inst->genRowId));
	Plugin_Exec(xrtFormat("UPDATE plugin_runtime SET status='error' WHERE xid='%s';", inst->xid));
	return false;
}

static bool Plugin_Start(PluginInstance* inst, char* error, size_t size)
{
	if (inst->started) return true;
	if (inst->stopping) return false;
	if (PluginContent_IsManaged(inst->manifest)) {
		if (!PluginContent_Recover(inst) || (!inst->contentImage &&
			(!PluginContent_CanBootstrap(inst) || !PluginContent_Snapshot(inst, false)))) {
			snprintf(error, size, "approved content package or recovery database unavailable");
			return false;
		}
	}
	if (!Plugin_Compile(inst, error, size, false)) {
		Plugin_RecordCompileFailure(inst, error);
		return false;
	}
	bool started = Plugin_StartCompiled(inst, NULL, error, size);
	if (!started && inst->contentImage && !PluginContent_Recover(inst))
		printf("[plugin][error] private database recovery pending for %s\n", inst->xid);
	return started;
}

static bool Plugin_StopInstance(PluginInstance* inst, bool keepImage, bool disable)
{
	const XAdminPluginDescriptor* desc;
	if (!inst->started) return !disable || Plugin_RecordStop(inst, true);
	if (!Plugin_RecordStop(inst, disable)) {
		printf("[plugin][error] could not record stop for %s\n", inst->xid);
		/* 显式禁用和重载失败时保留可用的原实例。宿主退出仍须释放回调和代码。 */
		if (disable || keepImage) return false;
	}
	desc = inst->desc;
	/* GR2：回调期间先关门——Register* 被 started 门控拒绝，Unregister* 不受影响。 */
	inst->started = false;
	inst->stopping = true;
	PluginChannel_Stop(inst); /* joins without G_RequestLock; code/state still live */
	if (desc && desc->OnStop) desc->OnStop(inst);
	Plugin_CleanupResources(inst);
	if (desc && desc->OnUnload) desc->OnUnload(inst);
	Plugin_RemoveRoutes(inst);
	inst->desc = NULL;
	inst->setGlobal = NULL;
	/* GR1：有未释放服务租借时不销毁代码镜像，压入退役队列等 ReleaseService 回收。 */
	if (inst->tcc && !keepImage) {
		if (inst->activeLeases > 0) {
			int k, slot = -1;
			for (k = 0; k < PLUGIN_TCC_RETIRE_MAX; k++)
				if (!G_PluginTccRetired[k].used) { slot = k; break; }
			if (slot >= 0) {
				G_PluginTccRetired[slot].used = true;
				G_PluginTccRetired[slot].tcc = inst->tcc;
				G_PluginTccRetired[slot].leases = inst->activeLeases;
			} else {
				/* 队列满退化为泄漏代码镜像而非悬垂指针。 */
				printf("[plugin][warn] tcc retire queue full; leak image of %s (leases=%d)\n",
					inst->xid, inst->activeLeases);
			}
			inst->activeLeases = 0;
			inst->tcc = NULL;
		} else {
			xsDestroyTCC(inst->tcc);
			inst->tcc = NULL;
		}
	}
	CacheRetire(inst->config);
	inst->config = NULL;
	inst->genRowId = 0;
	printf("[plugin] stopped %s\n", inst->xid);
	inst->stopping = false;
	return true;
}

/* ==================== 管理操作（供路由与插件 API） ==================== */

static bool PluginHost_SetEnabled(PluginInstance* inst, bool bEnable, bool adminRequest)
{
	char sError[2096] = {0};
	if (!inst) return false;
	if (inst->stopping || inst->compiling || inst->periodicPaused) return false;
	if (G_PluginChannelCallbacks || G_PluginChannelsStopping) return false;
	if (!bEnable && inst->activeIo) return false;
	if (G_PluginRegIdx >= 0) return false; /* GR3：插件启动期间禁止换代操作（防重入） */
	if (bEnable) {
		if (inst->started) return true;
		if (PluginContent_IsManaged(inst->manifest)) return PluginHost_Reload(inst, adminRequest);
		if (!Plugin_Start(inst, sError, sizeof(sError))) {
			printf("[plugin] enable failed %s: %s\n", inst->xid, sError);
			Plugin_Exec(xrtFormat("UPDATE plugin_runtime SET status='error' WHERE xid='%s';", inst->xid));
			return false;
		}
		return true;
	}
	return Plugin_StopInstance(inst, false, true);
}

/* The admin endpoint can wait for the periodic gate without holding the
 * request lock. Pausing launches lets pinned requests finish on this image. */
static bool Plugin_WaitPeriodicForReload(PluginInstance* inst)
{
	if (!inst || inst->periodicPaused) return false;
	if (!inst->activeIo) return true;
	if (!G_PluginPeriodicIdle || !inst->periodicGate || inst->activeIo != inst->periodicPins) return false;
	inst->periodicPaused = true;
	XAdminDeadline deadline = XAdmin_DeadlineAfterMs(5000);
	int64 remaining;
	while (inst->activeIo && inst->activeIo == inst->periodicPins &&
		(remaining = XAdmin_DeadlineRemainingMs(deadline)) > 0)
		xrtCondWaitFor(G_PluginPeriodicIdle, G_RequestLock, remaining);
	inst->periodicPaused = false;
	return !inst->activeIo;
}

static bool PluginHost_Reload(PluginInstance* inst, bool adminRequest)
{
	if (!inst || inst->stopping || inst->compiling || inst->periodicPaused || inst->activeIo || inst->activeLeases) return false;
	if (G_PluginChannelCallbacks || G_PluginChannelsStopping || G_PluginRegIdx >= 0) return false;

	char error[2096] = {0};
	char* package = PluginContent_IsManaged(inst->manifest) ? xrtFormat("%s/plugin/%s", AppPath, inst->xid) :
		xrtStrDup(inst->rootPath);
	char* path = package ? xrtPathJoin(package, "plugin.json") : NULL;
	xvalue* manifest = path ? Plugin_LoadFlatJson(path) : NULL;
	xrtFree(path);
	const char* manifestXid = ValueText(manifest, "xid");
	if (!manifestXid || strcmp(manifestXid, inst->xid) || !package ||
		strlen(package) >= sizeof(inst->rootPath) ||
		PluginContent_IsManaged(inst->manifest) != PluginContent_IsManaged(manifest)) {
		xrtValueRelease(manifest);
		xrtFree(package);
		return false;
	}
	PluginInstance candidate = {0};
	strcpy(candidate.xid, inst->xid);
	strcpy(candidate.rootPath, package);
	xrtFree(package);
	candidate.manifest = manifest;
	if (PluginContent_IsManaged(manifest)) {
		inst->compiling = adminRequest;
		if ((!inst->started && !PluginContent_Recover(inst)) || !PluginContent_Snapshot(&candidate, adminRequest)) {
			inst->compiling = false;
			xrtValueRelease(manifest);
			return false;
		}
	}
	bool compiled = Plugin_Compile(&candidate, error, sizeof(error), inst->compiling);
	bool busy = compiled && inst->compiling && (!Plugin_WaitPeriodicForReload(inst) ||
		inst->activeLeases || G_PluginChannelCallbacks || G_PluginChannelsStopping);
	inst->compiling = false;
	if (!compiled) {
		Plugin_RecordCompileFailure(&candidate, error);
		PluginContent_Discard(candidate.xid, candidate.contentImage, true);
		printf("[plugin] reload compile failed %s: %s\n", inst->xid, error);
		xrtValueRelease(manifest);
		return false;
	}

	char previousRoot[PLUGIN_PATH_MAX];
	strcpy(previousRoot, inst->rootPath);
	int previousContentImage = inst->contentImage;
	TCCState* previousImage = inst->tcc;
	const XAdminPluginDescriptor* previousDescriptor = inst->desc;
	void (*previousGlobals)(int, void*) = inst->setGlobal;
	xvalue* previousManifest = inst->manifest;
	xvalue* previousConfig = inst->started ? xrtValueRetain(inst->config) : NULL;
	/* 编译期间旧版可能取得新租约、处理读写或写入待迁移文件。 */
	if (busy || (candidate.contentImage && !PluginContent_SaveLegacyState(inst)) ||
		(inst->started && !Plugin_StopInstance(inst, true, false))) {
		xsDestroyTCC(candidate.tcc);
		PluginContent_Discard(candidate.xid, candidate.contentImage, true);
		xrtValueRelease(previousConfig);
		xrtValueRelease(manifest);
		return false;
	}
	inst->manifest = manifest;
	strcpy(inst->rootPath, candidate.rootPath);
	inst->contentImage = candidate.contentImage;
	inst->tcc = candidate.tcc;
	inst->desc = candidate.desc;
	inst->setGlobal = candidate.setGlobal;
	if (!Plugin_StartCompiled(inst, NULL, error, sizeof(error))) {
		printf("[plugin] reload start failed %s: %s\n", inst->xid, error);
		xrtValueRelease(manifest);
		inst->manifest = previousManifest;
		strcpy(inst->rootPath, previousRoot);
		inst->contentImage = previousContentImage;
		bool recovered = !candidate.contentImage || PluginContent_Recover(inst);
		if (candidate.contentImage && recovered) {
			PluginContent_Discard(inst->xid, candidate.contentImage, false);
			PluginContent_Discard(inst->xid, candidate.contentImage, true);
		}
		if (previousImage && recovered) {
			inst->tcc = previousImage;
			inst->desc = previousDescriptor;
			inst->setGlobal = previousGlobals;
			error[0] = 0;
			if (!Plugin_StartCompiled(inst, previousConfig, error, sizeof(error)))
				printf("[plugin][error] previous generation could not restart %s: %s\n", inst->xid, error);
		} else {
			if (previousImage) xsDestroyTCC(previousImage);
			xrtValueRelease(previousConfig);
			if (!recovered) printf("[plugin][error] private database recovery pending for %s\n", inst->xid);
		}
		return false;
	}
	xrtValueRelease(previousManifest);
	xrtValueRelease(previousConfig);
	if (previousImage) xsDestroyTCC(previousImage);
	PluginContent_Discard(inst->xid, previousContentImage, true);
	return true;
}

/* ==================== HostContext 聚合注入 ==================== */

/* XS 可独立于站点部署。宿主持有可执行文件路径，直到所有插件停止。 */
static void PluginHost_ContextInit(const XS_HostInfo* host)
{
	memset(&G_PluginHostContextTemplate, 0, sizeof(G_PluginHostContextTemplate));
	G_PluginHostContextTemplate.size = (uint32_t)sizeof(XAdminHostContext);
	G_PluginHostContextTemplate.abi_version = XADMIN_ABI_VERSION;
	G_PluginHostContextTemplate.exe_path = xrtPathExecutable();
	G_PluginHostContextTemplate.app_path = AppPath;
	G_PluginHostContextTemplate.web_path = host && host->Path ? host->Path : "";
	G_PluginHostContextTemplate.db_path = DBPath;
	G_PluginHostContextTemplate.log_path = xrtPathJoin(AppPath, "logs");
	G_PluginHostContextTemplate.temp_path = xrtPathJoin(AppPath, "temp");
	G_PluginHostContextTemplate.page_path = xrtPathJoin(AppPath, "page");
	G_PluginHostContextTemplate.site_page_path = G_SitePagePath ? G_SitePagePath : xrtPathJoin(AppPath, "site");
	G_PluginHostContextTemplate.tool_path = xrtPathJoin(AppPath, "tool");
	G_PluginHostContextTemplate.option_path = OptionPath;
	G_PluginHostContextTemplate.install_path = AppDataPath("install");
	G_PluginHostContextTemplate.template_path = xrtPathJoin(AppPath, "template");
	G_PluginHostContextTemplate.attachment_path = AttachmentPath ? AttachmentPath : AppDataPath("uploads");
}

/* ==================== 扫描与初始化 ==================== */

/* "a.b.c" 三元组比较（v1 PS_ManifestCompareVersion 轻量版）。 */
static int Plugin_CompareVersion(const char* a, const char* b)
{
	int ai[3] = {0, 0, 0}, bi[3] = {0, 0, 0};
	int i;
	sscanf(a ? a : "", "%d.%d.%d", &ai[0], &ai[1], &ai[2]);
	sscanf(b ? b : "", "%d.%d.%d", &bi[0], &bi[1], &bi[2]);
	for (i = 0; i < 3; i++) {
		if (ai[i] < bi[i]) return -1;
		if (ai[i] > bi[i]) return 1;
	}
	return 0;
}

static int Plugin_ScanProc(const char* path, size_t size, bool directory, void* param)
{
	(void)size; (void)param;
	if (!directory || G_PluginCount >= PLUGIN_MAX) return 0;
	const char* xid = path + strlen(path);
	while (xid > path && xid[-1] != '/' && xid[-1] != '\\') xid--;
	if (!Plugin_XidValid(xid)) return 0;
	int image = 0;
	char root[PLUGIN_PATH_MAX];
	xvalue* manifest = PluginContent_LoadApproved(xid, &image, root, sizeof(root));
	if (!manifest && !image) {
		char* file = xrtPathJoin(path, "plugin.json");
		manifest = file ? Plugin_LoadFlatJson(file) : NULL;
		xrtFree(file);
	}
	if (!manifest) return 0;

	xvalue* compat = ValueGet(manifest, "compat");
	xvalue* build = ValueGet(manifest, "build");
	const char* name = ValueText(manifest, "xid");
	const char* maxHost = ValueText(compat, "maxHostVersion");
	const char* minHost = ValueText(compat, "minHostVersion");
	if (ValueInt(manifest, "formatVersion") != 4 || ValueInt(compat, "abiVersion") > XADMIN_ABI_VERSION ||
		!build || !ValueText(build, "entry") || !ValueText(manifest, "name") || !ValueText(manifest, "title") ||
		!ValueText(manifest, "version") || !ValueText(manifest, "kind") || (name && strcmp(name, xid)) ||
		(maxHost && *maxHost && Plugin_CompareVersion(maxHost, PLUGIN_HOST_VERSION) < 0)) {
		printf("[plugin][warn] manifest invalid, skipped: %s\n", xid);
		xrtValueRelease(manifest);
		return 0;
	}
	if (minHost && *minHost && Plugin_CompareVersion(minHost, PLUGIN_HOST_VERSION) > 0)
		printf("[plugin][warn] %s requires host >= %s (running %s)\n", xid, minHost, PLUGIN_HOST_VERSION);
	PluginInstance* inst = Plugin_AddInstance(image ? root : path, xid, manifest);
	if (inst) inst->contentImage = image;
	else {
		printf("[plugin][warn] data path unavailable, skipped: %s\n", xid);
		xrtValueRelease(manifest);
	}
	return 0;
}

static bool Plugin_SyncDatabase(void)
{
	PluginCatalog catalog = {0};
	if (!G_PluginCount) return true;
	/* 在读快照前取得写权限，避免宿主换代时与旧代写入相互等待。 */
	if (!Plugin_Exec("BEGIN IMMEDIATE")) return false;
	bool ok = Plugin_PrepareCatalog(&catalog);
	for (size_t i = 0; ok && i < G_PluginCount; ) {
		PluginInstance* inst = &G_Plugins[i];
		size_t size = 0;
		char* text = Plugin_ReadManifest(inst->rootPath, &size);
		bool saved = Plugin_SyncEntry(&catalog, inst, "local", text, size);
		xrtFree(text);
		if (saved) { ++i; continue; }
		/* 单个包写入失败时，回滚这对记录，仅跳过该插件。启动前实例尚未对外发布。 */
		printf("[plugin][error] catalog sync failed for %s, skipped\n", inst->xid);
		xrtValueRelease(inst->manifest);
		--G_PluginCount;
		memmove(inst, inst + 1, (G_PluginCount - i) * sizeof(*inst));
		ok = !sqlite3_get_autocommit(G_DB);
	}
	Plugin_CloseCatalog(&catalog);
	if (ok && Plugin_Exec("COMMIT")) return true;
	Plugin_Exec("ROLLBACK");
	return false;
}

static bool PluginHost_Init(void)
{
	char* sPluginRoot;
	printf("        PluginHost_Init \n");
	G_PluginPeriodicStop = false;
	G_PluginPeriodicIdle = xrtCondCreate();
	memset(G_PluginEvents, 0, sizeof(G_PluginEvents));
	memset(G_PluginHooks, 0, sizeof(G_PluginHooks));
	memset(G_PluginServices, 0, sizeof(G_PluginServices));

	if (!G_PluginPeriodicIdle || !Plugin_Exec("CREATE TABLE IF NOT EXISTS plugin_content_activation("
		"xid TEXT PRIMARY KEY,approved INTEGER NOT NULL,pending INTEGER NOT NULL);")) return false;
	sPluginRoot = xrtPathJoin(AppPath, "plugin");
	if (sPluginRoot && xrtDirExists(sPluginRoot))
		DirScan(sPluginRoot, false, Plugin_ScanProc, NULL);
	if (sPluginRoot) xrtFree(sPluginRoot);
	/* An approved package can still boot after its candidate directory was
	 * removed or its candidate manifest was damaged. */
	sqlite3_stmt* approved = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT xid FROM plugin_content_activation WHERE approved>0", -1, &approved, NULL) == SQLITE_OK) {
		while (sqlite3_step(approved) == SQLITE_ROW) {
			const char* xid = (const char*)sqlite3_column_text(approved, 0);
			if (!Plugin_XidValid(xid) || Plugin_Find(xid)) continue;
			char* path = xrtFormat("%s/plugin/%s", AppPath, xid);
			if (path) Plugin_ScanProc(path, 0, true, NULL);
			xrtFree(path);
		}
	}
	sqlite3_finalize(approved);
	Plugin_ConvertLegacyPaths();
	if (!Plugin_SyncDatabase()) return false;
	for (size_t i = 0; i < G_PluginCount; i++) {
		PluginInstance* inst = &G_Plugins[i];
		if (PluginContent_IsManaged(inst->manifest)) PluginContent_RecoverAtBoot(inst);
	}

	/* 启动 enabled=1 的插件（依赖检查：manifest dependencies.plugins 须已启用） */
	{
		sqlite3_stmt* stmt = NULL;
		if (sqlite3_prepare_v2(G_DB, "SELECT xid FROM plugin_runtime WHERE enabled=1;", -1, &stmt, NULL) == SQLITE_OK) {
			while (sqlite3_step(stmt) == SQLITE_ROW) {
				const char* sXid = (const char*)sqlite3_column_text(stmt, 0);
				PluginInstance* inst = Plugin_Find(sXid);
				char sError[256] = {0};
				if (!inst) continue;
				{
					xvalue* arrDeps = ValueGet(
						ValueGet(inst->manifest, "dependencies"), "plugins");
					bool bMissing = false;
					if (arrDeps && xrtValueType(arrDeps) == XVALUE_ARRAY)
						for (uint32 d = 0; d < ValueCount(arrDeps); d++) {
							str sDep = ValueArrayText(arrDeps, d);
							sqlite3_stmt* chk = NULL;
							int bOn = 0;
							if (sqlite3_prepare_v2(G_DB, "SELECT enabled FROM plugin_runtime WHERE xid=?;", -1, &chk, NULL) == SQLITE_OK) {
								Plugin_BindText(chk, 1, sDep);
								if (sqlite3_step(chk) == SQLITE_ROW) bOn = sqlite3_column_int(chk, 0);
								sqlite3_finalize(chk);
							}
							if (!bOn) {
								printf("[plugin] dependency not enabled: %s needs %s\n", sXid, sDep);
								Plugin_Exec(xrtFormat("UPDATE plugin_runtime SET status='error' WHERE xid='%s';", sXid));
								bMissing = true;
								break;
							}
						}
					if (bMissing) continue;
				}
				if (!Plugin_Start(inst, sError, sizeof(sError)))
				{
					printf("[plugin] start failed %s: %s\n", sXid, sError);
					Plugin_Exec(xrtFormat("UPDATE plugin_runtime SET status='error' WHERE xid='%s';", sXid));
				}
			}
			sqlite3_finalize(stmt);
		}
	}
	/* 孤儿菜单清理（v1 语义：菜单只在插件活跃时可见）：enabled 但本轮未启动
	 * （编译失败/依赖缺失）的插件，其历史菜单行软删——否则菜单在、路由无，
	 * 点进去 404 死链。插件再次启动时 upsert 复活（RegisterMenu 幂等）。 */
	{
		char sStarted[PLUGIN_NAME_MAX * PLUGIN_MAX + 8];
		size_t used = 0;
		size_t mi;
		sStarted[0] = '\0';
		for (mi = 0; mi < G_PluginCount; mi++) {
			if (G_Plugins[mi].started) {
				int n = snprintf(used < sizeof(sStarted) ? sStarted + used : NULL,
					used < sizeof(sStarted) ? sizeof(sStarted) - used : 0,
					"'%s',", G_Plugins[mi].xid);
				if (n < 0) break;
				if (used + (size_t)n >= sizeof(sStarted) - 2) break; /* 截断防护：留闭引号空间 */
				used += (size_t)n;
			}
		}
		if (used > 0) {
			sStarted[used - 1] = '\0'; /* 去尾逗号 */
			Plugin_Exec(xrtFormat(
				"UPDATE menu SET isDelete=1, updateTime=%lld WHERE isDelete=0 AND plugin_xid<>'' AND plugin_xid NOT IN (%s);",
				XAdmin_UnixNowUs(), sStarted));
				} else {
					/* 本轮零插件启动：清全部插件自有菜单 */
					Plugin_Exec(xrtFormat(
						"UPDATE menu SET isDelete=1, updateTime=%lld WHERE isDelete=0 AND plugin_xid<>'';",
						XAdmin_UnixNowUs()));
				}
	}
	return true;
}

static void PluginHost_Unit(void)
{
	size_t i;
	printf("        PluginHost_Unit \n");
	PluginAsync_Unit(); /* callbacks finish before plugin state/code and DB teardown */
	PluginChannel_Unit(); /* channels join before plugin state and code are released */
	for (i = 0; i < G_PluginCount; i++)
		Plugin_StopInstance(&G_Plugins[i], false, false);
	for (i = 0; i < G_PluginCount; i++) {
		xrtValueRelease(G_Plugins[i].manifest);
	}
	G_PluginCount = 0;
	if (G_PluginPeriodicIdle) xrtCondDestroy(G_PluginPeriodicIdle);
	G_PluginPeriodicIdle = NULL;
	xrtFree((void*)G_PluginHostContextTemplate.exe_path);
	xrtFree((void*)G_PluginHostContextTemplate.log_path);
	xrtFree((void*)G_PluginHostContextTemplate.temp_path);
	xrtFree((void*)G_PluginHostContextTemplate.page_path);
	if (G_PluginHostContextTemplate.site_page_path != G_SitePagePath)
		xrtFree((void*)G_PluginHostContextTemplate.site_page_path);
	xrtFree((void*)G_PluginHostContextTemplate.tool_path);
	xrtFree((void*)G_PluginHostContextTemplate.install_path);
	xrtFree((void*)G_PluginHostContextTemplate.template_path);
	if (G_PluginHostContextTemplate.attachment_path != AttachmentPath)
		xrtFree((void*)G_PluginHostContextTemplate.attachment_path);
	memset(&G_PluginHostContextTemplate, 0, sizeof(G_PluginHostContextTemplate));
}
