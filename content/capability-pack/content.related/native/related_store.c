#include "related_internal.h"

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

#ifdef XADMIN_CAP_CONTENT_CATEGORY
#define RELATED_RECENCY " ORDER BY i.update_time DESC,i.id DESC LIMIT ?4"
#define RELATED_CATEGORY " FROM content_item i INDEXED BY idx_content_category_order WHERE i.delete_time=0 AND i.is_draft=0 " \
	"AND i.status>=?3 AND i.category_id=?2 AND i.id<>?1"
#ifdef XADMIN_CAP_CONTENT_TAG
#define RELATED_SHARED_TAGS "(SELECT count(*) FROM content_tag a JOIN content_tag b ON b.tag_id=a.tag_id " \
	"WHERE a.content_id=?1 AND b.content_id=c.id)"
#else
#define RELATED_SHARED_TAGS "0"
#endif
#ifdef XADMIN_CAP_CONTENT_TOPIC
#define RELATED_SHARED_TOPICS "(SELECT count(*) FROM topic_content a JOIN topic_content b ON b.topic_id=a.topic_id " \
	"WHERE a.content_id=?1 AND b.content_id=c.id)"
#else
#define RELATED_SHARED_TOPICS "0"
#endif
#define RELATED_SCORES "SELECT c.id,c.title," RELATED_SHARED_TAGS "," RELATED_SHARED_TOPICS " FROM (SELECT i.id,i.title" RELATED_CATEGORY
#define RELATED_MANUAL " AND m.relation_type='manual' AND m.status=1 AND m.delete_time=0)"
#endif

static const char* const RelatedSql[RELATED_STATEMENT_COUNT] = {
	[RELATED_EXISTS] = "SELECT 1 FROM content_item WHERE id=?1 AND delete_time=0",
	[RELATED_SAVE] = "INSERT INTO content_related(source_content_id,related_content_id,relation_type,weight,status,create_time,update_time) "
		"VALUES(?1,?2,?3,?4,?5,?6,?6) ON CONFLICT(source_content_id,related_content_id,relation_type) WHERE delete_time=0 "
		"DO UPDATE SET weight=excluded.weight,status=excluded.status,update_time=excluded.update_time RETURNING id",
	[RELATED_EDIT] = "UPDATE content_related SET source_content_id=?1,related_content_id=?2,relation_type=?3,weight=?4,status=?5,"
		"update_time=?6 WHERE id=?7 AND delete_time=0 RETURNING id",
	[RELATED_REMOVE] = "UPDATE content_related SET delete_time=?2,update_time=?2 WHERE id=?1 AND delete_time=0",
#define RELATED_LIST(filter) \
	"SELECT r.id,r.source_content_id,coalesce(src.title,''),r.related_content_id,coalesce(dst.title,'')," \
	"r.relation_type,r.weight,r.status,r.update_time FROM content_related r LEFT JOIN content_item src ON src.id=r.source_content_id " \
	"LEFT JOIN content_item dst ON dst.id=r.related_content_id WHERE r.delete_time=0 " filter \
	" AND (?3='' OR r.relation_type=?3) AND (?4 IS NULL OR r.status=?4) ORDER BY r.update_time DESC,r.id DESC LIMIT ?5"
	[RELATED_ADMIN_LIST] = RELATED_LIST(""),
	[RELATED_ADMIN_SOURCE] = RELATED_LIST("AND r.source_content_id=?1 AND (?2<=0 OR r.related_content_id=?2)"),
	[RELATED_ADMIN_TARGET] = RELATED_LIST("AND r.related_content_id=?2"),
#undef RELATED_LIST
	[RELATED_TOTALS] = "SELECT count(*),coalesce(sum(status=1),0),coalesce(sum(status<>1),0),coalesce(sum(relation_type='manual'),0),"
		"coalesce(sum(relation_type='rule'),0),coalesce(max(update_time),0) FROM content_related WHERE delete_time=0",
	[RELATED_TYPES] = "SELECT relation_type,count(*),sum(status=1),sum(status<>1),CAST(avg(weight) AS INTEGER),max(update_time) "
		"FROM content_related WHERE delete_time=0 GROUP BY relation_type ORDER BY count(*) DESC,relation_type",
	[RELATED_SOURCE] = "SELECT title,category_id,is_draft,status FROM content_item WHERE id=?1 AND delete_time=0",
	[RELATED_RETIRE_SOURCE] = "UPDATE content_related SET delete_time=?2,update_time=?2 WHERE source_content_id=?1 AND relation_type='rule' AND delete_time=0",
	[RELATED_SOURCE_RULE] = "SELECT 1 FROM content_related WHERE source_content_id=?1 AND relation_type='rule' AND delete_time=0 LIMIT 1",
	[RELATED_RETIRE_ITEM] = "UPDATE content_related SET delete_time=?2,update_time=?2 WHERE (source_content_id=?1 OR related_content_id=?1) AND delete_time=0",
	[RELATED_ITEM_RELATION] = "SELECT 1 FROM content_related WHERE (source_content_id=?1 OR related_content_id=?1) AND delete_time=0 LIMIT 1",
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	[RELATED_CANDIDATES] = RELATED_SCORES " AND NOT EXISTS(SELECT 1 FROM content_related m WHERE m.source_content_id=?1 "
		"AND m.related_content_id=i.id" RELATED_MANUAL RELATED_RECENCY ") c",
	[RELATED_REVERSE] = RELATED_SCORES " AND NOT EXISTS(SELECT 1 FROM content_related m WHERE m.related_content_id=?1 "
		"AND m.source_content_id=i.id" RELATED_MANUAL RELATED_RECENCY ") c",
	[RELATED_RECENT] = "SELECT i.id" RELATED_CATEGORY RELATED_RECENCY,
	[RELATED_SOURCES] = "SELECT id,category_id FROM content_item WHERE delete_time=0 AND is_draft=0 AND status>=?1 AND category_id>0 "
		"ORDER BY update_time DESC,id DESC LIMIT ?2",
	[RELATED_STORE_RULE] = "INSERT INTO content_related(source_content_id,related_content_id,relation_type,weight,create_time,update_time) "
		"VALUES(?1,?2,'rule',?3,?4,?4) ON CONFLICT(source_content_id,related_content_id,relation_type) WHERE delete_time=0 "
		"DO UPDATE SET weight=excluded.weight,status=1,update_time=excluded.update_time",
#define RELATED_DIFFERENT "related_content_id=?1 AND relation_type='rule' AND delete_time=0 AND (" \
	"?3<=0 OR NOT EXISTS(SELECT 1 FROM content_item i WHERE i.id=content_related.source_content_id AND i.category_id=?3 AND i.delete_time=0))"
	[RELATED_RETIRE_DIFFERENT] = "UPDATE content_related SET delete_time=?2,update_time=?2 WHERE " RELATED_DIFFERENT,
	[RELATED_DIFFERENT_RULE] = "SELECT 1 FROM content_related WHERE " RELATED_DIFFERENT " LIMIT 1",
#undef RELATED_DIFFERENT
#endif
};

RelatedState Related;

static int Related_WeightOption(const xvalue* options, const char* key)
{
	return Pack_Limit(ValueInt(options, key), 0, 1000);
}

bool Related_Configure(const xvalue* options)
{
	Related.ruleLimit = Pack_Limit(ValueInt(options, "ruleLimit"), 5, RELATED_RULE_MAX);
	Related.publishLimit = Pack_Limit(ValueInt(options, "publishRefreshLimit"), 20, RELATED_PEERS_MAX);
	Related.maxPublic = Pack_Limit(ValueInt(options, "maxPublicRelated"), 20, 50);
	Related.maxAdmin = Pack_Limit(ValueInt(options, "maxAdminListRows"), 500, 1000);
	Related.maxSources = Pack_Limit(ValueInt(options, "maxRebuildSources"), 1000, 10000);
	Related.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 65536, 262144);
	Related.categoryWeight = Related_WeightOption(options, "categoryWeight");
	Related.tagWeight = Related_WeightOption(options, "tagWeight");
	Related.topicWeight = Related_WeightOption(options, "topicWeight");
	return true;
}

static bool Related_PrepareTargets(RelatedTargetQuery* target, bool publicOnly)
{
	if (!Content_PreparePublishedProjection(&target->query, ",r.relation_type,r.weight",
		" FROM content_related r INDEXED BY idx_related_visible_order CROSS JOIN content_item ON content_item.id=r.related_content_id",
		" AND r.source_content_id=:source AND r.delete_time=0 AND r.status=1 "
		"ORDER BY r.weight DESC,r.update_time DESC,r.id DESC LIMIT :limit", publicOnly)) return false;
	target->sourceIndex = sqlite3_bind_parameter_index(target->query.statement, ":source");
	target->limitIndex = sqlite3_bind_parameter_index(target->query.statement, ":limit");
	return target->sourceIndex > 0 && target->limitIndex > 0;
}

bool Related_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Related.db = db;
	for (size_t i = 0; i < RELATED_STATEMENT_COUNT; i++) {
		Related.stmt[i] = XP_SQL(db, RelatedSql[i]);
		if (!Related.stmt[i]) return false;
	}
	if (!Related_PrepareTargets(&Related.publicTarget, true) || !Related_PrepareTargets(&Related.adminTarget, false)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_related", xid);
	XAdminMenuDecl menu = {.key = "content.related", .title = "相关推荐",
		.type = 1, .open_type = "_component", .href = href, .sort = 290, .visible = true};
	bool ok = href && Content_RegisterPackMenu(handle, &menu) == 0;
	xrtFree(href);
	return ok;
}

void Related_Stop(void)
{
	for (size_t i = 0; i < RELATED_STATEMENT_COUNT; i++) sqlite3_finalize(Related.stmt[i]);
	sqlite3_finalize(Related.publicTarget.query.statement);
	sqlite3_finalize(Related.adminTarget.query.statement);
	memset(&Related, 0, sizeof(Related));
}

bool Related_Audit(int64 id, const char* action, const char* summary, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record("related", id, action, summary, NULL, req, session);
#else
	(void)id; (void)action; (void)summary; (void)req; (void)session;
	return true;
#endif
}

bool Related_Weights(xvalue* output)
{
	return ValueSetInt(output, "categoryWeight", Related.categoryWeight) && ValueSetInt(output, "tagWeight", Related.tagWeight) &&
		ValueSetInt(output, "topicWeight", Related.topicWeight);
}

static bool Related_CollectTargets(sqlite3_stmt* stmt, void* rows)
{
	int extra = sqlite3_column_count(stmt) - 2, rc;
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		xvalue* row = Content_ReadPublicItem(stmt);
		bool ok = row && ValueSetText(row, "relationType", (const char*)sqlite3_column_text(stmt, extra)) &&
			ValueSetInt(row, "weight", sqlite3_column_int64(stmt, extra + 1)) && ValueArrayRef(rows, row);
		xrtValueRelease(row);
		if (!ok) return false;
	}
	return rc == SQLITE_DONE;
}

bool Related_ReadTargets(int64 source, int limit, XS_RequestObject req, xvalue* session, bool admin, xvalue* rows)
{
	RelatedTargetQuery* target = admin ? &Related.adminTarget : &Related.publicTarget;
	sqlite3_stmt* stmt = target->query.statement;
	if (Pack_BindInt(stmt, target->sourceIndex, source) && Pack_BindInt(stmt, target->limitIndex, limit))
		return Content_RunPublicQuery(&target->query, req, session, Related_CollectTargets, rows);
	Pack_Reset(stmt);
	return false;
}

bool Related_DetailFields(xvalue* item, XS_RequestObject req, xvalue* session, bool admin)
{
	xvalue* rows = ValueArray();
	bool ok = rows && Related_ReadTargets(ValueInt(item, "id"), Related.maxPublic, req, session, admin, rows) && ValueSetRef(item, "relatedList", rows);
	xrtValueRelease(rows);
	return ok;
}
