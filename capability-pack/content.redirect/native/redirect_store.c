#include "redirect_internal.h"
#ifdef XADMIN_CAP_CONTENT_SLUG
#include "packs/content.slug/native/slug.h"
#endif

#define REDIRECT_FILTER " FROM content_redirect WHERE delete_time=0 " \
	"AND (?1='' OR source_path LIKE '%'||?1||'%') AND (?2='' OR target_url LIKE '%'||?2||'%') AND (?3=999 OR status=?3)"
#define REDIRECT_VALUES "INSERT INTO content_redirect(source_path,target_url,status_code,status,create_time,update_time,content_id) " \
	"VALUES(?1,?2,?3,?4,?5,?5,?6)"

static const char* const RedirectSql[] = {
	[REDIRECT_LIST_COUNT] = "SELECT count(*)" REDIRECT_FILTER,
	[REDIRECT_LIST_ROWS] = "SELECT " REDIRECT_RETURN_COLUMNS ",status,create_time,update_time" REDIRECT_FILTER " ORDER BY id DESC LIMIT ?4 OFFSET ?5",
	[REDIRECT_SOURCE] = "SELECT id FROM content_redirect WHERE source_path=?1 AND delete_time=0 AND id<>?2",
	[REDIRECT_CHAIN] = "SELECT target_url FROM content_redirect WHERE source_path=?1 AND delete_time=0 AND status=1",
	[REDIRECT_INSERT] = REDIRECT_VALUES " RETURNING id",
	[REDIRECT_EDIT] = "UPDATE content_redirect SET source_path=?1,target_url=?2,status_code=?3,status=?4,update_time=?5,content_id=?6 "
		"WHERE id=?7 AND delete_time=0 RETURNING id",
	[REDIRECT_UPSERT] = REDIRECT_VALUES " ON CONFLICT(source_path) WHERE delete_time=0 DO UPDATE SET "
		"target_url=excluded.target_url,status_code=excluded.status_code,status=excluded.status,"
		"update_time=excluded.update_time,content_id=excluded.content_id RETURNING id",
	[REDIRECT_DELETE] = "UPDATE content_redirect SET delete_time=?2,update_time=?2 WHERE id=?1 AND delete_time=0",
	[REDIRECT_RETARGET] = "UPDATE content_redirect SET target_url=?1,update_time=?2,"
		"delete_time=CASE WHEN source_path=?1 THEN ?2 ELSE 0 END WHERE content_id=?3 AND content_id>0 AND delete_time=0"
};

struct RedirectState Redirect;

static const char* Redirect_PrefixWarning(const char* path);

#ifdef XADMIN_CAP_CONTENT_SLUG
static bool Redirect_ClaimLegacyHistory(sqlite3* db)
{
	/* Use the old writer's source, target and timestamp to identify its redirects.
	 * NULL marks legacy rows. New manual rules and unmatched legacy rules use zero. */
	sqlite3_stmt* stmt = XP_SQL(db,
		"UPDATE content_redirect AS r SET content_id=coalesce((SELECT h.content_id FROM content_slug_history AS h "
		"WHERE r.status_code=301 AND r.delete_time=0 AND h.status=1 AND h.content_id>0 AND h.new_slug<>'' AND h.create_time>0 "
		"AND (h.create_time=r.create_time OR h.create_time=r.update_time) "
		"AND h.old_slug=substr(r.source_path,length(?1)+1) AND r.source_path=?1||h.old_slug "
		"AND r.target_url=?1||h.new_slug ORDER BY h.create_time DESC,h.id DESC LIMIT 1),0) WHERE r.content_id IS NULL");
	char* prefix = xrtFormat("%s/", Slug_RoutePrefix());
	bool ok = stmt && prefix && Pack_BindText(stmt, 1, prefix) && sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);
	xrtFree(prefix);
	return ok;
}
#endif

bool Redirect_Configure(const xvalue* options)
{
	Redirect.maxList = Pack_Limit(ValueInt(options, "maxListRows"), 200, 1000);
	Redirect.maxImport = Pack_Limit(ValueInt(options, "maxImportRows"), 200, 1000);
	Redirect.maxBody = Pack_Limit(ValueInt(options, "maxRequestBytes"), 262144, 1048576);
	Redirect.pretty = !ValueHas(options, "enablePrettyRedirectRoute") || ValueBool(options, "enablePrettyRedirectRoute");
	const char* prefix = ValueText(options, "redirectRoutePrefix");
	Redirect.prefixOption = xrtStrDup(prefix && *prefix ? prefix : "/{pluginXid}/r");
	return Redirect.prefixOption != NULL;
}

bool Redirect_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid)
{
	Redirect.db = db;
#ifdef XADMIN_CAP_CONTENT_SLUG
	if (!Redirect_ClaimLegacyHistory(db)) return false;
#endif
	for (size_t i = 0; i < REDIRECT_STATEMENT_COUNT; i++)
		if (!(Redirect.stmt[i] = XP_SQL(db, RedirectSql[i]))) return false;
	if (!Content_PreparePublicQuery(&Redirect.hit,
		"UPDATE content_redirect SET hit_count=hit_count+1,last_hit_time=:now,update_time=:now "
		"WHERE source_path=:path AND status=1 AND delete_time=0 "
		"AND (content_id IS NULL OR content_id=0 OR EXISTS(SELECT 1 FROM content_item",
		" AND content_item.id=content_redirect.content_id)) RETURNING " REDIRECT_RETURN_COLUMNS)) return false;
	Redirect.hitPath = sqlite3_bind_parameter_index(Redirect.hit.statement, ":path");
	Redirect.hitTime = sqlite3_bind_parameter_index(Redirect.hit.statement, ":now");
	Redirect.prefix = RouteRules_Prefix(Redirect.prefixOption, xid, "/r");
	if (!Redirect.hitPath || !Redirect.hitTime || !Redirect.prefix) return false;
	ContentRouteRuleProvider provider = {.package = "content.redirect", .type = "redirect", .prefix = Redirect.prefix,
		.capture = "target", .description = "content.redirect public redirect", .warning = Redirect_PrefixWarning(Redirect.prefix),
		.handler = Redirect_Resolve, .defaultHandler = Redirect_Resolve, .priority = 850, .tail = true, .enabled = Redirect.pretty};
	if (!RouteRules_AddProvider(&provider)) return false;
	char* href = xrtFormat("/admin/view/plugin/%s/pack/content_redirect", xid);
	XAdminMenuDecl menu = {.key = "content.redirect", .parent_id = Content_PackMenuParent(), .title = "跳转规则",
		.type = 1, .open_type = "_component", .href = href, .sort = 220, .visible = true};
	bool ok = href && XAdmin_RegisterMenu(handle, &menu, NULL, NULL) == 0;
	xrtFree(href);
	return ok;
}

void Redirect_Stop(void)
{
	for (size_t i = 0; i < REDIRECT_STATEMENT_COUNT; i++) sqlite3_finalize(Redirect.stmt[i]);
	sqlite3_finalize(Redirect.hit.statement);
	xrtFree(Redirect.prefixOption);
	xrtFree(Redirect.prefix);
	memset(&Redirect, 0, sizeof(Redirect));
}

bool Redirect_SafeTarget(const char* input, size_t size)
{
	if (!input || !size || input[0] == ' ' || strlen(input) != size) return false;
	for (const unsigned char* p = (const unsigned char*)input; *p; p++)
		if (*p < 32 || *p == 127) return false;
	return true;
}

bool Redirect_NormalizePath(const char* input, char path[REDIRECT_PATH_CAPACITY])
{
	if (!input) return false;
	size_t length = strlen(input);
	size_t slash = *input != '/';
	if (length >= REDIRECT_PATH_CAPACITY - slash || !Redirect_SafeTarget(input, length)) return false;
	if (slash) path[0] = '/';
	memcpy(path + slash, input, length + 1);
	return true;
}

const char* Redirect_Parse(const xvalue* input, RedirectInput* rule)
{
	xstrview source = {0}, target = {0};
	memset(rule, 0, sizeof(*rule));
	rule->code = ValueInt(input, "statusCode") == 302 ? 302 : 301;
	rule->enabled = ValueInt(input, "status") != 0;
	if (!xrtValueGetString(ValueGet(input, "sourcePath"), &source) || !source.Size ||
		strlen(source.Data) != source.Size || !Redirect_NormalizePath(source.Data, rule->source)) return "sourcePath is required";
	if (!xrtValueGetString(ValueGet(input, "targetUrl"), &target) || !target.Size) return "targetUrl is required";
	if (!Redirect_SafeTarget(target.Data, target.Size)) return "invalid redirect target";
	rule->target = target.Data;
	return !strcmp(rule->source, rule->target) ? "redirect loop is not allowed" : NULL;
}

static const char* Redirect_PrefixWarning(const char* path)
{
	if (!strcmp(path, "/")) return "redirect sourcePath is site root; verify it will not hide the public home page";
	if (!strncmp(path, "/admin", 6) || !strncmp(path, "/api", 4))
		return "redirect sourcePath overlaps admin/API prefix; verify permission and route ownership before publishing";
	static const char* const assets[] = {"/css", "/js", "/img", "/res", "/static", "/uploads", "/plugin-static"};
	for (size_t i = 0; i < sizeof(assets) / sizeof(*assets); i++)
		if (!strncmp(path, assets[i], strlen(assets[i]))) return "redirect sourcePath looks like a static resource path";
	return NULL;
}

const char* Redirect_Warning(const RedirectInput* rule, const xvalue* batch)
{
	const char* warning = Redirect_PrefixWarning(rule->source);
	if (!warning) warning = Redirect_PrefixWarning(Redirect.prefix);
	if (warning || rule->target[0] != '/' || rule->target[1] == '/') return warning;
	char path[REDIRECT_PATH_CAPACITY], next[REDIRECT_PATH_CAPACITY];
	if (!Redirect_NormalizePath(rule->target, path)) return NULL;
	sqlite3_stmt* stmt = Redirect.stmt[REDIRECT_CHAIN];
	for (int depth = 0; depth < 8; depth++) {
		if (!strcmp(path, rule->source)) return "redirect target forms a loop";
		const char* target = batch ? ValueText(batch, path) : NULL;
		if (!target && Pack_BindText(stmt, 1, path) && sqlite3_step(stmt) == SQLITE_ROW)
			target = (const char*)sqlite3_column_text(stmt, 0);
		bool exists = target && *target;
		bool local = exists && target[0] == '/' && target[1] != '/' && Redirect_NormalizePath(target, next);
		Pack_Reset(stmt);
		if (!local) return exists || depth ? "redirect target is also a redirect source; verify chained redirect depth" : NULL;
		memcpy(path, next, strlen(next) + 1);
	}
	return "redirect chain depth reaches submit-time check limit 8; verify redirect ownership";
}

bool Redirect_Write(enum RedirectStatement operation, const RedirectInput* rule, int64 owner, int64* id)
{
	sqlite3_stmt* stmt = Redirect.stmt[operation];
	bool ok = Pack_BindText(stmt, 1, rule->source) && Pack_BindText(stmt, 2, rule->target) &&
		Pack_BindInt(stmt, 3, rule->code) && Pack_BindInt(stmt, 4, rule->enabled) &&
		Pack_BindInt(stmt, 5, xrtNow()) && Pack_BindInt(stmt, 6, owner) &&
		(operation != REDIRECT_EDIT || Pack_BindInt(stmt, 7, *id));
	if (ok && sqlite3_step(stmt) == SQLITE_ROW) {
		*id = sqlite3_column_int64(stmt, 0);
		ok = *id > 0 && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(Redirect.db) == 1;
	} else ok = false;
	Pack_Reset(stmt);
	return ok;
}

bool Redirect_SlugChanged(int64 id, const char* source, const char* target)
{
	RedirectInput rule = {.target = target, .code = 301, .enabled = true};
	if (!Redirect_NormalizePath(source, rule.source) || !Redirect_SafeTarget(target, strlen(target))) return false;
	if (!strcmp(rule.source, target)) return true;
	sqlite3_stmt* stmt = Redirect.stmt[REDIRECT_RETARGET];
	int64 ruleId = 0;
	return Pack_Done(stmt, Pack_BindText(stmt, 1, target) && Pack_BindInt(stmt, 2, xrtNow()) && Pack_BindInt(stmt, 3, id)) &&
		Redirect_Write(REDIRECT_UPSERT, &rule, id, &ruleId);
}
