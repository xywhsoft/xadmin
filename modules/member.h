


// 前台用户模块 - SQL 预编译和基础操作
/* Optional generic account service. 0 means never activated, 1 managed;
 * -1 means activated but unavailable and MUST NOT fall back to legacy cash. */
static int Member_BalanceAuthority(char name[65]);
static int Member_ServiceAdjust(int64 owner,int64 cents,const char* reason,const char* actor);
static bool Member_SetBalance(xvalue* data,int64 owner,int64 legacy_cents);



// ==================== SQL 预编译初始化 ====================

// 初始化前台用户模块
void Member_Init()
{
	printf("        Member_Init \n");
	sqlite3* db = G_DB;
	if (sqlite3_exec(db,
		"CREATE INDEX IF NOT EXISTS idx_member_group ON member(groupId,isDelete);"
		"CREATE INDEX IF NOT EXISTS idx_member_balance_owner ON memberBalanceLog(memberId);"
		"CREATE INDEX IF NOT EXISTS idx_member_removed ON member(isDelete) WHERE isDelete IS NOT 0;",
		NULL, NULL, NULL) != SQLITE_OK)
		printf("[member] list indexes: %s\n", sqlite3_errmsg(db));

	/* 搜索和全量查询共用返回列，计数复用同一筛选条件。 */
#define MEMBER_LIST_COLUMNS \
	"SELECT id,username,groupId,authLevel,balance,nickname,email,phone,status,createTime,phone_verified_at,email_verified_at," \
	"EXISTS(SELECT 1 FROM member_security_question WHERE member_id=member.id)," \
	"EXISTS(SELECT 1 FROM member_security_recovery WHERE member_id=member.id AND closed_at=0 AND expires_at>unixepoch()) "
#define MEMBER_LIST_FROM "FROM member WHERE isDelete=0"
#define MEMBER_LIST_FILTER " AND (username LIKE ?1 OR nickname LIKE ?1 OR email LIKE ?1)"
#define MEMBER_LIST_ORDER " ORDER BY id DESC LIMIT ? OFFSET ?"
	sqlite3_prepare_v3(db, MEMBER_LIST_COLUMNS MEMBER_LIST_FROM MEMBER_LIST_ORDER,
		-1, SQL_PREPARE_DEFAULT, &stmt_member_all, NULL);
	sqlite3_prepare_v3(db, MEMBER_LIST_COLUMNS MEMBER_LIST_FROM MEMBER_LIST_FILTER MEMBER_LIST_ORDER,
		-1, SQL_PREPARE_DEFAULT, &stmt_member_sel, NULL);
	/* 总数用 SQLite 的整表计数，只遍历不可见记录的部分索引。IS NOT 0 也排除旧库的 NULL。 */
	sqlite3_prepare_v3(db, "SELECT (SELECT COUNT(*) FROM member)-COUNT(*) FROM member WHERE isDelete IS NOT 0",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_count_all, NULL);
	sqlite3_prepare_v3(db, "SELECT COUNT(*) " MEMBER_LIST_FROM MEMBER_LIST_FILTER,
		-1, SQL_PREPARE_DEFAULT, &stmt_member_count_sel, NULL);
#undef MEMBER_LIST_ORDER
#undef MEMBER_LIST_FILTER
#undef MEMBER_LIST_FROM
#undef MEMBER_LIST_COLUMNS

	// member 表 - 根据 ID 获取前台用户记录
	sqlite3_prepare_v3(db,
		"SELECT id, username, groupId, authLevel, balance, nickname, email, phone, avatar, status, createTime, updateTime, phone_verified_at, email_verified_at, "
		"EXISTS(SELECT 1 FROM member_security_question WHERE member_id=member.id), "
		"EXISTS(SELECT 1 FROM member_security_recovery WHERE member_id=member.id AND closed_at=0 AND expires_at>unixepoch()) "
		"FROM member WHERE id = ? AND isDelete = 0",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_get, NULL);
	
	/* 密码处理期间会释放请求锁，写入时再核对分组仍然有效。 */
	sqlite3_prepare_v3(db,
		"INSERT INTO member (username, salt, pwd, groupId, authLevel, balance, nickname, email, phone, avatar, status, createTime, updateTime, isDelete) "
		"SELECT ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0 FROM memberGroup WHERE id=?4 AND isDelete=0",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_add, NULL);
	
	// member 表 - 修改前台用户记录
	sqlite3_prepare_v3(db,
		"UPDATE member SET groupId = ?, authLevel = ?, nickname = ?, avatar = ?, status = ?, updateTime = ? WHERE id = ? AND isDelete = 0 "
		"AND EXISTS(SELECT 1 FROM memberGroup WHERE id=?1 AND isDelete=0)",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_put, NULL);
	
	// member 表 - 删除前台用户记录（软删除）
	sqlite3_prepare_v3(db,
		"UPDATE member SET isDelete = 1, updateTime = ? WHERE id = ? AND isDelete=0",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_del, NULL);
	
	/* 显式匹配 member_account_key 的部分索引条件。软删除的账号仍然占名。 */
	sqlite3_prepare_v3(db,
		"SELECT 1 FROM member WHERE username IS NOT NULL AND lower(username)=?",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_chk, NULL);
	
	// member 表 - 修改用户密码
	sqlite3_prepare_v3(db,
		"UPDATE member SET salt = ?, pwd = ?, updateTime = ? WHERE id = ? AND isDelete=0",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_pwd, NULL);
	
	// member 表 - 修改用户余额
	sqlite3_prepare_v3(db,
		"UPDATE member SET balance = ?, updateTime = ? WHERE id = ?",
		-1, SQL_PREPARE_DEFAULT, &stmt_member_balance, NULL);

	// memberGroup 表 - 根据 ID 获取前台用户组记录
	sqlite3_prepare_v3(db,
		"SELECT id, name, desc, authList, authLevel, createTime, updateTime, isDelete "
		"FROM memberGroup WHERE id = ? AND isDelete = 0",
		-1, SQL_PREPARE_DEFAULT, &stmt_mgroup_get, NULL);
	
	// memberGroup 表 - 添加前台用户组记录
	sqlite3_prepare_v3(db,
		"INSERT INTO memberGroup (name, desc, authList, authLevel, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, ?, 0)",
		-1, SQL_PREPARE_DEFAULT, &stmt_mgroup_add, NULL);
	
	// memberGroup 表 - 修改前台用户组记录
	sqlite3_prepare_v3(db,
		"UPDATE memberGroup SET name = ?, desc = ?, authList = ?, authLevel = ?, updateTime = ? WHERE id = ? AND isDelete=0",
		-1, SQL_PREPARE_DEFAULT, &stmt_mgroup_put, NULL);
	
	/* 预查用于拒绝有关联的删除请求，实际写入时再次校验。 */
#define MEMBER_GROUP_USERS "SELECT 1 FROM member WHERE groupId=?1 AND isDelete=0"
	sqlite3_prepare_v3(db,
		"UPDATE memberGroup SET isDelete=1,updateTime=?2 WHERE id=?1 AND isDelete=0 AND NOT EXISTS(" MEMBER_GROUP_USERS ")",
		-1, SQL_PREPARE_DEFAULT, &stmt_mgroup_del, NULL);
	sqlite3_prepare_v3(db, MEMBER_GROUP_USERS, -1, SQL_PREPARE_DEFAULT, &stmt_mgroup_users, NULL);
#undef MEMBER_GROUP_USERS
	
	// memberAuthGroup 表 - 根据 ID 获取前台权限分类记录
	sqlite3_prepare_v3(db,
		"SELECT id, name, desc, sort, createTime, updateTime FROM memberAuthGroup WHERE id = ? AND isDelete = 0",
		-1, SQL_PREPARE_DEFAULT, &stmt_magroup_get, NULL);
	
	// memberAuthGroup 表 - 添加前台权限分类记录
	sqlite3_prepare_v3(db,
		"INSERT INTO memberAuthGroup (name, desc, sort, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, 0)",
		-1, SQL_PREPARE_DEFAULT, &stmt_magroup_add, NULL);
	
	// memberAuthGroup 表 - 修改前台权限分类记录
	sqlite3_prepare_v3(db,
		"UPDATE memberAuthGroup SET name = ?, desc = ?, sort = ?, updateTime = ? WHERE id = ?",
		-1, SQL_PREPARE_DEFAULT, &stmt_magroup_put, NULL);
	
	// memberAuthGroup 表 - 删除前台权限分类记录（软删除）
	sqlite3_prepare_v3(db,
		"UPDATE memberAuthGroup SET isDelete = 1, updateTime = ? WHERE id = ?",
		-1, SQL_PREPARE_DEFAULT, &stmt_magroup_del, NULL);
	
	// memberAuthGroup 表 - 移动权限分类下的权限分组到默认分组
	sqlite3_prepare_v3(db,
		"UPDATE memberAuth SET groupID = 1, updateTime = ? WHERE groupID = ?",
		-1, SQL_PREPARE_DEFAULT, &stmt_magroup_mov, NULL);
	
	// memberAuth 表 - 根据 ID 获取前台权限分组记录
	sqlite3_prepare_v3(db,
		"SELECT id, groupID, name, desc, sort, createTime, updateTime FROM memberAuth WHERE id = ? AND isDelete = 0",
		-1, SQL_PREPARE_DEFAULT, &stmt_mauth_get, NULL);
	
	// memberAuth 表 - 添加前台权限分组记录
	sqlite3_prepare_v3(db,
		"INSERT INTO memberAuth (groupID, name, desc, sort, createTime, updateTime, isDelete) VALUES (?, ?, ?, ?, ?, ?, 0)",
		-1, SQL_PREPARE_DEFAULT, &stmt_mauth_add, NULL);
	
	// memberAuth 表 - 修改前台权限分组记录
	sqlite3_prepare_v3(db,
		"UPDATE memberAuth SET groupID = ?, name = ?, desc = ?, sort = ?, updateTime = ? WHERE id = ?",
		-1, SQL_PREPARE_DEFAULT, &stmt_mauth_put, NULL);
	
	// memberAuth 表 - 删除前台权限分组记录（软删除）
	sqlite3_prepare_v3(db,
		"UPDATE memberAuth SET isDelete = 1, updateTime = ? WHERE id = ?2 "
		"AND NOT EXISTS (SELECT 1 FROM uris WHERE authID = ?2 AND isBackend = 0)",
		-1, SQL_PREPARE_DEFAULT, &stmt_mauth_del, NULL);
	
	// memberAuth 表 - 移动权限分组下的 URI 权限到默认分组（仅前台 URI）
	sqlite3_prepare_v3(db,
		"UPDATE uris SET authID = 1, updateTime = ? WHERE authID = ? AND isBackend = 0 RETURNING uri, isPersistent",
		-1, SQL_PREPARE_DEFAULT, &stmt_mauth_mov, NULL);
	
	// memberBalanceLog 表 - 分页获取余额变动日志
	sqlite3_prepare_v3(db,
		"SELECT id, type, amount, balance, remark, operator, createTime "
		"FROM memberBalanceLog WHERE memberId = ? ORDER BY id DESC LIMIT ? OFFSET ?",
		-1, SQL_PREPARE_DEFAULT, &stmt_mbalance_all, NULL);
	
	// memberBalanceLog 表 - 添加余额变动日志
	sqlite3_prepare_v3(db,
		"INSERT INTO memberBalanceLog (memberId, type, amount, balance, remark, operator, createTime) VALUES (?, ?, ?, ?, ?, ?, ?)",
		-1, SQL_PREPARE_DEFAULT, &stmt_mbalance_add, NULL);
	
	// 缓存用 SQL - 获取所有前台权限分组数据
	sqlite3_prepare_v3(db,
		"SELECT id, groupID, name, desc, sort FROM memberAuth WHERE isDelete = 0 ORDER BY sort ASC",
		-1, SQL_PREPARE_DEFAULT, &stmt_cache_mauth, NULL);
	
	// 缓存用 SQL - 获取所有前台权限分类数据
	sqlite3_prepare_v3(db,
		"SELECT id, name, desc, sort FROM memberAuthGroup WHERE isDelete = 0 ORDER BY sort ASC",
		-1, SQL_PREPARE_DEFAULT, &stmt_cache_magroup, NULL);
	
	// 缓存用 SQL - 获取所有前台用户组数据
	sqlite3_prepare_v3(db,
		"SELECT id, name, authList, authLevel FROM memberGroup WHERE isDelete = 0 ORDER BY id ASC",
		-1, SQL_PREPARE_DEFAULT, &stmt_cache_mgroup, NULL);
}

/* 在请求锁内使用 XA_AccountKey 的结果，返回 ROW、DONE 或数据库错误。 */
static int Member_CheckAccountKey(const char* key)
{
	if (!stmt_member_chk) return SQLITE_ERROR;
	int rc = sqlite3_bind_text(stmt_member_chk, 1, key, -1, SQLITE_STATIC);
	if (rc == SQLITE_OK) rc = sqlite3_step(stmt_member_chk);
	DB_ResetStatement(stmt_member_chk);
	return rc;
}

// 卸载前台用户模块
void Member_Unit()
{
	printf("        Member_Unit \n");
	
	// 释放 member 表预编译语句
	if (stmt_member_all) sqlite3_finalize(stmt_member_all);
	if (stmt_member_sel) sqlite3_finalize(stmt_member_sel);
	if (stmt_member_count_all) sqlite3_finalize(stmt_member_count_all);
	if (stmt_member_count_sel) sqlite3_finalize(stmt_member_count_sel);
	if (stmt_member_get) sqlite3_finalize(stmt_member_get);
	if (stmt_member_add) sqlite3_finalize(stmt_member_add);
	if (stmt_member_put) sqlite3_finalize(stmt_member_put);
	if (stmt_member_del) sqlite3_finalize(stmt_member_del);
	if (stmt_member_chk) sqlite3_finalize(stmt_member_chk);
	if (stmt_member_pwd) sqlite3_finalize(stmt_member_pwd);
	if (stmt_member_balance) sqlite3_finalize(stmt_member_balance);
	
	// 释放 memberGroup 表预编译语句
	if (stmt_mgroup_get) sqlite3_finalize(stmt_mgroup_get);
	if (stmt_mgroup_add) sqlite3_finalize(stmt_mgroup_add);
	if (stmt_mgroup_put) sqlite3_finalize(stmt_mgroup_put);
	if (stmt_mgroup_del) sqlite3_finalize(stmt_mgroup_del);
	if (stmt_mgroup_users) sqlite3_finalize(stmt_mgroup_users);
	
	// 释放 memberAuthGroup 表预编译语句
	if (stmt_magroup_get) sqlite3_finalize(stmt_magroup_get);
	if (stmt_magroup_add) sqlite3_finalize(stmt_magroup_add);
	if (stmt_magroup_put) sqlite3_finalize(stmt_magroup_put);
	if (stmt_magroup_del) sqlite3_finalize(stmt_magroup_del);
	if (stmt_magroup_mov) sqlite3_finalize(stmt_magroup_mov);
	
	// 释放 memberAuth 表预编译语句
	if (stmt_mauth_get) sqlite3_finalize(stmt_mauth_get);
	if (stmt_mauth_add) sqlite3_finalize(stmt_mauth_add);
	if (stmt_mauth_put) sqlite3_finalize(stmt_mauth_put);
	if (stmt_mauth_del) sqlite3_finalize(stmt_mauth_del);
	if (stmt_mauth_mov) sqlite3_finalize(stmt_mauth_mov);
	
	
	// 释放 memberBalanceLog 表预编译语句
	if (stmt_mbalance_all) sqlite3_finalize(stmt_mbalance_all);
	if (stmt_mbalance_add) sqlite3_finalize(stmt_mbalance_add);
	
	// 释放缓存用预编译语句
	if (stmt_cache_mauth) sqlite3_finalize(stmt_cache_mauth);
	if (stmt_cache_magroup) sqlite3_finalize(stmt_cache_magroup);
	if (stmt_cache_mgroup) sqlite3_finalize(stmt_cache_mgroup);
}



// ==================== 余额操作函数 ====================

// 修改用户余额并记录日志
// type: 0=系统调整, 1=充值, 2=消费, 3=退款, 4=提现
// amount: 变动金额（正数增加，负数减少，单位：分）
// 返回: true=成功, false=失败
bool Member_ChangeBalance(int64 memberId, int type, int64 amount, str remark, str operator)
{
	int managed=Member_ServiceAdjust(memberId,amount,remark,operator);
	if(managed)return managed>0;
	if (!DB_BeginWrite()) return false;
	// 获取当前余额
	sqlite3_bind_int64(stmt_member_get, 1, memberId);
	if (sqlite3_step(stmt_member_get) != SQLITE_ROW) {
		sqlite3_reset(stmt_member_get);
		return DB_EndWrite(false);
	}
	int64 currentBalance = sqlite3_column_int64(stmt_member_get, 4); // balance 字段
	sqlite3_reset(stmt_member_get);
	
	// 计算新余额
	int64 newBalance = currentBalance + amount;
	if (newBalance < 0) {
		return DB_EndWrite(false); // 余额不足
	}
	
	int64 now = XAdmin_UnixNowUs();
	
	// 更新余额
	sqlite3_bind_int64(stmt_member_balance, 1, newBalance);
	sqlite3_bind_int64(stmt_member_balance, 2, now);
	sqlite3_bind_int64(stmt_member_balance, 3, memberId);
	if (!DB_Write(stmt_member_balance, true)) return DB_EndWrite(false);
	
	// 添加余额变动日志
	sqlite3_bind_int64(stmt_mbalance_add, 1, memberId);
	sqlite3_bind_int(stmt_mbalance_add, 2, type);
	sqlite3_bind_int64(stmt_mbalance_add, 3, amount);
	sqlite3_bind_int64(stmt_mbalance_add, 4, newBalance);
	sqlite3_bind_text(stmt_mbalance_add, 5, remark ? remark : (str)"", -1, NULL);
	sqlite3_bind_text(stmt_mbalance_add, 6, operator ? operator : (str)"", -1, NULL);
	sqlite3_bind_int64(stmt_mbalance_add, 7, now);
	return DB_EndWrite(DB_Write(stmt_mbalance_add, true));
}


