static bool DB_Init(void)
{
	char* file = xrtPathJoin(DBPath, "main.db");
	int result;
	/* 禁止路径错误时静默创建空库；初始迁移由工具显式执行。 */
	if (!file || !xrtFileExists(file)) { xrtFree(file); return false; }
	result = sqlite3_open_v2(file, &G_DB, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
	xrtFree(file);
	if (result != SQLITE_OK) return false;
	sqlite3_busy_timeout(G_DB, 5000);
	return true;
}
static void DB_Unit(void)
{
	if (!G_DB) return;
	/* close_v2 会把仍有语句的连接留待最后一条语句释放，先检查旧代是否清理完整。 */
	int rc = sqlite3_close(G_DB);
	if (rc != SQLITE_OK) sqlite3_close_v2(G_DB);
	G_DB = NULL;
	printf("        DB_Unit close=%d\n", rc);
}

/* 旧库的本地日历秒按当前时差近似换算为 Unix 微秒。版本 3 只补版本 2 遗漏的列，
 * 同列中已换算的值和 0 均保留。版本号与数据一起提交。 */
static bool DB_MigrateTimeUnits(void)
{
	static const struct { const char* table; const char* columns[8]; bool added; } tables[] = {
		{"attachment", {"createTime", NULL}},
		{"attachmentOrder", {"createTime", NULL}},
		{"auth", {"createTime", "updateTime", NULL}},
		{"authGroup", {"createTime", "updateTime", NULL}},
		{"logs", {"createTime", NULL}},
		{"member", {"createTime", "updateTime", NULL}},
		{"memberAuth", {"createTime", "updateTime", NULL}},
		{"memberAuthGroup", {"createTime", "updateTime", NULL}},
		{"memberBalanceLog", {"createTime", NULL}},
		{"memberGroup", {"createTime", "updateTime", NULL}},
		{"menu", {"createTime", "updateTime", NULL}},
		{"plugin_generation", {"load_time", "start_time", "stop_time", NULL}},
		{"plugin_instance", {"create_time", "update_time", NULL}},
		{"plugin_migration_log", {"exec_time", NULL}},
		{"plugin_package", {"install_time", NULL}},
		{"plugin_resource", {"create_time", NULL}},
		{"plugin_runtime", {"create_time", "update_time", NULL}},
		{"role", {"createTime", "updateTime", NULL}},
		{"uris", {"createTime", "updateTime", NULL}},
		{"user", {"createTime", "updateTime", NULL}},
		{"sched_task", {"onceAt", "startAt", "nextRunAt", "lastRunAt", "lastFinishAt", "createTime", "updateTime", NULL}},
		{"sched_run_log", {"startTime", "finishTime", NULL}},
		{"notify_message", {"createTime", NULL}},
		{"notify_recipient", {"readTime", "deleteTime", NULL}},
		{"member_notify_setting", {"updateTime", NULL}},
		{"mail_task", {"nextRetryAt", "createTime", NULL}},
		{"mail_log", {"createTime", NULL}},
		{"notify_recipient", {"createTime", NULL}, true},
		{"mail_task", {"updateTime", "sendTime", NULL}, true},
		{"mail_template", {"createTime", "updateTime", NULL}, true},
		{"standalone_page", {"createTime", "updateTime", NULL}, true},
	};
	xdatetime local;
	char sql[512], filter[128];
	sqlite3_stmt* stmt = NULL;

	if (sqlite3_prepare_v2(G_DB, "PRAGMA user_version", -1, &stmt, NULL) != SQLITE_OK) return false;
	int rc = sqlite3_step(stmt);
	int version = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : 0;
	sqlite3_finalize(stmt);
	if (rc != SQLITE_ROW) return false;
	if (version >= 3) return true;
	if (!xrtTimeLocal(xrtNow(), &local) || sqlite3_exec(G_DB, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
		return false;
	/* 自装表可能尚未创建。只有确实缺表才跳过，查询失败不能推进版本。 */
	bool ok = sqlite3_prepare_v2(G_DB,
		"SELECT EXISTS(SELECT 1 FROM sqlite_schema WHERE type='trigger' AND tbl_name=?1 COLLATE NOCASE) "
		"FROM sqlite_schema WHERE type='table' AND name=?1 COLLATE NOCASE",
		-1, &stmt, NULL) == SQLITE_OK;
	for (size_t i = 0; ok && i < sizeof(tables) / sizeof(tables[0]); i++) {
		if (version == 2 && !tables[i].added) continue;
		rc = sqlite3_bind_text(stmt, 1, tables[i].table, -1, SQLITE_STATIC);
		if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
		bool triggers = rc == SQLITE_ROW && sqlite3_column_int(stmt, 0);
		sqlite3_reset(stmt);
		if (rc == SQLITE_DONE) continue;
		ok = rc == SQLITE_ROW;
		for (size_t c = 0; ok && c < 8 && tables[i].columns[c]; c++) {
			const char* column = tables[i].columns[c];
			snprintf(filter, sizeof(filter), "%s > 62167219200 AND %s < 64000000000", column, column);
			snprintf(sql, sizeof(sql), "UPDATE %s SET %s = (%s - 62167219200 - %lld) * 1000000 WHERE %s",
				tables[i].table, column, column, (long long)local.Offset, filter);
			ok = sqlite3_exec(G_DB, sql, NULL, NULL, NULL) == SQLITE_OK;
			/* RAISE(IGNORE) 不报错。仅在有触发器时复查，避免常规升级重复扫描。 */
			if (ok && triggers) {
				sqlite3_stmt* check = NULL;
				snprintf(sql, sizeof(sql), "SELECT 1 FROM %s WHERE %s LIMIT 1", tables[i].table, filter);
				ok = sqlite3_prepare_v2(G_DB, sql, -1, &check, NULL) == SQLITE_OK && sqlite3_step(check) == SQLITE_DONE;
				sqlite3_finalize(check);
			}
		}
	}
	sqlite3_finalize(stmt);
	if (ok && sqlite3_exec(G_DB, "PRAGMA user_version=3; COMMIT", NULL, NULL, NULL) == SQLITE_OK) return true;
	sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL);
	return false;
}

/* v1 库的 uris 表没有 maskBody 列，首次启动幂等补列。运行时以注册参数为权威。 */
static bool DB_EnsureUrisColumns(void)
{
	static const struct { const char* name; const char* add; } columns[] = {
		{"maskBody", "ALTER TABLE uris ADD COLUMN maskBody INTEGER NOT NULL DEFAULT 0"},
		{"isPersistent", "ALTER TABLE uris ADD COLUMN isPersistent INTEGER DEFAULT 0"},
		{"namespace", "ALTER TABLE uris ADD COLUMN namespace TEXT DEFAULT 'auto'"},
		{"routeActive", "ALTER TABLE uris ADD COLUMN routeActive INTEGER DEFAULT 1"}
	};
	if (sqlite3_exec(G_DB, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return false;
	bool ok = true;
	for (size_t i = 0; ok && i < sizeof(columns) / sizeof(*columns); i++)
		if (sqlite3_table_column_metadata(G_DB, NULL, "uris", columns[i].name,
			NULL, NULL, NULL, NULL, NULL) != SQLITE_OK)
			ok = sqlite3_exec(G_DB, columns[i].add, NULL, NULL, NULL) == SQLITE_OK;
	if (ok) ok = sqlite3_exec(G_DB,
		"UPDATE uris SET namespace='auto' WHERE namespace IS NULL OR namespace='';"
		"UPDATE uris SET routeActive=1 WHERE routeActive IS NULL;"
		"CREATE INDEX IF NOT EXISTS idx_uris_namespace ON uris(namespace);"
		"COMMIT;", NULL, NULL, NULL) == SQLITE_OK;
	if (!ok) {
		printf("[xadmin][error] uris migration: %s\n", sqlite3_errmsg(G_DB));
		sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL);
	}
	return ok;
}

static bool DB_EnsurePluginResourceIndex(void)
{
	sqlite3_stmt* stmt; bool bHas = false;
	if (sqlite3_prepare_v2(G_DB, "SELECT name FROM sqlite_master WHERE type='index' AND tbl_name='plugin_resource' AND name='idx_plugin_resource_lookup';", -1, &stmt, NULL) != SQLITE_OK) return false;
	if (sqlite3_step(stmt) == SQLITE_ROW) bHas = true;
	sqlite3_finalize(stmt);
	if (bHas) return true;
	return sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_plugin_resource_lookup ON plugin_resource(xid, generation, status);", NULL, NULL, NULL) == SQLITE_OK;
}

/* 可空列沿用空串，SQLite 转换失败仍然报错。视图仅在当前行有效。 */
static xstrview DB_TextOrEmpty(sqlite3_stmt* stmt, int col)
{
	const char* text = (const char*)sqlite3_column_text(stmt, col);
	if (!text && sqlite3_column_type(stmt, col) == SQLITE_NULL) text = "";
	return xrtStrViewN(text, sqlite3_column_bytes(stmt, col));
}

/* Use SQLite byte lengths to stop oversized pages early. The JSON writer checks escapes and framing. */
static bool DB_SetTextView(xvalue* row, const char* key, xstrview text, size_t* remaining)
{
	if (!text.Data) return false;
	if (text.Size >= *remaining) { *remaining = 0; return false; }
	*remaining -= text.Size;
	return ValueSetOwn(row, key, xrtValueString(text));
}

static bool DB_SetColumnText(xvalue* row, const char* key, sqlite3_stmt* stmt, int col, size_t* remaining)
{
	const char* text = (const char*)sqlite3_column_text(stmt, col);
	return DB_SetTextView(row, key, xrtStrViewN(text, sqlite3_column_bytes(stmt, col)), remaining);
}

/* 显示数据库中的 Unix 微秒。按该时刻的本地偏移格式化，系统不支持的日期沿用空文本。 */
static size_t DB_FormatTime(char* text, size_t capacity, int64 us)
{
	xtime time;
	xdatetime local;
	if (!XAdmin_TimeFromUnixUs(us, &time) || !xrtTimeLocal(time, &local)) return 0;
	return xrtTimeWrite(text, capacity, time, local.Offset, XRT_STR_LITERAL("%Y-%m-%d %H:%M:%S"));
}

static bool DB_SetTimeText(xvalue* row, const char* key, int64 us)
{
	char text[40];
	size_t n = DB_FormatTime(text, sizeof(text), us);
	return n < sizeof(text) && ValueSetOwn(row, key, xrtValueString(xrtStrViewN(text, n)));
}

/* 列表的计数与取数复用同一筛选条件。这里只接受程序内固定的 SQL 片段。 */
typedef struct DBPage {
	sqlite3_stmt* total;
	sqlite3_stmt* rows;
} DBPage;
typedef struct DBList {
	DBPage all;
	DBPage matching;
} DBList;

static sqlite3_stmt* DB_PageSQL(const char* columns, const char* source, const char* filter, const char* order, unsigned flags)
{
	char sql[1024];
	sqlite3_stmt* stmt = NULL;
	int n = snprintf(sql, sizeof(sql), "SELECT %s FROM %s%s%s%s%s", columns, source, filter,
		order ? " ORDER BY " : "", order ? order : "", order ? " LIMIT ? OFFSET ?" : "");
	if (n < 0 || n >= (int)sizeof(sql) || sqlite3_prepare_v3(G_DB, sql, -1, flags, &stmt, NULL) != SQLITE_OK) return NULL;
	return stmt;
}

static bool DB_PrepareList(DBList* list, const char* columns, const char* source, const char* search, const char* order)
{
	for (int i = 0; i < 2; ++i) {
		DBPage* page = i ? &list->matching : &list->all;
		const char* filter = i ? search : "";
		page->total = DB_PageSQL("COUNT(*)", source, filter, NULL, SQL_PREPARE_DEFAULT);
		page->rows = DB_PageSQL(columns, source, filter, order, SQL_PREPARE_DEFAULT);
		if (!page->total || !page->rows) {
			printf("[db] list query failed for %s: %s\n", source, sqlite3_errmsg(G_DB));
			return false;
		}
	}
	return true;
}

static void DB_FreeList(DBList* list)
{
	sqlite3_finalize(list->all.total);
	sqlite3_finalize(list->all.rows);
	sqlite3_finalize(list->matching.total);
	sqlite3_finalize(list->matching.rows);
}

/* 调用方持有请求锁；在下一条 SQL 前读取影响行数，并释放借用的绑定值。
 * 按 ID 修改/删除及新增必须实际写入；批量清理和关联迁移允许零行。 */
static void DB_ResetStatement(sqlite3_stmt* stmt)
{
	if (!stmt) return;
	sqlite3_reset(stmt);
	sqlite3_clear_bindings(stmt);
}
/* 只探测第一条关联记录。SQLITE_DONE 表示没有关联，查询失败不能放行。 */
static int DB_ProbeID(sqlite3_stmt* stmt, int64 id)
{
	int rc = stmt ? sqlite3_bind_int64(stmt, 1, id) : SQLITE_MISUSE;
	if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
	DB_ResetStatement(stmt);
	return rc;
}
static bool DB_Write(sqlite3_stmt* stmt, bool require_row)
{
	int result = stmt ? sqlite3_step(stmt) : SQLITE_MISUSE;
	bool written = result == SQLITE_DONE && (!require_row || sqlite3_changes(G_DB) > 0);
	DB_ResetStatement(stmt);
	return written;
}
/* 先读后写且必须自行提交的操作，在读取前等待写锁，不借用外层事务。 */
static bool DB_BeginImmediate(void)
{
	return sqlite3_exec(G_DB, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK;
}
static bool DB_EndImmediate(bool written)
{
	if (written && sqlite3_exec(G_DB, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) return true;
	if (!sqlite3_get_autocommit(G_DB) && sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK)
		printf("[db][error] could not roll back write: %s\n", sqlite3_errmsg(G_DB));
	return false;
}
/* G_DB 由请求锁串行化。只计入借用外部事务的保存点，包括插件自行 BEGIN 的情况。 */
static unsigned DB_NestedWrites;
static bool DB_BeginWrite(void)
{
	bool nested = !sqlite3_get_autocommit(G_DB);
	if (sqlite3_exec(G_DB, "SAVEPOINT xadmin_write", NULL, NULL, NULL) != SQLITE_OK) return false;
	DB_NestedWrites = nested ? DB_NestedWrites + 1 : 0;
	return true;
}
static bool DB_EndWrite(bool written)
{
	bool nested = DB_NestedWrites != 0;
	if (nested) --DB_NestedWrites;
	if (written && sqlite3_exec(G_DB, "RELEASE xadmin_write", NULL, NULL, NULL) == SQLITE_OK) return true;
	/* 外层直接回滚。此时 ROLLBACK TO 后再 RELEASE 会再次等待提交锁。 */
	if (nested && sqlite3_exec(G_DB, "ROLLBACK TO xadmin_write; RELEASE xadmin_write", NULL, NULL, NULL) == SQLITE_OK)
		return false;
	if (!sqlite3_get_autocommit(G_DB)) sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL);
	DB_NestedWrites = 0;
	return false;
}
/* 两个语句在调用前完成绑定；迁移关联和删除主记录必须一起提交。 */
static bool DB_MoveAndDelete(sqlite3_stmt* move, sqlite3_stmt* remove)
{
	bool written;
	if (!DB_BeginWrite()) { DB_ResetStatement(move); DB_ResetStatement(remove); return false; }
	written = DB_Write(move, false);
	if (written) written = DB_Write(remove, true);
	else DB_ResetStatement(remove);
	return DB_EndWrite(written);
}
