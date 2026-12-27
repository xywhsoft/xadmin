static DBList logList;
sqlite3_stmt* stmt_logs_add = NULL;
sqlite3_stmt* stmt_logs_clear = NULL;
static xmutex* G_LogsConfigLock;
static bool G_LogsCleanupEnabled;
static int G_LogsRetentionDays = 7;
static bool G_LogsCleanupSyncOK;
static int64 Logs_ExpiryCutoff(int days)
{
	return XAdmin_UnixNowUs() - (int64)days * 86400 * 1000000;
}
static void Logs_SyncCleanupConfig(void)
{
	bool enabled = Global_Int("admin_log_auto_cleanup") != 0;
	xrtMutexLock(G_LogsConfigLock);
	G_LogsCleanupEnabled = enabled;
	G_LogsRetentionDays = Global_Int("admin_log_retention_days");
	xrtMutexUnlock(G_LogsConfigLock);
	G_LogsCleanupSyncOK = Sched_EnsureLogCleanupTask(enabled, Global_Int("admin_log_cleanup_hour"));
	if (!G_LogsCleanupSyncOK) printf("[logs][error] failed to synchronize cleanup task: %s\n", sqlite3_errmsg(G_DB));
}
/* Worker 只用独立连接和日志配置锁，不访问请求锁或配置缓存。
 * Sched_Unit 在 Logs_Unit 前等待 worker，保证重载时的锁与回调寿命。 */
static bool Logs_RunScheduledCleanup(sqlite3* db, str* message)
{
	bool enabled; int days; sqlite3_stmt* stmt = NULL;
	xrtMutexLock(G_LogsConfigLock);
	enabled = G_LogsCleanupEnabled; days = G_LogsRetentionDays;
	xrtMutexUnlock(G_LogsConfigLock);
	if (!enabled) { *message = xrtStrDup("自动清理已关闭，本次跳过"); return true; }
	sqlite3_busy_timeout(db, 5000);
	bool ok = sqlite3_prepare_v3(db, "DELETE FROM logs WHERE createTime < ?", -1, 0, &stmt, NULL) == SQLITE_OK;
	if (ok) { sqlite3_bind_int64(stmt, 1, Logs_ExpiryCutoff(days)); ok = sqlite3_step(stmt) == SQLITE_DONE; }
	*message = ok ? xrtFormat("已清理 %d 天前的后台操作日志，共 %d 条", days, sqlite3_changes(db)) :
		xrtFormat("后台日志清理失败：%s", sqlite3_errmsg(db));
	sqlite3_finalize(stmt);
	return ok;
}



// init logs module
static bool Logs_Init(void)
{
	printf("        Logs_Init \n");
	G_LogsConfigLock = xrtMutexCreate();
	if (!G_LogsConfigLock) return false;

	if (sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_logs_createTime ON logs(createTime);", NULL, NULL, NULL) != SQLITE_OK) return false;
	if (!DB_PrepareList(&logList, "id,user,ip,uri,method,param,body,createTime",
		"logs", " WHERE uri LIKE ?1", "id DESC")) return false;
	int iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO logs (user, ip, uri, method, param, body, createTime) VALUES (?, ?, ?, ?, ?, ?, ?);", -1, SQL_PREPARE_DEFAULT, &stmt_logs_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Logs_Init [stmt_logs_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "DELETE FROM logs WHERE createTime < ?;", -1, SQL_PREPARE_DEFAULT, &stmt_logs_clear, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Logs_Init [stmt_logs_clear] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	return true;
}



// add access log
/* 敏感路由（注册标志 bMaskBody）只记录操作者、来源、路径、方法与时间，
 * 不保存查询串或请求体。其他路由的 POST/PUT 正文保持原有行为。 */
static bool Logs_Add(XS_RequestObject req, xvalue* session, bool mask)
{
	sqlite3_stmt* stmt = stmt_logs_add;
	const char* user = xrtValueType(session) == XVALUE_OBJECT ? ValueText(session, "user") : "(guest)";
	bool body = !mask && req->body && (xsReqMethodID(req) == XHTTP_METHOD_POST || xsReqMethodID(req) == XHTTP_METHOD_PUT);
	size_t size = body ? req->body_size : 0;
	if (size > INT_MAX ||
		sqlite3_bind_text(stmt, 1, user ? user : "(unknown)", -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 2, req->remote[0] ? req->remote : "(unknown)", -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 3, req->path, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 4, req->method, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 5, mask ? "" : req->query, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 6, body ? req->body : "", (int)size, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 7, XAdmin_UnixNowUs()) != SQLITE_OK) {
		DB_ResetStatement(stmt);
		return false;
	}
	return DB_Write(stmt, true);
}

static void Logs_ReplyUnavailable(XS_ResponseObject resp)
{
	xsHttpReplyAuto(resp, 503, HTTP_CT_JSON, "{\"result\":false,\"code\":503,\"message\":\"操作日志写入失败，请稍后重试\"}", 0);
}

// free logs module
void Logs_Unit()
{
	if (G_LogsConfigLock) xrtMutexDestroy(G_LogsConfigLock); G_LogsConfigLock = NULL;
	printf("        Logs_Unit \n");
	DB_FreeList(&logList);
	sqlite3_finalize(stmt_logs_add);
	sqlite3_finalize(stmt_logs_clear);
}
