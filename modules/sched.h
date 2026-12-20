/* 计划任务核心：cron/间隔/单次三种调度、skip/queue_one/parallel 重叠策略、
 * misfire 策略、失败重试、shell 与 C 双执行器（C 任务以独立 xs.exe 子进程
 * 运行生成的 runner）、运行日志与系统 tick 钩子。时间统一微秒。 */

#define SCHED_YEAR_BASE 2000
#define SCHED_YEAR_SPAN 100

typedef struct SchedCronExpr {
	bool second[60];
	bool minute[60];
	bool hour[24];
	bool day[32];
	bool month[13];
	bool weekday[7];
	bool year[SCHED_YEAR_SPAN];
	bool anyDay;
	bool anyWeekday;
	bool anyYear;
} SchedCronExpr;

typedef struct SchedTaskSnapshot {
	int64 id;
	bool enabled;
	str sName;
	str sScheduleType;   /* once / interval / cron */
	str sExecType;       /* shell / c */
	str sShellType;      /* cmd / powershell / sh */
	str sCodeText;
	str sCustomText;
	str sCronExpr;
	int64 onceAt;
	int64 intervalValue;
	str sIntervalUnit;
	int64 startAt;
	int64 nextRunAt;
	int64 lastRunAt;
	int64 lastFinishAt;
	int timeoutSec;
	str sOverlapPolicy;  /* skip / queue_one / parallel */
	str sMisfirePolicy;  /* skip / run_once */
	str sWorkDir;
	int isRunning;
	int runningCount;
	int pendingRun;
	int parallelLimit;
	int retryCount;
	int retryDelaySec;
	int retryState;
	int64 configRevision;
} SchedTaskSnapshot;

static xthread* G_SchedThread;
static xmutex* G_SchedLock;
static xcond* G_SchedCond;
static volatile bool G_SchedStop;
static int G_SchedWorkerCount;
static char* G_SchedPath;
static char* G_SchedCachePath;
static char* G_SchedXSPath;
#define SCHED_LOG_CLEANUP_KEY "xadmin.admin.logs.cleanup"

/* ---- 小工具 ---- */

static bool Sched_TextEquals(const char* a, const char* b)
{
	if (a == NULL || b == NULL) return !a && !b;
	return strcmp(a, b) == 0;
}

static const char* Sched_CStrOrEmpty(const char* s)
{
	return s ? s : "";
}

static str Sched_CopyText(const char* s)
{
	return xrtStrDup(s ? s : "");
}

static const char* Sched_SQLiteTextOrEmpty(sqlite3_stmt* stmt, int col)
{
	const unsigned char* text = sqlite3_column_text(stmt, col);
	return text ? (const char*)text : "";
}

static void Sched_FreeTaskSnapshot(SchedTaskSnapshot* task)
{
	if (!task) return;
	xrtFree(task->sName); xrtFree(task->sScheduleType); xrtFree(task->sExecType);
	xrtFree(task->sShellType); xrtFree(task->sCodeText); xrtFree(task->sCustomText);
	xrtFree(task->sCronExpr); xrtFree(task->sIntervalUnit); xrtFree(task->sOverlapPolicy);
	xrtFree(task->sMisfirePolicy); xrtFree(task->sWorkDir);
	memset(task, 0, sizeof(*task));
}

static sqlite3* Sched_OpenStandaloneDB(void)
{
	sqlite3* db = NULL;
	char* file = xrtPathJoin(DBPath, "main.db");
	if (!file) return NULL;
	int result = sqlite3_open_v2(file, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
	xrtFree(file);
	if (result != SQLITE_OK) {
		if (db) sqlite3_close(db);
		return NULL;
	}
	/* Scheduler workers share the file with request handlers and other workers.
	 * Match the main connection's wait policy instead of losing writes on BUSY. */
	sqlite3_busy_timeout(db, 5000);
	return db;
}

static int64 Sched_IntervalSeconds(int64 value, const char* unit)
{
	if (value <= 0) return 0;
	int scale = 0;
	if (Sched_TextEquals(unit, "second")) scale = 1;
	else if (Sched_TextEquals(unit, "minute")) scale = 60;
	else if (Sched_TextEquals(unit, "hour")) scale = 3600;
	else if (Sched_TextEquals(unit, "day")) scale = 86400;
	return scale && value <= INT64_MAX / 1000000 / scale ? value * scale : 0;
}

static const char* Sched_GetWorkDir(const SchedTaskSnapshot* task)
{
	return task->sWorkDir && task->sWorkDir[0] ? task->sWorkDir : G_SchedPath;
}

static int64 Sched_GetTimeoutMs(const SchedTaskSnapshot* task)
{
	return (int64)(task->timeoutSec > 0 ? task->timeoutSec : 300) * 1000;
}

/* ---- cron 解析（v1 语义：7 字段，DOM/DOW 通配时互斥退化） ---- */

static char* Sched_StrTokNext(char* text, const char* delim, char** context)
{
	char* begin;
	char* end;

	if (!context || !delim) return NULL;
	if (text) *context = text;
	begin = *context;
	if (!begin) return NULL;
	begin += strspn(begin, delim);
	if (!begin[0]) { *context = NULL; return NULL; }
	end = begin + strcspn(begin, delim);
	if (!end[0]) *context = NULL;
	else { *end = '\0'; *context = end + 1; }
	return begin;
}

static bool Sched_ParseCronNumber(const char* text, int min, int max, bool weekday, int* value)
{
	int v;

	if (!text || !text[0]) return false;
	v = atoi(text);
	if (weekday && v == 7) v = 0;
	if (v < min || v > max) return false;
	*value = v;
	return true;
}

static bool Sched_ParseCronField(const char* field, bool* allowed, int min, int max, bool* wildcard, bool weekday)
{
	char* copy;
	char* part;
	char* context = NULL;

	if (!field || !field[0]) return false;
	memset(allowed, 0, (size_t)(max + 1) * sizeof(bool));
	*wildcard = false;
	copy = xrtStrDup(field);
	part = Sched_StrTokNext(copy, ",", &context);
	while (part) {
		char* slash = strchr(part, '/');
		char* dash = strchr(part, '-');
		int step = 1, start = 0, end = 0;

		if (slash) {
			*slash = '\0';
			step = atoi(slash + 1);
			if (step <= 0) { xrtFree(copy); return false; }
		}
		if (strcmp(part, "*") == 0) {
			start = min; end = max; *wildcard = true;
		} else if (dash) {
			int vs, ve;
			*dash = '\0';
			if (!Sched_ParseCronNumber(part, min, max, weekday, &vs)
				|| !Sched_ParseCronNumber(dash + 1, min, max, weekday, &ve) || ve < vs) {
				xrtFree(copy);
				return false;
			}
			start = vs; end = ve;
		} else {
			int v;
			if (!Sched_ParseCronNumber(part, min, max, weekday, &v)) { xrtFree(copy); return false; }
			start = end = v;
		}
		{
			int i;
			for (i = start; i <= end; i += step) allowed[i] = true;
		}
		part = Sched_StrTokNext(NULL, ",", &context);
	}
	xrtFree(copy);
	return true;
}

static bool Sched_ParseCronYearField(const char* field, SchedCronExpr* cron)
{
	char* copy;
	char* part;
	char* context = NULL;

	memset(cron->year, 0, sizeof(cron->year));
	if (!field || !field[0] || strcmp(field, "*") == 0) {
		cron->anyYear = true;
		memset(cron->year, 1, sizeof(cron->year));
		return true;
	}
	copy = xrtStrDup(field);
	part = Sched_StrTokNext(copy, ",", &context);
	while (part) {
		char* slash = strchr(part, '/');
		char* dash = strchr(part, '-');
		int step = 1, start, end;

		if (slash) {
			*slash = '\0';
			step = atoi(slash + 1);
			if (step <= 0) { xrtFree(copy); return false; }
		}
		if (strcmp(part, "*") == 0) {
			start = SCHED_YEAR_BASE;
			end = SCHED_YEAR_BASE + SCHED_YEAR_SPAN - 1;
		} else if (dash) {
			*dash = '\0';
			start = atoi(part);
			end = atoi(dash + 1);
			if (end < start) { xrtFree(copy); return false; }
		} else {
			start = end = atoi(part);
		}
		if (start < SCHED_YEAR_BASE) start = SCHED_YEAR_BASE;
		if (end > SCHED_YEAR_BASE + SCHED_YEAR_SPAN - 1) end = SCHED_YEAR_BASE + SCHED_YEAR_SPAN - 1;
		{
			int y;
			for (y = start; y <= end; y += step) cron->year[y - SCHED_YEAR_BASE] = true;
		}
		part = Sched_StrTokNext(NULL, ",", &context);
	}
	xrtFree(copy);
	cron->anyYear = false;
	return true;
}

static bool Sched_ParseCronExpr(const char* expr, SchedCronExpr* cron)
{
	char* copy;
	char* token;
	char* context = NULL;
	char* fields[7] = {0};
	int count = 0;
	bool wildcard = false;

	if (!expr || !expr[0] || !cron) return false;
	memset(cron, 0, sizeof(*cron));
	copy = xrtStrDup(expr);
	token = Sched_StrTokNext(copy, " \t\r\n", &context);
	while (token && count < 7) {
		fields[count++] = token;
		token = Sched_StrTokNext(NULL, " \t\r\n", &context);
	}
	if (token || (count != 6 && count != 7)) { xrtFree(copy); return false; }
	if (!Sched_ParseCronField(fields[0], cron->second, 0, 59, &wildcard, false)
		|| !Sched_ParseCronField(fields[1], cron->minute, 0, 59, &wildcard, false)
		|| !Sched_ParseCronField(fields[2], cron->hour, 0, 23, &wildcard, false)
		|| !Sched_ParseCronField(fields[3], cron->day, 1, 31, &cron->anyDay, false)
		|| !Sched_ParseCronField(fields[4], cron->month, 1, 12, &wildcard, false)
		|| !Sched_ParseCronField(fields[5], cron->weekday, 0, 6, &cron->anyWeekday, true)) {
		xrtFree(copy);
		return false;
	}
	if (count == 7) {
		if (!Sched_ParseCronYearField(fields[6], cron)) { xrtFree(copy); return false; }
	} else {
		cron->anyYear = true;
		memset(cron->year, 1, sizeof(cron->year));
	}
	xrtFree(copy);
	return true;
}

static bool Sched_CronYearAllowed(const SchedCronExpr* cron, int64 year)
{
	if (year < SCHED_YEAR_BASE || year >= SCHED_YEAR_BASE + SCHED_YEAR_SPAN) return false;
	if (cron->anyYear) return true;
	return cron->year[year - SCHED_YEAR_BASE];
}

/* v1 语义：纯前向扫描。回绕变体会让"字段耗尽 + 高位回退"形成
 * 0→60→0 死循环（攻击评审 SCH-4 实测），不得扩展。 */
static int Sched_NextAllowed(const bool* allowed, int min, int max, int current)
{
	int i;
	for (i = current > min ? current : min; i <= max; i++)
		if (allowed[i]) return i;
	return -1;
}

static bool Sched_CronDayMatches(const SchedCronExpr* cron, int day, int weekday)
{
	bool dayOk = cron->day[day];
	bool weekdayOk = cron->weekday[weekday];

	if (cron->anyDay && cron->anyWeekday) return true;
	if (cron->anyDay) return weekdayOk;
	if (cron->anyWeekday) return dayOk;
	return dayOk || weekdayOk;
}

/* 返回 expr 在 afterMicro 之后（本地日历）的下一个触发时刻（微秒），0 表示无解。 */
static int64 Sched_CalcCronNextTime(const char* expr, int64 afterMicro)
{
	SchedCronExpr cron;
	xdatetime date;
	int year, month, day, hour, minute, second;

	if (!Sched_ParseCronExpr(expr, &cron)) return 0;
	xtime native;
	if (!XAdmin_TimeFromUnixUs(afterMicro, &native) ||
		!xrtTimeFromUnix(xrtTimeUnix(native) + 1, &native) || !xrtTimeLocal(native, &date)) return 0;
	/* cron 只有整秒候选，严格从 after 之后的下一秒开始。 */
	year = (int)date.Year; month = date.Month; day = date.Day;
	hour = date.Hour; minute = date.Minute; second = date.Second;

	{
		int guard = 0;
		while (year < SCHED_YEAR_BASE + SCHED_YEAR_SPAN) {
			int daysInMonth, next;
			if (++guard > 100000) return 0;   /* 畸形表达式的兜底（如全空字段） */

		if (month > 12) { year++; month = 1; day = 1; hour = 0; minute = 0; second = 0; continue; }
		if (!Sched_CronYearAllowed(&cron, year)) { year++; month = 1; day = 1; hour = 0; minute = 0; second = 0; continue; }

		next = Sched_NextAllowed(cron.month, 1, 12, month);
		if (next < 0) { year++; month = 1; day = 1; hour = 0; minute = 0; second = 0; continue; }
		if (next != month) { month = next; day = 1; hour = 0; minute = 0; second = 0; }

		daysInMonth = xrtDaysInMonth(year, month);
		if (day > daysInMonth) { month++; day = 1; hour = 0; minute = 0; second = 0; continue; }

		{
			bool matched = false;
			while (day <= daysInMonth) {
				xdatetime probe = {0};
				probe.Year = year; probe.Month = month; probe.Day = day;
				{
					xtime t;
					if (xrtTimeMake(&probe, &t)) {
						xdatetime local;
						if (xrtTimeSplit(t, &local) && Sched_CronDayMatches(&cron, day, local.Weekday % 7)) {
							matched = true;
							break;
						}
					}
				}
				day++; hour = 0; minute = 0; second = 0;
			}
			if (!matched) { month++; day = 1; hour = 0; minute = 0; second = 0; continue; }
		}

		next = Sched_NextAllowed(cron.hour, 0, 23, hour);
		if (next < 0) { day++; hour = 0; minute = 0; second = 0; continue; }
		if (next != hour) { hour = next; minute = 0; second = 0; }

		next = Sched_NextAllowed(cron.minute, 0, 59, minute);
		if (next < 0) { hour++; minute = 0; second = 0; continue; }
		if (next != minute) { minute = next; second = 0; }

		next = Sched_NextAllowed(cron.second, 0, 59, second);
		if (next < 0) { minute++; second = 0; continue; }
		second = next;

		{
			xdatetime when = {0};
			xtime t;
			when.Year = year; when.Month = month; when.Day = day;
			when.Hour = hour; when.Minute = minute; when.Second = second;
			if (!xrtTimeFromLocal(&when, XTIME_FOLD_EARLIER, &t)) {
				/* 夏令时跳过的本地秒不是候选，继续扫描。 */
				second++; continue;
			}
			return xrtTimeUnix(t) * 1000000;
		}
	}
	}
	return 0;
}

/* ---- 下一跳计算 ---- */

static int64 Sched_CalcNextTime(const SchedTaskSnapshot* task, int64 baseMicro)
{
	if (Sched_TextEquals(task->sScheduleType, "once"))
		return task->onceAt > 0 ? task->onceAt : 0;
	if (Sched_TextEquals(task->sScheduleType, "interval")) {
		int64 seconds = Sched_IntervalSeconds(task->intervalValue, task->sIntervalUnit);
		if (seconds <= 0) return 0;
		{
			int64 interval = seconds * 1000000;
			int64 anchor = task->startAt > 0 ? task->startAt : baseMicro;
			if (anchor >= baseMicro) return anchor <= INT64_MAX - interval ? anchor + interval : 0;
			int64 remaining = interval - (baseMicro - anchor) % interval;
			return baseMicro <= INT64_MAX - remaining ? baseMicro + remaining : 0;
		}
	}
	if (Sched_TextEquals(task->sScheduleType, "cron"))
		return Sched_CalcCronNextTime(task->sCronExpr, baseMicro);
	return 0;
}

static int64 Sched_CalcNextAfterRun(const SchedTaskSnapshot* task, int64 finishMicro)
{
	if (Sched_TextEquals(task->sScheduleType, "once")) return 0;
	if (Sched_TextEquals(task->sScheduleType, "interval")) {
		int64 seconds = Sched_IntervalSeconds(task->intervalValue, task->sIntervalUnit);
		if (seconds <= 0) return 0;
		int64 interval = seconds * 1000000;
		return finishMicro <= INT64_MAX - interval ? finishMicro + interval : 0;
	}
	return Sched_CalcCronNextTime(task->sCronExpr, finishMicro);
}

static int64 Sched_CalcBusyNext(const SchedTaskSnapshot* task, int64 nowMicro)
{
	if (Sched_TextEquals(task->sScheduleType, "interval")) {
		int64 seconds = Sched_IntervalSeconds(task->intervalValue, task->sIntervalUnit);
		if (seconds <= 0) return 0;
		{
			int64 next = task->nextRunAt;
			int64 interval = seconds * 1000000;
			if (next > 0 && next <= nowMicro) {
				int64 remaining = interval - (nowMicro - next) % interval;
				next = nowMicro <= INT64_MAX - remaining ? nowMicro + remaining : 0;
			}
			return next;
		}
	}
	return Sched_CalcNextAfterRun(task, nowMicro);
}

static bool Sched_IsOverlapPolicy(const SchedTaskSnapshot* task, const char* policy)
{
	return Sched_TextEquals(task->sOverlapPolicy, policy);
}

static bool Sched_TaskCanRetry(const SchedTaskSnapshot* task, const char* finalStatus)
{
	if (task->retryCount <= 0) return false;
	if (Sched_TextEquals(finalStatus, "success")) return false;
	if (task->retryState >= task->retryCount) return false;
	return true;
}

/* ---- 快照装载 ---- */

static bool Sched_LoadTaskSnapshotById(sqlite3* db, int64 id, SchedTaskSnapshot* task)
{
	sqlite3_stmt* stmt = NULL;

	memset(task, 0, sizeof(*task));
	if (sqlite3_prepare_v3(db,
		"SELECT id, name, enabled, scheduleType, execType, shellType, codeText, customText, cronExpr, "
		"onceAt, intervalValue, intervalUnit, startAt, nextRunAt, lastRunAt, lastFinishAt, timeoutSec, "
		"overlapPolicy, misfirePolicy, workDir, isRunning, runningCount, pendingRun, parallelLimit, "
		"retryCount, retryDelaySec, retryState, configRevision FROM sched_task WHERE id = ? AND isDelete = 0",
		-1, 0, &stmt, NULL) != SQLITE_OK)
		return false;
	sqlite3_bind_int64(stmt, 1, id);
	if (sqlite3_step(stmt) != SQLITE_ROW) {
		sqlite3_finalize(stmt);
		return false;
	}
	task->id = sqlite3_column_int64(stmt, 0);
	task->sName = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 1));
	task->enabled = sqlite3_column_int(stmt, 2) != 0;
	task->sScheduleType = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 3));
	task->sExecType = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 4));
	task->sShellType = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 5));
	task->sCodeText = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 6));
	task->sCustomText = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 7));
	task->sCronExpr = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 8));
	task->onceAt = sqlite3_column_int64(stmt, 9);
	task->intervalValue = sqlite3_column_int64(stmt, 10);
	task->sIntervalUnit = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 11));
	task->startAt = sqlite3_column_int64(stmt, 12);
	task->nextRunAt = sqlite3_column_int64(stmt, 13);
	task->lastRunAt = sqlite3_column_int64(stmt, 14);
	task->lastFinishAt = sqlite3_column_int64(stmt, 15);
	task->timeoutSec = sqlite3_column_int(stmt, 16);
	task->sOverlapPolicy = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 17));
	task->sMisfirePolicy = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 18));
	task->sWorkDir = Sched_CopyText(Sched_SQLiteTextOrEmpty(stmt, 19));
	task->isRunning = sqlite3_column_int(stmt, 20);
	task->runningCount = sqlite3_column_int(stmt, 21);
	task->pendingRun = sqlite3_column_int(stmt, 22);
	task->parallelLimit = sqlite3_column_int(stmt, 23);
	task->retryCount = sqlite3_column_int(stmt, 24);
	task->retryDelaySec = sqlite3_column_int(stmt, 25);
	task->retryState = sqlite3_column_int(stmt, 26);
	task->configRevision = sqlite3_column_int64(stmt, 27);
	sqlite3_finalize(stmt);
	return task->id > 0;
}

static void Sched_UpdateTaskRunningFlag(sqlite3* db, int64 id, int running, const char* status, const char* message)
{
	sqlite3_stmt* stmt = NULL;

	if (sqlite3_prepare_v3(db,
		"UPDATE sched_task SET isRunning = ?, lastStatus = ?, lastMessage = ?, updateTime = ? WHERE id = ?",
		-1, 0, &stmt, NULL) != SQLITE_OK) return;
	sqlite3_bind_int(stmt, 1, running);
	sqlite3_bind_text(stmt, 2, status, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 3, message, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 4, XAdmin_UnixNowUs());
	sqlite3_bind_int64(stmt, 5, id);
	sqlite3_step(stmt);
	sqlite3_finalize(stmt);
}

/* ---- 进程执行器（原生 xrtProcess：捕获输出 + 超时击杀进程树） ---- */

static bool Sched_RunProcessCommand(const char* commandLine, const char* workDir, int64 timeoutMs,
	int* exitCode, int* timedOut, str* outStdout, str* outStderr, str* outMessage)
{
	xprocessconfig cfg;
	xprocess* proc = NULL;
	xprocessstatus status;
	xbuffer* out = xrtBufferCreate();
	xbuffer* err = xrtBufferCreate();
	unsigned char buf[8192];
	int64 n;
	bool timedOutFlag = false;
	bool ok = false;

	if (timedOut) *timedOut = 0;
	if (!xrtProcessShellConfigInit(&cfg, commandLine)) {
		if (outMessage) *outMessage = xrtStrDup("Failed to build process config");
		xrtBufferDestroy(out);
		xrtBufferDestroy(err);
		return false;
	}
	cfg.WorkDir = workDir && workDir[0] ? workDir : NULL;
	cfg.HideWindow = true;
	cfg.NewGroup = true;
	cfg.Stdin.Mode = XPROCESS_IO_NULL;
	cfg.Stdout.Mode = XPROCESS_IO_PIPE;
	cfg.Stderr.Mode = XPROCESS_IO_PIPE;
	proc = xrtProcessSpawn(&cfg);
	if (!proc) {
		if (outMessage) *outMessage = xrtStrDup("Failed to spawn process");
		xrtBufferDestroy(out);
		xrtBufferDestroy(err);
		return false;
	}
	if (xrtProcessWaitFor(proc, timeoutMs) != XWAIT_OK) {
		xrtProcessKillTree(proc);
		xrtProcessWait(proc);
		timedOutFlag = true;
	}
	while ((n = xrtProcessRead(proc, XPROCESS_STDOUT, buf, sizeof(buf))) > 0)
		xrtBufferAppend(out, (xbytesview){buf, (size_t)n});
	while ((n = xrtProcessRead(proc, XPROCESS_STDERR, buf, sizeof(buf))) > 0)
		xrtBufferAppend(err, (xbytesview){buf, (size_t)n});
	if (xrtProcessStatus(proc, &status)) {
		if (exitCode) *exitCode = status.Kind == XPROCESS_EXIT_CODE ? status.Code : -1;
		ok = !timedOutFlag && status.Kind == XPROCESS_EXIT_CODE;
	}
	{
		xbytesview v = xrtBufferView(out);
		char* text = xrtMalloc(v.Size + 1);
		memcpy(text, v.Data ? v.Data : (cbytes)"", v.Size);
		text[v.Size] = '\0';
		if (outStdout) *outStdout = text; else xrtFree(text);
	}
	{
		xbytesview v = xrtBufferView(err);
		char* text = xrtMalloc(v.Size + 1);
		memcpy(text, v.Data ? v.Data : (cbytes)"", v.Size);
		text[v.Size] = '\0';
		if (outStderr) *outStderr = text; else xrtFree(text);
	}
	if (timedOut) *timedOut = timedOutFlag ? 1 : 0;
	if (timedOutFlag) {
		if (outMessage) *outMessage = xrtFormat("Process timed out after %lld ms", (long long)timeoutMs);
	} else if (!ok) {
		if (outMessage) *outMessage = xrtStrDup("Process did not exit normally");
	}
	xrtProcessDestroy(proc);
	xrtBufferDestroy(out);
	xrtBufferDestroy(err);
	return ok;
}

/* ---- shell 执行器 ---- */

static bool Sched_RunShellTask(const SchedTaskSnapshot* task, const char* triggerSource,
	int* exitCode, int* timedOut, str* outStdout, str* outStderr, str* outMessage)
{
	const char* ext;
	char* fileName;
	char* scriptPath;
	char* commandLine;
	bool ok;

	(void)triggerSource;
	if (!G_SchedCachePath) {
		if (outMessage) *outMessage = xrtStrDup("Scheduler cache path is missing");
		return false;
	}
	if (Sched_TextEquals(task->sShellType, "cmd")) ext = "bat";
	else if (Sched_TextEquals(task->sShellType, "powershell")) ext = "ps1";
	else ext = "sh";

	fileName = xrtFormat("task_%lld_%lld.%s", (long long)task->id, (long long)XAdmin_UnixNowUs(), ext);
	scriptPath = xrtPathJoin(G_SchedCachePath, fileName);
	xrtFree(fileName);
	if (!scriptPath
		|| !xrtFileWriteAtomic(scriptPath, (xbytesview){(cbytes)Sched_CStrOrEmpty(task->sCodeText), strlen(Sched_CStrOrEmpty(task->sCodeText))})) {
		xrtFree(scriptPath);
		if (outMessage) *outMessage = xrtStrDup("Failed to write script file");
		return false;
	}
#if defined(_WIN32) || defined(_WIN64)
	if (Sched_TextEquals(task->sShellType, "cmd"))
		commandLine = xrtFormat("cmd.exe /D /S /C \"%s\"", scriptPath);
	else if (Sched_TextEquals(task->sShellType, "powershell"))
		commandLine = xrtFormat("powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File \"%s\"", scriptPath);
	else
		commandLine = xrtFormat("sh \"%s\"", scriptPath);
#else
	commandLine = xrtFormat("sh \"%s\"", scriptPath);
#endif
	ok = Sched_RunProcessCommand(commandLine, Sched_GetWorkDir(task), Sched_GetTimeoutMs(task),
		exitCode, timedOut, outStdout, outStderr, outMessage);
	xrtFree(commandLine);
	xrtFileDelete(scriptPath);
	xrtFree(scriptPath);
	return ok;
}

/* ---- C 执行器：生成 runner 交独立 xs.exe 子进程运行 ---- */

/* JSON 内路径统一正斜杠，规避反斜杠转义问题 */
static str Sched_JsonPath(const char* path)
{
	str out = xrtStrDup(path ? path : "");
	char* p;
	for (p = out; *p; p++)
		if (*p == '\\') *p = '/';
	return out;
}

static str Sched_EscapeCString(const char* text)
{
	size_t n = 0, i;
	char* out;
	size_t j = 0;

	if (!text) return xrtStrDup("");
	for (i = 0; text[i]; i++) {
		switch (text[i]) {
		case '\"': case '\\': n += 2; break;
		case '\n': case '\r': case '\t': n += 2; break;
		default:
			if ((unsigned char)text[i] < 0x20) n += 4;
			else n++;
		}
	}
	out = xrtMalloc(n + 1);
	for (i = 0; text[i]; i++) {
		switch (text[i]) {
		case '\"': out[j++] = '\\'; out[j++] = '\"'; break;
		case '\\': out[j++] = '\\'; out[j++] = '\\'; break;
		case '\n': out[j++] = '\\'; out[j++] = 'n'; break;
		case '\r': out[j++] = '\\'; out[j++] = 'r'; break;
		case '\t': out[j++] = '\\'; out[j++] = 't'; break;
		default:
			if ((unsigned char)text[i] < 0x20) j += (size_t)sprintf(out + j, "\\x%02x", (unsigned char)text[i]);
			else out[j++] = text[i];
		}
	}
	out[j] = '\0';
	return out;
}

static bool Sched_RunCTask(const SchedTaskSnapshot* task, const char* triggerSource,
	int* exitCode, int* timedOut, str* outStdout, str* outStderr, str* outMessage)
{
	char* baseName;
	char* runnerFile;
	char* paramFile;
	char* configFile;
	char* runnerTemplate = NULL;
	char* runnerCode = NULL;
	char* paramJson = NULL;
	char* configJson = NULL;
	char* commandLine = NULL;
	size_t runnerSize = 0;
	bool ok = false;

	if (!G_SchedCachePath || !G_SchedXSPath || !xrtFileExists(G_SchedXSPath)) {
		if (outMessage) *outMessage = xrtStrDup("Scheduler xs runtime is missing");
		return false;
	}
	baseName = xrtFormat("task_%lld_%lld", (long long)task->id, (long long)XAdmin_UnixNowUs());
	runnerFile = xrtPathJoin(G_SchedCachePath, xrtFormat("%s_runner.c", baseName));
	paramFile = xrtPathJoin(G_SchedCachePath, xrtFormat("%s_param.json", baseName));
	configFile = xrtPathJoin(G_SchedCachePath, xrtFormat("%s_runner.json", baseName));
	{
		str name = Sched_EscapeCString(task->sName);
		str trig = Sched_EscapeCString(triggerSource ? triggerSource : "scheduler");
		str custom = Sched_EscapeCString(task->sCustomText);
		paramJson = xrtFormat(
			"{\"taskId\": %lld, \"taskName\": \"%s\", \"triggerSource\": \"%s\", "
			"\"customJson\": \"%s\", \"startTime\": %lld, \"timeoutSec\": %d}\n",
			(long long)task->id, Sched_CStrOrEmpty(name), Sched_CStrOrEmpty(trig),
			Sched_CStrOrEmpty(custom), (long long)XAdmin_UnixNowUs(), task->timeoutSec);
		xrtFree(name); xrtFree(trig); xrtFree(custom);
	}
	if (!paramJson || !xrtFileWriteAtomic(paramFile, (xbytesview){(cbytes)paramJson, strlen(paramJson)})) {
		if (outMessage) *outMessage = xrtStrDup("Failed to write C task param file");
		goto cleanup;
	}
	{
		char* tplPath = xrtPathJoin(xrtPathJoin(AppPath, "template"), "sched/c_task_runner.c");
		runnerTemplate = (char*)xrtFileReadAll(tplPath, &runnerSize);
		xrtFree(tplPath);
	}
	if (runnerTemplate) {
		const char* mark = strstr(runnerTemplate, "{{$taskSourceCode}}");
		const char* code = Sched_CStrOrEmpty(task->sCodeText);
		if (mark) {
			size_t head = (size_t)(mark - runnerTemplate);
			runnerCode = xrtMalloc(head + strlen(code) + strlen(mark + 19) + 1);
			memcpy(runnerCode, runnerTemplate, head);
			strcpy(runnerCode + head, code);
			strcat(runnerCode, mark + 19);
		}
		xrtFree(runnerTemplate);
	}
	if (!runnerCode || !xrtFileWriteAtomic(runnerFile, (xbytesview){(cbytes)runnerCode, strlen(runnerCode)})) {
		if (outMessage) *outMessage = xrtStrDup("Failed to write C task runner file");
		goto cleanup;
	}
	{
		char* dir = xrtPathParent(runnerFile);
		char* name = xrtPathStem(runnerFile);
		char* file = xrtFormat("%s.c", name);
		/* 同目录部署共享便捷层，runner 与应用同一套 value 语义 */
		{
			char* src = xrtPathJoin(AppPath, "plugin_sdk/value_util.h");
			char* dst = xrtPathJoin(dir, "value_util.h");
			bytes data;
			size_t size = 0;
			if ((data = xrtFileReadAll(src, &size)) != NULL) {
				xrtFileWriteAtomic(dst, (xbytesview){data, size});
				xrtFree(data);
			}
			xrtFree(src); xrtFree(dst);
		}
		configJson = xrtFormat(
			"{\"services\": [{\"enabled\": true, \"class\": \"custom\", \"name\": \"SchedRunner\", \"ip\": \"127.0.0.1\", \"port\": 0, "
			"\"host_default\": {\"enabled\": true, \"name\": \"runner\", \"param\": \"%s\", "
			"\"path\": \"%s\", \"dev_inc\": \"%s\", \"devlang\": \"c\", \"devfile\": \"%s\"}}]}\n",
			Sched_JsonPath(paramFile), Sched_JsonPath(dir), Sched_JsonPath(dir), Sched_JsonPath(file));
		xrtFree(dir); xrtFree(name); xrtFree(file);
	}
	if (!configJson || !xrtFileWriteAtomic(configFile, (xbytesview){(cbytes)configJson, strlen(configJson)})) {
		if (outMessage) *outMessage = xrtStrDup("Failed to write C task runner config");
		goto cleanup;
	}
	commandLine = xrtFormat("\"%s\" \"%s\"", G_SchedXSPath, configFile);
	ok = Sched_RunProcessCommand(commandLine, AppPath, Sched_GetTimeoutMs(task),
		exitCode, timedOut, outStdout, outStderr, outMessage);

cleanup:
	xrtFileDelete(runnerFile);
	xrtFileDelete(paramFile);
	xrtFileDelete(configFile);
	xrtFree(runnerFile);
	xrtFree(paramFile);
	xrtFree(configFile);
	xrtFree(baseName);
	xrtFree(runnerCode);
	xrtFree(paramJson);
	xrtFree(configJson);
	xrtFree(commandLine);
	return ok;
}

/* ---- 工作线程 ---- */

typedef struct SchedWorkerContext {
	SchedTaskSnapshot task;
	str sTriggerSource;
	sqlite3* db;
} SchedWorkerContext;

static void Sched_FreeWorkerContext(SchedWorkerContext* ctx)
{
	if (!ctx) return;
	Sched_FreeTaskSnapshot(&ctx->task);
	xrtFree(ctx->sTriggerSource);
	xrtFree(ctx);
}

static bool Sched_StartTaskRunInternal(int64 id, const char* triggerSource, bool allowDisabled, bool due, str* outMessage);
static void Plugin_RunPeriodicTasks(int64 now);
void Sched_NotifyChanged(void);

static int32 Sched_WorkerProc(ptr param)
{
	SchedWorkerContext* ctx = (SchedWorkerContext*)param;
	sqlite3* db = ctx->db;
	sqlite3_stmt* stmt = NULL;
	SchedTaskSnapshot state;
	int64 runLogId = 0;
	int64 start = XAdmin_UnixNowUs();
	int64 finish, durationMs, nextRun = 0;

	int exitCode = -1;
	int timedOutFlag = 0;
	const char* finalStatus;
	str stdoutText = NULL;
	str stderrText = NULL;
	str message = NULL;
	bool result = false;

	if (sqlite3_prepare_v3(db,
		"INSERT INTO sched_run_log (taskId, taskName, triggerSource, startTime, finishTime, durationMs, status, exitCode, stdoutText, stderrText, message) VALUES (?, ?, ?, ?, 0, 0, 'running', 0, '', '', '')",
		-1, 0, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, ctx->task.id);
		sqlite3_bind_text(stmt, 2, ctx->task.sName, -1, SQLITE_STATIC);
		sqlite3_bind_text(stmt, 3, Sched_CStrOrEmpty(ctx->sTriggerSource), -1, SQLITE_STATIC);
		sqlite3_bind_int64(stmt, 4, start);
		if (sqlite3_step(stmt) == SQLITE_DONE) runLogId = sqlite3_last_insert_rowid(db);
		sqlite3_finalize(stmt);
		stmt = NULL;
	}
	Sched_UpdateTaskRunningFlag(db, ctx->task.id, 1, "running", "Task started");

	if (Sched_TextEquals(ctx->task.sExecType, "shell"))
		result = Sched_RunShellTask(&ctx->task, ctx->sTriggerSource, &exitCode, &timedOutFlag, &stdoutText, &stderrText, &message);
	else if (Sched_TextEquals(ctx->task.sExecType, "builtin")) {
		result = Sched_TextEquals(ctx->task.sCodeText, SCHED_LOG_CLEANUP_KEY) && Logs_RunScheduledCleanup(db, &message);
		exitCode = result ? 0 : 1;
	}
	else
		result = Sched_RunCTask(&ctx->task, ctx->sTriggerSource, &exitCode, &timedOutFlag, &stdoutText, &stderrText, &message);

	finish = XAdmin_UnixNowUs();
	durationMs = (finish - start) / 1000;
	finalStatus = timedOutFlag ? "timeout" : (result && exitCode == 0 ? "success" : "failed");
	memset(&state, 0, sizeof(state));
	if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK) {
		bool ok = true;
		if (runLogId > 0) {
			ok = sqlite3_prepare_v3(db,
				"UPDATE sched_run_log SET finishTime=?,durationMs=?,status=?,exitCode=?,stdoutText=?,stderrText=?,message=? WHERE id=?",
				-1, 0, &stmt, NULL) == SQLITE_OK;
			if (ok) {
				sqlite3_bind_int64(stmt, 1, finish);
				sqlite3_bind_int64(stmt, 2, durationMs);
				sqlite3_bind_text(stmt, 3, finalStatus, -1, SQLITE_STATIC);
				sqlite3_bind_int(stmt, 4, exitCode);
				sqlite3_bind_text(stmt, 5, Sched_CStrOrEmpty(stdoutText), -1, SQLITE_STATIC);
				sqlite3_bind_text(stmt, 6, Sched_CStrOrEmpty(stderrText), -1, SQLITE_STATIC);
				sqlite3_bind_text(stmt, 7, Sched_CStrOrEmpty(message), -1, SQLITE_STATIC);
				sqlite3_bind_int64(stmt, 8, runLogId);
				ok = sqlite3_step(stmt) == SQLITE_DONE;
			}
			sqlite3_finalize(stmt); stmt = NULL;
		}
		if (ok && Sched_LoadTaskSnapshotById(db, ctx->task.id, &state)) {
			bool sameConfig = state.configRevision == ctx->task.configRevision;
			bool once = Sched_TextEquals(state.sScheduleType, "once");
			bool lastWorker = state.runningCount <= 1;
			bool parallel = Sched_IsOverlapPolicy(&state, "parallel");
			bool startPending = lastWorker && state.enabled && !once && state.pendingRun &&
				Sched_IsOverlapPolicy(&state, "queue_one");
			bool retry = sameConfig && lastWorker && !parallel && !startPending &&
				state.enabled && Sched_TaskCanRetry(&state, finalStatus);
			bool disable = sameConfig && once && !retry;
			nextRun = state.nextRunAt;
			if (retry) nextRun = finish + (int64)(state.retryDelaySec > 0 ? state.retryDelaySec : 1) * 1000000;
			else if (disable || !state.enabled) nextRun = 0;
			else if (sameConfig && !parallel && !startPending && nextRun <= 0)
				nextRun = Sched_CalcNextAfterRun(&state, finish);
			ok = sqlite3_prepare_v3(db,
				"UPDATE sched_task SET isRunning=(runningCount>1),runningCount=MAX(runningCount-1,0),"
				"enabled=?,nextRunAt=?,"
				"retryState=?,lastRunAt=?,lastFinishAt=?,lastStatus=?,lastMessage=?,lastExitCode=?,updateTime=? WHERE id=?",
				-1, 0, &stmt, NULL) == SQLITE_OK;
			if (ok) {
				sqlite3_bind_int(stmt, 1, state.enabled && !disable);
				sqlite3_bind_int64(stmt, 2, nextRun);
				sqlite3_bind_int(stmt, 3, retry ? state.retryState + 1 : 0);
				sqlite3_bind_int64(stmt, 4, start);
				sqlite3_bind_int64(stmt, 5, finish);
				sqlite3_bind_text(stmt, 6, retry ? "retrying" : finalStatus, -1, SQLITE_STATIC);
				sqlite3_bind_text(stmt, 7, Sched_CStrOrEmpty(message), -1, SQLITE_STATIC);
				sqlite3_bind_int(stmt, 8, exitCode);
				sqlite3_bind_int64(stmt, 9, finish);
				sqlite3_bind_int64(stmt, 10, ctx->task.id);
				ok = sqlite3_step(stmt) == SQLITE_DONE;
			}
			sqlite3_finalize(stmt);
		}
		if (!ok || sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
			sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
			printf("[sched][error] could not record completion of task %lld\n", (long long)ctx->task.id);
		}
	} else {
		printf("[sched][error] could not lock task %lld for completion\n", (long long)ctx->task.id);
	}
	xrtFree(stdoutText);
	xrtFree(stderrText);
	xrtFree(message);
	Sched_FreeTaskSnapshot(&state);
	sqlite3_close(db);
	Sched_FreeWorkerContext(ctx);
	if (G_SchedLock && G_SchedCond) {
		xrtMutexLock(G_SchedLock);
		if (G_SchedWorkerCount > 0) G_SchedWorkerCount--;
		xrtCondBroadcast(G_SchedCond);
		xrtMutexUnlock(G_SchedLock);
	}
	return 0;
}

static bool Sched_StartTaskRunInternal(int64 id, const char* triggerSource, bool allowDisabled, bool due, str* outMessage)
{
	sqlite3* db = Sched_OpenStandaloneDB();
	SchedTaskSnapshot task = {0};
	SchedWorkerContext* ctx = NULL;
	sqlite3_stmt* stmt = NULL;
	const char* message = "Could not update scheduler state";
	bool committed = false, accepted = false, claimed = false;
	int64 now = XAdmin_UnixNowUs();

	if (!db || sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) goto done;
	if (!Sched_LoadTaskSnapshotById(db, id, &task)) { message = "Task not found"; goto done; }
	if (!allowDisabled && !task.enabled) { message = "Task is disabled"; goto done; }
	bool pending = due && task.pendingRun && task.runningCount == 0 &&
		Sched_IsOverlapPolicy(&task, "queue_one") && !Sched_TextEquals(task.sScheduleType, "once");
	if (due && !pending && (task.nextRunAt <= 0 || task.nextRunAt > now)) goto done;

	bool parallel = Sched_IsOverlapPolicy(&task, "parallel");
	bool once = Sched_TextEquals(task.sScheduleType, "once");
	bool busy = task.runningCount > 0;
	bool queue = busy && !once && Sched_IsOverlapPolicy(&task, "queue_one");
	bool start = !busy || (!once && parallel && (!task.parallelLimit || task.runningCount < task.parallelLimit));
	if (!due && !start && !queue) { message = "Task is already running or parallel limit reached"; goto done; }
	if (start) {
		ctx = (SchedWorkerContext*)xrtMalloc(sizeof(*ctx));
		if (!ctx) goto done;
		memset(ctx, 0, sizeof(*ctx));
		ctx->sTriggerSource = Sched_CopyText(pending ? "queued" : triggerSource);
		if (!ctx->sTriggerSource) goto done;
	}

	if (sqlite3_prepare_v3(db,
		"UPDATE sched_task SET runningCount=runningCount+?,isRunning=(runningCount+?>0),"
		"pendingRun=CASE WHEN ? THEN 0 WHEN ? THEN 1 ELSE pendingRun END,nextRunAt=?,"
		"lastStatus=CASE WHEN ? THEN 'queued' ELSE lastStatus END,lastMessage=?,updateTime=? WHERE id=?",
		-1, 0, &stmt, NULL) != SQLITE_OK) goto done;
	message = start ? "Task queued" : queue ? "Task queued to run after current execution" : "Skipped overlapping run";
	sqlite3_bind_int(stmt, 1, start);
	sqlite3_bind_int(stmt, 2, start);
	sqlite3_bind_int(stmt, 3, pending);
	sqlite3_bind_int(stmt, 4, queue);
	int64 next = due && (!pending || (task.nextRunAt > 0 && task.nextRunAt <= now)) ?
		Sched_CalcBusyNext(&task, now) : task.nextRunAt;
	sqlite3_bind_int64(stmt, 5, next);
	sqlite3_bind_int(stmt, 6, start || queue);
	sqlite3_bind_text(stmt, 7, message, -1, SQLITE_STATIC);
	sqlite3_bind_int64(stmt, 8, now);
	sqlite3_bind_int64(stmt, 9, id);
	bool updated = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
	sqlite3_finalize(stmt); stmt = NULL;
	if (!updated || sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
		message = "Could not commit scheduler state";
		goto done;
	}
	committed = true;
	accepted = queue;
	if (!start) goto done;
	claimed = true;
	ctx->task = task;
	ctx->db = db;
	memset(&task, 0, sizeof(task));
	xrtMutexLock(G_SchedLock);
	if (!G_SchedStop) {
		xthread* thread = xrtThreadCreate(Sched_WorkerProc, ctx, 0);
		if (thread) {
			G_SchedWorkerCount++;
			xrtThreadDestroy(thread);
			ctx = NULL;
			db = NULL;
			accepted = true;
		}
	}
	xrtMutexUnlock(G_SchedLock);
	if (!accepted) {
		message = "Failed to start task thread";
		if (sqlite3_prepare_v3(db,
			"UPDATE sched_task SET isRunning=(runningCount>1),runningCount=MAX(0,runningCount-1),"
			"nextRunAt=CASE WHEN enabled=1 AND configRevision=? AND ? THEN ? ELSE nextRunAt END,"
			"lastStatus='failed',lastMessage=? WHERE id=?", -1, 0, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, ctx->task.configRevision);
			sqlite3_bind_int(stmt, 2, due);
			sqlite3_bind_int64(stmt, 3, now + 1000000);
			sqlite3_bind_text(stmt, 4, message, -1, SQLITE_STATIC);
			sqlite3_bind_int64(stmt, 5, id);
			if (sqlite3_step(stmt) != SQLITE_DONE) printf("[sched][error] could not release task claim\n");
		}
	}
done:
	sqlite3_finalize(stmt);
	if (db) {
		if (!committed) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
		sqlite3_close(db);
	}
	if (outMessage) *outMessage = xrtStrDup(message);
	if (ctx) Sched_FreeWorkerContext(ctx);
	Sched_FreeTaskSnapshot(&task);
	return due ? committed && (!claimed || accepted) : accepted;
}

bool Sched_RunNow(int64 id, str* outMessage)
{
	return Sched_StartTaskRunInternal(id, "manual", true, false, outMessage);
}

/* ---- 调度主循环 ---- */

/* 分别查找已到期和排队的任务。两边命中同一任务时只取首行，
 * 完整配置由 Sched_StartTaskRunInternal 在写事务中读取并复核。 */
static int64 Sched_FetchDueTaskId(sqlite3* db, sqlite3_stmt** query, int64 now, int64 cutoff)
{
	int64 id = 0;
	if (!*query && sqlite3_prepare_v3(db,
		"SELECT id, nextRunAt FROM sched_task WHERE isDelete=0 AND enabled=1 AND nextRunAt>=? AND nextRunAt<=? "
		"UNION ALL SELECT id, nextRunAt FROM sched_task WHERE isDelete=0 AND enabled=1 AND pendingRun=1 "
		"AND runningCount=0 AND overlapPolicy='queue_one' AND scheduleType<>'once' "
		"ORDER BY nextRunAt, id LIMIT 1", -1, 0, query, NULL) != SQLITE_OK)
		return 0;
	sqlite3_stmt* stmt = *query;
	sqlite3_bind_int64(stmt, 1, cutoff ? cutoff : 1);
	sqlite3_bind_int64(stmt, 2, now);
	if (sqlite3_step(stmt) == SQLITE_ROW) id = sqlite3_column_int64(stmt, 0);
	sqlite3_reset(stmt);
	return id;
}

static int64 Sched_QueryNextWakeTime(sqlite3* db)
{
	sqlite3_stmt* stmt = NULL;
	int64 next = 0;

	if (sqlite3_prepare_v3(db,
		"SELECT MIN(nextRunAt) FROM sched_task WHERE isDelete = 0 AND enabled = 1 AND nextRunAt > 0",
		-1, 0, &stmt, NULL) != SQLITE_OK)
		return 0;
	if (sqlite3_step(stmt) == SQLITE_ROW) next = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	return next;
}

/* 两个查询的前两列是各自的状态，其余列只在当前行有效。 */
#define SCHED_TIME_COLUMNS "scheduleType,onceAt,intervalValue,intervalUnit,startAt,cronExpr"
static int64 Sched_NextFromRow(sqlite3_stmt* row, int64 now, bool skipped)
{
	SchedTaskSnapshot task = {0};
	task.sScheduleType = (str)Sched_SQLiteTextOrEmpty(row, 2);
	if (skipped && Sched_TextEquals(task.sScheduleType, "once")) return 0;
	task.onceAt = sqlite3_column_int64(row, 3);
	task.intervalValue = sqlite3_column_int64(row, 4);
	task.sIntervalUnit = (str)Sched_SQLiteTextOrEmpty(row, 5);
	task.startAt = sqlite3_column_int64(row, 6);
	task.sCronExpr = (str)Sched_SQLiteTextOrEmpty(row, 7);
	return Sched_CalcNextTime(&task, now);
}

/* 每次从到期索引取第一项，释放游标后再改索引键。整批提交后才允许领取旧任务。 */
static bool Sched_ApplyMisfirePolicies(sqlite3* db, int64 cutoff)
{
	sqlite3_stmt *row = NULL, *update = NULL;
	if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return false;
	bool ok = sqlite3_prepare_v2(db, "SELECT id,misfirePolicy," SCHED_TIME_COLUMNS
		" FROM sched_task WHERE isDelete=0 AND enabled=1 AND nextRunAt>0 AND nextRunAt<? "
		"ORDER BY nextRunAt,id LIMIT 1", -1, &row, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(row, 1, cutoff) == SQLITE_OK &&
		sqlite3_prepare_v2(db, "UPDATE sched_task SET nextRunAt=?1,enabled=(?1>0) WHERE id=?2", -1, &update, NULL) == SQLITE_OK;
	int rc = SQLITE_ERROR;
	int64 previous = 0;
	while (ok && (rc = sqlite3_step(row)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(row, 0);
		int64 next = Sched_TextEquals(Sched_SQLiteTextOrEmpty(row, 1), "run_once") ?
			cutoff : Sched_NextFromRow(row, cutoff, true);
		sqlite3_reset(row);
		ok = id != previous && sqlite3_bind_int64(update, 1, next) == SQLITE_OK &&
			sqlite3_bind_int64(update, 2, id) == SQLITE_OK &&
			sqlite3_step(update) == SQLITE_DONE && sqlite3_changes(db) == 1;
		sqlite3_reset(update);
		previous = id;
	}
	sqlite3_finalize(row);
	sqlite3_finalize(update);
	if (ok && rc == SQLITE_DONE && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) return true;
	sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
	return false;
}

static int32 Sched_ThreadProc(ptr param)
{
	sqlite3* db = Sched_OpenStandaloneDB();
	sqlite3_stmt* due = NULL;
	int64 pluginTick = 0;
	(void)param;

	if (!db) return 1;
	int64 cutoff = XAdmin_UnixNowUs();
	while (true) {
		int64 now, nextWake, waitMicro;

		xrtMutexLock(G_SchedLock);
		if (G_SchedStop) { xrtMutexUnlock(G_SchedLock); break; }
		xrtMutexUnlock(G_SchedLock);

		now = XAdmin_UnixNowUs();
		if (now >= pluginTick) {
			/* 恢复失败时仍可处理启动后到期的任务，重试时不移动启动时间。 */
			if (cutoff && Sched_ApplyMisfirePolicies(db, cutoff)) cutoff = 0;
			else if (cutoff && !pluginTick) printf("[sched][error] overdue tasks deferred until recovery succeeds\n");
			Plugin_RunPeriodicTasks(now);
			pluginTick = now + 1000000;
		}
		int64 id = Sched_FetchDueTaskId(db, &due, now, cutoff);
		if (id > 0 && Sched_StartTaskRunInternal(id, "scheduler", false, true, NULL)) continue;
		nextWake = Sched_QueryNextWakeTime(db);
		xrtMutexLock(G_SchedLock);
		if (G_SchedStop) { xrtMutexUnlock(G_SchedLock); break; }
		if (nextWake <= 0) {
			xrtCondWaitFor(G_SchedCond, G_SchedLock, 1000);
		} else {
			waitMicro = nextWake - XAdmin_UnixNowUs();
			if (waitMicro < 100000) waitMicro = 100000;
			if (waitMicro > 1000000) waitMicro = 1000000;
			xrtCondWaitFor(G_SchedCond, G_SchedLock, (waitMicro + 999) / 1000);
		}
		xrtMutexUnlock(G_SchedLock);
	}
	sqlite3_finalize(due);
	sqlite3_close(db);
	return 0;
}

void Sched_NotifyChanged(void)
{
	if (!G_SchedLock || !G_SchedCond) return;
	xrtMutexLock(G_SchedLock);
	xrtCondBroadcast(G_SchedCond);
	xrtMutexUnlock(G_SchedLock);
}

/* ---- 任务 CRUD（保存校验/导入/复制/启用/删除） ---- */

static bool Sched_IsManagedTask(int64 id)
{
	sqlite3_stmt* stmt = NULL; bool managed = false;
	if (sqlite3_prepare_v3(G_DB, "SELECT systemKey FROM sched_task WHERE id=?", -1, 0, &stmt, NULL) != SQLITE_OK) return true;
	sqlite3_bind_int64(stmt, 1, id);
	if (sqlite3_step(stmt) == SQLITE_ROW) managed = sqlite3_column_type(stmt, 0) != SQLITE_NULL;
	sqlite3_finalize(stmt);
	return managed;
}
static bool Sched_RejectManagedChange(int64 id, str* message)
{
	if (!Sched_IsManagedTask(id)) return false;
	if (message) *message = xrtStrDup("此系统任务由全局配置管理，请在设置中调整");
	return true;
}
/* 固定标识保证升级、重载和保存配置不会重复建任务；不按名称覆盖用户任务。 */
static bool Sched_EnsureLogCleanupTask(bool enabled, int hour)
{
	char cron[48]; snprintf(cron, sizeof(cron), "0 0 %d * * * *", hour);
	SchedTaskSnapshot task = {0}; task.sScheduleType = "cron"; task.sCronExpr = cron;
	int64 now = XAdmin_UnixNowUs();
	int64 next = enabled ? Sched_CalcNextTime(&task, now) : 0;
	sqlite3_stmt* stmt = NULL;
	const char* sql = "INSERT INTO sched_task(systemKey,name,enabled,scheduleType,execType,codeText,cronExpr,nextRunAt,timeoutSec,overlapPolicy,misfirePolicy,retryCount,retryDelaySec,createTime,updateTime) "
		"VALUES(?,'后台操作日志自动清理',?,'cron','builtin',?,?,?,30,'skip','run_once',2,60,?,?) "
		"ON CONFLICT(systemKey) WHERE systemKey IS NOT NULL DO UPDATE SET "
		"nextRunAt=CASE WHEN excluded.enabled=0 THEN 0 WHEN sched_task.enabled<>excluded.enabled OR sched_task.cronExpr<>excluded.cronExpr OR sched_task.isDelete=1 OR sched_task.nextRunAt<=0 THEN excluded.nextRunAt ELSE sched_task.nextRunAt END,"
		"enabled=excluded.enabled,cronExpr=excluded.cronExpr,isDelete=0,scheduleType='cron',execType='builtin',codeText=excluded.codeText,overlapPolicy='skip',misfirePolicy='run_once',retryCount=2,retryDelaySec=60,updateTime=excluded.updateTime";
	if (sqlite3_prepare_v3(G_DB, sql, -1, 0, &stmt, NULL) != SQLITE_OK) return false;
	sqlite3_bind_text(stmt, 1, SCHED_LOG_CLEANUP_KEY, -1, SQLITE_STATIC);
	sqlite3_bind_int(stmt, 2, enabled);
	sqlite3_bind_text(stmt, 3, SCHED_LOG_CLEANUP_KEY, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 4, cron, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 5, next); sqlite3_bind_int64(stmt, 6, now); sqlite3_bind_int64(stmt, 7, now);
	bool ok = sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);
	if (ok) Sched_NotifyChanged();
	return ok;
}

static bool Sched_TaskIsValidForSave(SchedTaskSnapshot* task, str* outMessage)
{
	if (!task->sName || !task->sName[0]) {
		if (outMessage) *outMessage = xrtStrDup("任务名称不能为空");
		return false;
	}
	if (!Sched_TextEquals(task->sScheduleType, "once")
		&& !Sched_TextEquals(task->sScheduleType, "interval")
		&& !Sched_TextEquals(task->sScheduleType, "cron")) {
		if (outMessage) *outMessage = xrtStrDup("调度类型必须是 once/interval/cron");
		return false;
	}
	if (!Sched_TextEquals(task->sExecType, "shell") && !Sched_TextEquals(task->sExecType, "c")) {
		if (outMessage) *outMessage = xrtStrDup("执行类型必须是 shell/c");
		return false;
	}
	if (Sched_TextEquals(task->sScheduleType, "once") && task->onceAt <= 0) {
		if (outMessage) *outMessage = xrtStrDup("单次任务必须指定触发时间");
		return false;
	}
	if (Sched_TextEquals(task->sScheduleType, "interval") && Sched_IntervalSeconds(task->intervalValue, task->sIntervalUnit) <= 0) {
		if (outMessage) *outMessage = xrtStrDup("间隔任务的间隔值/单位无效");
		return false;
	}
	if (Sched_TextEquals(task->sScheduleType, "cron")) {
		SchedCronExpr cron;
		if (!task->sCronExpr || !task->sCronExpr[0]) {
			if (outMessage) *outMessage = xrtStrDup("cron 任务缺少表达式");
			return false;
		}
		if (!Sched_ParseCronExpr(task->sCronExpr, &cron)) {
			if (outMessage) *outMessage = xrtStrDup("cron 表达式无效");
			return false;
		}
	}
	if (!task->sCodeText || !task->sCodeText[0]) {
		if (outMessage) *outMessage = xrtStrDup("任务代码不能为空");
		return false;
	}
	/* 攻击评审 SCH-8：数值字段拒绝负值（超时/并行/重试/时刻/间隔） */
	if (task->timeoutSec < 0 || task->parallelLimit < 0 || task->retryCount < 0
		|| task->retryDelaySec < 0 || task->onceAt < 0 || task->intervalValue < 0
		|| task->startAt < 0) {
		if (outMessage) *outMessage = xrtStrDup("数值字段不允许为负");
		return false;
	}
	if (task->timeoutSec == 0) task->timeoutSec = 300;
	return true;
}

/* The browser submits wall-clock text in the scheduler's local timezone. */
static int64 Sched_LocalTime(const char* text)
{
	if (!text || !*text) return 0;
	xdatetime date = {0};
	int year, used = 0;
	xtime time;
	if (strlen(text) != 19 || sscanf(text, "%4d-%2d-%2d %2d:%2d:%2d%n", &year,
		&date.Month, &date.Day, &date.Hour, &date.Minute, &date.Second, &used) != 6 || used != 19)
		return -1;
	date.Year = year;
	return xrtTimeFromLocal(&date, XTIME_FOLD_EARLIER, &time) ? xrtTimeUnix(time) * 1000000 : -1;
}

static int64 Sched_ReadTime(xvalue* body, const char* numeric, const char* textKey)
{
	if (ValueHas(body, numeric)) {
		int64 value;
		return xrtValueGetInt(ValueGet(body, numeric), &value) ? value : -1;
	}
	return Sched_LocalTime(ValueText(body, textKey));
}

static void Sched_ReadTaskFieldFromBody(xvalue* body, SchedTaskSnapshot* task)
{
	str text;
	task->sName = Sched_CopyText(ValueText(body, "name"));
	text = ValueText(body, "scheduleType");
	task->sScheduleType = Sched_CopyText(text ? text : "once");
	text = ValueText(body, "execType");
	task->sExecType = Sched_CopyText(text ? text : "shell");
	text = ValueText(body, "shellType");
	task->sShellType = Sched_CopyText(text ? text : "cmd");
	task->sCodeText = Sched_CopyText(ValueText(body, "codeText"));
	task->sCustomText = Sched_CopyText(ValueText(body, "customText"));
	task->sCronExpr = Sched_CopyText(ValueText(body, "cronExpr"));
	task->onceAt = Sched_ReadTime(body, "onceAt", "onceAtText");
	task->intervalValue = ValueInt(body, "intervalValue");
	text = ValueText(body, "intervalUnit");
	task->sIntervalUnit = Sched_CopyText(text ? text : "second");
	task->startAt = Sched_ReadTime(body, "startAt", "startAtText");
	task->timeoutSec = (int)ValueInt(body, "timeoutSec");
	text = ValueText(body, "overlapPolicy");
	task->sOverlapPolicy = Sched_CopyText(text ? text : "skip");
	text = ValueText(body, "misfirePolicy");
	task->sMisfirePolicy = Sched_CopyText(text ? text : "skip");
	task->sWorkDir = Sched_CopyText(ValueText(body, "workDir"));
	task->parallelLimit = (int)ValueInt(body, "parallelLimit");
	task->retryCount = (int)ValueInt(body, "retryCount");
	task->retryDelaySec = (int)ValueInt(body, "retryDelaySec");
}

static bool Sched_SaveTaskRequest(xvalue* body, bool update, str* outMessage, int64* outTaskId)
{
	SchedTaskSnapshot task;
	sqlite3_stmt* stmt = NULL;
	int64 id = 0;
	int64 now = XAdmin_UnixNowUs();
	bool ok = false;

	memset(&task, 0, sizeof(task));
	if (outMessage) *outMessage = NULL;
	if (outTaskId) *outTaskId = 0;
	if (!body || xrtValueType(body) != XVALUE_OBJECT) {
		if (outMessage) *outMessage = xrtStrDup("无效的请求数据");
		return false;
	}
	Sched_ReadTaskFieldFromBody(body, &task);
	if (!xrtValueGetBool(ValueGet(body, "enabled"), &task.enabled))
		task.enabled = ValueInt(body, "enabled") == 1;
	if (update) {
		id = ValueInt(body, "id");
		if (!ValueHas(body, "enabled")) {
			SchedTaskSnapshot previous = {0};
			if (Sched_LoadTaskSnapshotById(G_DB, id, &previous)) task.enabled = previous.enabled;
			Sched_FreeTaskSnapshot(&previous);
		}
	}
	if (update && Sched_RejectManagedChange(id, outMessage)) { Sched_FreeTaskSnapshot(&task); return false; }
	if (!Sched_TaskIsValidForSave(&task, outMessage)) {
		Sched_FreeTaskSnapshot(&task);
		return false;
	}
	task.nextRunAt = task.enabled ? Sched_CalcNextTime(&task, now) : 0;

	if (!update) {
		if (sqlite3_prepare_v3(G_DB,
			"INSERT INTO sched_task (name, enabled, scheduleType, execType, shellType, codeText, customText, cronExpr, onceAt, intervalValue, intervalUnit, startAt, nextRunAt, timeoutSec, overlapPolicy, misfirePolicy, workDir, parallelLimit, retryCount, retryDelaySec, retryState, createTime, updateTime, isDelete, isRunning, runningCount, pendingRun, lastStatus, lastMessage, lastExitCode, lastRunAt, lastFinishAt) "
			"VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, 0, 0, 0, 0, '', '', 0, 0, 0)",
			-1, 0, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_text(stmt, 1, task.sName, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(stmt, 2, task.enabled ? 1 : 0);
			sqlite3_bind_text(stmt, 3, task.sScheduleType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 4, task.sExecType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 5, task.sShellType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 6, task.sCodeText, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 7, task.sCustomText, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 8, task.sCronExpr, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 9, task.onceAt);
			sqlite3_bind_int64(stmt, 10, task.intervalValue);
			sqlite3_bind_text(stmt, 11, task.sIntervalUnit, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 12, task.startAt);
			sqlite3_bind_int64(stmt, 13, task.nextRunAt);
			sqlite3_bind_int(stmt, 14, task.timeoutSec);
			sqlite3_bind_text(stmt, 15, task.sOverlapPolicy, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 16, task.sMisfirePolicy, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 17, task.sWorkDir, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(stmt, 18, task.parallelLimit);
			sqlite3_bind_int(stmt, 19, task.retryCount);
			sqlite3_bind_int(stmt, 20, task.retryDelaySec);
			sqlite3_bind_int64(stmt, 21, now);
			sqlite3_bind_int64(stmt, 22, now);
			if (sqlite3_step(stmt) == SQLITE_DONE) {
				id = sqlite3_last_insert_rowid(G_DB);
				ok = true;
			}
			sqlite3_finalize(stmt);
		}
	} else {
		if (sqlite3_prepare_v3(G_DB,
			"UPDATE sched_task SET name = ?, enabled = ?, scheduleType = ?, execType = ?, shellType = ?, codeText = ?, customText = ?, cronExpr = ?, onceAt = ?, intervalValue = ?, intervalUnit = ?, startAt = ?, nextRunAt = ?, timeoutSec = ?, overlapPolicy = ?, misfirePolicy = ?, workDir = ?, parallelLimit = ?, retryCount = ?, retryDelaySec = ?, retryState = 0, updateTime = ?, configRevision = configRevision + 1 WHERE id = ? AND isDelete = 0",
			-1, 0, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_text(stmt, 1, task.sName, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(stmt, 2, task.enabled ? 1 : 0);
			sqlite3_bind_text(stmt, 3, task.sScheduleType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 4, task.sExecType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 5, task.sShellType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 6, task.sCodeText, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 7, task.sCustomText, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 8, task.sCronExpr, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 9, task.onceAt);
			sqlite3_bind_int64(stmt, 10, task.intervalValue);
			sqlite3_bind_text(stmt, 11, task.sIntervalUnit, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 12, task.startAt);
			sqlite3_bind_int64(stmt, 13, task.nextRunAt);
			sqlite3_bind_int(stmt, 14, task.timeoutSec);
			sqlite3_bind_text(stmt, 15, task.sOverlapPolicy, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 16, task.sMisfirePolicy, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 17, task.sWorkDir, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(stmt, 18, task.parallelLimit);
			sqlite3_bind_int(stmt, 19, task.retryCount);
			sqlite3_bind_int(stmt, 20, task.retryDelaySec);
			sqlite3_bind_int64(stmt, 21, now);
			sqlite3_bind_int64(stmt, 22, id);
			if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(G_DB) > 0) ok = true;
			sqlite3_finalize(stmt);
		}
	}
	if (ok) {
		if (outTaskId) *outTaskId = id;
		if (outMessage) *outMessage = xrtStrDup(update ? "任务已更新" : "任务已创建");
		Sched_NotifyChanged();
	} else if (outMessage && !*outMessage) {
		if (outMessage) *outMessage = xrtStrDup(update ? "任务不存在或保存失败" : "任务创建失败");
	}
	Sched_FreeTaskSnapshot(&task);
	return ok;
}

static int64 Sched_FindTaskIdByName(const char* name)
{
	sqlite3_stmt* stmt = NULL;
	int64 id = 0;

	if (sqlite3_prepare_v3(G_DB, "SELECT id FROM sched_task WHERE name = ? AND isDelete = 0 ORDER BY id ASC LIMIT 1",
		-1, 0, &stmt, NULL) != SQLITE_OK)
		return 0;
	sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
	if (sqlite3_step(stmt) == SQLITE_ROW) id = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	return id;
}

/* 先锁定写事务，运行中、系统托管或不存在的目标可跳过，其余任务一起提交。
 * 启用时只借用计算下次执行时间所需的字段，不加载脚本和自定义数据。 */
static bool Sched_ChangeTasks(int64 single, xvalue* ids, bool remove, bool enabled, str* message)
{
	sqlite3_stmt *row = NULL, *update = NULL;
	size_t count = ids && xrtValueType(ids) == XVALUE_ARRAY ? xrtValueCount(ids) : single > 0;
	size_t changed = 0;
	const char* reason = "任务不存在";
	const char* sql = remove ?
		"UPDATE sched_task SET isDelete=1,enabled=0,nextRunAt=0,pendingRun=0,retryState=0,updateTime=?1 "
		"WHERE id=?2 AND isDelete=0 AND systemKey IS NULL AND isRunning=0 AND runningCount=0" :
		"UPDATE sched_task SET updateTime=?1,enabled=?3,nextRunAt=?4,configRevision=configRevision+(enabled<>?3),"
		"pendingRun=CASE WHEN ?3 THEN pendingRun ELSE 0 END,retryState=CASE WHEN ?3 THEN retryState ELSE 0 END "
		"WHERE id=?2 AND isDelete=0 AND systemKey IS NULL";
	if (!count) {
		*message = xrtStrDup("缺少任务 ID");
		return false;
	}
	if (sqlite3_exec(G_DB, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
		*message = xrtStrDup("无法启动任务更新事务");
		return false;
	}
	int64 now = XAdmin_UnixNowUs();
	bool ok = sqlite3_prepare_v3(G_DB,
		"SELECT systemKey IS NOT NULL,isRunning OR runningCount>0," SCHED_TIME_COLUMNS " "
		"FROM sched_task WHERE id=? AND isDelete=0", -1, 0, &row, NULL) == SQLITE_OK &&
		sqlite3_prepare_v3(G_DB, sql, -1, 0, &update, NULL) == SQLITE_OK;
	for (size_t i = 0; ok && i < count; ++i) {
		int64 id = ids ? ValueArrayInt(ids, i) : single;
		if (id <= 0) continue;
		int64 next = 0;
		int rc = sqlite3_bind_int64(row, 1, id);
		if (rc == SQLITE_OK) rc = sqlite3_step(row);
		if (rc != SQLITE_ROW && rc != SQLITE_DONE) { ok = false; break; }
		if (rc == SQLITE_DONE || sqlite3_column_int(row, 0) || (remove && sqlite3_column_int(row, 1))) {
			if (rc == SQLITE_ROW) reason = sqlite3_column_int(row, 0) ?
				"此系统任务由全局配置管理，请在设置中调整" : "运行中的任务不能删除";
			sqlite3_reset(row);
			continue;
		}
		if (enabled) next = Sched_NextFromRow(row, now, false);
		sqlite3_reset(row);
		ok = sqlite3_bind_int64(update, 1, now) == SQLITE_OK && sqlite3_bind_int64(update, 2, id) == SQLITE_OK &&
			(remove || (sqlite3_bind_int(update, 3, enabled) == SQLITE_OK && sqlite3_bind_int64(update, 4, next) == SQLITE_OK)) &&
			DB_Write(update, true);
		if (ok) ++changed;
	}
	sqlite3_finalize(row);
	sqlite3_finalize(update);
	if (!ok || sqlite3_exec(G_DB, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
		sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL);
		*message = xrtStrDup("任务操作失败");
		return false;
	}
	if (changed) Sched_NotifyChanged();
	if (ids) *message = xrtFormat("%s %lld 个任务，跳过 %lld 个", remove ? "已删除" : "已更新",
		(long long)changed, (long long)(count - changed));
	else *message = xrtStrDup(!changed ? reason : remove ? "任务已删除" : enabled ? "任务已启用" : "任务已停用");
	return changed > 0;
}

static bool Sched_CopyTask(int64 id, str* outMessage, int64* outTaskId)
{
	if (Sched_RejectManagedChange(id, outMessage)) return false;
	SchedTaskSnapshot task;
	sqlite3_stmt* stmt = NULL;
	int64 now = XAdmin_UnixNowUs();
	bool ok = false;

	memset(&task, 0, sizeof(task));
	if (!Sched_LoadTaskSnapshotById(G_DB, id, &task)) {
		if (outMessage) *outMessage = xrtStrDup("任务不存在");
		return false;
	}
	{
		str copyName = xrtFormat("%s (copy)", task.sName);
		if (sqlite3_prepare_v3(G_DB,
			"INSERT INTO sched_task (name, enabled, scheduleType, execType, shellType, codeText, customText, cronExpr, onceAt, intervalValue, intervalUnit, startAt, nextRunAt, timeoutSec, overlapPolicy, misfirePolicy, workDir, parallelLimit, retryCount, retryDelaySec, retryState, createTime, updateTime, isDelete) "
			"VALUES (?, 0, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, 0)",
			-1, 0, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_text(stmt, 1, copyName, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 2, task.sScheduleType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 3, task.sExecType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 4, task.sShellType, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 5, task.sCodeText, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 6, task.sCustomText, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 7, task.sCronExpr, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 8, task.onceAt);
			sqlite3_bind_int64(stmt, 9, task.intervalValue);
			sqlite3_bind_text(stmt, 10, task.sIntervalUnit, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 11, task.startAt);
			sqlite3_bind_int(stmt, 12, task.timeoutSec);
			sqlite3_bind_text(stmt, 13, task.sOverlapPolicy, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 14, task.sMisfirePolicy, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 15, task.sWorkDir, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(stmt, 16, task.parallelLimit);
			sqlite3_bind_int(stmt, 17, task.retryCount);
			sqlite3_bind_int(stmt, 18, task.retryDelaySec);
			sqlite3_bind_int64(stmt, 19, now);
			sqlite3_bind_int64(stmt, 20, now);
			if (sqlite3_step(stmt) == SQLITE_DONE) {
				if (outTaskId) *outTaskId = sqlite3_last_insert_rowid(G_DB);
				ok = true;
			}
			sqlite3_finalize(stmt);
		}
		xrtFree(copyName);
	}
	Sched_FreeTaskSnapshot(&task);
	if (outMessage) *outMessage = xrtStrDup(ok ? "任务已复制（停用状态）" : "任务复制失败");
	return ok;
}

static bool Sched_CreateExampleTask(const char* kind, str* outMessage, int64* outTaskId)
{
	xvalue* body = xrtValueObject();
	bool ok;

	if (Sched_TextEquals(kind, "c")) {
		ValueSetText(body, "name", "示例：C 任务（输出问候）");
		ValueSetText(body, "execType", "c");
		ValueSetText(body, "scheduleType", "once");
		ValueSetInt(body, "onceAt", (XAdmin_UnixNowUs() + 60 * 1000000) / 1000000 * 1000000);
		ValueSetText(body, "codeText",
			"int TaskProc(TaskInfo* info) {\n"
			"    snprintf(info->output, SCHED_OUTPUT_CAP, \"hello from C task %lld\", (long long)info->task_id);\n"
			"    return 0;\n"
			"}\n");
	} else {
		ValueSetText(body, "name", "示例：Shell 任务（回显）");
		ValueSetText(body, "execType", "shell");
		ValueSetText(body, "shellType", "cmd");
		ValueSetText(body, "scheduleType", "interval");
		ValueSetInt(body, "intervalValue", 60);
		ValueSetText(body, "intervalUnit", "second");
		ValueSetText(body, "codeText", "@echo sched example task ran\n");
	}
	ok = Sched_SaveTaskRequest(body, false, outMessage, outTaskId);
	xrtValueRelease(body);
	return ok;
}

/* ---- 批量操作 / 导入 / 导出 / 日志 ---- */

bool Sched_RunNowBatch(xvalue* ids, int64* queued, int64* skipped, int64* failed, str* outMessage)
{
	size_t i, count;
	str message = NULL;

	if (queued) *queued = 0;
	if (skipped) *skipped = 0;
	if (failed) *failed = 0;
	if (!ids || xrtValueType(ids) != XVALUE_ARRAY) {
		if (outMessage) *outMessage = xrtStrDup("缺少任务 ID 列表");
		return false;
	}
	count = xrtValueCount(ids);
	for (i = 0; i < count; i++) {
		if (Sched_RunNow(ValueArrayInt(ids, i), &message)) {
			if (queued) (*queued)++;
		} else if (message && (strstr(message, "disabled") || strstr(message, "running"))) {
			if (skipped) (*skipped)++;
		} else {
			if (failed) (*failed)++;
		}
		xrtFree(message);
		message = NULL;
	}
	if (outMessage) *outMessage = xrtFormat("已触发 %lld，跳过 %lld，失败 %lld",
		(long long)(queued ? *queued : 0), (long long)(skipped ? *skipped : 0), (long long)(failed ? *failed : 0));
	return true;
}

/* ---- 初始化 / 卸载 ---- */

void Sched_Init(void)
{
	printf("        Sched_Init \n");
	G_SchedPath = AppDataPath("sched");
	G_SchedCachePath = xrtPathJoin(G_SchedPath, "cache");
	G_SchedXSPath = xrtPathJoin(xsAppPath(), "xs.exe");
	xrtDirCreateAll(G_SchedCachePath);

	sqlite3_exec(G_DB, "CREATE TABLE IF NOT EXISTS sched_task (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, enabled INTEGER DEFAULT 1, scheduleType TEXT NOT NULL, execType TEXT NOT NULL, shellType TEXT DEFAULT '', codeText TEXT DEFAULT '', customText TEXT DEFAULT '', cronExpr TEXT DEFAULT '', onceAt INTEGER DEFAULT 0, intervalValue INTEGER DEFAULT 0, intervalUnit TEXT DEFAULT '', startAt INTEGER DEFAULT 0, nextRunAt INTEGER DEFAULT 0, lastRunAt INTEGER DEFAULT 0, lastFinishAt INTEGER DEFAULT 0, timeoutSec INTEGER DEFAULT 300, overlapPolicy TEXT DEFAULT 'skip', misfirePolicy TEXT DEFAULT 'skip', workDir TEXT DEFAULT '', isRunning INTEGER DEFAULT 0, runningCount INTEGER DEFAULT 0, pendingRun INTEGER DEFAULT 0, parallelLimit INTEGER DEFAULT 0, retryCount INTEGER DEFAULT 0, retryDelaySec INTEGER DEFAULT 60, retryState INTEGER DEFAULT 0, lastStatus TEXT DEFAULT '', lastMessage TEXT DEFAULT '', lastExitCode INTEGER DEFAULT 0, createTime INTEGER DEFAULT 0, updateTime INTEGER DEFAULT 0, isDelete INTEGER DEFAULT 0)", NULL, NULL, NULL);
	sqlite3_exec(G_DB, "CREATE TABLE IF NOT EXISTS sched_run_log (id INTEGER PRIMARY KEY AUTOINCREMENT, taskId INTEGER DEFAULT 0, taskName TEXT DEFAULT '', triggerSource TEXT DEFAULT '', startTime INTEGER DEFAULT 0, finishTime INTEGER DEFAULT 0, durationMs INTEGER DEFAULT 0, status TEXT DEFAULT '', exitCode INTEGER DEFAULT 0, stdoutText TEXT DEFAULT '', stderrText TEXT DEFAULT '', message TEXT DEFAULT '')", NULL, NULL, NULL);
	sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_sched_task_due ON sched_task(enabled, isDelete, nextRunAt)", NULL, NULL, NULL);
	sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_sched_task_pending ON sched_task(pendingRun, enabled, isDelete, nextRunAt) WHERE pendingRun=1", NULL, NULL, NULL);
	sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_sched_run_log_task ON sched_run_log(taskId, id)", NULL, NULL, NULL);
	sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_sched_run_log_time ON sched_run_log(startTime, status)", NULL, NULL, NULL);
	{
		sqlite3_stmt* columns = NULL; bool found = false, revision = false;
		if (sqlite3_prepare_v3(G_DB, "PRAGMA table_info(sched_task)", -1, 0, &columns, NULL) == SQLITE_OK)
			while (sqlite3_step(columns) == SQLITE_ROW) {
				const char* name = Sched_SQLiteTextOrEmpty(columns, 1);
				if (!strcmp(name, "systemKey")) found = true;
				if (!strcmp(name, "configRevision")) revision = true;
			}
		sqlite3_finalize(columns);
		if (!revision) sqlite3_exec(G_DB, "ALTER TABLE sched_task ADD COLUMN configRevision INTEGER NOT NULL DEFAULT 0", NULL, NULL, NULL);
		if (!found) sqlite3_exec(G_DB, "ALTER TABLE sched_task ADD COLUMN systemKey TEXT DEFAULT NULL", NULL, NULL, NULL);
		sqlite3_exec(G_DB, "CREATE UNIQUE INDEX IF NOT EXISTS idx_sched_task_system ON sched_task(systemKey) WHERE systemKey IS NOT NULL", NULL, NULL, NULL);
		if (sqlite3_exec(G_DB,
			"BEGIN IMMEDIATE;"
			/* Find unfinished runs in the covering index before touching their output. */
			"UPDATE sched_run_log SET status='interrupted',message='Service stopped before task completion' "
			"WHERE id IN (SELECT id FROM sched_run_log WHERE status='running');"
			"UPDATE sched_task SET isRunning=0,runningCount=0,pendingRun=0,lastStatus='interrupted',"
			"nextRunAt=CASE WHEN enabled=1 AND nextRunAt<=0 AND misfirePolicy='run_once' THEN 1 ELSE nextRunAt END,"
			"enabled=CASE WHEN scheduleType='once' AND nextRunAt<=0 AND misfirePolicy<>'run_once' THEN 0 ELSE enabled END "
			"WHERE isRunning<>0 OR runningCount<>0 OR pendingRun<>0;"
			"COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
			sqlite3_exec(G_DB, "ROLLBACK", NULL, NULL, NULL);
			printf("[sched][error] could not recover interrupted tasks\n");
		}
	}

	G_SchedLock = xrtMutexCreate();
	G_SchedCond = xrtCondCreate();
	G_SchedStop = false;
	G_SchedWorkerCount = 0;
}
static void Sched_Start(void)
{
	if (!G_SchedThread) G_SchedThread = xrtThreadCreate(Sched_ThreadProc, NULL, 0);
}

void Sched_Unit(void)
{
	printf("        Sched_Unit \n");

	if (G_SchedLock && G_SchedCond) {
		xrtMutexLock(G_SchedLock);
		G_SchedStop = true;
		xrtCondBroadcast(G_SchedCond);
		xrtMutexUnlock(G_SchedLock);
	}
	if (G_SchedThread) {
		xrtThreadWait(G_SchedThread);
		xrtThreadDestroy(G_SchedThread);
		G_SchedThread = NULL;
	}
	if (G_SchedLock && G_SchedCond) {
		xrtMutexLock(G_SchedLock);
		while (G_SchedWorkerCount > 0) xrtCondWait(G_SchedCond, G_SchedLock);
		xrtMutexUnlock(G_SchedLock);
	}
	if (G_SchedCond) { xrtCondDestroy(G_SchedCond); G_SchedCond = NULL; }
	if (G_SchedLock) { xrtMutexDestroy(G_SchedLock); G_SchedLock = NULL; }
	xrtFree(G_SchedPath); G_SchedPath = NULL;
	xrtFree(G_SchedCachePath); G_SchedCachePath = NULL;
	xrtFree(G_SchedXSPath); G_SchedXSPath = NULL;
}
