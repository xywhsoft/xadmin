static DBList authUsers, authRoles, authGroups, authPermissions, authUris;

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
	if (!DB_PrepareList(&authUris,
		"u.id,u.authID,u.uri,u.desc,u.isBackend,u.needAuth,u.needLog,u.keepActive,u.sort,u.createTime,u.updateTime,"
		"(SELECT name FROM auth WHERE id=u.authID),(SELECT name FROM memberAuth WHERE id=u.authID),"
		"u.isPersistent,u.namespace,u.plugin_xid,u.plugin_generation,u.routeActive",
		"uris u WHERE CASE ?1 WHEN '__all__' THEN 1 WHEN '__core__' THEN (u.plugin_xid IS NULL OR u.plugin_xid='') "
		"ELSE u.plugin_xid=?1 END",
		" AND (u.uri LIKE ?2 OR u.desc LIKE ?2 OR u.namespace LIKE ?2 OR u.plugin_xid LIKE ?2)", "u.sort,u.id")) return false;

	// 棰勭紪璇?SQL 璇彞 - uris 琛?
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO uris (authID, uri, desc, sort, maskBody, createTime, updateTime, isPersistent, namespace) VALUES (1, ?, \"\", 0, ?, ?, ?, 0, 'auto');", -1, SQL_PREPARE_DEFAULT, &stmt_uris_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE uris SET authID = ?, desc = ?, sort = ?, isBackend = ?, needAuth = ?, needLog = ?, keepActive = ?, isPersistent = ?, namespace = ?, updateTime = ? WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_uris_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "DELETE FROM uris WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_uris_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT * FROM uris WHERE id=?;", -1, SQL_PREPARE_DEFAULT, &stmt_uris_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_uris_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - auth 琛?
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO auth (groupID, name, desc, sort, createTime, updateTime) VALUES (?, ?, ?, ?, ?, ?);", -1, SQL_PREPARE_DEFAULT, &stmt_auth_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE auth SET groupID = ?, name = ?, desc = ?, sort = ?, updateTime = ? WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_auth_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE auth SET isDelete = 1 WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_auth_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT * FROM auth WHERE id=?;", -1, SQL_PREPARE_DEFAULT, &stmt_auth_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_auth_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE uris SET authID = 1 WHERE authID = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_auth_mov, NULL);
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
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE authGroup SET name = ?, desc = ?, sort = ?, updateTime = ? WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_group_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE authGroup SET isDelete = 1 WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_group_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT * FROM authGroup WHERE id=?;", -1, SQL_PREPARE_DEFAULT, &stmt_group_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE auth SET groupID = 1 WHERE (groupID = ?) AND (isDelete = 0);", -1, SQL_PREPARE_DEFAULT, &stmt_group_mov, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_group_mov] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - role 琛?
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id,name,desc,authList,authLevel,createTime,updateTime,isDelete FROM role WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_role_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO role (name, desc, authList, authLevel, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, ?, 0);", -1, SQL_PREPARE_DEFAULT, &stmt_role_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE role SET name = ?, desc = ?, authList = ?, authLevel = ?, updateTime = ? WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_role_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE role SET isDelete = 1 WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_role_del, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_del] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT COUNT(*) FROM user WHERE role = ? AND isDelete = 0;", -1, SQL_PREPARE_DEFAULT, &stmt_role_sum, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_role_sum] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	// 棰勭紪璇?SQL 璇彞 - user 琛?
	iRet = sqlite3_prepare_v3(G_DB, "SELECT u.*, role.name AS roleName FROM user u LEFT JOIN role ON u.role = role.id WHERE u.id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_user_get, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_get] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "INSERT INTO user (user, salt, pwd, role, authLevel, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, ?, ?, 0);", -1, SQL_PREPARE_DEFAULT, &stmt_user_add, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_add] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE user SET role = ?, authLevel = ?, updateTime = ? WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_user_put, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_user_put] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "UPDATE user SET isDelete = 1 WHERE id = ?;", -1, SQL_PREPARE_DEFAULT, &stmt_user_del, NULL);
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
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, groupID, name FROM auth WHERE isDelete = 0 ORDER BY sort ASC, id ASC;", -1, SQL_PREPARE_DEFAULT, &stmt_cache_auth, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_cache_auth] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, name FROM authGroup WHERE isDelete = 0 ORDER BY sort ASC, id ASC;", -1, SQL_PREPARE_DEFAULT, &stmt_cache_group, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_cache_group] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, name, authList, authLevel FROM role WHERE isDelete = 0;", -1, SQL_PREPARE_DEFAULT, &stmt_cache_role, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_cache_role] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	iRet = sqlite3_prepare_v3(G_DB, "SELECT id, authID, uri, isBackend, needAuth, needLog, keepActive, isPersistent FROM uris WHERE uri IS NOT NULL;", -1, SQL_PREPARE_DEFAULT, &stmt_cache_uris, NULL);
	if ( iRet != SQLITE_OK ) {
		printf("!!! ERROR !!! Auth_Init [stmt_cache_uris] - sqlite3_prepare_v3 error code : %d\n%s\n", iRet, sqlite3_errmsg(G_DB));
		return false;
	}
	
	if (sqlite3_prepare_v3(G_DB, "SELECT DISTINCT plugin_xid FROM uris WHERE plugin_xid IS NOT NULL AND plugin_xid != '' ORDER BY plugin_xid", -1, SQL_PREPARE_DEFAULT, &stmt_uris_plugins, NULL) != SQLITE_OK) return false;

	return true;
}



// 缂撳瓨鏉冮檺鍒嗙粍鍒楄〃 - ComboBox 浣跨敤



static bool XAdminValuePublishShared(xvalue* pVal);

static bool XAdminPublishListValueProc(int64 iKey, ptr pVal, ptr pArg)
{
	xvalue* objList = (xvalue*)pArg;
	xvalue* objVal = ValueMapGet(objList, iKey);
	XAdminValuePublishShared(objVal);
	return false;
}

static bool XAdminPublishTableValueProc(xstrview key, xvalue* value, void* pArg)
{
	xvalue* objTable = (xvalue*)pArg;
	xvalue* objVal = xrtValueObjectGet(objTable, key);
	(void)value;
	XAdminValuePublishShared(objVal);
	return false;
}

static bool XAdminValuePublishShared(xvalue* pVal)
{
	/* 新版值没有旧 Owner 发布协议；缓存访问统一在请求锁中完成。 */
	(void)pVal;
	return true;
}

static xvalue* XAdminCreateSharedArrayValue()
{
	xvalue* pVal = ValueArray();
	if ( pVal ) {
		XAdminValuePublishShared(pVal);
	}
	return pVal;
}

static xvalue* XAdminCreateSharedListValue()
{
	xvalue* pVal = xrtValueIntMap();
	if ( pVal ) {
		XAdminValuePublishShared(pVal);
	}
	return pVal;
}

static xvalue* XAdminCreateSharedTableValue()
{
	xvalue* pVal = ValueObject();
	if ( pVal ) {
		XAdminValuePublishShared(pVal);
	}
	return pVal;
}

void ReloadCache_Auth_Auth()
{
	xvalue* arrRet = XAdminCreateSharedArrayValue();
	
	// 浣跨敤棰勭紪璇戣鍙ユ煡璇㈡暟鎹?
	while ( sqlite3_step(stmt_cache_auth) == SQLITE_ROW ) {
		xvalue* tblRow = XAdminCreateSharedTableValue();
		int64 id = sqlite3_column_int64(stmt_cache_auth, 0);
		int64 groupId = sqlite3_column_int64(stmt_cache_auth, 1);
		ValueSetInt(tblRow, "id", id);
		ValueSetInt(tblRow, "groupId", groupId);
		ValueSetText(tblRow, "name", (str)sqlite3_column_text(stmt_cache_auth, 2));
		ValueArrayOwn(arrRet, tblRow);
	}
	sqlite3_reset(stmt_cache_auth);
	XAdminValuePublishShared(arrRet);
	
	// 鏇挎崲鍏ㄥ眬缂撳瓨锛堣繖鏍峰啓鏄负浜嗗绾跨▼鍚屾鏃犲啿绐侊級
	if ( G_CACHE_Auth ) {
		xvalue* oldCache = G_CACHE_Auth;
		G_CACHE_Auth = arrRet;
		CacheRetire(oldCache);
	} else {
		G_CACHE_Auth = arrRet;
	}
}



// 缂撳瓨鏉冮檺鍒嗙被鍒楄〃 - ComboBox 鍜?瑙掕壊鏉冮檺鍒嗛厤浣跨敤锛堜緷璧?G_CACHE_Auth 鐨勬暟鎹紝蹇呴』鍦?ReloadCache_Auth_Auth 涔嬪悗璋冪敤锛?
void ReloadCache_Auth_Group()
{
	// 鏌ヨ鎵€鏈夋潈闄愬垎绫伙紙鎸夋帓搴忓€硷級
	xvalue* arrRet = XAdminCreateSharedArrayValue();
	
	// 鍒涘缓 groupId -> 鏁扮粍涓嬫爣 鐨勬槧灏勮〃
	xvalue* listIndex = xrtValueIntMap();
	int iIndex = 0;
	
	// 浣跨敤棰勭紪璇戣鍙ユ煡璇㈡暟鎹?
	while ( sqlite3_step(stmt_cache_group) == SQLITE_ROW ) {
		int64 groupId = sqlite3_column_int64(stmt_cache_group, 0);
		str groupName = (str)sqlite3_column_text(stmt_cache_group, 1);
		
		// 鍒涘缓鍒嗙被椤?
		xvalue* tblGroup = XAdminCreateSharedTableValue();
		ValueSetInt(tblGroup, "id", groupId);
		ValueSetText(tblGroup, "name", groupName);
		
		// 鍒涘缓绌虹殑 auths 鏁扮粍
		xvalue* arrAuths = XAdminCreateSharedArrayValue();
		ValueSetOwn(tblGroup, "auths", arrAuths);
		
		// 娣诲姞鍒扮紦瀛樻暟缁?
		ValueArrayOwn(arrRet, tblGroup);
		
		// 璁板綍 groupId -> 鏁扮粍涓嬫爣 鐨勬槧灏?
		iIndex++;
		ValueMapSetInt(listIndex, groupId, iIndex);
	}
	sqlite3_reset(stmt_cache_group);
	
	// 閬嶅巻 G_CACHE_Auth锛屽皢鏉冮檺鍒嗙粍娣诲姞鍒板搴斿垎绫荤殑 auths 涓?
	for ( int i = 1; i <= xrtValueCount(G_CACHE_Auth); i++ ) {
		xvalue* pAuth = xrtValueArrayGet(G_CACHE_Auth, (i) - 1);
		int64 authId = ValueInt(pAuth, "id");
		int64 groupId = ValueInt(pAuth, "groupId");
		str authName = ValueText(pAuth, "name");
		
		// 閫氳繃鏄犲皠琛ㄨ幏鍙栧垎绫诲湪鏁扮粍涓殑涓嬫爣
		int64 idx = ValueMapInt(listIndex, groupId);
		if ( idx > 0 && idx <= xrtValueCount(arrRet) ) {
			xvalue* pGroup = xrtValueArrayGet(arrRet, (idx) - 1);
			xvalue* arrAuths = ValueGet(pGroup, "auths");
			
			// 鍒涘缓鏉冮檺椤瑰苟娣诲姞鍒?auths 鏁扮粍
			xvalue* tblAuth = XAdminCreateSharedTableValue();
			ValueSetInt(tblAuth, "id", authId);
			ValueSetText(tblAuth, "name", authName);
			ValueArrayOwn(arrAuths, tblAuth);
		}
		}
XAdminValuePublishShared(arrRet);
	
	// 閲婃斁鏄犲皠琛?
	xrtValueRelease(listIndex);
	
	// 鏇挎崲鍏ㄥ眬缂撳瓨锛堣繖鏍峰啓鏄负浜嗗绾跨▼鍚屾鏃犲啿绐侊級
	if ( G_CACHE_Group ) {
		xvalue* oldCache = G_CACHE_Group;
		G_CACHE_Group = arrRet;
		CacheRetire(oldCache);
	} else {
		G_CACHE_Group = arrRet;
	}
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
	xmap* grants = route->bAdmin ? G_CACHE_RoleGrants : G_CACHE_MemberGrants;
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

static void Auth_ReloadSubjects(sqlite3_stmt* stmt, xvalue** list, xmap** index)
{
	xvalue* rows = ValueArray();
	xmap* grants = xrtMapCreate(1);
	int rc = SQLITE_ERROR;
	while (rows && grants && stmt && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(stmt, 0);
		xvalue* row = ValueObject();
		if (!row || !ValueSetInt(row, "id", id) ||
			!ValueSetText(row, "name", (const char*)sqlite3_column_text(stmt, 1)) ||
			!ValueSetInt(row, "authLevel", sqlite3_column_int64(stmt, 3))) {
			xrtValueRelease(row);
			break;
		}
		if (!ValueArrayOwn(rows, row)) break;
		xvalue* ids = Auth_GrantList(stmt, 2);
		bool ok = Auth_AddGrants(grants, id, ids);
		xrtValueRelease(ids);
		if (!ok) break;
	}
	sqlite3_reset(stmt);
	if (rc != SQLITE_DONE) {
		/* 无法完整加载时撤下旧授权，避免权限撤销后继续命中。 */
		xrtValueRelease(rows);
		xrtMapDestroy(grants);
		rows = NULL;
		grants = NULL;
	}
	CacheRetire(*list);
	xrtMapDestroy(*index);
	*list = rows;
	*index = grants;
}

static void Auth_ReloadCache(void)
{
	Auth_ReloadSubjects(stmt_cache_role, &G_CACHE_Role, &G_CACHE_RoleGrants);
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
static bool Auth_UpdateURIS(void)
{
	bool ok = true;
	int rc;
	/* 加载路由配置，清理已经卸载的临时路由。 */
	while ((rc = sqlite3_step(stmt_cache_uris)) == SQLITE_ROW) {
		int64 id = sqlite3_column_int64(stmt_cache_uris, 0);
		int64 authID = sqlite3_column_int64(stmt_cache_uris, 1);
		str uri = (str)sqlite3_column_text(stmt_cache_uris, 2);
		int isBackend = sqlite3_column_int(stmt_cache_uris, 3);
		int needAuth = sqlite3_column_int(stmt_cache_uris, 4);
		int needLog = sqlite3_column_int(stmt_cache_uris, 5);
		int keepActive = sqlite3_column_int(stmt_cache_uris, 6);
		int isPersistent = sqlite3_column_int(stmt_cache_uris, 7);
		if (!uri) break;
		RouteInfo* pInfo = RouteHTTP_Registered(uri);
		if ( pInfo ) {
			/* An automatic fallback row can predate a package's named permission. */
			if (!pInfo->bPluginNamedAuth || isPersistent || authID != 1) {
				/* Existing rows with no grant use the same fallback as new routes. */
				pInfo->AuthID = needAuth && !authID ? 1 : authID;
				pInfo->bAdmin = isBackend ? true : false;
				pInfo->bAuth = needAuth ? true : false;
			}
			pInfo->bPutLog = needLog ? true : false;
			pInfo->bActive = keepActive ? true : false;
		} else {
			/* isPersistent=0 的行：路由已卸载，自动清理；持久声明保留。 */
			if (!isPersistent && strstr(uri, "/admin/") != uri) {
				sqlite3_bind_int64(stmt_uris_del, 1, id);
				if (!DB_Write(stmt_uris_del, true)) break;
			}
		}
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

static bool Auth_SyncURIS(void)
{
	if (!DB_BeginWrite() || !DB_EndWrite(Auth_UpdateURIS())) {
		printf("[xadmin] route synchronization failed\n");
		return false;
	}
	Auth_ReloadCache();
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
	sqlite3_finalize(stmt_role_sum);
	sqlite3_finalize(stmt_user_get);
	sqlite3_finalize(stmt_user_add);
	sqlite3_finalize(stmt_user_put);
	sqlite3_finalize(stmt_user_del);
	sqlite3_finalize(stmt_user_chk);
	sqlite3_finalize(stmt_user_pwd);
	
	// 閲婃斁缂撳瓨鐩稿叧鐨勯缂栬瘧璇彞
	sqlite3_finalize(stmt_cache_auth);
	sqlite3_finalize(stmt_cache_group);
	sqlite3_finalize(stmt_cache_role);
	sqlite3_finalize(stmt_cache_uris);
	
	// 閲婃斁鍏ㄥ眬缂撳瓨琛?
	xrtMapDestroy(G_CACHE_RoleGrants);
	xrtValueRelease(G_CACHE_Auth);
	xrtValueRelease(G_CACHE_Group);
	xrtValueRelease(G_CACHE_Role);
	sqlite3_finalize(stmt_uris_plugins);

}


