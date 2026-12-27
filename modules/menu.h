



// 菜单管理预编译 SQL 语句句柄
sqlite3_stmt* stmt_menu_all = NULL;
sqlite3_stmt* stmt_menu_get = NULL;
sqlite3_stmt* stmt_menu_add = NULL;
sqlite3_stmt* stmt_menu_put = NULL;
sqlite3_stmt* stmt_menu_del = NULL;
sqlite3_stmt* stmt_menu_chk = NULL;
static sqlite3_stmt* stmt_menu_cycle = NULL;
sqlite3_stmt* stmt_menu_tree = NULL;



// 预编译菜单管理 SQL 语句
static bool Menu_CompileSQL(void)
{
	int iRet = sqlite3_prepare_v3(G_DB, "SELECT id, parent, title, icon, type, openType, href, sort, visible, remark, createTime, updateTime FROM menu WHERE isDelete = 0 ORDER BY sort ASC, id ASC", -1, SQL_PREPARE_DEFAULT, &stmt_menu_all, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_all] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, parent, title, icon, type, openType, href, sort, visible, remark, createTime, updateTime FROM menu WHERE id = ?", -1, SQL_PREPARE_DEFAULT, &stmt_menu_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO menu (parent, title, icon, type, openType, href, sort, visible, remark, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0)", -1, SQL_PREPARE_DEFAULT, &stmt_menu_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

	iRet = sqlite3_prepare_v3(G_DB, "UPDATE menu SET parent = ?, title = ?, icon = ?, type = ?, openType = ?, href = ?, sort = ?, visible = ?, remark = ?, updateTime = ? WHERE id = ?", -1, SQL_PREPARE_DEFAULT, &stmt_menu_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

	iRet = sqlite3_prepare_v3(G_DB, "UPDATE menu SET isDelete = 1, updateTime = ? WHERE id = ?", -1, SQL_PREPARE_DEFAULT, &stmt_menu_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

	iRet = sqlite3_prepare_v3(G_DB, "SELECT 1 FROM menu WHERE parent=? AND isDelete=0 LIMIT 1", -1, SQL_PREPARE_DEFAULT, &stmt_menu_chk, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_chk] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

	/* UNION 对访问过的 ID 去重，旧数据中存在环时也能终止。 */
	if (sqlite3_prepare_v3(G_DB, "WITH RECURSIVE chain(id) AS (VALUES(?1) UNION "
		"SELECT m.parent FROM menu m JOIN chain c ON m.id=c.id WHERE m.parent>0) "
		"SELECT 1 FROM chain WHERE id=?2 LIMIT 1", -1, SQL_PREPARE_DEFAULT, &stmt_menu_cycle, NULL) != SQLITE_OK)
		return false;

	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, parent, title, icon, type, openType, href FROM menu WHERE isDelete = 0 AND visible = 1 ORDER BY sort ASC, id ASC", -1, SQL_PREPARE_DEFAULT, &stmt_menu_tree, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_tree] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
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
		const char* open = (const char*)sqlite3_column_text(stmt, 5);
		const char* href = (const char*)sqlite3_column_text(stmt, 6);
		ok = row && ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) &&
			ValueSetText(row, "title", (const char*)sqlite3_column_text(stmt, 2)) &&
			ValueSetText(row, "icon", (const char*)sqlite3_column_text(stmt, 3)) &&
			ValueSetInt(row, "type", sqlite3_column_int(stmt, 4)) &&
			(!open || !*open || ValueSetText(row, "openType", open)) &&
			(!href || !*href || ValueSetText(row, "href", href));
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

static int64 Menu_Save(int64 id, const MenuFields* item)
{
	sqlite3_stmt* stmt = id ? stmt_menu_put : stmt_menu_add;
	int64 now = XAdmin_UnixNowUs();
	if (!Menu_BindFields(stmt, item) || sqlite3_bind_int64(stmt, 10, now) != SQLITE_OK ||
		sqlite3_bind_int64(stmt, 11, id ? id : now) != SQLITE_OK) {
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
	return current ? id : Menu_Save(id, &item);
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
		if (!Menu_Save(0, &mail)) return false;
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
	sqlite3_finalize(stmt_menu_cycle);
	sqlite3_finalize(stmt_menu_tree);
}
