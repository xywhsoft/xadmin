/* v1 安装向导契约（module/install.h + http.h 拦截）：
 * install.lock 缺失且 db/main.db 缺失 → 向导接管请求（放行必需静态资源）；GET 出 install.html
 * （客户端 SHA-256(用户名+"_xywhsoft_"+密码) 后 POST 到 /），POST 四步：
 * 在临时库执行 install/init.sql 并创建超管 → 发布 main.db → 业务段启动 → 写 install.lock。
 * 加固偏差：db/main.db 已存在而 lock 缺失视为存量部署，不进向导（v1 会复制
 * 预置库覆盖既有数据，本代拒绝覆盖）；密码必须为 64 位小写十六进制客户端哈希。 */
static bool G_Install;     /* install.lock 存在 */
static bool G_InstallMode; /* 向导接管中（未安装） */
static bool G_InstallBusy; /* 安装事务执行中（防并发重复提交） */

static bool G_BusinessStarted; /* main.c 暂定定义合并：向导据此判断业务段是否已拉起 */
static bool XAdmin_BusinessStart(XS_HostInfo* host); /* main.c 后段定义 */

/* The previous installer could leave an empty SQLite file before reading
 * the seed. Only that recognizable empty file is eligible for replacement. */
static bool Install_IsEmptyDatabase(const char* path)
{
	sqlite3* db = NULL;
	sqlite3_stmt* stmt = NULL;
	bool empty = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master LIMIT 1", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);
	if (db) sqlite3_close(db);
	return empty;
}

static void Install_Init(void)
{
	char* path = xrtPathJoin(AppPath, "install.lock");
	G_Install = xrtPathExists(path);
	xrtFree(path);
	G_InstallMode = !G_Install;
	if (G_InstallMode) {
		char* db = xrtPathJoin(DBPath, "main.db");
		if (xrtPathExists(db) && !Install_IsEmptyDatabase(db)) {
			G_InstallMode = false;
			printf("[xadmin][warn] install.lock missing but db/main.db present; treat as migrated deployment\n");
		}
		xrtFree(db);
	}
}

static bool Install_IsHex64(const char* text)
{
	return IsClientPasswordHash(text);
}

/* Only the wizard's public resources bypass installation interception. Exact
 * paths keep database/source files and encoded traversal in the wizard. */
static bool Install_IsPublicAsset(const char* path)
{
	static const char* assets[] = {
		"/layui/layui.js", "/layui/css/layui.css",
		"/layui/font/iconfont.eot", "/layui/font/iconfont.svg",
		"/layui/font/iconfont.ttf", "/layui/font/iconfont.woff", "/layui/font/iconfont.woff2"
	};
	size_t i;
	for (i = 0; i < sizeof(assets)/sizeof(assets[0]); i++)
		if (!strcmp(path, assets[i])) return true;
	return false;
}

static bool Install_ValidUsername(const char* user)
{
	size_t i, len;
	if (!user || (len = strlen(user)) < 3 || len > 32) return false;
	for (i = 0; i < len; i++) {
		char c = user[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      c == '-' || c == '_' || c == '.')) return false;
	}
	return true;
}

/* 创建超管：role=1 / authLevel=999（v1 同语义），随机 salt + 服务端二次哈希。 */
static bool Install_CreateAdmin(sqlite3* db, const char* user, const char* clientHash, char* err, size_t errSize)
{
	str salt = Util_Token();
	str pwd = salt ? ServerHashPassword(user, salt, clientHash) : NULL;
	xtime now = XAdmin_UnixNowUs();
	sqlite3_stmt* stmt = NULL;
	bool ok = false;

	if (!salt || !pwd) { snprintf(err, errSize, "hash material failed"); goto done; }
	if (sqlite3_prepare_v2(db,
		"INSERT INTO user (user, salt, pwd, role, authLevel, createTime, updateTime, isDelete) "
		"VALUES (?, ?, ?, 1, 999, ?, ?, 0);", -1, &stmt, NULL) != SQLITE_OK) {
		snprintf(err, errSize, "prepare failed: %s", sqlite3_errmsg(db));
		goto done;
	}
	sqlite3_bind_text(stmt, 1, user, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, salt, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 3, pwd, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 4, now);
	sqlite3_bind_int64(stmt, 5, now);
	if (sqlite3_step(stmt) != SQLITE_DONE) {
		snprintf(err, errSize, "admin insert failed: %s", sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		goto done;
	}
	sqlite3_finalize(stmt);
	ok = true;
done:
	xrtFree(salt);
	xrtFree(pwd);
	return ok;
}

/* Publish main.db only after the schema and administrator are durable. */
static bool Install_CreateDatabase(const char* user, const char* clientHash, char* err, size_t errSize)
{
	char* scriptPath = xrtPathJoin(AppPath, "install/init.sql");
	char* databasePath = xrtPathJoin(DBPath, "main.db");
	char* token = Util_Token();
	char* stagingPath = token ? xrtFormat("%s/install-%s.db", DBPath, token) : NULL;
	sqlite3* db = NULL;
	char* reason = NULL;
	size_t size = 0;
	char* script = scriptPath ? (char*)xrtFileReadAll(scriptPath, &size) : NULL;
	const char* sql = script;
	bool ok = false;
	if (!script || !size) {
		snprintf(err, errSize, "install/init.sql missing or empty");
		goto done;
	}
	if (!databasePath || !stagingPath) {
		snprintf(err, errSize, "could not allocate installation paths");
		goto done;
	}
	if (size >= 3 && !memcmp(script, "\xef\xbb\xbf", 3)) sql += 3;
	xrtDirCreateAll(DBPath);
	if (sqlite3_open(stagingPath, &db) != SQLITE_OK) {
		snprintf(err, errSize, "could not open installation database");
		goto done;
	}
	if (sqlite3_exec(db, sql, NULL, NULL, &reason) != SQLITE_OK) {
		snprintf(err, errSize, "init.sql exec failed: %s", reason ? reason : "?");
		goto done;
	}
	if (!Install_CreateAdmin(db, user, clientHash, err, errSize)) goto done;
	if (sqlite3_close(db) != SQLITE_OK) {
		snprintf(err, errSize, "could not close installation database");
		goto done;
	}
	db = NULL;
	bool replaceEmpty = xrtFileExists(databasePath) && Install_IsEmptyDatabase(databasePath);
	ok = xrtPathRename(stagingPath, databasePath, replaceEmpty);
	if (!ok) snprintf(err, errSize, "could not publish main.db");
done:
	if (db) sqlite3_close_v2(db);
	if (!ok && stagingPath && xrtFileExists(stagingPath)) xrtFileDelete(stagingPath);
	sqlite3_free(reason);
	xrtFree(script); xrtFree(scriptPath); xrtFree(databasePath); xrtFree(stagingPath); xrtFree(token);
	return ok;
}

static void Install_ReplyJSON(XAdminRequest* req, int code, bool result, const char* message)
{
	xvalue* reply = ValueObject(); size_t size = 0;
	ValueSetBool(reply, "result", result);
	ValueSetText(reply, "message", message);
	if (result) ValueSetText(reply, "loginPath", Option_GetAdminLoginPath());
	char* body = xrtJsonStringify(reply, false, &size);
	xsHttpReplyAuto(req, code, HTTP_CT_JSON, body, size);
	xrtFree(body);
	xrtValueRelease(reply);
}

/* 由 Protocol 在向导模式调用：接管一切请求。host 与 ServiceInit 收到的是同一
 * 宿主对象（请求视图侧为 const），安装链内沿用原指针。 */
static void Install_RequestWizard(const XS_HostInfo* host, XAdminRequest* req)
{
	char err[256] = {0};
	xvalue* form = NULL;
	str user = NULL; str clientHash = NULL;
	char* lockPath;

	if (xsReqMethodID(req) == XHTTP_METHOD_GET || xsReqMethodID(req) == XHTTP_METHOD_HEAD) {
		LoadPage(req, 200, HTTP_CT_HTML, "install.html");
		return;
	}
	if (xsReqMethodID(req) != XHTTP_METHOD_POST) {
		LoadPage(req, 404, HTTP_CT_HTML, "status/404.html");
		return;
	}
	if (G_InstallBusy) {
		Install_ReplyJSON(req, 409, false, "installation already in progress");
		return;
	}
	G_InstallBusy = true;

	form = JsonParseN(req->body, req->body_size);
	user = ValueText(form, "username");
	clientHash = ValueText(form, "password");
	if (!Install_ValidUsername(user) || !Install_IsHex64(clientHash)) {
		G_InstallBusy = false;
		xrtValueRelease(form);
		Install_ReplyJSON(req, 400, false, "invalid username or password hash");
		return;
	}
	if (!Install_CreateDatabase(user, clientHash, err, sizeof(err))) {
		G_InstallBusy = false;
		xrtValueRelease(form);
		Install_ReplyJSON(req, 500, false, err);
		return;
	}
	/* A restart can resume business initialization from the published database. */
	G_InstallMode = false;
	if (!XAdmin_BusinessStart((XS_HostInfo*)host)) {
		G_InstallBusy = false;
		xrtValueRelease(form);
		Install_ReplyJSON(req, 503, false, "database installed; business initialization failed");
		return;
	}
	lockPath = xrtPathJoin(AppPath, "install.lock");
	if (!xrtFileWriteAtomic(lockPath, (xbytesview){(cbytes)"xadmin installed", 17})) {
		xrtFree(lockPath);
		G_InstallBusy = false;
		xrtValueRelease(form);
		printf("[xadmin][warn] installed database; could not write install.lock\n");
		Install_ReplyJSON(req, 200, true, "xadmin 安装完成，安装标记写入失败");
		return;
	}
	xrtFree(lockPath);
	G_Install = true;
	G_InstallMode = false;
	G_InstallBusy = false;
	xrtValueRelease(form);
	printf("[xadmin] installed; administrator created\n");
	Install_ReplyJSON(req, 200, true, "xadmin 安装成功，即将进入登录页");
}
