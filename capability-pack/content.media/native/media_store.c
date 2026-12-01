#include "media_internal.h"

#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
#include "packs/content.audit-log/native/audit_log.h"
#endif

MediaState Media;

#define ADMIN_ROW "SELECT " MEDIA_ROW "," MEDIA_REF_COUNT " FROM content_media m WHERE m.delete_time=0"
#define MEDIA_ORDER " ORDER BY m.id DESC LIMIT ?1"
#define REF_ROW "SELECT r.id,r.media_id,m.title,m.url,r.content_id,i.title,r.ref_type,r.create_time " \
	"FROM content_media_ref r JOIN content_media m ON m.id=r.media_id " \
	"LEFT JOIN content_item i ON i.id=r.content_id AND i.delete_time=0 WHERE m.delete_time=0"
#define REF_ORDER " ORDER BY r.create_time DESC,r.id DESC LIMIT ?1"
#define CONTENT_MEDIA_ROWS "SELECT m.id,m.title,m.url,m.mime,m.size,r.ref_type FROM content_media_ref r " \
	"JOIN content_media m ON m.id=r.media_id WHERE r.content_id=?1 AND m.delete_time=0"
#define CONTENT_MEDIA_ORDER " ORDER BY r.position,r.id LIMIT ?2"

static const char* const MediaSql[] = {
	[MEDIA_ADMIN_ALL] = ADMIN_ROW MEDIA_ORDER,
	[MEDIA_ADMIN_MIME] = ADMIN_ROW " AND m.mime=?2" MEDIA_ORDER,
	[MEDIA_ADMIN_STATUS] = ADMIN_ROW " AND m.status=?2" MEDIA_ORDER,
	[MEDIA_ADMIN_MIME_STATUS] = ADMIN_ROW " AND m.mime=?2 AND m.status=?3" MEDIA_ORDER,
	[MEDIA_REF_ALL] = REF_ROW REF_ORDER,
	[MEDIA_REF_ONE] = REF_ROW " AND r.media_id=?2" REF_ORDER,
	[MEDIA_DETAILS_ADMIN] = CONTENT_MEDIA_ROWS CONTENT_MEDIA_ORDER,
	[MEDIA_DETAILS_PUBLIC] = CONTENT_MEDIA_ROWS " AND m.status=1" CONTENT_MEDIA_ORDER,
	[MEDIA_LINKS] = "SELECT media_id,position FROM content_media_ref WHERE content_id=?1 AND ref_type=?2 ORDER BY media_id",
	[MEDIA_LINK_SET] = "INSERT INTO content_media_ref(media_id,content_id,ref_type,create_time,position) VALUES(?1,?2,?3,?4,?5) "
		"ON CONFLICT(media_id,content_id,ref_type) DO UPDATE SET position=excluded.position",
	[MEDIA_LINK_REMOVE] = "DELETE FROM content_media_ref WHERE media_id=?1 AND content_id=?2 AND ref_type=?3",
	[MEDIA_LINK_CLEAR] = "DELETE FROM content_media_ref WHERE content_id=?1",
	[MEDIA_STORED_REFS] = "SELECT media_id,ref_type FROM content_media_ref WHERE content_id=?1 ORDER BY position,id",
	[MEDIA_INSERT] = "INSERT INTO content_media(attachment_xid,title,url,mime,ext,size,width,height,status,create_time,update_time) "
		"VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?10)",
	[MEDIA_UPDATE] = "UPDATE content_media SET attachment_xid=?1,title=?2,url=?3,mime=?4,ext=?5,size=?6,width=?7,height=?8,"
		"status=?9,update_time=?10 WHERE id=?11 AND delete_time=0",
	[MEDIA_DELETE] = "UPDATE content_media SET delete_time=?1,update_time=?1 WHERE id=?2 AND delete_time=0 "
		"AND NOT EXISTS(SELECT 1 FROM content_media_ref WHERE media_id=?2)",
	[MEDIA_STATUS] = "UPDATE content_media SET status=?3,update_time=?1 WHERE id=?2 AND delete_time=0",
	[MEDIA_HAS_REFS] = "SELECT 1 FROM content_media_ref WHERE media_id=?1 LIMIT 1"
};

static bool Media_RepairModelFields(void)
{
	const char* cover = NULL, *body = NULL;
	for (const ContentModelColumn* col = Content_ModelColumns(); col->name; col++) {
		if (!strcmp(col->name, "cover_media_id")) cover = col->column;
		if (!strcmp(col->name, "media_ids")) body = col->column;
	}
	if (!cover || !body) return false;
	char* sql = sqlite3_mprintf(
		"UPDATE content_item SET \"%w\"=(SELECT media_id FROM content_media_ref r WHERE r.content_id=content_item.id "
		"AND ref_type='cover' ORDER BY position,id LIMIT 1) WHERE delete_time=0 AND \"%w\" IS NULL "
		"AND id IN (SELECT content_id FROM content_media_ref WHERE ref_type='cover');"
		"UPDATE content_item SET \"%w\"=(SELECT group_concat(media_id,',') FROM (SELECT media_id FROM content_media_ref r "
		"WHERE r.content_id=content_item.id AND ref_type='body' ORDER BY position,id)) WHERE delete_time=0 AND \"%w\" IS NULL "
		"AND id IN (SELECT content_id FROM content_media_ref WHERE ref_type='body');",
		cover, cover, body, body);
	bool ok = sql && Pack_Exec(Media.db, sql);
	sqlite3_free(sql);
	return ok;
}

bool Media_Configure(const xvalue* config)
{
	Media.listMax = Pack_Limit(ValueInt(config, "maxListRows"), 500, 2000);
	Media.refMax = Pack_Limit(ValueInt(config, "maxRefListRows"), 300, 1000);
	Media.detailMax = Pack_Limit(ValueInt(config, "maxDetailMediaRows"), 50, 200);
	Media.publicRefMax = Pack_Limit(ValueInt(config, "maxPublicRefCheckRows"), 100, 1000);
	Media.batchMax = Pack_Limit(ValueInt(config, "maxBatchRows"), 200, 1000);
	Media.requestMax = Pack_Limit(ValueInt(config, "maxRequestBytes"), 262144, 1048576);
	Media.dimensionMax = Pack_Limit(ValueInt(config, "maxImageDimension"), 100000, 100000);
	Media.sizeMax = Pack_Limit(ValueInt(config, "maxAssetSizeBytes"), 0, INT32_MAX);
	Media.detect = !ValueHas(config, "serverDetectImageSize") || ValueBool(config, "serverDetectImageSize");
	const char* mime = ValueText(config, "allowedMimeTypes");
	Media.mimeAllow = xrtStrDup(mime ? mime : "");
	return Media.mimeAllow != NULL;
}

bool Media_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Media.db = db;
	Media.handle = handle;
	Media.staticPrefix = xrtFormat("/plugin-static/%s/", xid);
	if (!Media.staticPrefix) return false;
	for (size_t i = 0; i < MEDIA_QUERY_COUNT; i++)
		if (sqlite3_prepare_v3(db, MediaSql[i], -1, SQLITE_PREPARE_PERSISTENT, &Media.sql[i], NULL) != SQLITE_OK) return false;
	if (!Media_PreparePublic() || !Media_RepairModelFields()) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_media", xid);
	XAdminMenuDecl menu = {.key = "content.media", .parent_id = Content_PackMenuParent(), .title = "媒体资源",
		.type = 1, .open_type = "_component", .href = href, .sort = 240, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Media_Stop(void)
{
	for (size_t i = 0; i < MEDIA_QUERY_COUNT; i++) sqlite3_finalize(Media.sql[i]);
	sqlite3_finalize(Media.publicList.statement);
	sqlite3_finalize(Media.publicDetail.statement);
	xrtFree(Media.staticPrefix);
	xrtFree(Media.mimeAllow);
	memset(&Media, 0, sizeof(Media));
}

bool Media_Blank(const char* value)
{
	return !value || !value[strspn(value, " \t\r\n")];
}

bool Media_Audit(int64 id, const char* action, const char* subject, const char* details, XS_RequestObject req, xvalue* session)
{
#ifdef XADMIN_CAP_CONTENT_AUDIT_LOG
	return AuditLog_Record("media", id, action, subject, details, req, session);
#else
	(void)id; (void)action; (void)subject; (void)details; (void)req; (void)session;
	return true;
#endif
}

void Media_Page(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host; (void)session;
	if (Pack_Method(req, resp, XHTTP_METHOD_GET))
		xsHttpReplyAuto(resp, 200, "Content-Type: text/html; charset=utf-8\r\nCache-Control: private, no-store\r\n",
			MediaWorkbench, strlen(MediaWorkbench));
}
