/* 站点代码和静态资源使用 AppPath；站点数据统一从 DataPath 派生。 */
#define SQL_PREPARE_DEFAULT (SQLITE_PREPARE_PERSISTENT | SQLITE_PREPARE_DONT_LOG)
static char* AppPath;
static char* DataPath;
static char* DBPath;
static char* OptionPath;

static char* AppDataPath(const char* relative)
{
	return xrtPathJoin(DataPath, relative);
}
static const char* HTTP_CT_HTML = "Content-Type: text/html; charset=utf-8\r\n";
static const char* HTTP_CT_TEXT = "Content-Type: text/plain; charset=utf-8\r\n";
static const char* HTTP_CT_JSON = "Content-Type: application/json; charset=utf-8\r\n";
static sqlite3* G_DB;
static xmutex* G_RequestLock;
static bool G_Ready;
static xvalue* G_Option;
static bool G_AdminEntryEnabled;
static char* G_AdminEntryPath;

typedef void (*XAdminRouteProc)(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
typedef struct RouteInfo {
	XAdminRouteProc Proc[10];
	const char* Path; /* 权限配置键：静态 URI 或动态 pattern，不是某次捕获的实际路径。 */
	bool bAuth, bAdmin, bPutLog, bActive;
	bool bMaskBody; /* 攻击评审 F2：true 时该路由日志不记录请求体（口令类接口）。 */
	bool bPluginNamedAuth, bDynamic;
	bool bParallelRead;
	bool bIsolatedWrite;
	uint32 AuthID, AuthLevel;
	int DynamicPriority;
	void* PluginOwner; /* internal admission gate while a plugin joins channels */
	const char* DynamicGroup;
	uint64 Registration; /* plugin_resource.id，随动态路由一起换位 */
} RouteInfo;
static xmap* G_StaticRouteTableHTTP;
static const xhttpmethod G_Methods[10] = {
	XHTTP_METHOD_GET, XHTTP_METHOD_HEAD, XHTTP_METHOD_POST, XHTTP_METHOD_PUT,
	XHTTP_METHOD_DELETE, XHTTP_METHOD_CONNECT, XHTTP_METHOD_OPTIONS,
	XHTTP_METHOD_TRACE, XHTTP_METHOD_PATCH, XHTTP_METHOD_OTHER
};

/* 后台页面传入小写 SHA-256 hex，不能把明文或其他格式当作第一层哈希保存。 */
static bool IsClientPasswordHash(const char* hash)
{
	if (!hash || strlen(hash) != 64) return false;
	for (size_t i = 0; i < 64; ++i) {
		if (!((hash[i] >= '0' && hash[i] <= '9') || (hash[i] >= 'a' && hash[i] <= 'f'))) return false;
	}
	return true;
}

/* 密码算法保持 v1 契约，兼容既有 salt/pwd 和旧页面的客户端哈希。 */
static char* ServerHashPassword(const char* user, const char* salt, const char* client_hash)
{
	unsigned char digest[32]; char* combined; char* result;
	if (!user || !salt || !client_hash) return NULL;
	combined = xrtFormat("%s%s%s", user, salt, client_hash);
	if (!combined) return NULL;
	if (!xrtSha256(combined, strlen(combined), digest)) { xrtFree(combined); return NULL; }
	result = Util_HexUpper(digest, sizeof(digest));
	xrtFree(combined);
	return result;
}
