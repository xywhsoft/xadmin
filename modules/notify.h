/* 站内通知：notify_message / notify_recipient 的核心操作与自装（菜单/URI）。
 * 秒单位 v1 库列已由 DB_MigrateTimeUnits 换算为微秒；新写入一律 XAdmin_UnixNowUs()。 */

static const char* Notify_StrOrEmpty(const char* text)
{
	return text ? text : "";
}

/* 站内信为纯文本业务：输出边界统一做 HTML 实体转义，任何客户端
 * （layui/外部 App）直接渲染都不执行脚本（攻击评审 NOT-8 裁定）。 */
static bool Notify_SetHtml(xvalue* row, const char* key, sqlite3_stmt* stmt, int col, size_t* remaining)
{
	xstrview raw = DB_TextOrEmpty(stmt, col);
	if (!raw.Data || raw.Size >= *remaining) return false;
	if (!strpbrk(raw.Data, "&<>\"'") && !memchr(raw.Data, 0, raw.Size)) {
		*remaining -= raw.Size;
		return ValueSetOwn(row, key, xrtValueString(raw));
	}
	size_t size = 0;
	char* escaped = xrtHtmlEscape(raw, XHTML_ESCAPE_ATTRIBUTE, &size);
	bool ok = escaped && size < *remaining && ValueSetOwn(row, key, xrtValueStringTakeTerminated(&escaped, size));
	if (ok) *remaining -= size;
	xrtFree(escaped);
	return ok;
}

/* actionUrl 只放行站内相对路径与 http(s) 外链，阻断 javascript:/data: 等。 */
static const char* Notify_SafeActionUrl(const char* url)
{
	if (!url || !url[0]) return "";
	if (url[0] == '/' && url[1] != '/' && url[1] != '\\') return url;   /* 排除 // 与 /\ */
	if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0) return url;
	return "";
}

/* 直接生成 json_each 使用的正整数数组，避免为每个 ID 再建一个 xvalue。
 * 回执依次采用 ids 数组、单个 id、分隔文本。收件人使用相同的文本规则。 */
static char* Notify_IDJson(const xvalue* form, const char* text, size_t* size)
{
	xjsonwriteconfig config;
	xrtJsonWriteConfigInit(&config);
	xjsonwriter* writer = xrtJsonWriterCreate(&config);
	bool ok = writer && xrtJsonWriterArray(writer);
	xvalue* ids = form ? ValueGet(form, "ids") : NULL;
	bool array = ids && xrtValueType(ids) == XVALUE_ARRAY;
	if (array || (form && ValueGet(form, "id"))) {
		size_t count = array ? xrtValueCount(ids) : 1;
		for (size_t i = 0; ok && i < count; ++i) {
			int64 id = array ? ValueArrayInt(ids, i) : ValueInt(form, "id");
			if (id > 0) ok = xrtJsonWriterInt(writer, id);
		}
	} else {
		const char* p = Notify_StrOrEmpty(form ? XA_Text(form, "ids", INT_MAX) : text);
		while (ok && *p) {
			if (*p < '0' || *p > '9') { ++p; continue; }
			const char* begin = p;
			do { ++p; } while (*p >= '0' && *p <= '9');
			int64 id;
			if (xrtIntParse(xrtStrViewN(begin, p - begin), 10, 0, &id) && id > 0) ok = xrtJsonWriterInt(writer, id);
		}
	}
	char* json = ok && xrtJsonWriterEnd(writer) && xrtJsonWriterFinish(writer) ? xrtJsonWriterTake(writer, size) : NULL;
	xrtJsonWriterFree(writer);
	return json;
}

#define NOTIFY_TARGETS(key) " JOIN (SELECT value AS target,MIN(key) AS seq FROM json_each(?1) GROUP BY value) t ON m." key "=t.target"
#define NOTIFY_INSERT_RECIPIENT "INSERT INTO notify_recipient(messageId,memberId,isRead,readTime,isDelete,deleteTime,createTime) SELECT ?2,m.id,0,0,0,0,?3"

static sqlite3_stmt* Notify_RecipientQuery(const char* select, const char* join, const char* order,
	const char* json, size_t size)
{
	char sql[512];
	sqlite3_stmt* stmt = NULL;
	int n = snprintf(sql, sizeof(sql), "%s FROM member m%s WHERE m.id>0 AND m.isDelete=0 AND m.status=1%s", select, join, order);
	if (n > 0 && n < (int)sizeof(sql) && sqlite3_prepare_v2(G_DB, sql, n + 1, &stmt, NULL) == SQLITE_OK &&
		(!json || sqlite3_bind_text(stmt, 1, json, (int)size, SQLITE_TRANSIENT) == SQLITE_OK)) return stmt;
	sqlite3_finalize(stmt);
	return NULL;
}

/* 邮件需逐人校验地址，站内信用相同的收件人条件计数和批量插入。保留首次出现顺序，组内按会员编号排序。 */
static sqlite3_stmt* Notify_OpenRecipients(const char* sendType, const char* memberIds, const char* groupIds,
	sqlite3_stmt** insert)
{
	bool all = sendType && !strcmp(sendType, "all");
	bool groups = sendType && !strcmp(sendType, "groups");
	char* json = NULL;
	size_t size = 0;
	if (!all) {
		if (!groups && (!sendType || (strcmp(sendType, "single") && strcmp(sendType, "users")))) return NULL;
		json = Notify_IDJson(NULL, groups ? groupIds : memberIds, &size);
		if (!json) return NULL;
	}
	const char* join = all ? "" : groups ? NOTIFY_TARGETS("groupId") : NOTIFY_TARGETS("id");
	const char* order = all ? " ORDER BY m.id" : " ORDER BY t.seq,m.id";
	sqlite3_stmt* stmt = Notify_RecipientQuery(insert ? "SELECT count(*)" : "SELECT m.id,m.email",
		join, insert ? "" : order, json, size);
	if (stmt && insert) {
		*insert = Notify_RecipientQuery(NOTIFY_INSERT_RECIPIENT, join, order, json, size);
		if (!*insert) { sqlite3_finalize(stmt); stmt = NULL; }
	}
	xrtFree(json);
	return stmt;
}

static bool Notify_Send(const char* sendType, const char* memberIds, const char* groupIds,
	xstrview title, xstrview content, const char* actionUrl,
	int64 senderAdminId, str* outMessage, int64* outMessageId, int64* outRecipientCount)
{
	sqlite3_stmt* stmtMessage = NULL;
	sqlite3_stmt* stmtRecipient = NULL;
	xtime now = XAdmin_UnixNowUs();
	int64 count = 0, messageId = 0;
	bool ok = false;

	if (outMessage) *outMessage = NULL;
	if (outMessageId) *outMessageId = 0;
	if (outRecipientCount) *outRecipientCount = 0;

	if (!title.Size || !title.Data[0] || !content.Size || !content.Data[0]) {
		if (outMessage) *outMessage = xrtStrDup("标题和内容不能为空");
		return false;
	}
	sqlite3_stmt* recipients = Notify_OpenRecipients(sendType, memberIds, groupIds, &stmtRecipient);
	if (!recipients || !DB_BeginWrite()) {
		sqlite3_finalize(recipients);
		sqlite3_finalize(stmtRecipient);
		if (outMessage) *outMessage = xrtStrDup("收件人构建失败");
		return false;
	}
	if (sqlite3_prepare_v2(G_DB,
		"INSERT INTO notify_message(title,content,type,sourcePlugin,bizType,bizId,actionUrl,payloadJson,senderAdminId,sendType,createTime) "
		"VALUES(?,?,'manual','','',0,?,'',?,?,?)", -1, &stmtMessage, NULL) != SQLITE_OK) goto cleanup;
	if (title.Size > INT_MAX || content.Size > INT_MAX ||
		sqlite3_bind_text(stmtMessage, 1, title.Data, (int)title.Size, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmtMessage, 2, content.Data, (int)content.Size, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmtMessage, 3, Notify_SafeActionUrl(actionUrl), -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_int64(stmtMessage, 4, senderAdminId) != SQLITE_OK ||
		sqlite3_bind_text(stmtMessage, 5, sendType, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_int64(stmtMessage, 6, now) != SQLITE_OK || !DB_Write(stmtMessage, true)) goto cleanup;
	messageId = sqlite3_last_insert_rowid(G_DB);
	/* 同一写事务中核对人数，防止触发器 IGNORE 造成部分投递。 */
	if (sqlite3_step(recipients) != SQLITE_ROW) goto cleanup;
	count = sqlite3_column_int64(recipients, 0);
	sqlite3_reset(recipients);
	ok = count > 0 && sqlite3_bind_int64(stmtRecipient, 2, messageId) == SQLITE_OK &&
		sqlite3_bind_int64(stmtRecipient, 3, now) == SQLITE_OK &&
		DB_Write(stmtRecipient, false) && sqlite3_changes64(G_DB) == count;
	if (!count && outMessage) *outMessage = xrtStrDup("没有匹配到可用的前台用户");

cleanup:
	sqlite3_finalize(stmtMessage);
	sqlite3_finalize(stmtRecipient);
	sqlite3_finalize(recipients);
	ok = DB_EndWrite(ok);
	if (ok) {
		if (outMessage) *outMessage = xrtFormat("已发送给 %lld 位用户", (long long)count);
		if (outMessageId) *outMessageId = messageId;
		if (outRecipientCount) *outRecipientCount = count;
	} else if (outMessage && !*outMessage) *outMessage = xrtStrDup("发送失败，请稍后重试");
	return ok;
}

static xstrview Notify_ActionUrl(sqlite3_stmt* stmt)
{
	xstrview url = DB_TextOrEmpty(stmt, 7);
	if (url.Data && (!*Notify_SafeActionUrl(url.Data) || memchr(url.Data, 0, url.Size))) return xrtStrView("");
	return url;
}

static bool Notify_FillMessage(xvalue* row, sqlite3_stmt* stmt, size_t* remaining, xstrview url)
{
	return ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
		ValueSetInt(row, "messageId", sqlite3_column_int64(stmt, 1)) &&
		ValueSetBool(row, "isRead", sqlite3_column_int(stmt, 2) == 1) &&
		ValueSetInt(row, "readTime", sqlite3_column_int64(stmt, 3)) &&
		Notify_SetHtml(row, "title", stmt, 4, remaining) &&
		Notify_SetHtml(row, "content", stmt, 5, remaining) &&
		DB_SetTextView(row, "type", DB_TextOrEmpty(stmt, 6), remaining) &&
		DB_SetTextView(row, "actionUrl", url, remaining) &&
		ValueSetInt(row, "createTime", sqlite3_column_int64(stmt, 8));
}

typedef enum { NOTIFY_READ, NOTIFY_DELETE, NOTIFY_READ_ALL } NotifyAction;

/* 探测逐个按主键查找，命中即停。只在更新时用 IN 对 ID 去重。 */
#define NOTIFY_VISIBLE " WHERE memberId=?1 AND isDelete=0"
#define NOTIFY_PENDING "SELECT 1 FROM json_each(?2) j CROSS JOIN notify_recipient r ON r.id=j.value" NOTIFY_VISIBLE
#define NOTIFY_SELECTED NOTIFY_VISIBLE " AND id IN (SELECT value FROM json_each(?2))"
#define NOTIFY_MARKABLE " AND isRead IS NOT 1"
#define NOTIFY_UNREAD NOTIFY_VISIBLE " AND (isRead IS 0)=1"

static int64 Notify_UnreadCount(int64 memberId)
{
	sqlite3_stmt* stmt = XA_SQL("SELECT COUNT(*) FROM notify_recipient" NOTIFY_UNREAD);
	int64 count = -1;
	if (stmt && sqlite3_bind_int64(stmt, 1, memberId) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
		count = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	return count;
}

static const char* Notify_MemberDetail(int64 memberId, int64 recipientId, size_t limit, xvalue** row)
{
	sqlite3_stmt* stmt = XA_SQL(
		"SELECT r.id, r.messageId, r.isRead, r.readTime, m.title, m.content, m.type, m.actionUrl, m.createTime "
		"FROM notify_recipient r INNER JOIN notify_message m ON r.messageId = m.id "
		"WHERE r.id = ? AND r.memberId = ? AND r.isDelete = 0 LIMIT 1");
	*row = NULL;
	int rc = stmt && sqlite3_bind_int64(stmt, 1, recipientId) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, memberId) == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
	const char* error = rc == SQLITE_DONE ? NULL : "Inbox query failed";
	if (rc == SQLITE_ROW) {
		xjsonwriteconfig config;
		xrtJsonWriteConfigInit(&config);
		/* 标题和正文沿用行上限。只有实际返回的链接参与 HTTP 预算。 */
		xstrview url = Notify_ActionUrl(stmt);
		size_t bytes = (size_t)sqlite3_column_bytes(stmt, 4) + sqlite3_column_bytes(stmt, 5);
		if (bytes + sqlite3_column_bytes(stmt, 6) + url.Size < limit) {
			*row = ValueObject();
			if (*row && Notify_FillMessage(*row, stmt, &config.MaxOutputBytes, url)) error = NULL;
			else if (!config.MaxOutputBytes) error = "Could not encode response";
		} else if (bytes < config.MaxOutputBytes) error = "Could not encode response";
	}
	sqlite3_finalize(stmt);
	return error;
}

static bool Notify_BindTargets(sqlite3_stmt* stmt, int64 memberId, const char* json, size_t size)
{
	return stmt && sqlite3_bind_int64(stmt, 1, memberId) == SQLITE_OK &&
		(!json || sqlite3_bind_text(stmt, 2, json, (int)size, SQLITE_STATIC) == SQLITE_OK);
}

static bool Notify_Update(int64 memberId, const char* json, size_t size, NotifyAction action)
{
	if (!json && action != NOTIFY_READ_ALL) return false;
	/* 先结束读快照，避免持有读锁升级写锁时立即 SQLITE_BUSY。写后在同一事务复查漏项。 */
	sqlite3_stmt* pending = XA_SQL(action == NOTIFY_READ_ALL
		? "SELECT 1 FROM notify_recipient" NOTIFY_UNREAD
		: action == NOTIFY_DELETE ? NOTIFY_PENDING : NOTIFY_PENDING NOTIFY_MARKABLE);
	int rc = Notify_BindTargets(pending, memberId, json, size) ? sqlite3_step(pending) : SQLITE_ERROR;
	if (rc != SQLITE_ROW) { sqlite3_finalize(pending); return rc == SQLITE_DONE; }
	sqlite3_reset(pending);
	sqlite3_stmt* stmt = XA_SQL(action == NOTIFY_READ_ALL
		? "UPDATE notify_recipient SET isRead=1,readTime=?3" NOTIFY_UNREAD
		: action == NOTIFY_DELETE
		? "UPDATE notify_recipient NOT INDEXED SET isDelete=1,deleteTime=?3" NOTIFY_SELECTED
		: "UPDATE notify_recipient NOT INDEXED SET isRead=1,readTime=?3" NOTIFY_SELECTED NOTIFY_MARKABLE);
	bool started = Notify_BindTargets(stmt, memberId, json, size) &&
		sqlite3_bind_int64(stmt, 3, XAdmin_UnixNowUs()) == SQLITE_OK && DB_BeginWrite();
	bool ok = started && DB_Write(stmt, false) && sqlite3_step(pending) == SQLITE_DONE;
	sqlite3_finalize(pending);
	sqlite3_finalize(stmt);
	return started && DB_EndWrite(ok);
}
#undef NOTIFY_UNREAD
#undef NOTIFY_MARKABLE
#undef NOTIFY_SELECTED
#undef NOTIFY_PENDING
#undef NOTIFY_VISIBLE

/* ---- 自装：表和索引 ---- */

static DBPage notifyInbox;

static void Notify_Unit(void)
{
	sqlite3_finalize(notifyInbox.total);
	sqlite3_finalize(notifyInbox.rows);
}

static bool Notify_Init(void)
{
	printf("        Notify_Init \n");
	/* 一个索引同时支持未读统计和收件箱。IS 0 将旧数据中的 NULL 也归入非未读一组。 */
	if (sqlite3_exec(G_DB,
		"CREATE TABLE IF NOT EXISTS notify_message (id INTEGER PRIMARY KEY AUTOINCREMENT, title TEXT DEFAULT '', content TEXT DEFAULT '', type TEXT DEFAULT 'manual', sourcePlugin TEXT DEFAULT '', bizType TEXT DEFAULT '', bizId INTEGER DEFAULT 0, actionUrl TEXT DEFAULT '', payloadJson TEXT DEFAULT '', senderAdminId INTEGER DEFAULT 0, sendType TEXT DEFAULT 'users', createTime INTEGER DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS notify_recipient (id INTEGER PRIMARY KEY AUTOINCREMENT, messageId INTEGER DEFAULT 0, memberId INTEGER DEFAULT 0, isRead INTEGER DEFAULT 0, readTime INTEGER DEFAULT 0, isDelete INTEGER DEFAULT 0, deleteTime INTEGER DEFAULT 0, createTime INTEGER DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS member_notify_setting (memberId INTEGER PRIMARY KEY, siteInboxEnabled INTEGER DEFAULT 1, emailEnabled INTEGER DEFAULT 1, updateTime INTEGER DEFAULT 0);"
		"CREATE INDEX IF NOT EXISTS idx_notify_inbox ON notify_recipient(memberId,(isRead IS 0)) WHERE isDelete=0;"
		"DROP INDEX IF EXISTS idx_notify_recipient_member;"
		"CREATE INDEX IF NOT EXISTS idx_notify_recipient_message ON notify_recipient(messageId);", NULL, NULL, NULL) != SQLITE_OK) return false;
	/* 按 id 合并索引中的两组记录，只为当前页加载收件信息和正文。 */
	notifyInbox.total = DB_PageSQL("COUNT(*)", "notify_recipient WHERE memberId=? AND isDelete=0",
		"", NULL, SQL_PREPARE_DEFAULT);
	return notifyInbox.total && sqlite3_prepare_v3(G_DB,
		"SELECT r.id,r.messageId,r.isRead,r.readTime,m.title,m.content,m.type,m.actionUrl,m.createTime "
		"FROM notify_recipient r JOIN notify_message m ON m.id=r.messageId "
		"WHERE r.id IN (SELECT id FROM notify_recipient WHERE memberId=?1 AND isDelete=0 AND (isRead IS 0)=1 "
		"UNION ALL SELECT id FROM notify_recipient WHERE memberId=?1 AND isDelete=0 AND (isRead IS 0)=0 "
		"ORDER BY id DESC LIMIT ? OFFSET ?) ORDER BY r.id DESC",
		-1, SQL_PREPARE_DEFAULT, &notifyInbox.rows, NULL) == SQLITE_OK;
}
