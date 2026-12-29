/* 前台与后台共用加载逻辑，预编译查询和授权索引各自独立。 */
static bool MemberAuth_DBGroupGetAccess(int64 group, int64 grant, int64* level)
{
	return Auth_DBGetAccess(stmt_mgroup_get, group, grant, level);
}

static void MemberAuth_ReloadCache(void)
{
	Auth_ReloadSubjects(stmt_cache_mgroup, &G_CACHE_MemberGroup, &G_CACHE_MemberGrants);
}

/* 启动时等插件注册和路由同步完成后，再统一读取两端权限。 */
static void Auth_ReloadAll(void)
{
	Auth_ClearCatalog(&G_AdminCatalog);
	Auth_ReloadCache();
	Auth_ClearCatalog(&G_MemberCatalog);
	MemberAuth_ReloadCache();
}

// 前台权限缓存模块卸载
void MemberAuth_Unit()
{
	printf("        MemberAuth_Unit \n");
	
	// 释放全局缓存数据
	xrtMapDestroy(G_CACHE_MemberGrants);
	G_CACHE_MemberGrants = NULL;
	Auth_ClearCatalog(&G_MemberCatalog);
	if ( G_CACHE_MemberGroup ) {
		xrtValueRelease(G_CACHE_MemberGroup);
		G_CACHE_MemberGroup = NULL;
	}
}


