/* 前台与后台共用加载逻辑，预编译查询和授权索引各自独立。 */
static bool MemberAuth_DBGroupGetAccess(int64 group, int64 grant, int64* level)
{
	return Auth_DBGetAccess(stmt_mgroup_get, group, grant, level);
}

static void ReloadCache_MemberAuth(void)
{
	Auth_LoadPermissions(stmt_cache_mauth, &G_CACHE_MemberAuth);
}

static void ReloadCache_MemberAuthGroup(void)
{
	Auth_GroupPermissions(stmt_cache_magroup, G_CACHE_MemberAuth, &G_CACHE_MemberAuthGroup);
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


