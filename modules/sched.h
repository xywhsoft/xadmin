/* 计划任务核心：cron/间隔/单次三种调度、skip/queue_one/parallel 重叠策略、
 * misfire 策略、失败重试、shell 与 C 双执行器（C 任务以独立 XS 子进程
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
	str sShellType;      /* cmd / powershell / sh / bash */
	str sCodeText;
	str sCustomText;
	str sCronExpr;
	int64 onceAt;
	int64 intervalValue;
	str sIntervalUnit;
	int64 startAt;
	int64 nextRunAt;
	int timeoutSec;
	str sOverlapPolicy;  /* skip / queue_one / parallel */
	str sMisfirePolicy;  /* skip / run_once */
	str sWorkDir;
	int runningCount;
	int pendingRun;
	int parallelLimit;
	int retryCount;
	int retryDelaySec;
	int retryState;
	int64 configRevision;
} SchedTaskSnapshot;

static xthread* G_SchedThread;
/* 同一数据库的各代宿主共享首次启动时间，发布后只读。 */
static xvalue* G_SchedHandoff;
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

static str Sched_CopyText(sqlite3_stmt* stmt, int column)
{
	const char* s = sqlite3_column_type(stmt, column) == SQLITE_NULL ? "" : (const char*)sqlite3_column_text(stmt, column);
	return s ? xrtStrDup(s) : NULL;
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
	xrtFree(task->sWorkDir);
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

static const char* Sched_GetWorkDir(const SchedTaskSnapshot* task, const char* fallback)
{
	return task->sWorkDir && task->sWorkDir[0] ? task->sWorkDir : fallback;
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
	if (v < min || v > (weekday ? 7 : max)) return false;
	*value = v;
	return true;
}

/* Tokens are writable slices of the private expression copy. */
static bool Sched_ParseCronField(char* field, bool* allowed, int min, int max, bool* wildcard, bool weekday)
{
	char* part;
	char* context = NULL;

	if (!field || !field[0]) return false;
	memset(allowed, 0, (size_t)(max + 1) * sizeof(bool));
	*wildcard = false;
	part = Sched_StrTokNext(field, ",", &context);
	while (part) {
		char* slash = strchr(part, '/');
		char* dash = strchr(part, '-');
		int step = 1, start = 0, end = 0;

		if (slash) {
			*slash = '\0';
			step = atoi(slash + 1);
			if (step <= 0) return false;
		}
		if (strcmp(part, "*") == 0) {
			start = min; end = max; *wildcard = true;
		} else if (dash) {
			*dash = '\0';
			if (!Sched_ParseCronNumber(part, min, max, weekday, &start)
				|| !Sched_ParseCronNumber(dash + 1, min, max, weekday, &end)) return false;
			/* Apply the Sunday alias after stepping through a range ending in 7.
			 * Keep the existing 7-1 through 7-6 shorthand for a Sunday start. */
			if (weekday && start == 7 && end < 7) start = 0;
			if (end < start) return false;
		} else {
			int v;
			if (!Sched_ParseCronNumber(part, min, max, weekday, &v)) return false;
			start = end = v;
		}
		{
			int i;
			for (i = start; i <= end; i += step) allowed[weekday && i == 7 ? 0 : i] = true;
		}
		part = Sched_StrTokNext(NULL, ",", &context);
	}
	return true;
}

static bool Sched_ParseCronYearField(char* field, SchedCronExpr* cron)
{
	char* part;
	char* context = NULL;

	memset(cron->year, 0, sizeof(cron->year));
	if (!field || !field[0] || strcmp(field, "*") == 0) {
		cron->anyYear = true;
		memset(cron->year, 1, sizeof(cron->year));
		return true;
	}
	part = Sched_StrTokNext(field, ",", &context);
	while (part) {
		char* slash = strchr(part, '/');
		char* dash = strchr(part, '-');
		int step = 1, start, end;

		if (slash) {
			*slash = '\0';
			step = atoi(slash + 1);
			if (step <= 0) return false;
		}
		if (strcmp(part, "*") == 0) {
			start = SCHED_YEAR_BASE;
			end = SCHED_YEAR_BASE + SCHED_YEAR_SPAN - 1;
		} else if (dash) {
			*dash = '\0';
			start = atoi(part);
			end = atoi(dash + 1);
			if (end < start) return false;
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

	/* A star can carry a step. Apply both masks in wildcard mode. */
	if (cron->anyDay || cron->anyWeekday) return dayOk && weekdayOk;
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

/* 只读领取、执行和收尾需要的字段。任何文本复制失败都不能执行残缺的脚本。 */
static int Sched_LoadTaskSnapshotById(sqlite3* db, int64 id, SchedTaskSnapshot* task)
{
	sqlite3_stmt* stmt = NULL;
	if (id <= 0) return SQLITE_DONE;
	int rc = sqlite3_prepare_v2(db,
		"SELECT name,scheduleType,execType,shellType,codeText,customText,cronExpr,intervalUnit,overlapPolicy,workDir,"
		"enabled,intervalValue,nextRunAt,timeoutSec,runningCount,pendingRun,parallelLimit,retryCount,retryDelaySec,"
		"configRevision FROM sched_task WHERE id=? AND isDelete=0", -1, &stmt, NULL);
	if (rc == SQLITE_OK) rc = sqlite3_bind_int64(stmt, 1, id);
	if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) {
		task->id = id;
		str* fields[] = {&task->sName, &task->sScheduleType, &task->sExecType, &task->sShellType,
			&task->sCodeText, &task->sCustomText, &task->sCronExpr, &task->sIntervalUnit, &task->sOverlapPolicy, &task->sWorkDir};
		for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
			*fields[i] = Sched_CopyText(stmt, i);
			if (!*fields[i]) { rc = SQLITE_NOMEM; break; }
		}
		task->enabled = sqlite3_column_int(stmt, 10) != 0;
		task->intervalValue = sqlite3_column_int64(stmt, 11);
		task->nextRunAt = sqlite3_column_int64(stmt, 12);
		task->timeoutSec = sqlite3_column_int(stmt, 13);
		task->runningCount = sqlite3_column_int(stmt, 14);
		task->pendingRun = sqlite3_column_int(stmt, 15);
		task->parallelLimit = sqlite3_column_int(stmt, 16);
		task->retryCount = sqlite3_column_int(stmt, 17);
		task->retryDelaySec = sqlite3_column_int(stmt, 18);
		task->configRevision = sqlite3_column_int64(stmt, 19);
	}
	sqlite3_finalize(stmt);
	return rc;
}

/* ---- 进程执行器（原生 xrtProcess：捕获输出 + 超时击杀进程树） ---- */

static bool Sched_RunProcess(xprocessconfig* cfg, const char* workDir, int64 timeoutMs,
	xprocessresult* result, str* message)
{
	cfg->WorkDir = workDir && workDir[0] ? workDir : NULL;
	cfg->HideWindow = true;
	cfg->Stdin.Mode = XPROCESS_IO_NULL;
	xprocessrunoptions options;
	xrtProcessRunOptionsInit(&options);
	options.Timeout = timeoutMs;
	options.StopGrace = 0;
	/* 同时排空两个管道，达到 XRT 的单流捕获上限后继续读取。 */
	options.Overflow = XPROCESS_OVERFLOW_KEEP_FIRST;
	bool ran = xrtProcessRun(cfg, &options, result);
	if (result->Wait == XWAIT_TIMEOUT)
		*message = xrtFormat("Process timed out after %lld ms", (long long)timeoutMs);
	else if (!ran || result->Wait != XWAIT_OK || result->Status.Kind != XPROCESS_EXIT_CODE)
		*message = xrtStrDup("Process did not exit normally");
	else if (result->StdoutTruncated || result->StderrTruncated)
		*message = xrtStrDup("Process output truncated at the capture limit");
	return ran && xrtProcessResultSuccess(result);
}

/* 同一任务可以在同一时钟刻度并发执行，每个已提交的运行日志有独立 ID。 */
static str Sched_TaskPath(int64 taskId, int64 runId, const char* suffix)
{
	char file[80];
	snprintf(file, sizeof(file), "task_%lld_%lld%s", (long long)taskId, (long long)runId, suffix);
	return xrtPathJoin(G_SchedCachePath, file);
}

/* ---- shell 执行器 ---- */

static bool Sched_RunShellTask(const SchedTaskSnapshot* task, int64 runId,
	xprocessresult* result, str* outMessage)
{
	const char* ext;
	char* scriptPath;
	char* commandLine = NULL;
	xprocessconfig cfg;

	if (!G_SchedCachePath) {
		if (outMessage) *outMessage = xrtStrDup("Scheduler cache path is missing");
		return false;
	}
	if (Sched_TextEquals(task->sShellType, "cmd")) ext = ".bat";
	else if (Sched_TextEquals(task->sShellType, "powershell")) ext = ".ps1";
	else ext = ".sh";
	scriptPath = Sched_TaskPath(task->id, runId, ext);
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
	bool ready = commandLine && xrtProcessShellConfigInit(&cfg, commandLine);
#else
	const char* args[] = {scriptPath};
	bool ready = xrtProcessConfigInit(&cfg);
	cfg.Program = Sched_TextEquals(task->sShellType, "bash") ? "bash" : "sh";
	cfg.Args = args;
	cfg.ArgCount = 1;
#endif
	bool ok = ready && Sched_RunProcess(&cfg, Sched_GetWorkDir(task, G_SchedPath),
		Sched_GetTimeoutMs(task), result, outMessage);
	xrtFree(commandLine);
	xrtFileDelete(scriptPath);
	xrtFree(scriptPath);
	return ok;
}

/* ---- C 执行器：由当前 XS 的独立子进程运行 ---- */

static bool Sched_WriteRunner(const char* path, const char* code)
{
	size_t size = 0;
	str tpl = xrtPathJoin(AppPath, "template/sched/c_task_runner.c");
	str source = tpl ? (str)xrtFileReadAll(tpl, &size) : NULL;
	xrtFree(tpl);
	const char* mark = "{{$taskSourceCode}}";
	str runner = source && strstr(source, mark) ? xrtStrReplace(xrtStrViewN(source, size),
		xrtStrView(mark), xrtStrView(code)) : NULL;
	xrtFree(source);
	bool ok = runner && xrtFileWriteAtomic(path, (xbytesview){(cbytes)runner, strlen(runner)});
	xrtFree(runner);
	return ok;
}

static bool Sched_WriteRunnerConfig(const char* path, const char* runner, const char* param)
{
	/* XS 在脚本目录前搜索 dev_inc。直接使用站点 SDK，避免并发覆盖旧缓存。 */
	xvalue* config = JsonParseN("{\"services\":[{\"enabled\":true,\"class\":\"custom\","
		"\"name\":\"SchedRunner\",\"ip\":\"127.0.0.1\",\"port\":0,"
		"\"host_default\":{\"enabled\":true,\"name\":\"runner\",\"devlang\":\"c\"}}]}", 0);
	if (!config) return false;
	xvalue* host = ValueGet(xrtValueArrayGet(ValueGet(config, "services"), 0), "host_default");
	str sdk = xrtPathJoin(AppPath, "plugin_sdk");
	bool ok = host && sdk && ValueSetText(host, "param", param) &&
		ValueSetText(host, "path", G_SchedCachePath) && ValueSetText(host, "dev_inc", sdk) &&
		ValueSetText(host, "devfile", runner) && JsonWriteFile(path, config, false);
	xrtFree(sdk);
	xrtValueRelease(config);
	return ok;
}

static bool Sched_RunCTask(const SchedTaskSnapshot* task, int64 runId, const char* triggerSource,
	xprocessresult* result, str* outMessage)
{
	if (!G_SchedCachePath || !G_SchedXSPath || !xrtFileExists(G_SchedXSPath)) {
		if (outMessage) *outMessage = xrtStrDup("Scheduler xs runtime is missing");
		return false;
	}
	str runner = Sched_TaskPath(task->id, runId, "_runner.c");
	str param = Sched_TaskPath(task->id, runId, "_param.json");
	str config = Sched_TaskPath(task->id, runId, "_runner.json");
	const char* workDir = Sched_GetWorkDir(task, AppPath);
	xvalue* data = ValueObject();
	bool ok = false;
	bool written = runner && param && config && data && ValueSetInt(data, "taskId", task->id) &&
		ValueSetText(data, "taskName", task->sName) &&
		ValueSetText(data, "triggerSource", triggerSource ? triggerSource : "scheduler") &&
		ValueSetText(data, "scheduleType", task->sScheduleType) && ValueSetText(data, "execType", task->sExecType) &&
		ValueSetText(data, "shellType", task->sShellType) && ValueSetText(data, "overlapPolicy", task->sOverlapPolicy) &&
		ValueSetText(data, "workDir", workDir) && ValueSetText(data, "appPath", AppPath) &&
		ValueSetText(data, "schedPath", G_SchedPath) && ValueSetText(data, "cachePath", G_SchedCachePath) &&
		ValueSetText(data, "runnerFile", runner) && ValueSetText(data, "runnerConfigFile", config) &&
		ValueSetText(data, "runnerParamFile", param) &&
		ValueSetText(data, "customJson", task->sCustomText) &&
		ValueSetInt(data, "startTime", XAdmin_UnixNowUs()) && ValueSetInt(data, "timeoutSec", task->timeoutSec) &&
		JsonWriteFile(param, data, false);
	xrtValueRelease(data);
	if (!written) {
		if (outMessage) *outMessage = xrtStrDup("Failed to write C task param file");
	} else if (!Sched_WriteRunner(runner, Sched_CStrOrEmpty(task->sCodeText))) {
		if (outMessage) *outMessage = xrtStrDup("Failed to write C task runner file");
	} else if (!Sched_WriteRunnerConfig(config, runner, param)) {
		if (outMessage) *outMessage = xrtStrDup("Failed to write C task runner config");
	} else {
		xprocessconfig cfg;
		const char* args[] = {config};
		xrtProcessConfigInit(&cfg);
		cfg.Program = G_SchedXSPath;
		cfg.Args = args;
		cfg.ArgCount = 1;
		ok = Sched_RunProcess(&cfg, workDir, Sched_GetTimeoutMs(task), result, outMessage);
	}
	if (runner) xrtFileDelete(runner);
	if (param) xrtFileDelete(param);
	if (config) xrtFileDelete(config);
	xrtFree(runner);
	xrtFree(param);
	xrtFree(config);
	return ok;
}

/* ---- 工作线程 ---- */

typedef struct SchedWorkerContext {
	SchedTaskSnapshot task;
	const char* sTriggerSource;
	sqlite3* db;
	int64 runLogId, start;
} SchedWorkerContext;

static void Sched_FreeWorkerContext(SchedWorkerContext* ctx)
{
	if (!ctx) return;
	Sched_FreeTaskSnapshot(&ctx->task);
	xrtFree(ctx);
}

/* 工作线程已有执行配置。只读完成时可能变化的状态，旧配置不能改写新计划。 */
static bool Sched_FinishTask(SchedWorkerContext* ctx, int64 finish, const char* status, int exitCode, const char* message)
{
	sqlite3* db = ctx->db;
	sqlite3_stmt* stmt = NULL;
	SchedTaskSnapshot* task = &ctx->task;
	if (sqlite3_prepare_v2(db, "SELECT enabled,runningCount,pendingRun,nextRunAt,retryState,configRevision "
		"FROM sched_task WHERE id=? AND isDelete=0", -1, &stmt, NULL) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 1, task->id) != SQLITE_OK || sqlite3_step(stmt) != SQLITE_ROW) {
		sqlite3_finalize(stmt);
		return false;
	}
	bool enabled = sqlite3_column_int(stmt, 0) != 0;
	bool last = sqlite3_column_int(stmt, 1) <= 1;
	bool pending = sqlite3_column_int(stmt, 2) != 0;
	int64 next = sqlite3_column_int64(stmt, 3);
	task->retryState = sqlite3_column_int(stmt, 4);
	bool same = sqlite3_column_int64(stmt, 5) == task->configRevision;
	sqlite3_finalize(stmt); stmt = NULL;

	bool once = Sched_TextEquals(task->sScheduleType, "once");
	bool parallel = Sched_IsOverlapPolicy(task, "parallel");
	bool queued = last && enabled && !once && pending && Sched_IsOverlapPolicy(task, "queue_one");
	bool retry = same && last && !parallel && !queued && enabled && Sched_TaskCanRetry(task, status);
	if (same && once && !retry) enabled = false;
	if (retry) next = finish + (int64)(task->retryDelaySec > 0 ? task->retryDelaySec : 1) * 1000000;
	else if (!enabled) next = 0;
	else if (same && !parallel && !queued && next <= 0) next = Sched_CalcNextAfterRun(task, finish);

	bool ok = sqlite3_prepare_v2(db,
		"UPDATE sched_task SET isRunning=(runningCount>1),runningCount=MAX(runningCount-1,0),enabled=?1,nextRunAt=?2,"
		"retryState=?3,lastRunAt=?4,lastFinishAt=?5,lastStatus=?6,lastMessage=?7,lastExitCode=?8,updateTime=?5 WHERE id=?9",
		-1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 1, enabled) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, next) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 3, !same ? task->retryState : retry ? task->retryState + 1 : 0) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 4, ctx->start) == SQLITE_OK && sqlite3_bind_int64(stmt, 5, finish) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 6, retry ? "retrying" : status, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 7, Sched_CStrOrEmpty(message), -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 8, exitCode) == SQLITE_OK && sqlite3_bind_int64(stmt, 9, task->id) == SQLITE_OK &&
		sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
	sqlite3_finalize(stmt);
	return ok;
}

static bool Sched_FinishLog(SchedWorkerContext* ctx, int64 finish, const char* status, int exitCode,
	const xprocessresult* output, const char* message)
{
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(ctx->db, "UPDATE sched_run_log SET finishTime=?,durationMs=?,status=?,exitCode=?,"
		"stdoutText=?,stderrText=?,message=? WHERE id=?", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, finish) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, (finish - ctx->start) / 1000) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 3, status, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 4, exitCode) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 5, output && output->Stdout ? (cstr)output->Stdout : "",
			output ? (int)output->StdoutSize : 0, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 6, output && output->Stderr ? (cstr)output->Stderr : "",
			output ? (int)output->StderrSize : 0, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 7, Sched_CStrOrEmpty(message), -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 8, ctx->runLogId) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE &&
		sqlite3_changes(ctx->db) == 1;
	sqlite3_finalize(stmt);
	return ok;
}

/* 执行器只运行一次。写回遇到 BUSY 时先确认没有未决事务，再短暂让行。
 * 仅在超时后改用 EXCLUSIVE，等待读者退出后再写，避免反复改写大段输出。 */
static bool Sched_RecordCompletion(SchedWorkerContext* ctx, int64 finish, const char* status,
	int exitCode, const xprocessresult* output, const char* message, bool* logged)
{
	sqlite3* db = ctx->db;
	const char* begin = "BEGIN IMMEDIATE";
	*logged = true;
	for (;;) {
		int rc = sqlite3_exec(db, begin, NULL, NULL, NULL);
		if (rc == SQLITE_OK) {
			bool logFailed = *logged && !Sched_FinishLog(ctx, finish, status, exitCode, output, message);
			if (logFailed || !Sched_FinishTask(ctx, finish, status, exitCode, message))
				rc = sqlite3_errcode(db) == SQLITE_BUSY ? SQLITE_BUSY : SQLITE_ERROR;
			else {
				rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
				if (rc == SQLITE_OK) return true;
				if (sqlite3_get_autocommit(db)) return false;
			}
			if (!sqlite3_get_autocommit(db) && sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK)
				return false;
			/* 日志已清理或写入被拒绝。撤销触发器副作用后独立释放运行名额。 */
			if (logFailed && rc != SQLITE_BUSY) { *logged = false; continue; }
		}
		if (rc != SQLITE_BUSY || !sqlite3_get_autocommit(db)) return false;
		xrtMutexLock(G_SchedLock);
		bool stop = G_SchedStop;
		xrtMutexUnlock(G_SchedLock);
		if (stop) return false;
		begin = "BEGIN EXCLUSIVE";
		sqlite3_busy_timeout(db, 50);
		xrtSleep(50);
	}
}

static int32 Sched_WorkerProc(ptr param)
{
	SchedWorkerContext* ctx = (SchedWorkerContext*)param;
	/* 创建者持锁至事务提交；提交失败时不执行任务。 */
	xrtMutexLock(G_SchedLock);
	sqlite3* db = ctx->db;
	xrtMutexUnlock(G_SchedLock);
	int exitCode = -1;
	const char* finalStatus;
	xprocessresult output = {0};
	str message = NULL;
	bool result = false;

	if (!db) goto done;
	if (Sched_TextEquals(ctx->task.sExecType, "shell"))
		result = Sched_RunShellTask(&ctx->task, ctx->runLogId, &output, &message);
	else if (Sched_TextEquals(ctx->task.sExecType, "builtin")) {
		result = Sched_TextEquals(ctx->task.sCodeText, SCHED_LOG_CLEANUP_KEY) && Logs_RunScheduledCleanup(db, &message);
		exitCode = result ? 0 : 1;
	}
	else
		result = Sched_RunCTask(&ctx->task, ctx->runLogId, ctx->sTriggerSource, &output, &message);

	int64 finish = XAdmin_UnixNowUs();
	if (output.Status.Kind == XPROCESS_EXIT_CODE) exitCode = output.Status.Code;
	finalStatus = output.Wait == XWAIT_TIMEOUT ? "timeout" : (result ? "success" : "failed");
	bool logged;
	bool ok = Sched_RecordCompletion(ctx, finish, finalStatus, exitCode, &output, message, &logged);
	xrtProcessResultUnit(&output);
	if (!ok) {
		printf("[sched][error] could not record completion of task %lld\n", (long long)ctx->task.id);
	} else if (!logged) {
		str reason = xrtFormat("Task result: %s. Could not store full run log.", finalStatus);
		if (!Sched_FinishLog(ctx, finish, "interrupted", exitCode, NULL, reason))
			printf("[sched] run log %lld removed or unavailable\n", (long long)ctx->runLogId);
		xrtFree(reason);
	}
	xrtFree(message);
	sqlite3_close(db);
done:
	Sched_FreeWorkerContext(ctx);
	if (G_SchedLock && G_SchedCond) {
		xrtMutexLock(G_SchedLock);
		if (G_SchedWorkerCount > 0) G_SchedWorkerCount--;
		xrtCondBroadcast(G_SchedCond);
		xrtMutexUnlock(G_SchedLock);
	}
	return 0;
}

/* 调度线程在同一轮复用未交给 worker 的连接；手工触发不参与调度轮询。 */
static bool Sched_StartTaskRunInternal(int64 id, sqlite3** idle, str* outMessage)
{
	bool due = idle != NULL;
	sqlite3* db = due && *idle ? *idle : Sched_OpenStandaloneDB();
	SchedTaskSnapshot task = {0};
	SchedWorkerContext* ctx = NULL;
	sqlite3_stmt* stmt = NULL;
	const char* message = "Could not update scheduler state";
	bool committed = false, accepted = false;
	int64 now = XAdmin_UnixNowUs();

	if (!db || sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) goto done;
	int rc = Sched_LoadTaskSnapshotById(db, id, &task);
	if (rc != SQLITE_ROW) { message = rc == SQLITE_DONE ? "Task not found" : "Could not load task configuration"; goto done; }
	if (due && !task.enabled) { message = "Task is disabled"; goto done; }
	bool pending = due && task.pendingRun && task.runningCount == 0 &&
		Sched_IsOverlapPolicy(&task, "queue_one") && !Sched_TextEquals(task.sScheduleType, "once");
	if (due && !pending && (task.nextRunAt <= 0 || task.nextRunAt > now)) goto done;

	bool parallel = Sched_IsOverlapPolicy(&task, "parallel");
	bool once = Sched_TextEquals(task.sScheduleType, "once");
	bool busy = task.runningCount > 0;
	bool queue = task.enabled && busy && !once && Sched_IsOverlapPolicy(&task, "queue_one");
	bool start = !busy || (!once && parallel && (!task.parallelLimit || task.runningCount < task.parallelLimit));
	if (!due && !start && !queue) { message = "Task is already running or parallel limit reached"; goto done; }
	if (start) {
		ctx = (SchedWorkerContext*)xrtMalloc(sizeof(*ctx));
		if (!ctx) goto done;
		memset(ctx, 0, sizeof(*ctx));
		ctx->sTriggerSource = pending ? "queued" : due ? "scheduler" : "manual";
	}

	if (sqlite3_prepare_v3(db,
		"UPDATE sched_task SET runningCount=runningCount+?,isRunning=(runningCount+?>0),"
		"pendingRun=CASE WHEN ? THEN 0 WHEN ? THEN 1 ELSE pendingRun END,nextRunAt=?,"
		"lastStatus=coalesce(?,lastStatus),lastMessage=?,updateTime=? WHERE id=?",
		-1, 0, &stmt, NULL) != SQLITE_OK) goto done;
	message = start ? "Task queued" : queue ? "Task queued to run after current execution" : "Skipped overlapping run";
	sqlite3_bind_int(stmt, 1, start);
	sqlite3_bind_int(stmt, 2, start);
	sqlite3_bind_int(stmt, 3, pending);
	sqlite3_bind_int(stmt, 4, queue);
	int64 next = due && (!pending || (task.nextRunAt > 0 && task.nextRunAt <= now)) ?
		Sched_CalcBusyNext(&task, now) : task.nextRunAt;
	sqlite3_bind_int64(stmt, 5, next);
	sqlite3_bind_text(stmt, 6, start ? "running" : queue ? "queued" : NULL, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 7, start ? "Task started" : message, -1, SQLITE_STATIC);
	sqlite3_bind_int64(stmt, 8, now);
	sqlite3_bind_int64(stmt, 9, id);
	bool updated = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
	sqlite3_finalize(stmt); stmt = NULL;
	if (!updated) { message = "Could not claim task"; goto done; }
	if (start) {
		/* 领取和运行日志一并提交。线程创建失败也能回滚到原来的调度时间。 */
		message = "Could not create task log";
		ctx->start = XAdmin_UnixNowUs();
		if (sqlite3_prepare_v2(db,
			"INSERT INTO sched_run_log(taskId,taskName,triggerSource,startTime,status) VALUES(?,?,?,?,'running')",
			-1, &stmt, NULL) != SQLITE_OK ||
			sqlite3_bind_int64(stmt, 1, id) != SQLITE_OK ||
			sqlite3_bind_text(stmt, 2, task.sName, -1, SQLITE_STATIC) != SQLITE_OK ||
			sqlite3_bind_text(stmt, 3, ctx->sTriggerSource, -1, SQLITE_STATIC) != SQLITE_OK ||
			sqlite3_bind_int64(stmt, 4, ctx->start) != SQLITE_OK ||
			sqlite3_step(stmt) != SQLITE_DONE || sqlite3_changes(db) != 1) goto done;
		sqlite3_finalize(stmt); stmt = NULL;
		ctx->runLogId = sqlite3_last_insert_rowid(db);
		ctx->task = task;
		memset(&task, 0, sizeof(task));
		xrtMutexLock(G_SchedLock);
		xthread* thread = G_SchedStop ? NULL : xrtThreadCreate(Sched_WorkerProc, ctx, 0);
		if (!thread) {
			xrtMutexUnlock(G_SchedLock);
			message = "Failed to start task thread";
			goto done;
		}
		G_SchedWorkerCount++;
		xrtThreadDestroy(thread);
	}
	committed = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
	if (!committed) message = "Could not commit scheduler state";
	if (start) {
		if (committed) {
			ctx->db = db;
			db = NULL;
			message = "Task queued";
		}
		ctx = NULL; /* 即使提交失败，由线程清理快照。 */
		xrtMutexUnlock(G_SchedLock);
	}
	accepted = committed && (start || queue);
done:
	sqlite3_finalize(stmt);
	if (db && !committed && sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK) {
		sqlite3_close(db);
		db = NULL;
	}
	if (idle) *idle = db;
	else if (db) sqlite3_close(db);
	if (outMessage) *outMessage = xrtStrDup(message);
	if (ctx) Sched_FreeWorkerContext(ctx);
	Sched_FreeTaskSnapshot(&task);
	return due ? committed : accepted;
}

bool Sched_RunNow(int64 id, str* outMessage)
{
	return Sched_StartTaskRunInternal(id, NULL, outMessage);
}

/* ---- 调度主循环 ---- */

/* 到期与排队索引按时间、ID 合并去重。先释放读游标，再逐条在写事务内复核。 */
#define SCHED_BATCH 32
static int Sched_FetchDueTaskIds(sqlite3* db, sqlite3_stmt** query, int64 now, int64 cutoff, int64 skipped, int64* ids)
{
	int count = 0;
	if (!*query && sqlite3_prepare_v3(db,
		"SELECT id, nextRunAt FROM sched_task WHERE isDelete=0 AND enabled=1 AND nextRunAt>=? AND nextRunAt<=? "
		"UNION SELECT id, nextRunAt FROM sched_task WHERE isDelete=0 AND enabled=1 AND pendingRun=1 "
		"AND runningCount=0 AND overlapPolicy='queue_one' AND scheduleType<>'once' "
		"ORDER BY nextRunAt, id LIMIT ? OFFSET ?", -1, 0, query, NULL) != SQLITE_OK)
		return 0;
	sqlite3_stmt* stmt = *query;
	sqlite3_bind_int64(stmt, 1, cutoff ? cutoff : 1);
	sqlite3_bind_int64(stmt, 2, now);
	sqlite3_bind_int(stmt, 3, SCHED_BATCH);
	sqlite3_bind_int64(stmt, 4, skipped);
	while (count < SCHED_BATCH && sqlite3_step(stmt) == SQLITE_ROW) ids[count++] = sqlite3_column_int64(stmt, 0);
	sqlite3_reset(stmt);
	return count;
}

static int64 Sched_QueryNextWakeTime(sqlite3* db, int64 after)
{
	sqlite3_stmt* stmt = NULL;
	int64 next = 0;

	if (sqlite3_prepare_v3(db,
		"SELECT MIN(nextRunAt) FROM sched_task WHERE isDelete = 0 AND enabled = 1 AND nextRunAt > ?",
		-1, 0, &stmt, NULL) != SQLITE_OK)
		return 0;
	sqlite3_bind_int64(stmt, 1, after);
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
	sqlite3* db = param, *idle = NULL;
	sqlite3_stmt* due = NULL;
	int64 retryAt = 0, skipped = 0, ids[SCHED_BATCH];
	int pos = 0, count = 0;
	int64 cutoff = ValueInt(G_SchedHandoff, DBPath);
	while (true) {
		int64 now, nextWake, waitMicro;

		xrtMutexLock(G_SchedLock);
		if (G_SchedStop) { xrtMutexUnlock(G_SchedLock); break; }
		xrtMutexUnlock(G_SchedLock);

		now = XAdmin_UnixNowUs();
		if (cutoff && now >= retryAt) {
			/* 恢复失败时仍可处理启动后到期的任务，重试时不移动启动时间。 */
			if (Sched_ApplyMisfirePolicies(db, cutoff)) cutoff = 0;
			else if (!retryAt) printf("[sched][error] overdue tasks deferred until recovery succeeds\n");
			retryAt = now + 1000000;
		}
		if (pos == count) {
			count = Sched_FetchDueTaskIds(db, &due, now, cutoff, skipped, ids);
			pos = 0;
		}
		if (count) {
			if (Sched_StartTaskRunInternal(ids[pos++], &idle, NULL)) continue;
			/* 单行失败不挡住同批任务。连接不可用或累计失败满一批时让出调度线程。 */
			++skipped;
			if (idle && skipped % SCHED_BATCH) continue;
			nextWake = now;
		} else {
			/* 故障重试退避不应推迟即将到期的任务。 */
			nextWake = Sched_QueryNextWakeTime(db, skipped ? now : 0);
			if (skipped) {
				int64 retry = now + (skipped < 10 ? skipped * 100000 : 1000000);
				if (!nextWake || retry < nextWake) nextWake = retry;
			}
			skipped = 0;
		}
		if (idle) { sqlite3_close(idle); idle = NULL; }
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
	if (idle) sqlite3_close(idle);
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
	/* 配置缓存可能频繁重建。已同步时保留到期时间、重试状态和自增序列。 */
	sqlite3_stmt* stmt = XA_SQL("SELECT enabled=?1 AND cronExpr=?2 AND isDelete=0 AND scheduleType='cron' "
		"AND execType='builtin' AND codeText=systemKey AND overlapPolicy='skip' AND misfirePolicy='run_once' "
		"AND timeoutSec=30 AND retryCount=2 AND retryDelaySec=60 "
		"AND ((enabled=0 AND nextRunAt=0) OR (enabled=1 AND nextRunAt>0)) "
		"FROM sched_task WHERE systemKey='" SCHED_LOG_CLEANUP_KEY "'");
	if (!stmt) return false;
	int rc = sqlite3_bind_int(stmt, 1, enabled) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 2, cron, -1, SQLITE_STATIC) == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
	bool current = rc == SQLITE_ROW && sqlite3_column_int(stmt, 0);
	sqlite3_finalize(stmt);
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
	if (current) { Sched_NotifyChanged(); return true; }

	int64 now = XAdmin_UnixNowUs();
	int64 next = enabled ? Sched_CalcCronNextTime(cron, now) : 0;
	if (enabled && next <= 0) return false;
	stmt = XA_SQL(rc == SQLITE_ROW ?
		"UPDATE sched_task SET nextRunAt=CASE WHEN enabled=1 AND ?1 AND cronExpr=?2 AND isDelete=0 AND nextRunAt>0 "
		"THEN nextRunAt ELSE ?3 END,enabled=?1,cronExpr=?2,isDelete=0,scheduleType='cron',execType='builtin',"
		"codeText=systemKey,timeoutSec=30,overlapPolicy='skip',misfirePolicy='run_once',retryCount=2,retryDelaySec=60,"
		"retryState=0,configRevision=configRevision+1,updateTime=?4 WHERE systemKey=?5" :
		"INSERT INTO sched_task(systemKey,name,enabled,scheduleType,execType,codeText,cronExpr,nextRunAt,timeoutSec,"
		"overlapPolicy,misfirePolicy,retryCount,retryDelaySec,createTime,updateTime) "
		"VALUES(?5,'后台操作日志自动清理',?1,'cron','builtin',?5,?2,?3,30,'skip','run_once',2,60,?4,?4)");
	bool ok = stmt && sqlite3_bind_int(stmt, 1, enabled) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 2, cron, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 3, next) == SQLITE_OK && sqlite3_bind_int64(stmt, 4, now) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 5, SCHED_LOG_CLEANUP_KEY, -1, SQLITE_STATIC) == SQLITE_OK && DB_Write(stmt, true);
	sqlite3_finalize(stmt);
	if (ok) Sched_NotifyChanged();
	return ok;
}

static bool Sched_ScheduleValid(const SchedTaskSnapshot* task, str* message)
{
	const char* error = NULL;
	if (!task->sScheduleType || !task->sCronExpr || !task->sIntervalUnit)
		error = "调度字段无效";
	else if (Sched_TextEquals(task->sScheduleType, "once")) {
		if (task->onceAt <= 0) error = "单次任务必须指定触发时间";
	} else if (Sched_TextEquals(task->sScheduleType, "interval")) {
		if (Sched_IntervalSeconds(task->intervalValue, task->sIntervalUnit) <= 0) error = "间隔任务的间隔值/单位无效";
		else if (task->startAt < 0) error = "间隔任务的起始时间无效";
	} else if (Sched_TextEquals(task->sScheduleType, "cron")) {
		SchedCronExpr cron;
		if (!task->sCronExpr[0]) error = "cron 任务缺少表达式";
		else if (!Sched_ParseCronExpr(task->sCronExpr, &cron)) error = "cron 表达式无效";
	} else error = "调度类型必须是 once/interval/cron";
	if (error && message) *message = xrtStrDup(error);
	return !error;
}

static bool Sched_TaskIsValidForSave(SchedTaskSnapshot* task, str* outMessage)
{
	if (!task->sName || !task->sName[0]) {
		if (outMessage) *outMessage = xrtStrDup("任务名称不能为空");
		return false;
	}
	if (!Sched_ScheduleValid(task, outMessage)) return false;
	if (!task->sShellType || !task->sCustomText || !task->sOverlapPolicy || !task->sMisfirePolicy || !task->sWorkDir) {
		if (outMessage) *outMessage = xrtStrDup("任务字段无效");
		return false;
	}
	if (!Sched_TextEquals(task->sExecType, "shell") && !Sched_TextEquals(task->sExecType, "c")) {
		if (outMessage) *outMessage = xrtStrDup("执行类型必须是 shell/c");
		return false;
	}
	if (!task->sCodeText || !task->sCodeText[0]) {
		if (outMessage) *outMessage = xrtStrDup("任务代码不能为空");
		return false;
	}
	if (task->timeoutSec < 0 || task->parallelLimit < 0 || task->retryCount < 0 || task->retryDelaySec < 0) {
		if (outMessage) *outMessage = xrtStrDup("超时、并行上限、重试次数和重试延迟须为 0 到 2147483647 的整数");
		return false;
	}
	if (task->onceAt < 0 || task->intervalValue < 0 || task->startAt < 0) {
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

/* 表单字符串借用到语句解除绑定。缺省值沿用原规则，内嵌 NUL 的字符串不能按前缀保存或执行。 */
static str Sched_Field(xvalue* body, const char* key, str fallback)
{
	xstrview text;
	if (!xrtValueGetString(ValueGet(body, key), &text)) return fallback;
	return memchr(text.Data, 0, text.Size) ? NULL : (str)text.Data;
}

static int64 Sched_ReadTime(xvalue* body, const char* numeric, const char* textKey)
{
	if (ValueHas(body, numeric)) {
		int64 value;
		return xrtValueGetInt(ValueGet(body, numeric), &value) ? value : -1;
	}
	const char* text = Sched_Field(body, textKey, "");
	return text ? Sched_LocalTime(text) : -1;
}

static void Sched_BorrowSchedule(xvalue* body, SchedTaskSnapshot* task)
{
	task->sScheduleType = Sched_Field(body, "scheduleType", "once");
	task->sCronExpr = Sched_Field(body, "cronExpr", "");
	task->onceAt = Sched_ReadTime(body, "onceAt", "onceAtText");
	task->intervalValue = ValueInt(body, "intervalValue");
	task->sIntervalUnit = Sched_Field(body, "intervalUnit", "second");
	task->startAt = Sched_ReadTime(body, "startAt", "startAtText");
}

/* 缺省为 0。先校验再转成 int，避免溢出把并行上限变成无限制。 */
static int Sched_ReadLimit(xvalue* body, const char* key)
{
	xvalue* field = ValueGet(body, key);
	int64 n;
	if (!field) return 0;
	return xrtValueGetInt(field, &n) && n >= 0 && n <= INT_MAX ? (int)n : -1;
}

static void Sched_BorrowTask(xvalue* body, SchedTaskSnapshot* task)
{
	Sched_BorrowSchedule(body, task);
	task->sName = Sched_Field(body, "name", "");
	task->enabled = ValueBool(body, "enabled") || ValueInt(body, "enabled") == 1;
	task->sExecType = Sched_Field(body, "execType", "shell");
	task->sShellType = Sched_Field(body, "shellType", "cmd");
	task->sCodeText = Sched_Field(body, "codeText", "");
	task->sCustomText = Sched_Field(body, "customText", "");
	task->timeoutSec = Sched_ReadLimit(body, "timeoutSec");
	task->sOverlapPolicy = Sched_Field(body, "overlapPolicy", "skip");
	task->sMisfirePolicy = Sched_Field(body, "misfirePolicy", "skip");
	task->sWorkDir = Sched_Field(body, "workDir", "");
	task->parallelLimit = Sched_ReadLimit(body, "parallelLimit");
	task->retryCount = Sched_ReadLimit(body, "retryCount");
	task->retryDelaySec = Sched_ReadLimit(body, "retryDelaySec");
}

static bool Sched_WriteTask(sqlite3_stmt** statement, const SchedTaskSnapshot* task, int64 id, bool keepEnabled)
{
	const char* sql = id ?
		"UPDATE sched_task SET name=?1,enabled=coalesce(?2,enabled),scheduleType=?3,execType=?4,shellType=?5,"
		"codeText=?6,customText=?7,cronExpr=?8,onceAt=?9,intervalValue=?10,intervalUnit=?11,startAt=?12,"
		"nextRunAt=CASE WHEN coalesce(?2,enabled) THEN ?13 ELSE 0 END,timeoutSec=?14,overlapPolicy=?15,"
		"misfirePolicy=?16,workDir=?17,parallelLimit=?18,retryCount=?19,retryDelaySec=?20,retryState=0,"
		"pendingRun=CASE WHEN coalesce(?2,enabled) AND ?15='queue_one' AND ?3<>'once' THEN pendingRun ELSE 0 END,"
		"updateTime=?21,configRevision=configRevision+1 WHERE id=?22 AND isDelete=0 AND systemKey IS NULL" :
		"INSERT INTO sched_task(name,enabled,scheduleType,execType,shellType,codeText,customText,cronExpr,onceAt,"
		"intervalValue,intervalUnit,startAt,nextRunAt,timeoutSec,overlapPolicy,misfirePolicy,workDir,parallelLimit,"
		"retryCount,retryDelaySec,createTime,updateTime) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?21,?21)";
	if (!*statement && sqlite3_prepare_v2(G_DB, sql, -1, statement, NULL) != SQLITE_OK) return false;
	sqlite3_stmt* stmt = *statement;
	int64 now = XAdmin_UnixNowUs();
	int64 next = task->enabled || keepEnabled ? Sched_CalcNextTime(task, now) : 0;
	bool ok = sqlite3_bind_text(stmt, 1, task->sName, -1, SQLITE_STATIC) == SQLITE_OK &&
		(keepEnabled ? sqlite3_bind_null(stmt, 2) : sqlite3_bind_int(stmt, 2, task->enabled)) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 3, task->sScheduleType, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 4, task->sExecType, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 5, task->sShellType, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 6, task->sCodeText, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 7, task->sCustomText, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 8, task->sCronExpr, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 9, task->onceAt) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 10, task->intervalValue) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 11, task->sIntervalUnit, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 12, task->startAt) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 13, next) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 14, task->timeoutSec) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 15, task->sOverlapPolicy, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 16, task->sMisfirePolicy, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 17, task->sWorkDir, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 18, task->parallelLimit) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 19, task->retryCount) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 20, task->retryDelaySec) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 21, now) == SQLITE_OK &&
		(!id || sqlite3_bind_int64(stmt, 22, id) == SQLITE_OK);
	if (ok) return DB_Write(stmt, true);
	DB_ResetStatement(stmt);
	return false;
}

static bool Sched_SaveTaskRequest(xvalue* body, bool update, str* message, int64* taskId)
{
	SchedTaskSnapshot task = {0};
	sqlite3_stmt* stmt = NULL;
	if (!body || xrtValueType(body) != XVALUE_OBJECT) {
		*message = xrtStrDup("无效的请求数据");
		return false;
	}
	int64 id = update ? ValueInt(body, "id") : 0;
	if (update && id <= 0) {
		*message = xrtStrDup("任务不存在");
		return false;
	}
	Sched_BorrowTask(body, &task);
	if (!Sched_TaskIsValidForSave(&task, message)) return false;
	bool ok = DB_BeginWrite() && DB_EndWrite(Sched_WriteTask(&stmt, &task, id, update && !ValueHas(body, "enabled")));
	sqlite3_finalize(stmt);
	if (!ok) {
		if (!update || !Sched_RejectManagedChange(id, message))
			*message = xrtStrDup(update ? "任务不存在或保存失败" : "任务创建失败");
		return false;
	}
	*taskId = id ? id : sqlite3_last_insert_rowid(G_DB);
	*message = xrtStrDup(update ? "任务已更新" : "任务已创建");
	Sched_NotifyChanged();
	return true;
}

static bool Sched_CommitChanges(bool ok, bool changed)
{
	if (!DB_EndImmediate(ok)) return false;
	if (changed) Sched_NotifyChanged();
	return true;
}

/* 以任务名匹配本站目标，忽略备份中的 ID。格式错误按项计数，写入异常则整批回滚。 */
static bool Sched_ImportTasks(xvalue* tasks, const char* policy, int64* imported, int64* skipped, int64* failed)
{
	sqlite3_stmt *find = NULL, *insert = NULL, *update = NULL;
	xmap* suffixes = NULL;
	bool array = xrtValueType(tasks) == XVALUE_ARRAY;
	size_t count = array ? ValueCount(tasks) : 1;
	bool rename = Sched_TextEquals(policy, "rename");
	bool overwrite = Sched_TextEquals(policy, "overwrite");
	if (!DB_BeginImmediate()) return false;
	bool ok = sqlite3_prepare_v2(G_DB, "SELECT id FROM sched_task WHERE isDelete=0 AND name=? ORDER BY id DESC LIMIT 1",
		-1, &find, NULL) == SQLITE_OK;
	for (size_t i = 0; ok && i < count; ++i) {
		xvalue* item = array ? xrtValueArrayGet(tasks, i) : tasks;
		xstrview name;
		if (!item || xrtValueType(item) != XVALUE_OBJECT || !xrtValueGetString(ValueGet(item, "name"), &name) ||
			!name.Size || memchr(name.Data, 0, name.Size)) { (*failed)++; continue; }
		const char* base = (const char*)name.Data;
		str copy = NULL;
		int64 id = 0, *suffix = NULL;
		for (;;) {
			int rc = sqlite3_bind_text(find, 1, copy ? copy : base, -1, SQLITE_STATIC);
			if (rc == SQLITE_OK) rc = sqlite3_step(find);
			id = rc == SQLITE_ROW ? sqlite3_column_int64(find, 0) : 0;
			DB_ResetStatement(find);
			if (rc != SQLITE_ROW && rc != SQLITE_DONE) ok = false;
			if (!id || !rename) break;
			/* 同一写事务内已占用的编号不会释放。只为重名项记录进度，仍逐个核对候选名。 */
			if (!suffix) {
				if (!suffixes) suffixes = xrtMapCreate(sizeof(*suffix));
				suffix = suffixes ? xrtMapGetOrAdd(suffixes, KeyViewN(base, name.Size), NULL) : NULL;
				if (!suffix) { ok = false; break; }
			}
			xrtFree(copy);
			copy = ++*suffix == 1 ? xrtFormat("%s - 导入副本", base) : xrtFormat("%s - 导入副本 %lld", base, (long long)*suffix);
			if (!copy) { ok = false; break; }
		}
		if (ok && id && !overwrite) (*skipped)++;
		else if (ok) {
			SchedTaskSnapshot task = {0};
			Sched_BorrowTask(item, &task);
			if (copy) task.sName = copy;
			if (!Sched_TaskIsValidForSave(&task, NULL)) {
				if (suffix) --*suffix; /* 未写入的候选名留给下一项。 */
				(*failed)++;
			} else {
				ok = Sched_WriteTask(id ? &update : &insert, &task, id, false);
				if (ok) (*imported)++;
			}
		}
		xrtFree(copy);
	}
	sqlite3_finalize(find);
	sqlite3_finalize(insert);
	sqlite3_finalize(update);
	xrtMapDestroy(suffixes);
	return Sched_CommitChanges(ok, *imported > 0);
}

/* 先锁定写事务，运行中、系统托管或不存在的目标可跳过，其余任务一起提交。
 * 启用时只借用计算下次执行时间所需的字段，不加载脚本和自定义数据。 */
static bool Sched_ChangeTasks(int64 single, xvalue* ids, bool remove, bool enabled, str* message)
{
	sqlite3_stmt *row = NULL, *update = NULL;
	size_t count = ids && xrtValueType(ids) == XVALUE_ARRAY ? xrtValueCount(ids) : single > 0;
	size_t changed = 0;
	bool unchanged = false;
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
	if (!DB_BeginImmediate()) {
		*message = xrtStrDup("无法启动任务更新事务");
		return false;
	}
	int64 now = XAdmin_UnixNowUs();
	/* 重复启用不能推迟下一次触发或重试。停用仍须修复遗留的排队和重试状态。 */
#define SCHED_CHANGE_ROW(fields) "SELECT systemKey IS NOT NULL," fields " FROM sched_task WHERE id=? AND isDelete=0"
	const char* check = remove ? SCHED_CHANGE_ROW("isRunning OR runningCount>0") :
		enabled ? SCHED_CHANGE_ROW("enabled=1 AND (nextRunAt>0 OR isRunning OR runningCount>0 OR pendingRun=1)," SCHED_TIME_COLUMNS) :
		SCHED_CHANGE_ROW("enabled=0 AND nextRunAt=0 AND pendingRun=0 AND retryState=0");
#undef SCHED_CHANGE_ROW
	bool ok = sqlite3_prepare_v3(G_DB, check, -1, 0, &row, NULL) == SQLITE_OK &&
		sqlite3_prepare_v3(G_DB, sql, -1, 0, &update, NULL) == SQLITE_OK;
	for (size_t i = 0; ok && i < count; ++i) {
		int64 id = ids ? ValueArrayInt(ids, i) : single;
		if (id <= 0) continue;
		int64 next = 0;
		int rc = sqlite3_bind_int64(row, 1, id);
		if (rc == SQLITE_OK) rc = sqlite3_step(row);
		if (rc != SQLITE_ROW && rc != SQLITE_DONE) { ok = false; break; }
		if (rc == SQLITE_DONE || sqlite3_column_int(row, 0) || sqlite3_column_int(row, 1)) {
			if (rc == SQLITE_ROW) {
				if (sqlite3_column_int(row, 0)) reason = "此系统任务由全局配置管理，请在设置中调整";
				else if (remove) reason = "运行中的任务不能删除";
				else unchanged = true;
			}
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
	if (!Sched_CommitChanges(ok, changed > 0)) {
		*message = xrtStrDup("任务操作失败");
		return false;
	}
	if (ids) *message = xrtFormat("%s %lld 个任务，跳过 %lld 个", remove ? "已删除" : "已更新",
		(long long)changed, (long long)(count - changed));
	else *message = xrtStrDup(!changed && !unchanged ? reason : remove ? "任务已删除" : enabled ? "任务已启用" : "任务已停用");
	return changed > 0 || unchanged;
}

static bool Sched_CopyTask(int64 id, str* message, int64* taskId)
{
	sqlite3_stmt* stmt = NULL;
	bool ok = sqlite3_prepare_v2(G_DB,
		"INSERT INTO sched_task(name,enabled,scheduleType,execType,shellType,codeText,customText,cronExpr,onceAt,"
		"intervalValue,intervalUnit,startAt,timeoutSec,overlapPolicy,misfirePolicy,workDir,parallelLimit,"
		"retryCount,retryDelaySec,createTime,updateTime) "
		"SELECT name||' (copy)',0,scheduleType,execType,shellType,codeText,customText,cronExpr,onceAt,"
		"intervalValue,intervalUnit,startAt,timeoutSec,overlapPolicy,misfirePolicy,workDir,parallelLimit,"
		"retryCount,retryDelaySec,?1,?1 FROM sched_task WHERE id=?2 AND isDelete=0 AND systemKey IS NULL",
		-1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK && sqlite3_bind_int64(stmt, 2, id) == SQLITE_OK &&
		DB_BeginWrite() && DB_EndWrite(DB_Write(stmt, true));
	sqlite3_finalize(stmt);
	if (!ok && Sched_RejectManagedChange(id, message)) return false;
	if (ok) *taskId = sqlite3_last_insert_rowid(G_DB);
	*message = xrtStrDup(ok ? "任务已复制（停用状态）" : "任务不存在或复制失败");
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
#if defined(_WIN32) || defined(_WIN64)
		ValueSetText(body, "shellType", "cmd");
		ValueSetText(body, "codeText", "@echo sched example task ran\n");
#else
		ValueSetText(body, "shellType", "sh");
		ValueSetText(body, "codeText", "echo sched example task ran\n");
#endif
		ValueSetText(body, "scheduleType", "interval");
		ValueSetInt(body, "intervalValue", 60);
		ValueSetText(body, "intervalUnit", "second");
	}
	ok = Sched_SaveTaskRequest(body, false, outMessage, outTaskId);
	xrtValueRelease(body);
	return ok;
}

/* ---- 批量操作 / 导入 / 导出 / 日志 ---- */

static bool Sched_RunNowBatch(xvalue* ids, str* outMessage)
{
	int64 queued = 0, skipped = 0, failed = 0;
	if (!ids || xrtValueType(ids) != XVALUE_ARRAY || !ValueCount(ids)) {
		*outMessage = xrtStrDup("缺少任务 ID 列表");
		return false;
	}
	for (size_t i = 0; i < ValueCount(ids); ++i) {
		str message = NULL;
		if (Sched_RunNow(ValueArrayInt(ids, i), &message)) ++queued;
		else if (message && (strstr(message, "disabled") || strstr(message, "running"))) ++skipped;
		else ++failed;
		xrtFree(message);
	}
	*outMessage = xrtFormat("已触发 %lld，跳过 %lld，失败 %lld",
		(long long)queued, (long long)skipped, (long long)failed);
	return !failed && queued > 0;
}

/* ---- 初始化 / 卸载 ---- */

static bool Sched_EnsureStorage(void)
{
	if (sqlite3_exec(G_DB,
		"CREATE TABLE IF NOT EXISTS sched_task (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, enabled INTEGER DEFAULT 1, scheduleType TEXT NOT NULL, execType TEXT NOT NULL, shellType TEXT DEFAULT '', codeText TEXT DEFAULT '', customText TEXT DEFAULT '', cronExpr TEXT DEFAULT '', onceAt INTEGER DEFAULT 0, intervalValue INTEGER DEFAULT 0, intervalUnit TEXT DEFAULT '', startAt INTEGER DEFAULT 0, nextRunAt INTEGER DEFAULT 0, lastRunAt INTEGER DEFAULT 0, lastFinishAt INTEGER DEFAULT 0, timeoutSec INTEGER DEFAULT 300, overlapPolicy TEXT DEFAULT 'skip', misfirePolicy TEXT DEFAULT 'skip', workDir TEXT DEFAULT '', isRunning INTEGER DEFAULT 0, runningCount INTEGER DEFAULT 0, pendingRun INTEGER DEFAULT 0, parallelLimit INTEGER DEFAULT 0, retryCount INTEGER DEFAULT 0, retryDelaySec INTEGER DEFAULT 60, retryState INTEGER DEFAULT 0, lastStatus TEXT DEFAULT '', lastMessage TEXT DEFAULT '', lastExitCode INTEGER DEFAULT 0, createTime INTEGER DEFAULT 0, updateTime INTEGER DEFAULT 0, isDelete INTEGER DEFAULT 0);"
		"CREATE TABLE IF NOT EXISTS sched_run_log (id INTEGER PRIMARY KEY AUTOINCREMENT, taskId INTEGER DEFAULT 0, taskName TEXT DEFAULT '', triggerSource TEXT DEFAULT '', startTime INTEGER DEFAULT 0, finishTime INTEGER DEFAULT 0, durationMs INTEGER DEFAULT 0, status TEXT DEFAULT '', exitCode INTEGER DEFAULT 0, stdoutText TEXT DEFAULT '', stderrText TEXT DEFAULT '', message TEXT DEFAULT '');"
		"CREATE INDEX IF NOT EXISTS idx_sched_task_name ON sched_task(name,isDelete);"
		"CREATE INDEX IF NOT EXISTS idx_sched_task_due ON sched_task(enabled, isDelete, nextRunAt);"
		"CREATE INDEX IF NOT EXISTS idx_sched_task_pending ON sched_task(pendingRun, enabled, isDelete, nextRunAt) WHERE pendingRun=1;"
		"CREATE INDEX IF NOT EXISTS idx_sched_run_log_task ON sched_run_log(taskId, id);"
		/* 正常任务从 running 变为 success，全程无需维护此索引。 */
		"CREATE INDEX IF NOT EXISTS idx_sched_run_log_exception ON sched_run_log(status) "
		"WHERE status<>'success' AND status<>'running';"
		"CREATE INDEX IF NOT EXISTS idx_sched_run_log_time ON sched_run_log(startTime, status);", NULL, NULL, NULL) != SQLITE_OK) return false;
	if (sqlite3_table_column_metadata(G_DB, NULL, "sched_task", "configRevision", NULL, NULL, NULL, NULL, NULL) != SQLITE_OK &&
		sqlite3_exec(G_DB, "ALTER TABLE sched_task ADD COLUMN configRevision INTEGER NOT NULL DEFAULT 0", NULL, NULL, NULL) != SQLITE_OK) return false;
	if (sqlite3_table_column_metadata(G_DB, NULL, "sched_task", "systemKey", NULL, NULL, NULL, NULL, NULL) != SQLITE_OK &&
		sqlite3_exec(G_DB, "ALTER TABLE sched_task ADD COLUMN systemKey TEXT DEFAULT NULL", NULL, NULL, NULL) != SQLITE_OK) return false;
	if (sqlite3_exec(G_DB, "CREATE UNIQUE INDEX IF NOT EXISTS idx_sched_task_system ON sched_task(systemKey) WHERE systemKey IS NOT NULL",
		NULL, NULL, NULL) != SQLITE_OK) return false;
	/* 热重载时旧宿主仍在执行任务，完成状态由其工作线程写回。 */
	if (G_SchedHandoff) return true;

	/* 正常关机后只读检查。发生中断时再检查一次，避免触发器跳过更新却提交部分恢复。 */
#define SCHED_UNFINISHED "isRunning<>0 OR runningCount<>0 OR pendingRun<>0"
	sqlite3_stmt* check = XA_SQL("SELECT 1 FROM sched_run_log WHERE status='running' "
		"UNION ALL SELECT 1 FROM sched_task WHERE " SCHED_UNFINISHED " LIMIT 1");
	if (!check) return false;
	int rc = sqlite3_step(check);
	if (rc == SQLITE_ROW) {
		sqlite3_reset(check);
		if (sqlite3_exec(G_DB,
			"UPDATE sched_run_log SET status='interrupted',message='Service stopped before task completion' "
			"WHERE id IN (SELECT id FROM sched_run_log WHERE status='running');"
			"UPDATE sched_task SET isRunning=0,runningCount=0,pendingRun=0,lastStatus='interrupted',"
			"nextRunAt=CASE WHEN enabled=1 AND nextRunAt<=0 AND misfirePolicy='run_once' THEN 1 ELSE nextRunAt END,"
			"enabled=CASE WHEN scheduleType='once' AND nextRunAt<=0 AND misfirePolicy<>'run_once' THEN 0 ELSE enabled END "
			"WHERE " SCHED_UNFINISHED, NULL, NULL, NULL) == SQLITE_OK) rc = sqlite3_step(check);
	}
#undef SCHED_UNFINISHED
	sqlite3_finalize(check);
	return rc == SQLITE_DONE;
}

static bool Sched_Init(void)
{
	printf("        Sched_Init \n");
	G_SchedPath = AppDataPath("sched");
	G_SchedCachePath = G_SchedPath ? xrtPathJoin(G_SchedPath, "cache") : NULL;
	G_SchedXSPath = xrtPathExecutable();
	G_SchedLock = xrtMutexCreate();
	G_SchedCond = xrtCondCreate();
	return G_SchedLock && G_SchedCond && G_SchedXSPath && G_SchedCachePath && xrtDirCreateAll(G_SchedCachePath) &&
		DB_BeginWrite() && DB_EndWrite(Sched_EnsureStorage());
}

static bool Sched_Start(void)
{
	sqlite3* db = Sched_OpenStandaloneDB();
	if (!db) return false;
	if (!G_SchedHandoff) {
		xvalue* start = ValueObject();
		if (!start || !ValueSetInt(start, DBPath, XAdmin_UnixNowUs())) {
			xrtValueRelease(start);
			sqlite3_close(db);
			return false;
		}
		G_SchedHandoff = start;
	}
	G_SchedThread = xrtThreadCreate(Sched_ThreadProc, db, 0);
	if (!G_SchedThread) sqlite3_close(db);
	return G_SchedThread != NULL;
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
