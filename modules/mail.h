/* 邮件队列按扫描间隔和速率限制批量大小，按并发上限投递。 */

#ifndef XADMIN_WITH_SMTP
#define XADMIN_WITH_SMTP 1
#endif

#if XADMIN_WITH_SMTP

#include <xsmtp.h>   /* 伞形头：features 级联 + xmail 基座 + smtp 全模块 */

/* ---- 配置读取（global.json 的 smtp 前缀与 mail 前缀字段） ---- */

static xvalue* Mail_GlobalOption(void)
{
	return ValueGet(G_Option, "global");
}

static const char* Mail_GetText(const xvalue* cfg, const char* name, const char* fallback)
{
	str text = cfg ? ValueText(cfg, name) : NULL;
	return text && text[0] ? text : fallback;
}

static int64 Mail_GetInt(const xvalue* cfg, const char* name, int64 fallback)
{
	int64 value = cfg ? ValueInt(cfg, name) : 0;
	return value != 0 ? value : fallback;
}

static bool Mail_GetBool(const xvalue* cfg, const char* name, bool fallback)
{
	xvalue* v = cfg ? ValueGet(cfg, name) : NULL;
	if (!v) return fallback;
	if (xrtValueType(v) == XVALUE_BOOL) return ValueBoolOf(v);
	if (xrtValueType(v) == XVALUE_INT) return ValueIntOf(v) != 0;
	return fallback;
}

static bool Mail_Enabled(const xvalue* cfg)
{
	return Mail_GetBool(cfg, "mail_enabled", false);
}

static int64 Mail_ScanInterval(const xvalue* cfg)
{
	int64 sec = Mail_GetInt(cfg, "mail_queue_scan_interval_sec", 60);
	if (sec < 5) sec = 5;
	if (sec > 86400) sec = 86400;
	return sec;
}

#define MAIL_BATCH_MAX 1000
#define MAIL_CONCURRENCY_MAX 32
static int Mail_Concurrency(const xvalue* cfg)
{
	int64 n = Mail_GetInt(cfg, "mail_queue_concurrency", 5);
	return n < 1 ? 1 : n > MAIL_CONCURRENCY_MAX ? MAIL_CONCURRENCY_MAX : (int)n;
}

static int64 Mail_BatchLimit(const xvalue* cfg, int64 intervalSec)
{
	int64 rate = Mail_GetInt(cfg, "mail_rate_limit_per_minute", 60);
	int64 limit;
	if (rate <= 0) rate = 20;
	if (intervalSec <= 0) intervalSec = 60;
	limit = (rate * intervalSec + 59) / 60;
	if (limit < 1) limit = 1;
	if (limit > MAIL_BATCH_MAX) limit = MAIL_BATCH_MAX;
	return limit;
}

/* ---- 小工具 ---- */

static bool Mail_EmailValid(const char* email)
{
	const char* at;
	if (!email || !email[0]) return false;
	at = strchr(email, '@');
	if (!at || at == email || !at[1] || strchr(at + 1, '@')) return false;
	if (!strchr(at + 1, '.') || strchr(at + 1, '.') == at + 1) return false;
	if (email[0] == '.' || email[strlen(email) - 1] == '.') return false;
	return strpbrk(email, " \t\r\n") == NULL;
}

/* ---- SMTP 运行时（借用 Engine/Resolver 的客户端装配 + 发送） ---- */

/* smtp_verify_peer=false：接受所有对端证书的验证回调 */
static xtlsverifydecision Mail_AcceptAllVerify(const xtlspeer* peer, ptr context)
{
	(void)peer; (void)context;
	return XTLS_VERIFY_ACCEPT;
}

typedef struct MailRuntime {
	xnetengine* engine;
	xnetresolver* resolver;
	xtlscontext* tls;
	xtlsverifier* verifier;
	xsmtpclientconfig client;
	char error[192];
} MailRuntime;

static void Mail_RuntimeUnit(MailRuntime* rt)
{
	if (rt->engine) {
		xrtNetEngineStop(rt->engine);
		xrtNetEngineDestroy(rt->engine);
		rt->engine = NULL;
	}
	if (rt->resolver) {
		xrtNetResolverDestroy(rt->resolver);
		rt->resolver = NULL;
	}
	if (rt->tls) {
		xrtTlsContextRelease(rt->tls);
		rt->tls = NULL;
	}
	if (rt->verifier) {
		xrtTlsVerifierRelease(rt->verifier);
		rt->verifier = NULL;
	}
}

static bool Mail_RuntimeInit(const xvalue* cfg, MailRuntime* rt)
{
	xnetengineconfig engineCfg;
	const char* host = Mail_GetText(cfg, "smtp_host", "");
	const char* fromEmail = Mail_GetText(cfg, "mail_from_email", "");
	const char* secure = Mail_GetText(cfg, "smtp_secure", "ssl");
	uint16 port = (uint16)Mail_GetInt(cfg, "smtp_port", 465);
	xmailsecurity security;

	memset(rt, 0, sizeof(*rt));
	if (!host[0]) {
		snprintf(rt->error, sizeof(rt->error), "SMTP 配置不完整，请先填写主机");
		return false;
	}
	if (!Mail_EmailValid(fromEmail)) {
		snprintf(rt->error, sizeof(rt->error), "SMTP 配置不完整，请先填写发件邮箱");
		return false;
	}
	/* v1 的 auto = STARTTLS 优先失败回落明文；新 API 显式选择 */
	if (strcmp(secure, "starttls") == 0 || strcmp(secure, "auto") == 0)
		security = XMAIL_SECURITY_STARTTLS;
	else if (strcmp(secure, "none") == 0)
		security = XMAIL_SECURITY_PLAIN;
	else
		security = XMAIL_SECURITY_TLS;

	{
		xnetresolverconfig resolverCfg;
		xrtNetEngineConfigInit(&engineCfg);
		xrtNetResolverConfigInit(&resolverCfg);
		rt->engine = xrtNetEngineCreate(&engineCfg);
		rt->resolver = xrtNetResolverCreate(&resolverCfg);
		if (!rt->engine || !rt->resolver || !xrtNetEngineStart(rt->engine)) {
			snprintf(rt->error, sizeof(rt->error), "SMTP 网络引擎创建失败");
			Mail_RuntimeUnit(rt);
			return false;
		}
	}
	xrtSmtpClientConfigInit(&rt->client);
	if (security != XMAIL_SECURITY_PLAIN) {
		xtlscontextconfig tlsCfg;
		xrtTlsContextConfigInit(&tlsCfg);
		rt->tls = xrtTlsContextCreate(&tlsCfg);
		if (Mail_GetBool(cfg, "smtp_verify_peer", false)) {
			rt->verifier = XA_TlsVerifier(NULL);
		} else {
			xtlsverifierconfig verifierCfg;
			xrtTlsVerifierConfigInit(&verifierCfg);
			verifierCfg.Verify = Mail_AcceptAllVerify;
			rt->verifier = xrtTlsVerifierCreate(&verifierCfg);
		}
		if (!rt->tls || !rt->verifier) {
			snprintf(rt->error, sizeof(rt->error), "SMTP TLS 初始化失败");
			Mail_RuntimeUnit(rt);
			return false;
		}
	}
	rt->client.Net.Engine = rt->engine;
	rt->client.Net.Resolver = rt->resolver;
	rt->client.Net.Tls.Context = rt->tls;
	rt->client.Net.Tls.Verifier = rt->verifier;
	rt->client.Net.Host = host;
	rt->client.Net.Port = port;
	rt->client.Net.Security = security;
	return true;
}

static bool Mail_SendOne(const xvalue* cfg, const xsmtpclientconfig* config, const char* toEmail, const char* subject,
	const char* htmlBody, const char* textBody, char* error, size_t errorCap)
{
	xsmtpclient* client = NULL;
	xsmtpauthconfig auth;
	xmailmessage msg;
	xmailaddress to;
	XAdminDeadline deadline;
	uint64 timeoutUs = (uint64)(Mail_GetInt(cfg, "smtp_timeout_sec", 15)) * 1000000;
	const char* user = Mail_GetText(cfg, "smtp_username", "");
	const char* pass = Mail_GetText(cfg, "smtp_password", "");
	bool ok = false;

	xrtMailMessageInit(&msg);
	to.Address = xrtStrView(toEmail ? toEmail : "");
	to.Name = xrtStrView("");
	msg.From.Address = xrtStrView(Mail_GetText(cfg, "mail_from_email", ""));
	msg.From.Name = xrtStrView(Mail_GetText(cfg, "mail_from_name", "xadmin"));
	msg.ReplyTo.Address = xrtStrView(Mail_GetText(cfg, "mail_reply_to", ""));
	msg.ReplyTo.Name = xrtStrView("");
	msg.To = &to;
	msg.ToCount = 1;
	msg.Subject = xrtStrView(subject ? subject : "");
	msg.Text = xrtStrView(textBody ? textBody : "");
	if (htmlBody && htmlBody[0]) msg.Html = xrtStrView(htmlBody);

	deadline = XAdmin_DeadlineAfterMs(timeoutUs / 1000);
	if (!xrtSmtpClientConfigValid(config)) {
		snprintf(error, errorCap, "SMTP 配置无效（主机/端口/安全模式/TLS 验证器）");
		return false;
	}
	client = xrtSmtpClientOpen(config, XAdmin_DeadlineRemainingMs(deadline), NULL);
	if (!client) {
		/* 旧版 auto 仅在未启用严格验证时允许回落明文。 */
		if (config->Net.Security == XMAIL_SECURITY_STARTTLS &&
			!Mail_GetBool(cfg, "smtp_verify_peer", false) &&
			strcmp(Mail_GetText(cfg, "smtp_secure", "ssl"), "auto") == 0) {
			xsmtpclientconfig plain = *config;
			plain.Net.Security = XMAIL_SECURITY_PLAIN;
			deadline = XAdmin_DeadlineAfterMs(timeoutUs / 1000);
			client = xrtSmtpClientOpen(&plain, XAdmin_DeadlineRemainingMs(deadline), NULL);
		}
	}
	if (!client) {
		snprintf(error, errorCap, "SMTP 连接失败（%s:%d）",
			config->Net.Host ? config->Net.Host : "", (int)config->Net.Port);
		return false;
	}
	if (Mail_GetBool(cfg, "smtp_auth", true) && user[0] && pass[0]) {
		xrtSmtpAuthConfigInit(&auth);
		auth.Method = XSMTP_AUTH_PLAIN;
		auth.Username = xrtStrView(user);
		auth.Secret = xrtStrView(pass);
		if (!xrtSmtpClientAuth(client, &auth, XAdmin_DeadlineRemainingMs(deadline), NULL)) {
			/* PLAIN 被拒时回落 LOGIN */
			auth.Method = XSMTP_AUTH_LOGIN;
			if (!xrtSmtpClientAuth(client, &auth, XAdmin_DeadlineRemainingMs(deadline), NULL)) {
				snprintf(error, errorCap, "SMTP 认证失败");
				xrtSmtpClientQuit(client, XAdmin_DeadlineRemainingMs(deadline), NULL);
				xrtSmtpClientDestroy(client);
				return false;
			}
		}
	}
	{
		char* composed;
		size_t composedSize = 0;
		composed = xrtMailCompose(&msg, &composedSize);
		if (!composed) {
			snprintf(error, errorCap, "SMTP 邮件内容构建失败");
			xrtSmtpClientQuit(client, XAdmin_DeadlineRemainingMs(deadline), NULL);
			xrtSmtpClientDestroy(client);
			return false;
		}
		ok = xrtSmtpClientMail(client, msg.From.Address, xrtStrView(""), XAdmin_DeadlineRemainingMs(deadline), NULL)
			&& xrtSmtpClientRcpt(client, to.Address, xrtStrView(""), XAdmin_DeadlineRemainingMs(deadline), NULL);
		if (ok) {
			ok = xrtSmtpClientData(client, xrtStrViewN(composed, composedSize), XAdmin_DeadlineRemainingMs(deadline), NULL);
			if (!ok) {
				xsmtpreply reply;
				if (xrtSmtpClientLastReply(client, &reply)) {
					snprintf(error, errorCap, "SMTP DATA 被拒（%d）", reply.Code);
				}
			}
		} else {
			xsmtpreply reply;
			if (xrtSmtpClientLastReply(client, &reply)) {
				snprintf(error, errorCap, "SMTP MAIL/RCPT 被拒（%d）", reply.Code);
			}
		}
		xrtFree(composed);
	}
	xrtSmtpClientQuit(client, XAdmin_DeadlineRemainingMs(deadline), NULL);
	xrtSmtpClientDestroy(client);
	return ok;
}

/* 后台路由和工作线程在 G_RequestLock 下交换运行状态和配置。
 * 停止信号也在投递之间检查，退出不必等完整批次。 */
static xatomic32 G_MailStop;
static bool G_MailRunning, G_MailForceRun, G_MailRetryRequested;
static int64 G_MailLastSuccess, G_MailLastFail, G_MailLastRun, G_MailLastLimit;
static int G_MailLastConcurrency;
static xthread* G_MailThread;

/* ---- 任务记录 ---- */

/* 只在保存结果时短暂持有写锁。日志失败不应把已投递的邮件退回待发队列。
 * 领取时间已变更则本次结果过期，不能覆盖后续任务。 */
static void Mail_UpdateTaskResult(sqlite3* db, int64 taskId, int64 claimedAt, const char* status,
	int64 retryCount, int64 nextRetryAt, int64 sendTime, const char* errorMessage)
{
	sqlite3_stmt *result = NULL, *log = NULL;
	bool bound = sqlite3_prepare_v2(db,
		"UPDATE mail_task SET status=?,retryCount=?,nextRetryAt=?,sendTime=?,errorMessage=?,updateTime=? "
		"WHERE id=? AND status='sending' AND updateTime=?", -1, &result, NULL) == SQLITE_OK &&
		sqlite3_bind_text(result, 1, status, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(result, 2, retryCount) == SQLITE_OK &&
		sqlite3_bind_int64(result, 3, nextRetryAt) == SQLITE_OK &&
		sqlite3_bind_int64(result, 4, sendTime) == SQLITE_OK &&
		sqlite3_bind_text(result, 5, errorMessage, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(result, 6, XAdmin_UnixNowUs()) == SQLITE_OK &&
		sqlite3_bind_int64(result, 7, taskId) == SQLITE_OK &&
		sqlite3_bind_int64(result, 8, claimedAt) == SQLITE_OK;
	bool withLog = bound && sqlite3_prepare_v2(db,
		"INSERT INTO mail_log(taskId,memberId,toEmail,status,responseText,errorMessage,createTime) "
		"SELECT id,memberId,toEmail,status,'',errorMessage,updateTime FROM mail_task WHERE id=?",
		-1, &log, NULL) == SQLITE_OK && sqlite3_bind_int64(log, 1, taskId) == SQLITE_OK;
	bool saved = false, stopping = false;
	const char* begin = "BEGIN IMMEDIATE";
	/* 提交等待旧读者时会挡住新读者。缩短本次写回的等待，退出后恢复队列连接的默认值。 */
	sqlite3_busy_timeout(db, 50);
	while (bound) {
		int rc = sqlite3_exec(db, begin, NULL, NULL, NULL);
		if (rc == SQLITE_OK) {
			rc = sqlite3_step(result);
			bool updated = rc == SQLITE_DONE && sqlite3_changes(db) == 1;
			sqlite3_reset(result);
			bool logFailed = false;
			if (updated && withLog) {
				rc = sqlite3_step(log);
				logFailed = rc != SQLITE_DONE || sqlite3_changes(db) != 1;
				sqlite3_reset(log);
			}
			if (updated && !logFailed) {
				rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
				if (rc == SQLITE_OK) { saved = true; break; }
				if (sqlite3_get_autocommit(db)) break;
				logFailed = withLog;
			}
			if (!sqlite3_get_autocommit(db) && sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK) break;
			if (logFailed && rc != SQLITE_BUSY) { withLog = false; continue; }
		}
		/* 已投递的邮件不能因锁超时变回待发。先让出写锁，再等待读者退出，仅重试写回。 */
		if (rc != SQLITE_BUSY || !sqlite3_get_autocommit(db) || stopping) break;
		/* 热重载交接前保留一次常规等待，不无限拖住卸载。 */
		stopping = xrtAtomic32Load(&G_MailStop, XMEMORY_ACQUIRE);
		if (stopping) sqlite3_busy_timeout(db, 5000);
		begin = "BEGIN EXCLUSIVE";
		xrtSleep(50);
	}
	sqlite3_busy_timeout(db, 5000);
	sqlite3_finalize(log);
	sqlite3_finalize(result);
	if (!saved) printf("[mail_queue] result not saved for task %lld\n", (long long)taskId);
	else if (!withLog) printf("[mail_queue] log write failed for task %lld\n", (long long)taskId);
}

/* 卡死恢复：sending 超过超时×2 视为进程中断，复位为 pending */
static void Mail_RecoverStale(const xvalue* cfg, sqlite3* db, int64 now)
{
	sqlite3_stmt* stmt = NULL;
	int64 cutoff = now - Mail_GetInt(cfg, "smtp_timeout_sec", 15) * 2000000;

	/* 空队列只读到期索引。释放读游标后再申请写锁，更新时重新核对条件。 */
	bool stale = sqlite3_prepare_v2(db,
		"SELECT 1 FROM mail_task WHERE status='sending' AND updateTime<? LIMIT 1",
		-1, &stmt, NULL) == SQLITE_OK && sqlite3_bind_int64(stmt, 1, cutoff) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW;
	sqlite3_finalize(stmt);
	if (!stale) return;
	if (sqlite3_prepare_v3(db,
		"UPDATE mail_task SET status = 'pending', updateTime = ? WHERE status = 'sending' AND updateTime < ?",
		-1, 0, &stmt, NULL) != SQLITE_OK) return;
	sqlite3_bind_int64(stmt, 1, now);
	sqlite3_bind_int64(stmt, 2, cutoff);
	sqlite3_step(stmt);
	sqlite3_finalize(stmt);
}

/* 一批共用独立 FULLMUTEX 连接、配置和网络引擎。连接锁保护游标、领取和
 * 整个结果事务。每个并发槽只持有一封邮件，SMTP 等待期间不占用连接锁。 */
typedef struct {
	sqlite3* db;
	sqlite3_stmt* stmt, * claim;
	const xvalue* cfg;
	const xsmtpclientconfig* client;
	const int64* ids;
	int64 retryInterval;
	int count, next, active, peak, success, fail;
	bool force;
} MailBatch;

static int32 Mail_Deliver(ptr arg)
{
	MailBatch* batch = arg;
	sqlite3* db = batch->db;
	sqlite3_stmt* stmt = batch->stmt, * claim = batch->claim;
	sqlite3_mutex* lock = sqlite3_db_mutex(db);
	sqlite3_mutex_enter(lock);
	while (batch->next < batch->count && !xrtAtomic32Load(&G_MailStop, XMEMORY_ACQUIRE)) {
		int64 taskId = batch->ids[batch->next++];
		int rc = sqlite3_bind_int64(stmt, 1, taskId);
		if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
		if (rc != SQLITE_ROW) {
			sqlite3_reset(stmt);
			if (rc == SQLITE_DONE) continue;
			printf("[mail_queue] %s\n", sqlite3_errmsg(db));
			batch->next = batch->count;
			break;
		}
		/* 仅保留当前邮件。网络等待期间不能持有 SQLite 读游标，否则阻塞其他连接提交。 */
		char* fields[4] = {0};
		bool invalid = false;
		int n = 0;
		for (; n < 4; ++n) {
			const char* text = (const char*)sqlite3_column_text(stmt, n);
			if (!text && sqlite3_column_type(stmt, n) != SQLITE_NULL) break;
			int size = sqlite3_column_bytes(stmt, n);
			if (text && memchr(text, 0, size)) invalid = true;
			fields[n] = xrtStrDupN(text ? text : "", size);
			if (!fields[n]) break;
		}
		int64 retryCount = sqlite3_column_int64(stmt, 4);
		int64 maxAttempts = sqlite3_column_int64(stmt, 5);
		sqlite3_reset(stmt);
		int64 claimedAt = XAdmin_UnixNowUs();
		bool claimed = n == 4 && sqlite3_bind_int64(claim, 1, claimedAt) == SQLITE_OK &&
			sqlite3_bind_int64(claim, 2, taskId) == SQLITE_OK && sqlite3_step(claim) == SQLITE_DONE &&
			sqlite3_changes(db) == 1;
		sqlite3_reset(claim);
		char sendError[192] = {0};
		bool sent = false;
		/* Never pass a truncated address or message from an existing queue to SMTP. */
		if (claimed && invalid) snprintf(sendError, sizeof(sendError), "邮件地址或内容含空字符");
		else if (claimed) {
			if (++batch->active > batch->peak) batch->peak = batch->active;
			sqlite3_mutex_leave(lock);
			sent = Mail_SendOne(batch->cfg, batch->client, fields[0], fields[1], fields[2], fields[3], sendError, sizeof(sendError));
			sqlite3_mutex_enter(lock);
			--batch->active;
		}
		for (int j = 0; j < n; ++j) xrtFree(fields[j]);
		if (!claimed) continue;
		if (sent) {
			Mail_UpdateTaskResult(db, taskId, claimedAt, "success", retryCount, 0, XAdmin_UnixNowUs(), "");
			batch->success++;
		} else {
			if (retryCount < INT64_MAX) ++retryCount;
			bool willRetry = retryCount < (maxAttempts > 0 ? maxAttempts : 3);
			int64 nextRetryAt = willRetry ? XAdmin_UnixNowUs() + batch->retryInterval : 0;
			Mail_UpdateTaskResult(db, taskId, claimedAt, willRetry ? "pending" : "fail",
				retryCount, nextRetryAt, 0, sendError);
			if (++batch->fail == 1) printf("[mail_queue] first error: %s\n", sendError);
		}
	}
	sqlite3_mutex_leave(lock);
	return 0;
}

static void Mail_RunBatch(MailBatch* batch, int64 limit)
{
	sqlite3* db = batch->db;
	const xvalue* cfg = batch->cfg;
	sqlite3_stmt* stmt = NULL;
	MailRuntime rt;
	xtime now = XAdmin_UnixNowUs();
	Mail_RecoverStale(cfg, db, now);

	/* 只按 ID 排序，避免把正文装入排序表。先结束列表快照，再逐封读取。 */
	int64 ids[MAIL_BATCH_MAX];
	int count = 0, rc;
	if (limit < 1 || limit > MAIL_BATCH_MAX) return;
	/* 新任务的 nextRetryAt=0，沿到期索引按行号取满即停。与两侧的重试记录按 ID 归并。 */
	if (sqlite3_prepare_v2(db, batch->force
			? "SELECT id FROM mail_task WHERE status='pending' ORDER BY id LIMIT ?1"
			: "SELECT id FROM mail_task WHERE status='pending' AND nextRetryAt=0 AND ?2>=0 "
			  "UNION ALL SELECT id FROM mail_task WHERE status='pending' AND nextRetryAt>0 AND nextRetryAt<=?2 "
			  "UNION ALL SELECT id FROM mail_task WHERE status='pending' AND nextRetryAt<0 AND nextRetryAt<=?2 "
			  "ORDER BY id LIMIT ?1",
		-1, &stmt, NULL) != SQLITE_OK) goto db_error;
	sqlite3_bind_int64(stmt, 1, limit);
	if (!batch->force) sqlite3_bind_int64(stmt, 2, now);
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) ids[count++] = sqlite3_column_int64(stmt, 0);
	if (rc != SQLITE_DONE) goto db_error;
	sqlite3_finalize(stmt);
	if (!count) return;
	if (sqlite3_prepare_v2(db, "SELECT toEmail,subject,htmlBody,textBody,retryCount,maxRetryCount "
		"FROM mail_task WHERE id=? AND status='pending'", -1, &stmt, NULL) != SQLITE_OK) goto db_error;
	/* 领取时仍原子核对状态和到期时间，整批复用不变的两个参数。 */
	if (sqlite3_prepare_v2(db,
			"UPDATE mail_task SET status='sending',updateTime=? WHERE id=? AND status='pending' AND (? OR nextRetryAt<=?)",
			-1, &batch->claim, NULL) != SQLITE_OK ||
		sqlite3_bind_int(batch->claim, 3, batch->force) != SQLITE_OK ||
		sqlite3_bind_int64(batch->claim, 4, now) != SQLITE_OK) goto db_error;
	if (!Mail_RuntimeInit(cfg, &rt)) {
		printf("[mail_queue] %s\n", rt.error);
		goto cleanup;
	}
	batch->ids = ids;
	batch->count = count;
	batch->retryInterval = Mail_GetInt(cfg, "mail_retry_interval_sec", 300) * 1000000;
	batch->stmt = stmt;
	batch->client = &rt.client;
	/* 队列线程也参与投递。线程不足时由已启动的线程完成本批。 */
	xthread* helpers[MAIL_CONCURRENCY_MAX - 1];
	int workers = sqlite3_db_mutex(db) ? Mail_Concurrency(cfg) : 1, started = 0;
	while (started + 1 < workers && started + 1 < count) {
		helpers[started] = xrtThreadCreate(Mail_Deliver, batch, 0);
		if (!helpers[started]) break;
		++started;
	}
	Mail_Deliver(batch);
	for (int i = 0; i < started; i++) {
		xrtThreadWait(helpers[i]);
		xrtThreadDestroy(helpers[i]);
	}
	Mail_RuntimeUnit(&rt);
	goto cleanup;
db_error:
	printf("[mail_queue] %s\n", sqlite3_errmsg(db));
cleanup:
	sqlite3_finalize(batch->claim);
	sqlite3_finalize(stmt);
}

/* ---- 队列线程 ---- */

static int32 Mail_ThreadProc(ptr param)
{
	sqlite3* db = Sched_OpenStandaloneDB();
	int64 lastRun = 0;
	bool warned = false;

	(void)param;
	if (!db) return 1;
	char* lockPath = xrtPathJoin(DBPath, "mail-queue.lock");
	if (!lockPath) { sqlite3_close(db); return 1; }
	while (!xrtAtomic32Load(&G_MailStop, XMEMORY_ACQUIRE)) {
		xrtMutexLock(G_RequestLock);
		xvalue* cfg = Mail_GlobalOption();
		int64 interval = Mail_ScanInterval(cfg);
		int64 now = XAdmin_UnixNowUs();
		bool force = G_MailForceRun;
		bool due = force || G_MailRetryRequested || !lastRun || now >= lastRun + interval * 1000000;
		G_MailForceRun = G_MailRetryRequested = false;
		if (!due || !Mail_Enabled(cfg) || !Mail_GetBool(cfg, "mail_queue_enabled", true)) {
			if (due) lastRun = now;
			xrtMutexUnlock(G_RequestLock);
			xrtSleep(1000);
			continue;
		}
		/* 配置重载会替换整张表。保留本批快照，释放请求锁后再访问数据库和网络。 */
		xrtValueRetain(cfg);
		G_MailRunning = true;
		xrtMutexUnlock(G_RequestLock);

		int64 limit = Mail_BatchLimit(cfg, interval);
		MailBatch batch = {.db = db, .cfg = cfg, .force = force};
		/* XS 热重载会先启动新宿主。旧批次的结果落库前，新宿主不能恢复或领取任务。
		 * 只关闭句柄，不删除锁文件，确保各代宿主始终锁定同一个文件。 */
		xfile owner = xrtOpen(lockPath, XFILE_READ | XFILE_WRITE | XFILE_CREATE | XFILE_NOFOLLOW);
		bool locked = owner && xrtFileTryLockExclusiveUntilClose(owner);
		if (locked) {
			warned = false;
			Mail_RunBatch(&batch, limit);
			lastRun = XAdmin_UnixNowUs();
		} else if (!warned && (!owner || xrtErrorKind(xrtGetError()) != XERR_AGAIN)) {
			printf("[mail_queue] cannot lock %s, will retry\n", lockPath);
			warned = true;
		}
		if (owner) xrtClose(owner);
		xrtMutexLock(G_RequestLock);
		xrtValueRelease(cfg);
		G_MailRunning = false;
		if (!locked) {
			G_MailForceRun |= force;
			G_MailRetryRequested = true;
		}
		if (batch.success || batch.fail) {
			G_MailLastSuccess = batch.success;
			G_MailLastFail = batch.fail;
			G_MailLastConcurrency = batch.peak;
			G_MailLastLimit = limit;
			G_MailLastRun = lastRun / 1000000;
		}
		xrtMutexUnlock(G_RequestLock);
		if (!locked) xrtSleep(500);
		if (batch.success || batch.fail)
			printf("[mail_queue] success=%d fail=%d\n", batch.success, batch.fail);
	}
	xrtFree(lockPath);
	sqlite3_close(db);
	return 0;
}

/* ---- 路由支撑（CRUD） ---- */

static xvalue* Mail_QueueStatus(void)
{
	const xvalue* cfg = Mail_GlobalOption();
	sqlite3_stmt* stmt = NULL;
	int64 interval = Mail_ScanInterval(cfg), pending = -1;
	if (sqlite3_prepare_v2(G_DB, "SELECT COUNT(*) FROM mail_task WHERE status='pending' AND nextRetryAt<=?",
		-1, &stmt, NULL) == SQLITE_OK && sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_ROW) pending = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	if (pending < 0) return NULL;
	xvalue* status = ValueObject();
	if (status && ValueSetBool(status, "enabled", Mail_Enabled(cfg)) &&
		ValueSetBool(status, "queueEnabled", Mail_GetBool(cfg, "mail_queue_enabled", true)) &&
		ValueSetInt(status, "scanIntervalSec", interval) &&
		ValueSetInt(status, "ratePerMinute", Mail_GetInt(cfg, "mail_rate_limit_per_minute", 60)) &&
		ValueSetInt(status, "batchLimit", Mail_BatchLimit(cfg, interval)) &&
		ValueSetInt(status, "concurrency", Mail_Concurrency(cfg)) &&
		ValueSetInt(status, "pendingCount", pending) &&
		ValueSetBool(status, "running", G_MailRunning) &&
		ValueSetInt(status, "lastSuccess", G_MailLastSuccess) &&
		ValueSetInt(status, "lastFail", G_MailLastFail) &&
		ValueSetInt(status, "lastRunTime", G_MailLastRun) &&
		ValueSetInt(status, "lastLimit", G_MailLastLimit) &&
		ValueSetInt(status, "lastConcurrency", G_MailLastConcurrency)) return status;
	xrtValueRelease(status);
	return NULL;
}

/* 只在后台请求锁内使用，邮件工作线程使用独立连接。 */
static sqlite3_stmt* G_MailInsert;

static bool Mail_CreateTasks(const char* sendType, const char* memberIds, const char* groupIds,
	xstrview subject, xstrview content, str* outMessage, int64* created, int64* skipped)
{
	const xvalue* cfg = Mail_GlobalOption();
	sqlite3_stmt* recipients = NULL;
	/* maxRetryCount 历来保存总尝试次数。配置只计首次投递之后的重试，0 也有效。 */
	int64 retries, maxAttempts = Mail_GetInt(cfg, "mail_max_retry", 3);
	xvalue* setting = ValueGet(cfg, "mail_retry_count");
	if (setting && xrtValueGetInt(setting, &retries) && retries >= 0)
		maxAttempts = 1 + (retries > 20 ? 20 : retries);
	int64 made = 0, skip = 0;
	bool ok = false;

	if (outMessage) *outMessage = NULL;
	if (created) *created = 0;
	if (skipped) *skipped = 0;
	if (!Mail_Enabled(cfg)) {
		if (outMessage) *outMessage = xrtStrDup("邮件功能未启用，请先在全局配置中开启");
		return false;
	}
	if (!subject.Size || !content.Size) {
		if (outMessage) *outMessage = xrtStrDup("邮件主题和内容不能为空");
		return false;
	}
	if (subject.Size > INT_MAX || content.Size > INT_MAX ||
		memchr(subject.Data, 0, subject.Size) || memchr(content.Data, 0, content.Size)) {
		if (outMessage) *outMessage = xrtStrDup("邮件主题或内容过长或含空字符");
		return false;
	}
	/* 每次绑定至多 16 位收件人，末批未绑定的位置为 NULL。OFFSET 0 阻止 SQLite
	 * 展平子查询，只排序地址和时间，避免把每封邮件的正文也复制进排序表。 */
	if (!G_MailInsert) G_MailInsert = XA_SQL(
		"WITH batch(seq,mid,email,stamp) AS (VALUES "
		"(0,?,?,?),(1,?,?,?),(2,?,?,?),(3,?,?,?),(4,?,?,?),(5,?,?,?),(6,?,?,?),(7,?,?,?),"
		"(8,?,?,?),(9,?,?,?),(10,?,?,?),(11,?,?,?),(12,?,?,?),(13,?,?,?),(14,?,?,?),(15,?,?,?)) "
		"INSERT INTO mail_task (memberId, toEmail, templateCode, subject, htmlBody, textBody, payloadJson, sourcePlugin, bizType, bizId, status, retryCount, maxRetryCount, nextRetryAt, errorMessage, createTime, updateTime, sendTime) "
		"SELECT mid,email,'',?,'',?,'','','',0,'pending',0,?,0,'',stamp,stamp,0 "
		"FROM (SELECT mid,email,stamp FROM batch WHERE mid IS NOT NULL ORDER BY seq LIMIT -1 OFFSET 0)");
	sqlite3_stmt* stmt = G_MailInsert;
	recipients = Notify_OpenRecipients(sendType, memberIds, groupIds, NULL);
	/* 读取收件人前等待其他写入提交，避免读快照升级写锁时立即 SQLITE_BUSY。 */
	if (!stmt || !recipients || !DB_BeginImmediate()) {
		sqlite3_finalize(recipients);
		if (outMessage) *outMessage = xrtStrDup("收件人构建失败");
		return false;
	}
	int slots = sqlite3_bind_parameter_count(stmt) - 3, used = 0;
	for (;;) {
		int rc = sqlite3_step(recipients);
		if (rc == SQLITE_ROW) {
			const char* email = (const char*)sqlite3_column_text(recipients, 1);
			if (!email && sqlite3_column_type(recipients, 1) != SQLITE_NULL) goto cleanup;
			int length = sqlite3_column_bytes(recipients, 1);
			if (!Mail_EmailValid(email) || memchr(email, 0, length)) { skip++; continue; }
			if (sqlite3_bind_int64(stmt, used + 1, sqlite3_column_int64(recipients, 0)) != SQLITE_OK ||
				sqlite3_bind_text(stmt, used + 2, email, length, SQLITE_TRANSIENT) != SQLITE_OK ||
				sqlite3_bind_int64(stmt, used + 3, XAdmin_UnixNowUs()) != SQLITE_OK) goto cleanup;
			used += 3;
			if (used < slots) continue;
		} else if (rc != SQLITE_DONE) goto cleanup;
		if (used) {
			if (sqlite3_bind_text(stmt, slots + 1, subject.Data, (int)subject.Size, SQLITE_STATIC) != SQLITE_OK ||
				sqlite3_bind_text(stmt, slots + 2, content.Data, (int)content.Size, SQLITE_STATIC) != SQLITE_OK ||
				sqlite3_bind_int64(stmt, slots + 3, maxAttempts) != SQLITE_OK ||
				!DB_Write(stmt, false) || sqlite3_changes(G_DB) != used / 3) goto cleanup;
			made += used / 3;
			used = 0;
		}
		if (rc == SQLITE_DONE) break;
	}
	ok = true;
cleanup:
	DB_ResetStatement(stmt);
	sqlite3_finalize(recipients);
	if (!DB_EndImmediate(ok)) {
		if (outMessage) *outMessage = xrtStrDup("创建邮件任务失败，请稍后重试");
		return false;
	}
	if (created) *created = made;
	if (skipped) *skipped = skip;
	if (made == 0) {
		if (outMessage) *outMessage = xrtStrDup("没有匹配到可用邮箱的收件人");
		return false;
	}
	if (outMessage) *outMessage = xrtFormat("已创建 %lld 个邮件任务，跳过 %lld 个无效邮箱",
		(long long)made, (long long)skip);
	return true;
}

static bool Mail_RetryTask(int64 taskId, str* outMessage)
{
	sqlite3_stmt* stmt = NULL;
	const char* message = "邮件任务重试失败";
	bool ok = false;
	if (taskId <= 0) message = "邮件任务 ID 无效";
	else {
		/* 领取任务使用独立连接，重试条件必须和写入在同一条语句里判断。 */
		ok = sqlite3_prepare_v2(G_DB,
			"UPDATE mail_task SET status='pending',nextRetryAt=0,updateTime=?,errorMessage='' "
			"WHERE id=? AND status IN ('fail','pending')", -1, &stmt, NULL) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 2, taskId) == SQLITE_OK && DB_Write(stmt, true);
		sqlite3_finalize(stmt);
		if (ok) {
			message = "邮件任务已重新加入待发送队列";
			/* 仅唤醒队列。本条的 nextRetryAt 已清零，其他任务仍按原时间重试。 */
			G_MailRetryRequested = true;
		} else if (sqlite3_prepare_v2(G_DB, "SELECT status FROM mail_task WHERE id=?", -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, taskId);
			int rc = sqlite3_step(stmt);
			if (rc == SQLITE_DONE) message = "邮件任务不存在";
			if (rc == SQLITE_ROW) {
				const char* status = Notify_StrOrEmpty((const char*)sqlite3_column_text(stmt, 0));
				if (!*status) message = "邮件任务不存在";
				else if (!strcmp(status, "sending")) message = "邮件任务正在发送中，暂时不能重试";
				else if (strcmp(status, "fail") && strcmp(status, "pending")) message = "仅失败任务支持手动重试";
			}
			sqlite3_finalize(stmt);
		}
	}
	if (outMessage) *outMessage = xrtStrDup(message);
	return ok;
}

static bool Mail_DeleteTask(int64 taskId, str* outMessage)
{
	sqlite3_stmt* logs = NULL, * task = NULL;
	if (taskId <= 0) {
		if (outMessage) *outMessage = xrtStrDup("邮件任务 ID 无效");
		return false;
	}
	/* 仅清理可删除任务的日志。按任务索引复查，触发器跳过日志时整笔回滚。 */
	bool ok = sqlite3_prepare_v2(G_DB,
		"DELETE FROM mail_log WHERE taskId=(SELECT id FROM mail_task WHERE id=? AND status!='sending')",
		-1, &logs, NULL) == SQLITE_OK &&
		sqlite3_prepare_v2(G_DB,
			"DELETE FROM mail_task WHERE id=?1 AND status!='sending' "
			"AND NOT EXISTS(SELECT 1 FROM mail_log WHERE taskId=?1)", -1, &task, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(logs, 1, taskId) == SQLITE_OK && sqlite3_bind_int64(task, 1, taskId) == SQLITE_OK &&
		DB_MoveAndDelete(logs, task);
	sqlite3_finalize(logs);
	sqlite3_finalize(task);
	if (outMessage) *outMessage = xrtStrDup(ok ? "邮件任务已删除" : "邮件任务不存在、正在发送中或清理失败");
	return ok;
}

static bool Mail_TestSmtp(const xvalue* cfg, const char* toEmail, str* outMessage)
{
	MailRuntime rt;
	char subject[128], body[512], error[192] = {0};

	if (!toEmail || !toEmail[0]) toEmail = Mail_GetText(cfg, "mail_from_email", "");
	if (!Mail_EmailValid(toEmail)) {
		*outMessage = xrtStrDup("测试收件邮箱格式无效");
		return false;
	}
	if (!Mail_RuntimeInit(cfg, &rt)) {
		*outMessage = xrtStrDup(rt.error);
		return false;
	}
	char* now = TimeText(XAdmin_UnixNowUs(), TIME_TEXT_DATETIME);
	snprintf(subject, sizeof(subject), "[xadmin] SMTP 测试 %s", now ? now : "");
	snprintf(body, sizeof(body), "这是一封来自 xadmin 的 SMTP 测试邮件。\r\n时间：%s\r\n主机：%s:%d",
		now ? now : "", Mail_GetText(cfg, "smtp_host", ""), (int)rt.client.Net.Port);
	xrtFree(now);
	bool ok = Mail_SendOne(cfg, &rt.client, toEmail, subject, "", body, error, sizeof(error));
	*outMessage = ok ? xrtFormat("测试邮件已发送到 %s", toEmail) : xrtFormat("测试发信失败：%s", error);
	Mail_RuntimeUnit(&rt);
	return ok;
}

/* ---- 初始化 / 卸载 ---- */

static bool Mail_Init(void)
{
	printf("        Mail_Init \n");
	return sqlite3_exec(G_DB,
		"CREATE TABLE IF NOT EXISTS mail_template (id INTEGER PRIMARY KEY AUTOINCREMENT, code TEXT UNIQUE, name TEXT DEFAULT '', sourcePlugin TEXT DEFAULT '', subjectTpl TEXT DEFAULT '', htmlTpl TEXT DEFAULT '', textTpl TEXT DEFAULT '', enabled INTEGER DEFAULT 1, remark TEXT DEFAULT '', createTime INTEGER DEFAULT 0, updateTime INTEGER DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS mail_task (id INTEGER PRIMARY KEY AUTOINCREMENT, memberId INTEGER DEFAULT 0, toEmail TEXT DEFAULT '', templateCode TEXT DEFAULT '', subject TEXT DEFAULT '', htmlBody TEXT DEFAULT '', textBody TEXT DEFAULT '', payloadJson TEXT DEFAULT '', sourcePlugin TEXT DEFAULT '', bizType TEXT DEFAULT '', bizId INTEGER DEFAULT 0, status TEXT DEFAULT 'pending', retryCount INTEGER DEFAULT 0, maxRetryCount INTEGER DEFAULT 0, nextRetryAt INTEGER DEFAULT 0, errorMessage TEXT DEFAULT '', createTime INTEGER DEFAULT 0, updateTime INTEGER DEFAULT 0, sendTime INTEGER DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS mail_log (id INTEGER PRIMARY KEY AUTOINCREMENT, taskId INTEGER DEFAULT 0, memberId INTEGER DEFAULT 0, toEmail TEXT DEFAULT '', status TEXT DEFAULT '', responseText TEXT DEFAULT '', errorMessage TEXT DEFAULT '', createTime INTEGER DEFAULT 0);"
		"CREATE INDEX IF NOT EXISTS idx_mail_task_due ON mail_task(status, nextRetryAt);"
		"CREATE INDEX IF NOT EXISTS idx_mail_log_task ON mail_log(taskId);", NULL, NULL, NULL) == SQLITE_OK;
}

static void Mail_Start(void)
{
	xrtAtomic32Init(&G_MailStop, 0);
	G_MailRunning = G_MailForceRun = G_MailRetryRequested = false;
	G_MailLastSuccess = G_MailLastFail = G_MailLastRun = G_MailLastLimit = 0;
	G_MailLastConcurrency = 0;
	G_MailThread = xrtThreadCreate(Mail_ThreadProc, NULL, 0);
}

void Mail_Unit(void)
{
	sqlite3_finalize(G_MailInsert);
	G_MailInsert = NULL;
	if (!G_MailThread) return;
	xrtAtomic32Store(&G_MailStop, 1, XMEMORY_RELEASE);
	xrtThreadWait(G_MailThread);
	xrtThreadDestroy(G_MailThread);
	G_MailThread = NULL;
}

#endif /* XADMIN_WITH_SMTP */
