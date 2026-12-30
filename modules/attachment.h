/* 附件存储核心：路径布局 data/uploads/<model>/<YYYY>/<MM>/<xid>.<ext>、
 * MIME 映射、防盗链白名单、扩展名/配额检查与附件/订单表操作。
 * 时间列已由 DB_MigrateTimeUnits 换算微秒；新写入一律 XAdmin_UnixNowUs()。 */

static char* AttachmentPath;

/* ---- MIME 类型映射 ---- */

typedef struct {
	const char* ext;
	const char* mime;
	int isInline;  /* 1=inline 显示, 0=attachment 下载 */
} AttachmentMime;

static const AttachmentMime G_AttachmentMimeTable[] = {
	{"jpg",  "image/jpeg", 1},
	{"jpeg", "image/jpeg", 1},
	{"png",  "image/png", 1},
	{"gif",  "image/gif", 1},
	{"webp", "image/webp", 1},
	{"bmp",  "image/bmp", 1},
	{"svg",  "image/svg+xml", 1},
	{"ico",  "image/x-icon", 1},
	{"txt",  "text/plain; charset=utf-8", 1},
	{"html", "text/html; charset=utf-8", 1},
	{"htm",  "text/html; charset=utf-8", 1},
	{"css",  "text/css; charset=utf-8", 1},
	{"js",   "application/javascript; charset=utf-8", 1},
	{"json", "application/json; charset=utf-8", 1},
	{"xml",  "application/xml; charset=utf-8", 1},
	{"md",   "text/markdown; charset=utf-8", 1},
	{"pdf",  "application/pdf", 1},
	{"mp4",  "video/mp4", 1},
	{"webm", "video/webm", 1},
	{"ogg",  "video/ogg", 1},
	{"mp3",  "audio/mpeg", 1},
	{"wav",  "audio/wav", 1},
	{"flac", "audio/flac", 1},
	{"zip",  "application/zip", 0},
	{"rar",  "application/x-rar-compressed", 0},
	{"7z",   "application/x-7z-compressed", 0},
	{"tar",  "application/x-tar", 0},
	{"gz",   "application/gzip", 0},
	{"doc",  "application/msword", 0},
	{"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document", 0},
	{"xls",  "application/vnd.ms-excel", 0},
	{"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", 0},
	{"ppt",  "application/vnd.ms-powerpoint", 0},
	{"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation", 0},
	{NULL, NULL, 0}
};

static const AttachmentMime* Attachment_GetMime(const char* ext)
{
	int i;
	if (!ext) return NULL;
	for (i = 0; G_AttachmentMimeTable[i].ext; i++)
		if (xrtStrCaseCompare(xrtStrView(ext), xrtStrView(G_AttachmentMimeTable[i].ext)) == 0)
			return &G_AttachmentMimeTable[i];
	return NULL;
}

/* ---- 防盗链白名单 ---- */

static xmap* G_HotlinkExact;
static xmap* G_HotlinkSuffix;

static void Attachment_LoadHotlinkWhitelist(void)
{
	xvalue* cfg;
	str whitelist;

	if (G_HotlinkExact) xrtMapDestroy(G_HotlinkExact);
	if (G_HotlinkSuffix) xrtMapDestroy(G_HotlinkSuffix);
	G_HotlinkExact = xrtMapCreate(0);
	G_HotlinkSuffix = xrtMapCreate(0);

	cfg = ValueGet(G_Option, "attachment");
	if (!cfg) return;
	whitelist = ValueText(cfg, "hotlinkWhitelist");
	if (!whitelist || !whitelist[0]) return;
	{
		char* copy = xrtStrDup(whitelist);
		char* line = copy;
		while (line) {
			char* next = strpbrk(line, "\r\n");
			char* p;
			size_t len;
			if (next) *next++ = '\0';
			p = line;
			while (*p == ' ' || *p == '\t') p++;
			len = strlen(p);
			while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) p[--len] = '\0';
			if (len > 0) {
				if (p[0] == '*' && p[1] == '.')
					xrtMapGetOrAdd(G_HotlinkSuffix, KeyViewN(p + 1, len - 1), NULL);
				else
					xrtMapGetOrAdd(G_HotlinkExact, KeyViewN(p, len), NULL);
			}
			line = next;
		}
		xrtFree(copy);
	}
}

static bool Attachment_CheckHotlinkWhitelist(const char* host, size_t len)
{
	const char* p;

	if (!host || len == 0) return false;
	if (xrtMapGet(G_HotlinkExact, KeyViewN(host, len))) return true;
	for (p = host; (p = strchr(p, '.')) != NULL; p++) {
		if (xrtMapGet(G_HotlinkSuffix, KeyViewN(p, len - (size_t)(p - host)))) return true;
	}
	return false;
}

static bool Attachment_CheckHotlink(XS_RequestObject objReq, bool allowHotlink)
{
	const char* referer;
	const char* host;
	const char* p;
	const char* pEnd;
	size_t hostLen;

	if (allowHotlink) return true;
	referer = XAdmin_PluginReqHeader(objReq, "Referer");
	if (!referer || !referer[0]) return true;   /* 直达访问放行 */
	p = strstr(referer, "://");
	p = p ? p + 3 : referer;
	pEnd = p;
	while (*pEnd && *pEnd != '/' && *pEnd != ':' && *pEnd != '?') pEnd++;
	hostLen = (size_t)(pEnd - p);
	host = p;
	if (!hostLen) return false;
	if ((hostLen == 9 && strncmp(host, "localhost", 9) == 0) ||
	    (hostLen == 9 && strncmp(host, "127.0.0.1", 9) == 0))
		return true;
	return Attachment_CheckHotlinkWhitelist(host, hostLen);
}

/* ---- 上传约束 ---- */

static bool Attachment_IsExtAllowed(const char* ext)
{
	xvalue* cfg = ValueGet(G_Option, "attachment");
	str allowed;
	char* copy;
	char* token;
	bool found = false;

	if (!ext) return false;
	if (!cfg) return true;
	allowed = ValueText(cfg, "allowedExts");
	if (!allowed || !allowed[0]) return true;
	copy = xrtStrDup(allowed);
	token = copy;
	while (token) {
		char* next = strchr(token, ',');
		if (next) *next++ = '\0';
		while (*token == ' ') token++;
		if (xrtStrCaseCompare(xrtStrView(token), xrtStrView(ext)) == 0) {
			found = true;
			break;
		}
		token = next;
	}
	xrtFree(copy);
	return found;
}

static int64 Attachment_ByteLimit(const char* key)
{
	xvalue* cfg = ValueGet(G_Option, "attachment");
	int64 mb = cfg ? ValueInt(cfg, key) : 0;
	if (mb <= 0) return 0;
	return mb > INT64_MAX / 1048576 ? INT64_MAX : mb * 1048576;
}

/* ---- 存储路径 ---- */

static char* Attachment_GeneratePath(const char* modelName, const char* xid, const char* ext)
{
	xdatetime date;
	const char* subDir = (modelName && modelName[0]) ? modelName : "global";

	if (!xrtTimeLocal(xrtNow(), &date)) return NULL;
	return xrtFormat("%s/%d/%d/%s.%s", subDir, (int)date.Year, (int)date.Month, xid, ext);
}

static bool Attachment_EnsureDir(const char* full)
{
	char* dir = xrtPathParent(full);
	bool ok = dir && xrtDirCreateAll(dir);
	xrtFree(dir);
	return ok;
}

/* ---- 数据库操作 ---- */

static sqlite3_stmt* stmt_attachment_add;
static sqlite3_stmt* stmt_attachment_get;
static sqlite3_stmt* stmt_attachment_check_order;
static sqlite3_stmt* stmt_attachment_add_order;
static sqlite3_stmt* stmt_attachment_update_sales;
static sqlite3_stmt* stmt_attachment_update_downloads;
static sqlite3_stmt* stmt_attachment_user_usage;
static sqlite3_stmt* stmt_attachment_stats;

#define ATTACHMENT_COLUMNS "xid, filename, ext, mime, size, modelName, recordId, uploaderId, uploaderType, " \
	"allowHotlink, accessType, accessLevel, price, priceType, salesCount, downloadCount, createTime"

/* A successful lookup borrows xid until the caller resets the row. */
static sqlite3_stmt* Attachment_Find(const char* xid)
{
	sqlite3_stmt* stmt = stmt_attachment_get;
	if (stmt && sqlite3_bind_text(stmt, 1, xid, -1, SQLITE_STATIC) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
		return stmt;
	DB_ResetStatement(stmt);
	return NULL;
}

static bool Attachment_Add(const char* xid, const char* filename, const char* ext, const char* mime,
	int64 size, const char* path, const char* modelName, int64 recordId,
	int64 uploaderId, int uploaderType, int allowHotlink, int accessType,
	int accessLevel, int64 price, int priceType)
{
	sqlite3_stmt* stmt = stmt_attachment_add;
	if (!stmt ||
		sqlite3_bind_text(stmt, 1, xid, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 2, filename, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 3, ext, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 4, mime, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 5, size) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 6, path, -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_text(stmt, 7, modelName ? modelName : "", -1, SQLITE_STATIC) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 8, recordId) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 9, uploaderId) != SQLITE_OK ||
		sqlite3_bind_int(stmt, 10, uploaderType) != SQLITE_OK ||
		sqlite3_bind_int(stmt, 11, allowHotlink) != SQLITE_OK ||
		sqlite3_bind_int(stmt, 12, accessType) != SQLITE_OK ||
		sqlite3_bind_int(stmt, 13, accessLevel) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 14, price) != SQLITE_OK ||
		sqlite3_bind_int(stmt, 15, priceType) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 16, XAdmin_UnixNowUs()) != SQLITE_OK) {
		DB_ResetStatement(stmt);
		return false;
	}
	return DB_Write(stmt, true);
}

/* Only SQLITE_DONE confirms the order is absent. */
static int Attachment_ProbeOrder(const char* xid, int64 memberId)
{
	sqlite3_stmt* stmt = stmt_attachment_check_order;
	int rc = stmt && sqlite3_bind_text(stmt, 1, xid, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 2, memberId) == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
	DB_ResetStatement(stmt);
	return rc;
}

static bool Attachment_AddOrder(const char* xid, int64 memberId, int64 price, int priceType,
	int64 sellerId, int64 sellerIncome)
{
	sqlite3_bind_text(stmt_attachment_add_order, 1, xid, -1, NULL);
	sqlite3_bind_int64(stmt_attachment_add_order, 2, memberId);
	sqlite3_bind_int64(stmt_attachment_add_order, 3, price);
	sqlite3_bind_int(stmt_attachment_add_order, 4, priceType);
	sqlite3_bind_int64(stmt_attachment_add_order, 5, sellerId);
	sqlite3_bind_int64(stmt_attachment_add_order, 6, sellerIncome);
	sqlite3_bind_int64(stmt_attachment_add_order, 7, XAdmin_UnixNowUs());
	return DB_Write(stmt_attachment_add_order, true);
}

static bool Attachment_UpdateSales(const char* xid)
{
	sqlite3_bind_text(stmt_attachment_update_sales, 1, xid, -1, NULL);
	return DB_Write(stmt_attachment_update_sales, true);
}

static void Attachment_UpdateDownloadCount(const char* xid)
{
	sqlite3_stmt* stmt = stmt_attachment_update_downloads;
	if (stmt && sqlite3_bind_text(stmt, 1, xid, -1, SQLITE_STATIC) == SQLITE_OK) DB_Write(stmt, true);
	else DB_ResetStatement(stmt);
}

static int64 Attachment_GetUserUsage(int64 uploaderId, int uploaderType)
{
	sqlite3_stmt* stmt = stmt_attachment_user_usage;
	int64 usage = -1;
	if (stmt && sqlite3_bind_int64(stmt, 1, uploaderId) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 2, uploaderType) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
		usage = sqlite3_column_int64(stmt, 0);
	DB_ResetStatement(stmt);
	return usage;
}

void Attachment_Init(void)
{
	printf("        Attachment_Init \n");
	AttachmentPath = AppDataPath("uploads");
	xrtDirCreateAll(AttachmentPath);
	Attachment_LoadHotlinkWhitelist();

	if (sqlite3_exec(G_DB,
		"CREATE INDEX IF NOT EXISTS idx_attachment_recent ON attachment(createTime DESC, accessType) WHERE isDelete=0;"
		/* 会员列表按时间、rowid 排序。配额单独覆盖 size，避免持写锁逐条回表。 */
		"CREATE INDEX IF NOT EXISTS idx_attachment_uploader ON attachment(uploaderId, uploaderType, isDelete, createTime DESC);"
		"CREATE INDEX IF NOT EXISTS idx_attachment_usage ON attachment(uploaderId,uploaderType,size) WHERE isDelete=0;"
		/* 已购列表依赖同一会员下的 rowid 顺序。单件查询单独按两列定位，兼容历史重复订单。 */
		"CREATE INDEX IF NOT EXISTS idx_attachment_order_member ON attachmentOrder(memberId);"
		"CREATE INDEX IF NOT EXISTS idx_attachment_order_item ON attachmentOrder(attachmentXid,memberId);"
		/* 常量键让有效附件按 rowid 排列，文件名搜索计数不必按上传者顺序随机回表。 */
		"CREATE INDEX IF NOT EXISTS idx_attachment_active ON attachment(1) WHERE isDelete=0;"
		"CREATE INDEX IF NOT EXISTS idx_attachment_groups ON attachment(modelName,ext,size) WHERE isDelete=0;",
		NULL, NULL, NULL) != SQLITE_OK) printf("[attachment] could not prepare list indexes\n");

	sqlite3_prepare_v3(G_DB,
		"INSERT INTO attachment (xid, filename, ext, mime, size, path, modelName, recordId, "
		"uploaderId, uploaderType, allowHotlink, accessType, accessLevel, price, priceType, createTime) "
		"VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
		-1, 0, &stmt_attachment_add, NULL);
	sqlite3_prepare_v3(G_DB,
		"SELECT " ATTACHMENT_COLUMNS ", path, remark "
		"FROM attachment WHERE xid = ? AND isDelete = 0",
		-1, 0, &stmt_attachment_get, NULL);
	sqlite3_prepare_v3(G_DB,
		"SELECT 1 FROM attachmentOrder WHERE attachmentXid = ? AND memberId = ?",
		-1, 0, &stmt_attachment_check_order, NULL);
	sqlite3_prepare_v3(G_DB,
		"INSERT INTO attachmentOrder (attachmentXid, memberId, price, priceType, sellerId, sellerIncome, createTime) "
		"VALUES (?, ?, ?, ?, ?, ?, ?)",
		-1, 0, &stmt_attachment_add_order, NULL);
	sqlite3_prepare_v3(G_DB,
		"UPDATE attachment SET salesCount = salesCount + 1 WHERE xid = ?",
		-1, 0, &stmt_attachment_update_sales, NULL);
	sqlite3_prepare_v3(G_DB,
		"UPDATE attachment SET downloadCount = downloadCount + 1 WHERE xid = ?",
		-1, 0, &stmt_attachment_update_downloads, NULL);
	sqlite3_prepare_v3(G_DB,
		"SELECT COALESCE(SUM(size), 0) FROM attachment WHERE uploaderId = ? AND uploaderType = ? AND isDelete = 0",
		-1, 0, &stmt_attachment_user_usage, NULL);
	sqlite3_prepare_v3(G_DB,
		"SELECT modelName,COUNT(*),COALESCE(SUM(size),0),0 FROM attachment WHERE isDelete=0 GROUP BY modelName "
		"UNION ALL SELECT *,1 FROM (SELECT ext,COUNT(*),COALESCE(SUM(size),0) FROM attachment "
		"WHERE isDelete=0 GROUP BY ext ORDER BY SUM(size) DESC)", -1, 0, &stmt_attachment_stats, NULL);

}

void Attachment_Unit(void)
{
	printf("        Attachment_Unit \n");
	if (AttachmentPath) { xrtFree(AttachmentPath); AttachmentPath = NULL; }
	if (G_HotlinkExact) { xrtMapDestroy(G_HotlinkExact); G_HotlinkExact = NULL; }
	if (G_HotlinkSuffix) { xrtMapDestroy(G_HotlinkSuffix); G_HotlinkSuffix = NULL; }
	if (stmt_attachment_add) sqlite3_finalize(stmt_attachment_add);
	if (stmt_attachment_get) sqlite3_finalize(stmt_attachment_get);
	if (stmt_attachment_check_order) sqlite3_finalize(stmt_attachment_check_order);
	if (stmt_attachment_add_order) sqlite3_finalize(stmt_attachment_add_order);
	if (stmt_attachment_update_sales) sqlite3_finalize(stmt_attachment_update_sales);
	sqlite3_finalize(stmt_attachment_update_downloads);
	if (stmt_attachment_user_usage) sqlite3_finalize(stmt_attachment_user_usage);
	sqlite3_finalize(stmt_attachment_stats);
}
