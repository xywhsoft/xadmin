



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

	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, parent, title, icon, type, openType, href, sort FROM menu WHERE isDelete = 0 AND visible = 1 ORDER BY sort ASC, id ASC", -1, SQL_PREPARE_DEFAULT, &stmt_menu_tree, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Menu_CompileSQL [stmt_menu_tree] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	return true;
}



// 构建菜单树（递归）
void Menu_BuildTree_Recursive(xvalue* arrResult, xvalue* arrAll, int iParentID)
{
	uint32 iCount = ValueCount(arrAll);

	for ( uint32 i = 0; i < iCount; i++ ) {
		xvalue* tblItem = xrtValueArrayGet(arrAll, i);
		int iItemParent = ValueInt(tblItem, "parent");

		if ( iItemParent == iParentID ) {
			xvalue* tblMenu = ValueObject();

			int iID = ValueInt(tblItem, "id");
			ValueSetInt(tblMenu, "id", iID);
			ValueSetText(tblMenu, "title", ValueText(tblItem, "title"));

			// 确保 icon 字段始终输出，即使为空
			str sIcon = ValueText(tblItem, "icon");
			ValueSetText(tblMenu, "icon", sIcon ? (ptr)sIcon : (str)"");

			ValueSetInt(tblMenu, "type", ValueInt(tblItem, "type"));

			str sOpenType = ValueText(tblItem, "openType");
			if ( sOpenType && (strlen(sOpenType) > 0) ) {
				ValueSetText(tblMenu, "openType", sOpenType);
			}

			str sHref = ValueText(tblItem, "href");
			if ( sHref && (strlen(sHref) > 0) ) {
				ValueSetText(tblMenu, "href", sHref);
			}

			xvalue* arrChildren = ValueArray();
			Menu_BuildTree_Recursive(arrChildren, arrAll, iID);

			if ( ValueCount(arrChildren) > 0 ) {
				ValueSetOwn(tblMenu, "children", arrChildren);
			} else {
				xrtValueRelease(arrChildren);
			}

			ValueArrayOwn(arrResult, tblMenu);
		}
	}
}



// 构建菜单树（入口函数，只返回可见且启用的菜单）
xvalue* Menu_BuildTree()
{
	xvalue* arrAll = ValueArray();

	while ( sqlite3_step(stmt_menu_tree) == SQLITE_ROW ) {
		xvalue* tblRow = ValueObject();
		ValueSetInt(tblRow, "id", sqlite3_column_int(stmt_menu_tree, 0));
		ValueSetInt(tblRow, "parent", sqlite3_column_int(stmt_menu_tree, 1));
		ValueSetText(tblRow, "title", (char*)sqlite3_column_text(stmt_menu_tree, 2));

		str sIcon = (str)sqlite3_column_text(stmt_menu_tree, 3);
		ValueSetText(tblRow, "icon", sIcon ? sIcon : (str)"");

		ValueSetInt(tblRow, "type", sqlite3_column_int(stmt_menu_tree, 4));
		ValueSetText(tblRow, "openType", (char*)sqlite3_column_text(stmt_menu_tree, 5));
		ValueSetText(tblRow, "href", (char*)sqlite3_column_text(stmt_menu_tree, 6));
		ValueSetInt(tblRow, "sort", sqlite3_column_int(stmt_menu_tree, 7));
		ValueArrayOwn(arrAll, tblRow);
	}
	sqlite3_reset(stmt_menu_tree);

	xvalue* arrResult = ValueArray();

	xvalue* tblHome = ValueObject();
	ValueSetText(tblHome, "id", "home");
	ValueSetText(tblHome, "title", "主页");
	ValueSetText(tblHome, "icon", "layui-icon layui-icon-home");
	ValueSetInt(tblHome, "type", 1);
	ValueSetText(tblHome, "openType", "_iframe");
	ValueSetText(tblHome, "href", "/admin/view/home");
	ValueArrayOwn(arrResult, tblHome);

	Menu_BuildTree_Recursive(arrResult, arrAll, 0);

	xrtValueRelease(arrAll);
	return arrResult;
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
