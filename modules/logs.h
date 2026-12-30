static DBList logList;
sqlite3_stmt* stmt_logs_add = NULL;
static xmutex* G_LogsConfigLock;
static bool G_LogsCleanupEnabled;
static int G_LogsRetentionDays = 7;
static int64 Logs_ExpiryCutoff(int days)
{
	return XAdmin_UnixNowUs() - (int64)days * 86400 * 1000000;
}
static bool Logs_SyncCleanupConfig(void)
{
	bool enabled = Global_Int("admin_log_auto_cleanup") != 0;
	xrtMutexLock(G_LogsConfigLock);
	G_LogsCleanupEnabled = enabled;
	G_LogsRetentionDays = Global_Int("admin_log_retention_days");
	xrtMutexUnlock(G_LogsConfigLock);
	if (Sched_EnsureLogCleanupTask(enabled, Global_Int("admin_log_cleanup_hour"))) return true;
	printf("[logs][error] failed to synchronize cleanup task: %s\n", sqlite3_errmsg(G_DB));
	return false;
}
/* 空表或没有过期记录时不申请写锁。删除后复用索引查询，避免触发器静默跳过部分记录。 */
static bool Logs_ClearExpired(sqlite3* db, int days, str* message)
{
	sqlite3_stmt *check = NULL, *remove = NULL;
	int64 cutoff = Logs_ExpiryCutoff(days), removed = 0;
	bool nested = !sqlite3_get_autocommit(db), started = false;
	int rc = SQLITE_ERROR;
	if (sqlite3_prepare_v2(db, "SELECT 1 FROM logs WHERE createTime < ? LIMIT 1", -1, &check, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(check, 1, cutoff) == SQLITE_OK) rc = sqlite3_step(check);
	if (rc == SQLITE_ROW) {
		sqlite3_reset(check);
		started = sqlite3_exec(db, "SAVEPOINT clear_logs", NULL, NULL, NULL) == SQLITE_OK;
		rc = SQLITE_ERROR;
		if (started && sqlite3_prepare_v2(db, "DELETE FROM logs WHERE createTime < ?", -1, &remove, NULL) == SQLITE_OK &&
			sqlite3_bind_int64(remove, 1, cutoff) == SQLITE_OK && sqlite3_step(remove) == SQLITE_DONE) {
			removed = sqlite3_changes64(db);
			rc = sqlite3_step(check);
		}
	}
	sqlite3_finalize(remove);
	sqlite3_finalize(check);
	bool ok = rc == SQLITE_DONE && (!started || sqlite3_exec(db, "RELEASE clear_logs", NULL, NULL, NULL) == SQLITE_OK);
	if (message) *message = ok ? xrtFormat("已清理 %d 天前的后台操作日志，共 %lld 条", days, (long long)removed) :
		xrtFormat("后台日志清理失败：%s", rc == SQLITE_ROW ? "仍有过期日志" : sqlite3_errmsg(db));
	if (started && !ok && !sqlite3_get_autocommit(db)) {
		if (!nested || sqlite3_exec(db, "ROLLBACK TO clear_logs; RELEASE clear_logs", NULL, NULL, NULL) != SQLITE_OK)
			sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
	}
	return ok;
}

/* Worker 只用独立连接和日志配置锁，不访问请求锁或配置缓存。
 * Sched_Unit 在 Logs_Unit 前等待 worker，保证重载时的锁与回调寿命。 */
static bool Logs_RunScheduledCleanup(sqlite3* db, str* message)
{
	bool enabled; int days;
	xrtMutexLock(G_LogsConfigLock);
	enabled = G_LogsCleanupEnabled; days = G_LogsRetentionDays;
	xrtMutexUnlock(G_LogsConfigLock);
	if (!enabled) { *message = xrtStrDup("自动清理已关闭，本次跳过"); return true; }
	sqlite3_busy_timeout(db, 5000);
	return Logs_ClearExpired(db, days, message);
}



// init logs module
static bool Logs_Init(void)
{
	printf("        Logs_Init \n");
	G_LogsConfigLock = xrtMutexCreate();
	if (!G_LogsConfigLock) return false;

	/* 按 id 倒序跳页、筛选 URI 时从索引扫描，只为当前页读取请求体。 */
	if (sqlite3_exec(G_DB,
		"CREATE INDEX IF NOT EXISTS idx_logs_createTime ON logs(createTime);"
		"CREATE INDEX IF NOT EXISTS idx_logs_id_uri ON logs(id,uri);", NULL, NULL, NULL) != SQLITE_OK) return false;
	if (!DB_PrepareList(&logList, "id,user,ip,uri,method,param,body,createTime",
		"logs INDEXED BY idx_logs_id_uri", " WHERE uri LIKE ?1", "id DESC")) return false;
	int iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO logs (user, ip, uri, method, param, body, createTime) VALUES (?, ?, ?, ?, ?, ?, ?);", -1, SQL_PREPARE_DEFAULT, &stmt_logs_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Logs_Init [stmt_logs_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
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
}
