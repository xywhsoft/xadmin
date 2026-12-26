/* 前台与后台共用加载逻辑，预编译查询和授权索引各自独立。 */
static bool MemberAuth_DBGroupGetAccess(int64 group, int64 grant, int64* level)
{
	return Auth_DBGetAccess(stmt_mgroup_get, group, grant, level);
}

void ReloadCache_MemberAuth()
{
	xvalue* arrRet = XAdminCreateSharedArrayValue();
	
	// 使用预编译语句查询数据
	while ( sqlite3_step(stmt_cache_mauth) == SQLITE_ROW ) {
		xvalue* tblRow = XAdminCreateSharedTableValue();
		int64 id = sqlite3_column_int64(stmt_cache_mauth, 0);
		int64 groupId = sqlite3_column_int64(stmt_cache_mauth, 1);
		ValueSetInt(tblRow, "id", id);
		ValueSetInt(tblRow, "groupId", groupId);
		ValueSetText(tblRow, "name", (str)sqlite3_column_text(stmt_cache_mauth, 2));
		ValueArrayOwn(arrRet, tblRow);
	}
	sqlite3_reset(stmt_cache_mauth);
	XAdminValuePublishShared(arrRet);
	
	// 替换全局缓存（线程安全写法）
	if ( G_CACHE_MemberAuth ) {
		xvalue* oldCache = G_CACHE_MemberAuth;
		G_CACHE_MemberAuth = arrRet;
		CacheRetire(oldCache);
	} else {
		G_CACHE_MemberAuth = arrRet;
	}
}



// ==================== 前台权限分类缓存 ====================

// 缓存前台权限分类列表（依赖 G_CACHE_MemberAuth 数据）
void ReloadCache_MemberAuthGroup()
{
	// 查询所有权限分类（按排序值）
	xvalue* arrRet = XAdminCreateSharedArrayValue();
	
	// 使用预编译语句查询数据
	while ( sqlite3_step(stmt_cache_magroup) == SQLITE_ROW ) {
		int64 groupId = sqlite3_column_int64(stmt_cache_magroup, 0);
		str groupName = (str)sqlite3_column_text(stmt_cache_magroup, 1);
		
		// 创建分类对象
		xvalue* tblGroup = XAdminCreateSharedTableValue();
		ValueSetInt(tblGroup, "id", groupId);
		ValueSetText(tblGroup, "name", groupName);
		
		// 创建空的 auths 数组
		xvalue* arrAuths = XAdminCreateSharedArrayValue();
		ValueSetOwn(tblGroup, "auths", arrAuths);
		
		// 添加到缓存数组
		ValueArrayOwn(arrRet, tblGroup);
	}
	sqlite3_reset(stmt_cache_magroup);
	
	// 遍历 G_CACHE_MemberAuth，将权限分组添加到对应分类的 auths 数组
	for ( int i = 0; i < xrtValueCount(G_CACHE_MemberAuth); i++ ) {
		xvalue* pAuth = xrtValueArrayGet(G_CACHE_MemberAuth, i);
		int64 authId = ValueInt(pAuth, "id");
		int64 groupId = ValueInt(pAuth, "groupId");
		str authName = ValueText(pAuth, "name");
		
		xvalue* pGroup = NULL;
		for ( int j = 0; j < xrtValueCount(arrRet); j++ ) {
			xvalue* pGroupItem = xrtValueArrayGet(arrRet, j);
			if ( pGroupItem && (ValueInt(pGroupItem, "id") == groupId) ) {
				pGroup = pGroupItem;
				break;
			}
		}
		if ( pGroup ) {
			xvalue* arrAuths = ValueGet(pGroup, "auths");
			
			// 创建权限项并添加到 auths 数组
			xvalue* tblAuth = XAdminCreateSharedTableValue();
			ValueSetInt(tblAuth, "id", authId);
			ValueSetText(tblAuth, "name", authName);
			ValueArrayOwn(arrAuths, tblAuth);
		}
	}
	XAdminValuePublishShared(arrRet);
	
	// 替换全局缓存（线程安全写法）
	if ( G_CACHE_MemberAuthGroup ) {
		xvalue* oldCache = G_CACHE_MemberAuthGroup;
		G_CACHE_MemberAuthGroup = arrRet;
		CacheRetire(oldCache);
	} else {
		G_CACHE_MemberAuthGroup = arrRet;
	}
}



static void MemberAuth_ReloadCache(void)
{
	Auth_ReloadSubjects(stmt_cache_mgroup, &G_CACHE_MemberGroup, &G_CACHE_MemberGrants);
}

// ==================== 前台 URI 缓存加载 ====================

// 加载前台 URI 配置到路由表（从 uris 表筛选 isBackend=0 的记录）
void MemberAuth_LoadURIS()
{
	// 遍历数据库中的前台 URI 记录，更新路由表中的 AuthID
	while ( sqlite3_step(stmt_cache_muris) == SQLITE_ROW ) {
		int64 authID = sqlite3_column_int64(stmt_cache_muris, 1);
		str uri = (str)sqlite3_column_text(stmt_cache_muris, 2);
		size_t iSize = strlen(uri);
		RouteInfo* pInfo = xrtMapGet(G_StaticRouteTableHTTP, KeyViewN(uri, iSize));
		if ( pInfo && !pInfo->bAdmin ) {
			// 前台路由存在，更新 AuthID
			pInfo->AuthID = authID;
		}
	}
	sqlite3_reset(stmt_cache_muris);
}



// ==================== 模块初始化与卸载 ====================

// 前台权限缓存模块初始化
void MemberAuth_Init()
{
	printf("        MemberAuth_Init \n");
	
	// 从 uris 表加载前台 URI 配置到路由表
	MemberAuth_LoadURIS();
	
	// 重新加载全局缓存
	ReloadCache_MemberAuth();
	ReloadCache_MemberAuthGroup();
	MemberAuth_ReloadCache();
}



// 前台权限缓存模块卸载
void MemberAuth_Unit()
{
	printf("        MemberAuth_Unit \n");
	
	// 释放全局缓存数据
	xrtMapDestroy(G_CACHE_MemberGrants);
	G_CACHE_MemberGrants = NULL;
	if ( G_CACHE_MemberAuth ) {
		xrtValueRelease(G_CACHE_MemberAuth);
		G_CACHE_MemberAuth = NULL;
	}
	if ( G_CACHE_MemberAuthGroup ) {
		xrtValueRelease(G_CACHE_MemberAuthGroup);
		G_CACHE_MemberAuthGroup = NULL;
	}
	if ( G_CACHE_MemberGroup ) {
		xrtValueRelease(G_CACHE_MemberGroup);
		G_CACHE_MemberGroup = NULL;
	}
}


