static DBList authUsers, authRoles, authGroups, authPermissions, authUris;
static sqlite3_stmt *authPluginTotal, *authPluginMatching;

#define AUTH_URI_COLUMNS "id, authID, uri, isBackend, needAuth, needLog, keepActive, isPersistent"
#define AUTH_URI_SELECT "SELECT " AUTH_URI_COLUMNS " FROM uris"

static bool Auth_CompileSQL(void)
{
	int iRet;
	if (sqlite3_exec(G_DB,
		"CREATE INDEX IF NOT EXISTS idx_user_role ON user(role,isDelete);"
		"CREATE INDEX IF NOT EXISTS idx_auth_group ON auth(groupID,isDelete);"
		"CREATE INDEX IF NOT EXISTS idx_auth_sort ON auth(sort);"
		"CREATE INDEX IF NOT EXISTS idx_uris_sort ON uris(sort);"
		"CREATE INDEX IF NOT EXISTS idx_uris_plugin ON uris(plugin_xid);",
		NULL, NULL, NULL) != SQLITE_OK)
		printf("[auth] list indexes: %s\n", sqlite3_errmsg(G_DB));

	if (!DB_PrepareList(&authUsers,
		"u.id,u.user,u.role,u.authLevel,u.createTime,u.updateTime,(SELECT name FROM role WHERE id=u.role)",
		"user u WHERE u.isDelete=0", " AND u.user LIKE ?1", "u.id")) return false;
	if (!DB_PrepareList(&authRoles,
		"r.id,r.name,r.desc,r.authList,r.authLevel,r.createTime,r.updateTime,"
		"CASE WHEN json_valid(r.authList) THEN json_array_length(r.authList) ELSE 0 END,"
		"(SELECT count(*) FROM user u WHERE u.role=r.id AND u.isDelete=0)",
		"role r WHERE r.isDelete=0", " AND (r.name LIKE ?1 OR r.desc LIKE ?1)", "r.id")) return false;
	if (!DB_PrepareList(&authGroups,
		"g.id,g.name,g.desc,g.sort,g.createTime,g.updateTime,"
		"(SELECT count(*) FROM auth a WHERE a.groupID=g.id AND a.isDelete=0)",
		"authGroup g WHERE g.isDelete=0", " AND (g.name LIKE ?1 OR g.desc LIKE ?1)", "g.sort,g.id")) return false;
	if (!DB_PrepareList(&authPermissions,
		"a.id,a.groupID,a.name,a.desc,a.sort,a.createTime,a.updateTime,g.name",
		"auth a JOIN authGroup g ON g.id=a.groupID WHERE a.isDelete=0",
		" AND (a.name LIKE ?1 OR a.desc LIKE ?1)", "a.sort,a.id")) return false;
	const char* uriSearch = " AND (u.uri LIKE ?2 OR u.desc LIKE ?2 OR u.namespace LIKE ?2 OR u.plugin_xid LIKE ?2)";
	if (!DB_PrepareList(&authUris,
		"u.id,u.authID,u.uri,u.desc,u.isBackend,u.needAuth,u.needLog,u.keepActive,u.sort,u.createTime,u.updateTime,"
		"(SELECT name FROM auth WHERE id=u.authID),(SELECT name FROM memberAuth WHERE id=u.authID),"
		"u.isPersistent,u.namespace,u.plugin_xid,u.plugin_generation,u.routeActive",
		"uris u WHERE CASE ?1 WHEN '__all__' THEN 1 WHEN '__core__' THEN (u.plugin_xid IS NULL OR u.plugin_xid='') "
		"ELSE u.plugin_xid=?1 END", uriSearch, "u.sort,u.id")) return false;
	/* Count one plugin via idx_uris_plugin. Keep ordered pages on the sort
	 * index so a plugin owning most routes does not need a temporary sort. */
	const char* onePlugin = "uris u WHERE u.plugin_xid=?1";
	authPluginTotal = DB_PageSQL("COUNT(*)", onePlugin, "", NULL, SQL_PREPARE_DEFAULT);
	authPluginMatching = DB_PageSQL("COUNT(*)", onePlugin, uriSearch, NULL, SQL_PREPARE_DEFAULT);
	if (!authPluginTotal || !authPluginMatching) return false;

	// 棰勭紪璇?SQL 璇彞 - uris 琛?
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO uris (authID, uri, desc, sort, maskBody, createTime, updateTime, isPersistent, namespace) VALUES (1, ?, \"\", 0, ?, ?, ?, 0, 'auto');", -1, SQL_PREPARE_DEFAULT, &stmt_uris_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE uris SET authID = ?, desc = ?, sort = ?, isBackend = ?, needAuth = ?, needLog = ?, keepActive = ?, "
		"isPersistent = COALESCE(?, isPersistent), namespace = COALESCE(?, namespace), updateTime = ? WHERE id = ?;",
		-1, SQL_PREPARE_DEFAULT, &stmt_uris_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "DELETE FROM uris WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_uris_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB,
		"SELECT " AUTH_URI_COLUMNS ",desc,sort,namespace,plugin_xid,plugin_generation,routeActive FROM uris WHERE id=?",
		-1, SQL_PREPARE_DEFAULT, &stmt_uris_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - auth 琛?
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO auth (groupID,name,desc,sort,createTime,updateTime) "
		"SELECT ?1,?,?,?,?,? FROM authGroup WHERE id=?1 AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_auth_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE auth SET groupID=?,name=?,desc=?,sort=?,updateTime=? WHERE id=? AND isDelete=0 "
		"AND EXISTS(SELECT 1 FROM authGroup WHERE id=?1 AND isDelete=0)", -1, SQL_PREPARE_DEFAULT, &stmt_auth_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE auth SET isDelete = 1 WHERE id = ?1 AND isDelete=0 AND NOT EXISTS (SELECT 1 FROM uris WHERE authID = ?1 AND isBackend = 1);", -1, SQL_PREPARE_DEFAULT, &stmt_auth_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT * FROM auth WHERE id=? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_auth_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE uris SET authID = 1 WHERE authID = ? AND isBackend = 1 RETURNING uri, isPersistent;", -1, SQL_PREPARE_DEFAULT, &stmt_auth_mov, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_mov] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - authGroup 琛?
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO authGroup (name, desc, sort, createTime, updateTime) VALUES (?, ?, ?, ?, ?);", -1, SQL_PREPARE_DEFAULT, &stmt_group_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE authGroup SET name = ?, desc = ?, sort = ?, updateTime = ? WHERE id = ? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_group_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE authGroup SET isDelete=1 WHERE id=?1 AND isDelete=0 "
		"AND NOT EXISTS(SELECT 1 FROM auth WHERE groupID=?1 AND isDelete=0)", -1, SQL_PREPARE_DEFAULT, &stmt_group_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT * FROM authGroup WHERE id=? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_group_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE auth SET groupID=1 WHERE groupID=? AND isDelete=0 "
		"AND EXISTS(SELECT 1 FROM authGroup WHERE id=1 AND isDelete=0)", -1, SQL_PREPARE_DEFAULT, &stmt_group_mov, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_mov] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - role 琛?
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id,name,desc,authList,authLevel,createTime,updateTime,isDelete FROM role WHERE id=? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_role_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO role (name, desc, authList, authLevel, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, ?, 0);", -1, SQL_PREPARE_DEFAULT, &stmt_role_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE role SET name = ?, desc = ?, authList = ?, authLevel = ?, updateTime = ? WHERE id = ? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_role_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
#define ROLE_USERS "SELECT 1 FROM user WHERE role=?1 AND isDelete=0"
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE role SET isDelete=1 WHERE id=?1 AND isDelete=0 AND NOT EXISTS(" ROLE_USERS ")",
		-1, SQL_PREPARE_DEFAULT, &stmt_role_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, ROLE_USERS, -1, SQL_PREPARE_DEFAULT, &stmt_role_users, NULL);
#undef ROLE_USERS
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_users] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - user 琛?
	iRet = sqlite3_prepare_v3(G_DB, "SELECT user,role,authLevel FROM user WHERE id=? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_user_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO user (user,salt,pwd,role,authLevel,createTime,updateTime,isDelete) "
		"SELECT ?,?,?,?,?,?,?,0 FROM role WHERE id=?4 AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_user_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE user SET role=?,authLevel=?,updateTime=? WHERE id=? AND isDelete=0 "
		"AND EXISTS(SELECT 1 FROM role WHERE id=?1 AND isDelete=0)", -1, SQL_PREPARE_DEFAULT, &stmt_user_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE user SET isDelete=1 WHERE id=? AND isDelete=0", -1, SQL_PREPARE_DEFAULT, &stmt_user_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id FROM user WHERE (user = ?) AND (id != ?) AND (isDelete = 0);", -1, SQL_PREPARE_DEFAULT, &stmt_user_chk, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_chk] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE user SET salt = ?, pwd = ?, updateTime = ? WHERE id = ? AND user = ? AND isDelete = 0;", -1, SQL_PREPARE_DEFAULT, &stmt_user_pwd, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_pwd] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - 缂撳瓨鐩稿叧
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, groupID, name FROM auth WHERE isDelete = 0 ORDER BY sort ASC, id ASC;", -1, SQL_PREPARE_DEFAULT, &G_AdminCatalog.itemsQuery, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [G_AdminCatalog.itemsQuery] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, name FROM authGroup WHERE isDelete = 0 ORDER BY sort ASC, id ASC;", -1, SQL_PREPARE_DEFAULT, &G_AdminCatalog.groupsQuery, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [G_AdminCatalog.groupsQuery] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, name, authList, authLevel FROM role WHERE isDelete = 0;", -1, SQL_PREPARE_DEFAULT, &G_AdminRoles.query, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [G_AdminRoles.query] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, AUTH_URI_SELECT " WHERE uri IS NOT NULL;", -1, SQL_PREPARE_DEFAULT, &stmt_cache_uris, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_cache_uris] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	if (sqlite3_prepare_v3(G_DB, "SELECT DISTINCT plugin_xid FROM uris WHERE plugin_xid IS NOT NULL AND plugin_xid != '' ORDER BY plugin_xid", -1, SQL_PREPARE_DEFAULT, &stmt_uris_plugins, NULL) != SQLITE_OK) return false;

	return true;
}



static bool XAdminValuePublishShared(xvalue* value)
{
	/* 兼容旧配置模块，当前版本在请求锁内交换缓存。 */
	(void)value;
	return true;
}

static void Auth_ClearCatalog(AuthCatalog* catalog)
{
	xrtValueRelease(catalog->groups);
	xrtValueRelease(catalog->items);
	catalog->groups = catalog->items = NULL;
}

static xvalue* Auth_LoadPermissions(sqlite3_stmt* stmt)
{
	xvalue* rows = ValueArray();
	int rc = SQLITE_ERROR;
	while (rows && stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		if (!row || !ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) ||
			!ValueSetInt(row, "groupId", sqlite3_column_int64(stmt, 1)) ||
			!ValueSetText(row, "name", (const char*)sqlite3_column_text(stmt, 2))) {
			xrtValueRelease(row);
			break;
		}
		if (!ValueArrayOwn(rows, row)) break;
	}
	sqlite3_reset(stmt);
	if (rc == SQLITE_DONE) return rows;
	xrtValueRelease(rows);
	return NULL;
}

/* 按 SQL 排序保留分类及权限顺序。用分类 ID 索引数组位置，孤立权限不进入编辑页。 */
static xvalue* Auth_GroupPermissions(sqlite3_stmt* stmt, xvalue* permissions)
{
	xvalue* groups = ValueArray();
	xvalue* index = xrtValueIntMap();
	int rc = SQLITE_ERROR;
	while (groups && index && stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(stmt, 0);
		xvalue* group = ValueObject();
		if (!group || !ValueSetInt(group, "id", id) ||
			!ValueSetText(group, "name", (const char*)sqlite3_column_text(stmt, 1)) ||
			!ValueSetOwn(group, "auths", ValueArray())) {
			xrtValueRelease(group);
			break;
		}
		if (!ValueArrayOwn(groups, group) || !ValueMapSetInt(index, id, ValueCount(groups))) break;
	}
	sqlite3_reset(stmt);
	if (rc != SQLITE_DONE) goto fail;
	for (size_t i = 0; i < ValueCount(permissions); i++) {
		xvalue* src = xrtValueArrayGet(permissions, i);
		int64 pos = ValueMapInt(index, ValueInt(src, "groupId"));
		if (!pos) continue;
		xvalue* group = xrtValueArrayGet(groups, pos - 1);
		xvalue* row = ValueObject();
		if (!row || !ValueSetInt(row, "id", ValueInt(src, "id")) ||
			!ValueSetRef(row, "name", ValueGet(src, "name"))) {
			xrtValueRelease(row);
			goto fail;
		}
		if (!ValueArrayOwn(ValueGet(group, "auths"), row)) goto fail;
	}
	xrtValueRelease(index);
	return groups;
fail:
	xrtValueRelease(index);
	xrtValueRelease(groups);
	return NULL;
}

/* 分类下拉框只需组名。请求锁内按需补齐权限，查询失败不发布残缺的勾选列表。 */
static bool Auth_LoadCatalog(AuthCatalog* catalog, bool withItems)
{
	if (catalog->groups && (!withItems || catalog->items)) return true;
	xvalue* items = withItems ? Auth_LoadPermissions(catalog->itemsQuery) : NULL;
	if (withItems && !items) return false;
	xvalue* groups = Auth_GroupPermissions(catalog->groupsQuery, items);
	if (!groups) { xrtValueRelease(items); return false; }
	xrtValueRelease(catalog->groups);
	catalog->items = items;
	catalog->groups = groups;
	return true;
}

/* 两个查询的列顺序一致。登录、动态路由及未命中的授权仍向数据库复核。 */
static xvalue* Auth_GrantList(sqlite3_stmt* stmt, int column)
{
	const char* text = (const char*)sqlite3_column_text(stmt, column);
	int size = sqlite3_column_bytes(stmt, column);
	if (!text || size <= 2) return NULL;
	xvalue* ids = JsonParseN(text, size);
	if (xrtValueType(ids) == XVALUE_ARRAY) return ids;
	xrtValueRelease(ids);
	return NULL;
}

static bool Auth_DBGetAccess(sqlite3_stmt* stmt, int64 id, int64 grant, int64* level)
{
	if (level) *level = -1;
	if (!stmt || id <= 0) return false;
	bool allowed = false;
	sqlite3_bind_int64(stmt, 1, id);
	if (sqlite3_step(stmt) == SQLITE_ROW && !sqlite3_column_int64(stmt, 7)) {
		if (level) *level = sqlite3_column_int64(stmt, 4);
		allowed = grant <= 0;
		if (!allowed) {
			xvalue* ids = Auth_GrantList(stmt, 3);
			for (size_t i = 0; i < ValueCount(ids); i++) {
				if (ValueArrayInt(ids, i) == grant) { allowed = true; break; }
			}
			xrtValueRelease(ids);
		}
	}
	sqlite3_reset(stmt);
	return allowed;
}

static bool Auth_DBRoleGetAccess(int64 role, int64 grant, int64* level)
{
	return Auth_DBGetAccess(stmt_role_get, role, grant, level);
}

/* 请求锁内用角色或用户组 ID 索引权限集合。路径和授权的对应关系由当前路由提供。 */
static bool Auth_CachedGrant(const RouteInfo* route, int64 id)
{
	if (route->bDynamic || id <= 0 || !route->AuthID) return false;
	xmap* grants = route->bAdmin ? G_AdminRoles.grants : G_MemberGroups.grants;
	int64 key[2] = {id, route->AuthID};
	return grants && xrtMapHas(grants, KeyViewN((const char*)key, sizeof(key)));
}

static bool Auth_AddGrants(xmap* grants, int64 id, xvalue* ids)
{
	for (size_t i = 0; i < ValueCount(ids); i++) {
		int64 key[2] = {id, ValueArrayInt(ids, i)};
		if (key[1] > 0 && !xrtMapGetOrAdd(grants, KeyViewN((const char*)key, sizeof(key)), NULL)) return false;
	}
	return true;
}

static void Auth_ReloadSubjects(AuthSubjects* subjects)
{
	sqlite3_stmt* stmt = subjects->query;
	xmap* grants = xrtMapCreate(1);
	size_t count = 0;
	int rc = SQLITE_ERROR;
	while (grants && stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* ids = Auth_GrantList(stmt, 2);
		bool ok = Auth_AddGrants(grants, sqlite3_column_int64(stmt, 0), ids);
		xrtValueRelease(ids);
		if (!ok) break;
		++count;
	}
	sqlite3_reset(stmt);
	if (rc != SQLITE_DONE) {
		/* 无法完整加载时撤下旧授权，避免权限撤销后继续命中。 */
		xrtMapDestroy(grants);
		grants = NULL;
	}
	xrtValueRelease(subjects->choices);
	xrtMapDestroy(subjects->grants);
	subjects->choices = NULL;
	subjects->grants = grants;
	subjects->count = grants ? count : 0;
}

static xvalue* Auth_SubjectChoices(AuthSubjects* subjects)
{
	if (subjects->choices || !subjects->grants) return subjects->choices;
	sqlite3_stmt* stmt = subjects->query;
	xvalue* rows = ValueArray();
	int rc = SQLITE_ERROR;
	while (rows && stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = ValueObject();
		if (!row || !ValueSetInt(row, "id", sqlite3_column_int64(stmt, 0)) ||
			!ValueSetText(row, "name", (const char*)sqlite3_column_text(stmt, 1)) ||
			!ValueSetInt(row, "authLevel", sqlite3_column_int64(stmt, 3))) {
			xrtValueRelease(row);
			break;
		}
		if (!ValueArrayOwn(rows, row)) break;
	}
	sqlite3_reset(stmt);
	if (rc != SQLITE_DONE) { xrtValueRelease(rows); return NULL; }
	subjects->choices = rows;
	return rows;
}

static void Auth_ReloadCache(void)
{
	Auth_ReloadSubjects(&G_AdminRoles);
}

/* 仅在两条写入一起提交后更新路由。请求锁保证此期间静态和动态路由地址稳定。 */
static bool Auth_DeleteGrant(sqlite3_stmt* move, sqlite3_stmt* remove)
{
	xarray routes = {0};
	bool ok = xrtArrayInit(&routes, sizeof(RouteInfo*)) && DB_BeginWrite();
	if (ok) {
		int rc;
		while ((rc = sqlite3_step(move)) == SQLITE_ROW) {
			if (sqlite3_column_type(move, 0) == SQLITE_NULL) continue;
			const char* path = (const char*)sqlite3_column_text(move, 0);
			if (!path) break;
			RouteInfo* route = RouteHTTP_Registered(path);
			/* 自动占位记录不能覆盖插件声明的具名权限，与启动同步规则一致。 */
			if (route && (!route->bPluginNamedAuth || sqlite3_column_int(move, 1)) &&
				!xrtArrayPush(&routes, &route)) break;
		}
		DB_ResetStatement(move);
		ok = DB_EndWrite(rc == SQLITE_DONE && DB_Write(remove, true));
	}
	if (ok) {
		for (size_t i = 0; i < routes.Count; i++) ((RouteInfo**)routes.Data)[i]->AuthID = 1;
	} else {
		DB_ResetStatement(move);
		DB_ResetStatement(remove);
	}
	xrtArrayUnit(&routes);
	return ok;
}

/* 自动收录需要鉴权的路由，写入失败时停止遍历。 */
static bool AuthRouteCheckProc(xbytesview key, void* value, void* param)
{
	RouteInfo* pInfo = value;
	if ( pInfo->bAuth && (pInfo->AuthID == 0) ) {
		printf("            new uris table item : %.*s\n", (int)key.Size, (const char*)key.Data);
		sqlite3_bind_text(stmt_uris_add, 1, (const char*)key.Data, (int)key.Size, SQLITE_STATIC);
		/* F2：新路由把注册参数的脱敏开关写入列（仅作记录，运行时以参数为权威）。 */
		sqlite3_bind_int(stmt_uris_add, 2, pInfo->bMaskBody ? 1 : 0);
		xtime tNow = XAdmin_UnixNowUs();
		sqlite3_bind_int64(stmt_uris_add, 3, tNow);
		sqlite3_bind_int64(stmt_uris_add, 4, tNow);
		if (!DB_Write(stmt_uris_add, true)) { *(bool*)param = false; return true; }
		pInfo->AuthID = 1;
	}
	return false;
}
/* 启动同步和单条插件路由复用相同的配置优先级。 */
static void Auth_ApplyURI(RouteInfo* route, sqlite3_stmt* stmt)
{
	int64 authID = sqlite3_column_int64(stmt, 1);
	bool needAuth = sqlite3_column_int(stmt, 4) != 0;
	/* 旧的自动占位记录不能覆盖插件声明的具名权限。 */
	if (!route->bPluginNamedAuth || sqlite3_column_int(stmt, 7) || authID != 1) {
		route->AuthID = needAuth && !authID ? 1 : authID;
		route->bAdmin = sqlite3_column_int(stmt, 3) != 0;
		route->bAuth = needAuth;
	}
	route->bPutLog = sqlite3_column_int(stmt, 5) != 0;
	route->bActive = sqlite3_column_int(stmt, 6) != 0;
}

/* Apply the same cleanup rule to a single edit and to startup discovery. */
static bool Auth_ResolveURI(sqlite3_stmt* stmt, RouteInfo** route)
{
	if (sqlite3_column_type(stmt, 2) == SQLITE_NULL) return true;
	const char* uri = (const char*)sqlite3_column_text(stmt, 2);
	if (!uri) return false;
	*route = RouteHTTP_Registered(uri);
	if (*route || sqlite3_column_int(stmt, 7) || !strncmp(uri, "/admin/", 7)) return true;
	return sqlite3_bind_int64(stmt_uris_del, 1, sqlite3_column_int64(stmt, 0)) == SQLITE_OK &&
		DB_Write(stmt_uris_del, true);
}

static bool Auth_SaveURI(int64 id)
{
	/* Re-read the final row after triggers. Keep its read cursor until commit
	 * so failed writes cannot publish new flags to the registered route. */
	RouteInfo* route = NULL;
	if (!DB_BeginImmediate()) { DB_ResetStatement(stmt_uris_put); return false; }
	bool ok = DB_Write(stmt_uris_put, true) &&
		sqlite3_bind_int64(stmt_uris_get, 1, id) == SQLITE_OK &&
		sqlite3_step(stmt_uris_get) == SQLITE_ROW && Auth_ResolveURI(stmt_uris_get, &route);
	ok = DB_EndImmediate(ok);
	if (ok && route) Auth_ApplyURI(route, stmt_uris_get);
	DB_ResetStatement(stmt_uris_get);
	return ok;
}

static bool Auth_UpdateURIS(void)
{
	bool ok = true;
	int rc;
	/* 加载路由配置，清理已经卸载的临时路由。 */
	while ((rc = sqlite3_step(stmt_cache_uris)) == SQLITE_ROW) {
		RouteInfo* route = NULL;
		if (!Auth_ResolveURI(stmt_cache_uris, &route)) break;
		if (route) Auth_ApplyURI(route, stmt_cache_uris);
	}
	sqlite3_reset(stmt_cache_uris);
	if (rc != SQLITE_DONE) return false;
	/* 补齐静态和动态路由。 */
	MapWalk(G_StaticRouteTableHTTP, AuthRouteCheckProc, &ok);
	for (size_t i = 0; ok && i < G_DynamicCount; i++) {
		xbytesview key = {(cbytes)G_DynamicRoutes[i].Path, strlen(G_DynamicRoutes[i].Path)};
		AuthRouteCheckProc(key, &G_DynamicRoutes[i], &ok);
	}
	return ok;
}

/* These built-in APIs use member authentication even on older installations.
 * Repair them before loading route flags, in the same transaction as auto-discovery. */
static bool Auth_SyncMemberAPIs(void)
{
	static const char* const paths[] = {
		"/api/v1/notify/list", "/api/v1/notify/unread_count", "/api/v1/notify/detail",
		"/api/v1/notify/read", "/api/v1/notify/read_all", "/api/v1/notify/delete",
		"/api/v1/attachment/upload", "/api/v1/attachment/purchase", "/api/v1/attachment/my", "/api/v1/attachment/purchased"
	};
	sqlite3_stmt* check = NULL;
	if (sqlite3_prepare_v2(G_DB, "SELECT authID IS 1 AND isBackend IS 0 AND needAuth IS 1 AND needLog IS 0 AND keepActive IS 0 "
		"FROM uris WHERE uri=?", -1, &check, NULL) != SQLITE_OK) return false;
	bool ok = true;
	for (size_t i = 0; ok && i < sizeof(paths)/sizeof(paths[0]); i++) {
		if (sqlite3_bind_text(check, 1, paths[i], -1, SQLITE_STATIC) != SQLITE_OK) { ok = false; break; }
		int rc = sqlite3_step(check);
		bool current = rc == SQLITE_ROW && sqlite3_column_int(check, 0);
		sqlite3_reset(check);
		if (current) continue;
		if (rc != SQLITE_ROW && rc != SQLITE_DONE) { ok = false; break; }
		const char* sql = rc == SQLITE_ROW
			? "UPDATE uris SET authID=1,isBackend=0,needAuth=1,needLog=0,keepActive=0,updateTime=?2 WHERE uri=?1"
			: "INSERT INTO uris(authID,uri,desc,isBackend,needAuth,needLog,keepActive,sort,createTime,updateTime) VALUES(1,?1,'',0,1,0,0,0,?2,?2)";
		sqlite3_stmt* stmt = NULL;
		ok = sqlite3_prepare_v2(G_DB, sql, -1, &stmt, NULL) == SQLITE_OK &&
			sqlite3_bind_text(stmt, 1, paths[i], -1, SQLITE_STATIC) == SQLITE_OK &&
			sqlite3_bind_int64(stmt, 2, XAdmin_UnixNowUs()) == SQLITE_OK && DB_Write(stmt, true);
		sqlite3_finalize(stmt);
	}
	sqlite3_finalize(check);
	return ok;
}

/* 自动收录后再修复，确保新建的记录首次启动就生效。只改指定列，保留站点自定义授权。 */
static bool Auth_RepairBuiltinFlags(void)
{
#define AUTH_REPAIR(condition, fields) { "SELECT count(*) FROM uris WHERE " condition, \
	"UPDATE uris SET " fields " WHERE " condition " RETURNING " AUTH_URI_COLUMNS }
	static const struct { const char *count, *update; } rules[] = {
		AUTH_REPAIR("uri LIKE '/admin/trace%' AND needLog IS NOT 1", "needLog=1"),
		AUTH_REPAIR("uri='/attachment' AND isBackend IS NOT 0", "isBackend=0"),
		AUTH_REPAIR("uri IN ('/','/features','/plugins','/capabilities','/content-system','/docs',"
			"'/docs/plugin','/docs/content','/docs/capability','/download','/demo') AND "
			"(isBackend IS NOT 0 OR needAuth IS NOT 0)", "isBackend=0,needAuth=0")
	};
#undef AUTH_REPAIR
	for (size_t i = 0; i < sizeof(rules)/sizeof(rules[0]); i++) {
		sqlite3_stmt* stmt = NULL;
		if (sqlite3_prepare_v2(G_DB, rules[i].count, -1, &stmt, NULL) != SQLITE_OK) return false;
		int64 pending = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
		sqlite3_finalize(stmt);
		if (pending < 0) return false;
		if (!pending) continue;
		if (sqlite3_prepare_v2(G_DB, rules[i].update, -1, &stmt, NULL) != SQLITE_OK) return false;
		int rc;
		while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
			const char* uri = (const char*)sqlite3_column_text(stmt, 2);
			if (!uri) break;
			RouteInfo* route = RouteHTTP_Registered(uri);
			if (route) Auth_ApplyURI(route, stmt);
			--pending;
		}
		sqlite3_finalize(stmt);
		if (rc != SQLITE_DONE || pending) return false;
	}
	return true;
}

static bool Auth_SyncURIS(void)
{
	if (!DB_BeginWrite() || !DB_EndWrite(Auth_SyncMemberAPIs() && Auth_UpdateURIS() && Auth_RepairBuiltinFlags())) {
		printf("[xadmin] route synchronization failed\n");
		return false;
	}
	return true;
}



// 鍗歌浇鏉冮檺妯″潡
void Auth_Unit()
{
	printf("        Auth_Unit \n");
	DB_FreeList(&authUsers);
	DB_FreeList(&authRoles);
	DB_FreeList(&authGroups);
	DB_FreeList(&authPermissions);
	DB_FreeList(&authUris);
	sqlite3_finalize(authPluginTotal);
	sqlite3_finalize(authPluginMatching);
	sqlite3_finalize(stmt_uris_add);
	sqlite3_finalize(stmt_uris_del);
	sqlite3_finalize(stmt_uris_put);
	sqlite3_finalize(stmt_uris_get);
	sqlite3_finalize(stmt_auth_add);
	sqlite3_finalize(stmt_auth_del);
	sqlite3_finalize(stmt_auth_put);
	sqlite3_finalize(stmt_auth_get);
	sqlite3_finalize(stmt_auth_mov);
	sqlite3_finalize(stmt_group_add);
	sqlite3_finalize(stmt_group_del);
	sqlite3_finalize(stmt_group_put);
	sqlite3_finalize(stmt_group_get);
	sqlite3_finalize(stmt_group_mov);
	sqlite3_finalize(stmt_role_get);
	sqlite3_finalize(stmt_role_add);
	sqlite3_finalize(stmt_role_put);
	sqlite3_finalize(stmt_role_del);
	sqlite3_finalize(stmt_role_users);
	sqlite3_finalize(stmt_user_get);
	sqlite3_finalize(stmt_user_add);
	sqlite3_finalize(stmt_user_put);
	sqlite3_finalize(stmt_user_del);
	sqlite3_finalize(stmt_user_chk);
	sqlite3_finalize(stmt_user_pwd);
	
	// 閲婃斁缂撳瓨鐩稿叧鐨勯缂栬瘧璇彞
	sqlite3_finalize(G_AdminCatalog.itemsQuery);
	sqlite3_finalize(G_AdminCatalog.groupsQuery);
	sqlite3_finalize(G_AdminRoles.query);
	sqlite3_finalize(stmt_cache_uris);
	
	// 閲婃斁鍏ㄥ眬缂撳瓨琛?
	xrtMapDestroy(G_AdminRoles.grants);
	Auth_ClearCatalog(&G_AdminCatalog);
	xrtValueRelease(G_AdminRoles.choices);
	sqlite3_finalize(stmt_uris_plugins);

}


