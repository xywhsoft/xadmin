



// 菜单管理预编译 SQL 语句句柄
sqlite3_stmt* stmt_menu_all = NULL;
sqlite3_stmt* stmt_menu_get = NULL;
sqlite3_stmt* stmt_menu_add = NULL;
sqlite3_stmt* stmt_menu_put = NULL;
sqlite3_stmt* stmt_menu_del = NULL;
sqlite3_stmt* stmt_menu_chk = NULL;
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

	iRet = sqlite3_prepare_v3(G_DB, "SELECT COUNT(*) as cnt FROM menu WHERE parent = ? AND isDelete = 0", -1, SQL_PREPARE_DEFAULT, &stmt_menu_chk, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_chk] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}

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

// 检查菜单是否有子菜单
int Menu_HasChildren(int iID)
{
	sqlite3_bind_int(stmt_menu_chk, 1, iID);
	int iCount = 0;
	if ( sqlite3_step(stmt_menu_chk) == SQLITE_ROW ) {
		iCount = sqlite3_column_int(stmt_menu_chk, 0);
	}
	sqlite3_reset(stmt_menu_chk);
	return iCount;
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
	sqlite3_finalize(stmt_menu_tree);
}
