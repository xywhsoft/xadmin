/* GLOB 中的问号须按字面量匹配。只索引配置挂载，等值查找后按 sort、rowid 取首项。 */
#define MENU_OPTION_PATH "/admin/view/option"
#define MENU_OPTION_HREF MENU_OPTION_PATH "?file="
#define MENU_OPTION_LINKS "isDelete=0 AND href GLOB '" MENU_OPTION_PATH "[?]file=*'"

static sqlite3_stmt *stmt_menu_all, *stmt_menu_get, *stmt_menu_add, *stmt_menu_put;
static sqlite3_stmt *stmt_menu_del, *stmt_menu_chk, *stmt_menu_tree, *stmt_menu_version;
static struct {
	int64 version[3];
	char* json;
	size_t size;
} menuCache;

/* 只接受沿未删除父节点能到达根的路径。移动时截断经过自身的路径，UNION 终止旧环。 */
#define MENU_PARENT_OK(exclude) "(?1=0 OR ?12 OR EXISTS(WITH RECURSIVE chain(id) AS (VALUES(?1) UNION " \
	"SELECT coalesce(m.parent,0) FROM menu m JOIN chain c ON m.id=c.id WHERE c.id>0 AND m.isDelete=0" exclude \
	") SELECT 1 FROM chain WHERE id=0))"

static bool Menu_CompileSQL(void)
{
#define MENU_ROW "SELECT id,parent,title,icon,type,openType,href,sort,visible,remark FROM menu WHERE isDelete=0"
	static const struct { sqlite3_stmt** stmt; const char* sql; } queries[] = {
		{&stmt_menu_all, MENU_ROW " ORDER BY sort,id"},
		{&stmt_menu_get, MENU_ROW " AND id=?"},
		{&stmt_menu_add, "INSERT INTO menu(parent,title,icon,type,openType,href,sort,visible,remark,createTime,updateTime,isDelete) "
			"SELECT ?,?,?,?,?,?,?,?,?,?,?,0 WHERE " MENU_PARENT_OK("")},
		{&stmt_menu_put, "UPDATE menu SET parent=?,title=?,icon=?,type=?,openType=?,href=?,sort=?,visible=?,remark=?,updateTime=? "
			"WHERE id=? AND isDelete=0 AND " MENU_PARENT_OK(" AND c.id<>?11")},
		{&stmt_menu_del, "UPDATE menu SET isDelete=1,updateTime=? WHERE id=? AND isDelete=0 "
			"AND NOT EXISTS(SELECT 1 FROM menu WHERE parent=?2 AND isDelete=0)"},
		{&stmt_menu_chk, "SELECT 1 FROM menu WHERE parent=? AND isDelete=0 LIMIT 1"},
		{&stmt_menu_tree, "SELECT id,parent,title,icon,type,openType,href FROM menu WHERE isDelete=0 AND visible=1 ORDER BY sort,id"}
	};
#undef MENU_ROW
#undef MENU_PARENT_OK
	for (size_t i = 0; i < sizeof(queries)/sizeof(*queries); ++i) {
		if (sqlite3_prepare_v3(G_DB, queries[i].sql, -1, SQL_PREPARE_DEFAULT, queries[i].stmt, NULL) != SQLITE_OK) {
			printf("[menu] %s: %s\n", queries[i].sql, sqlite3_errmsg(G_DB));
			return false;
		}
	}
	return true;
}

/* Each parent owns one ordered array. Only attach groups reachable from the
 * root, so hidden parents and disconnected cycles never enter the result. */
static void Menu_DropGroup(xbytesview key, ptr value, ptr context)
{
	(void)key; (void)context;
	xrtValueRelease(*(xvalue**)value);
}

static bool Menu_SetText(xvalue* row, const char* key, xstrview text, bool omitEmpty)
{
	return text.Data && ((omitEmpty && !text.Size) || ValueSetOwn(row, key, xrtValueString(text)));
}

static xvalue* Menu_BuildTree(void)
{
	xmap* groups = xrtMapCreate(sizeof(xvalue*));
	xarray pending = {0};
	xvalue* root = ValueArray();
	xvalue* home = ValueObject();
	bool ok = groups && root && home && xrtMapSetDrop(groups, Menu_DropGroup, NULL) &&
		xrtArrayInit(&pending, sizeof(xvalue*)) && xrtArrayPush(&pending, &root) &&
		ValueSetText(home, "id", "home") && ValueSetText(home, "title", "主页") &&
		ValueSetText(home, "icon", "layui-icon layui-icon-home") && ValueSetInt(home, "type", 1) &&
		ValueSetText(home, "openType", "_iframe") && ValueSetText(home, "href", "/admin/view/home");
	if (ok) ok = ValueArrayOwn(root, home);
	else xrtValueRelease(home);

	sqlite3_stmt* stmt = stmt_menu_tree;
	int rc = SQLITE_DONE;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64 parent = sqlite3_column_int64(stmt, 1);
		xvalue* items = root;
		if (parent) {
			bool added = false;
			xvalue** slot = xrtMapGetOrAdd(groups, KeyViewN((const char*)&parent, sizeof(parent)), &added);
			if (!slot) break;
			if (added) *slot = ValueArray();
			if (!(items = *slot)) break;
		}
		xvalue* row = ValueObject();
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
			Menu_SetText(row, "title", DB_TextOrEmpty(stmt, 2), false) &&
			Menu_SetText(row, "icon", DB_TextOrEmpty(stmt, 3), false) &&
			ValueSetInt(row, "type", sqlite3_column_int(stmt, 4)) &&
			Menu_SetText(row, "openType", DB_TextOrEmpty(stmt, 5), true) &&
			Menu_SetText(row, "href", DB_TextOrEmpty(stmt, 6), true);
		if (ok) ok = ValueArrayOwn(items, row);
		else xrtValueRelease(row);
	}
	sqlite3_reset(stmt);
	ok = ok && rc == SQLITE_DONE;
	for (size_t i = 0; ok && i < pending.Count; i++) {
		xvalue* items = ((xvalue**)pending.Data)[i];
		for (size_t j = i ? 0 : 1; ok && j < ValueCount(items); j++) {
			xvalue* row = xrtValueArrayGet(items, j);
			int64 id = ValueInt(row, "id");
			xvalue** children = xrtMapGet(groups, KeyViewN((const char*)&id, sizeof(id)));
			if (children) ok = xrtArrayPush(&pending, children) &&
				xrtValueObjectSetTake(row, xrtStrView("children"), children);
		}
	}
	xrtArrayUnit(&pending);
	xrtMapDestroy(groups);
	if (ok) return root;
	xrtValueRelease(root);
	return NULL;
}

typedef struct {
	int64 parent;
	const char *title, *icon;
	int type;
	const char *openType, *href;
	int sort, visible;
	const char* remark;
} MenuFields;

/* 查询、添加和修改共用前九个参数。字符串由调用方保留至语句重置。 */
static bool Menu_BindFields(sqlite3_stmt* stmt, const MenuFields* item)
{
	return sqlite3_bind_int64(stmt, 1, item->parent) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 2, item->title, -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 3, item->icon ? item->icon : "", -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 4, item->type) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 5, item->openType ? item->openType : "_component", -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 6, item->href ? item->href : "", -1, SQLITE_STATIC) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 7, item->sort) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 8, item->visible) == SQLITE_OK &&
		sqlite3_bind_text(stmt, 9, item->remark ? item->remark : "", -1, SQLITE_STATIC) == SQLITE_OK;
}

/* 配置链接和内置菜单沿用已有分组，允许分批恢复时父项尚未到位。手工选择的父项必须有效。 */
static int64 Menu_Save(int64 id, const MenuFields* item, bool inheritedParent)
{
	sqlite3_stmt* stmt = id ? stmt_menu_put : stmt_menu_add;
	int64 now = XAdmin_UnixNowUs();
	if (!Menu_BindFields(stmt, item) || sqlite3_bind_int64(stmt, 10, now) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 11, id ? id : now) != SQLITE_OK ||
		sqlite3_bind_int(stmt, 12, inheritedParent) != SQLITE_OK) {
		DB_ResetStatement(stmt);
		return 0;
	}
	if (!DB_Write(stmt, true)) return 0;
	return id ? id : sqlite3_last_insert_rowid(G_DB);
}

static int64 Menu_EnsureBuiltin(int64 parent, const char* title, const char* href, const char* icon, int sort, const char* remark)
{
	/* 旧版内容管理可能只有模型链接。已存在分组时优先保留分组 ID。 */
#define MENU_MATCH "SELECT id,parent IS ?1 AND title IS ?2 AND icon IS ?3 AND type IS ?4 AND openType IS ?5 " \
	"AND href IS ?6 AND sort IS ?7 AND visible IS ?8 AND remark IS ?9 FROM menu WHERE isDelete=0 AND "
	const char* lookup = parent
		? MENU_MATCH "href=?6 ORDER BY id LIMIT 1"
		: MENU_MATCH "(href='/admin/view/content' OR title IN ('内容管理','内容模型','Content Model')) "
			"ORDER BY (title=?2 AND type=0) DESC,id LIMIT 1";
#undef MENU_MATCH
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, lookup, -1, &stmt, NULL) != SQLITE_OK) return 0;
	MenuFields item = {parent, title, icon, parent ? 1 : 0, parent ? "_component" : "", href, sort, 1, remark};
	int rc = Menu_BindFields(stmt, &item) ? sqlite3_step(stmt) : SQLITE_ERROR;
	int64 id = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	bool current = rc == SQLITE_ROW && sqlite3_column_int(stmt, 1);
	sqlite3_finalize(stmt);
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) return 0;
	return current ? id : Menu_Save(id, &item, true);
}

static bool Menu_EnsureBuiltins(void)
{
	sqlite3_stmt* stmt = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT parent FROM menu WHERE isDelete=0 AND href='/admin/view/member/user' ORDER BY id LIMIT 1",
		-1, &stmt, NULL) != SQLITE_OK) return false;
	int rc = sqlite3_step(stmt);
	int64 parent = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
	sqlite3_finalize(stmt);
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
#if XADMIN_WITH_SMTP
	/* 邮件任务沿用已有菜单的分组、标题和可见性。 */
	if (sqlite3_prepare_v2(G_DB, "SELECT 1 FROM menu WHERE isDelete=0 AND href='/admin/view/member/mail' LIMIT 1",
		-1, &stmt, NULL) != SQLITE_OK) return false;
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	if (rc == SQLITE_DONE) {
		const MenuFields mail = {0, "邮件任务", "layui-icon layui-icon-email", 1, "_iframe",
			"/admin/view/member/mail", 401700, 1, "前台用户邮件任务与发送记录"};
		if (!Menu_Save(0, &mail, true)) return false;
	} else if (rc != SQLITE_ROW) return false;
#endif
	if (parent > 0 && !Menu_EnsureBuiltin(parent, "站内信管理", "/admin/view/member/notify",
		"layui-icon layui-icon-notice", 401600, "前台用户站内信发送与查看")) return false;

	int64 menuId = Menu_EnsureBuiltin(0, "内容管理", "", "layui-icon layui-icon-template-1", 540100, "内容管理与能力包系统");
#define MENU_LEGACY " WHERE isDelete=0 AND type=0 AND title IN ('内容模型','Content Model')"
	if (!menuId || sqlite3_prepare_v2(G_DB, "SELECT count(*) FROM menu" MENU_LEGACY, -1, &stmt, NULL) != SQLITE_OK) return false;
	int64 legacy = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
	sqlite3_finalize(stmt);
	if (legacy < 0) return false;
	if (legacy) {
		if (sqlite3_prepare_v2(G_DB, "UPDATE menu SET isDelete=1,updateTime=?" MENU_LEGACY, -1, &stmt, NULL) != SQLITE_OK) return false;
		bool ok = sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs()) == SQLITE_OK &&
			DB_Write(stmt, true) && sqlite3_changes64(G_DB) == legacy;
		sqlite3_finalize(stmt);
		if (!ok) return false;
	}
#undef MENU_LEGACY
	return Menu_EnsureBuiltin(menuId, "独立页面", "/admin/view/content/page", "layui-icon layui-icon-template", 540105, "独立页面管理")
		&& Menu_EnsureBuiltin(menuId, "模型管理", "/admin/view/content", "layui-icon layui-icon-list", 540110, "内容模型管理")
		&& Menu_EnsureBuiltin(menuId, "能力包商店", "/admin/view/content/pack-store", "layui-icon layui-icon-cart", 540120, "能力包商店")
		&& Menu_EnsureBuiltin(menuId, "能力包管理", "/admin/view/content/packs", "layui-icon layui-icon-component", 540130, "本机能力包管理");
}

// 初始化菜单模块
static bool Menu_Init(void)
{
	printf("        Menu_Init \n");
	if (sqlite3_exec(G_DB, "CREATE INDEX IF NOT EXISTS idx_menu_option ON menu(href,sort) WHERE " MENU_OPTION_LINKS,
		NULL, NULL, NULL) != SQLITE_OK) printf("[menu] option index: %s\n", sqlite3_errmsg(G_DB));
	/* 分别检测本连接的数据写入、其他连接的提交及表结构变化。
	 * 版本查询不可用时仍逐次构建菜单。 */
	sqlite3_prepare_v2(G_DB, "SELECT total_changes(),data_version,schema_version "
		"FROM pragma_data_version,pragma_schema_version", -1, &stmt_menu_version, NULL);
	return Menu_CompileSQL();
}



// 卸载菜单模块
void Menu_Unit()
{
	printf("        Menu_Unit \n");
	sqlite3_finalize(stmt_menu_all);
	sqlite3_finalize(stmt_menu_get);
	sqlite3_finalize(stmt_menu_add);
	sqlite3_finalize(stmt_menu_put);
	sqlite3_finalize(stmt_menu_del);
	sqlite3_finalize(stmt_menu_chk);
	sqlite3_finalize(stmt_menu_tree);
	sqlite3_finalize(stmt_menu_version);
	xrtFree(menuCache.json);
	menuCache.json = NULL;
}
