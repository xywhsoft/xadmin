#include "category_internal.h"
#if defined(XADMIN_CAP_CONTENT_SITEMAP) && defined(XADMIN_CAP_CONTENT_ACCESS)
#include "packs/content.sitemap/native/sitemap.h"
#endif
#include <string.h>

typedef struct CategoryNode {
	char* slug;
	char* path;
	int64 level;
} CategoryNode;

typedef struct CategoryPlacement {
	CategoryNode old;
	char* oldEnd;
	char* path;
	int64 level;
	int64 descendants;
} CategoryPlacement;

static bool Category_LoadNode(int64 id, CategoryNode* node)
{
	sqlite3_stmt* stmt = Category.stmt[CAT_NODE];
	bool ok = Category_Int(stmt, 1, id) && sqlite3_step(stmt) == SQLITE_ROW;
	if (ok) {
		node->slug = xrtStrDup((const char*)sqlite3_column_text(stmt, 0));
		node->path = xrtStrDup((const char*)sqlite3_column_text(stmt, 1));
		node->level = sqlite3_column_int64(stmt, 2);
		ok = node->slug && node->path && *node->path == '/' && node->level >= 0 && node->level < 32;
		if (ok) ok = node->path[strlen(node->path) - 1] == '/';
	}
	Category_Reset(stmt);
	return ok;
}

static void Category_FreeNode(CategoryNode* node)
{
	xrtFree(node->slug);
	xrtFree(node->path);
}

static void Category_FreePlacement(CategoryPlacement* placement)
{
	Category_FreeNode(&placement->old);
	xrtFree(placement->oldEnd);
	xrtFree(placement->path);
}

static bool Category_ValidSlug(const char* slug)
{
	if (!slug || !*slug || strstr(slug, "..")) return false;
	for (; *slug; slug++)
		if ((unsigned char)*slug <= 32 || strchr("/\\:?#%", *slug)) return false;
	return true;
}

static const char* Category_PlanPlacement(int64 id, int64 parentId, const char* slug, CategoryPlacement* placement)
{
	if (id > 0 && parentId == id) return "parent category cannot be itself";
	if (id > 0 && !Category_LoadNode(id, &placement->old)) return "category not found or has an invalid path";
	CategoryNode parent = {0};
	const char* error = NULL;
	if (parentId > 0 && !Category_LoadNode(parentId, &parent)) error = "parent category not found";
	if (!error && parent.path && placement->old.path &&
		!strncmp(parent.path, placement->old.path, strlen(placement->old.path))) error = "parent category cannot be descendant";
	if (!error) placement->level = parentId > 0 ? parent.level + 1 : 0;
	if (!error && (placement->level < 0 || placement->level >= Category.maxDepth)) error = "category tree exceeds maxDepth";
	if (!error && placement->old.path) {
		placement->oldEnd = xrtStrDup(placement->old.path);
		if (!placement->oldEnd) error = "could not plan category move";
		else {
			/* All stored paths end in /, whose next byte in BINARY order is 0. */
			placement->oldEnd[strlen(placement->oldEnd) - 1] = '0';
			sqlite3_stmt* depth = Category.stmt[CAT_DESCENDANT_LEVEL];
			if (!Category_Text(depth, 1, placement->old.path) || !Category_Text(depth, 2, placement->oldEnd) ||
				!Category_Int(depth, 3, placement->old.level) || sqlite3_step(depth) != SQLITE_ROW)
				error = "could not read category depth";
			else if (sqlite3_column_int64(depth, 0) - placement->old.level >= Category.maxDepth - placement->level)
				error = "category tree exceeds maxDepth";
			/* The depth scan includes the node, but the rewrite excludes it. */
			else placement->descendants = sqlite3_column_int64(depth, 1);
			Category_Reset(depth);
		}
	}
	if (!error) {
		placement->path = xrtFormat("%s%s/", parent.path ? parent.path : "/", slug ? slug : placement->old.slug);
		if (!placement->path) error = "could not plan category path";
	}
	Category_FreeNode(&parent);
	return error;
}

static bool Category_MoveChildren(int64 id, const CategoryPlacement* placement, int64 now)
{
	if (!placement->old.path || !strcmp(placement->old.path, placement->path)) return true;
	sqlite3_stmt* stmt = Category.stmt[CAT_DESCENDANT_MOVE];
	bool ok = Category_Text(stmt, 1, placement->old.path) && Category_Text(stmt, 2, placement->oldEnd) &&
		Category_Text(stmt, 3, placement->path) && Category_Int(stmt, 4, placement->level - placement->old.level) &&
		Category_Int(stmt, 5, now) && Category_Int(stmt, 6, id) && sqlite3_step(stmt) == SQLITE_DONE &&
		sqlite3_changes64(Category.db) == placement->descendants;
	Category_Reset(stmt);
	return ok;
}

static bool Category_SaveNode(const xvalue* form, int64* id, int64 parentId, const CategoryPlacement* placement, int64 now)
{
	sqlite3_stmt* stmt = Category.stmt[*id <= 0 ? CAT_INSERT : CAT_UPDATE];
	bool ok = Category_Int(stmt, 1, parentId) && Category_Text(stmt, 2, ValueText(form, "title")) &&
		Category_Text(stmt, 3, ValueText(form, "slug")) && Category_Text(stmt, 4, placement->path) &&
		Category_Int(stmt, 5, placement->level) && Category_Int(stmt, 6, ValueInt(form, "sort")) &&
		Category_Int(stmt, 7, ValueInt(form, "status") != 0) && Category_Text(stmt, 8, ValueText(form, "description")) &&
		Category_Text(stmt, 9, ValueText(form, "coverUrl")) && Category_Text(stmt, 10, ValueText(form, "templateKey")) &&
		Category_Text(stmt, 11, ValueText(form, "seoTitle")) && Category_Text(stmt, 12, ValueText(form, "seoKeywords")) &&
		Category_Text(stmt, 13, ValueText(form, "seoDescription")) && Category_Int(stmt, 14, now) &&
		(*id <= 0 || Category_Int(stmt, 15, *id)) && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(Category.db) == 1;
	if (ok && *id <= 0) *id = sqlite3_last_insert_rowid(Category.db);
	Category_Reset(stmt);
	return ok;
}

#if defined(XADMIN_CAP_CONTENT_STATIC) && defined(XADMIN_CAP_CONTENT_ACCESS)
#include "packs/content.static/native/static_pack.h"
#endif

static bool Category_RefreshMovedAccess(int64 id)
{
#if defined(XADMIN_CAP_CONTENT_STATIC) && defined(XADMIN_CAP_CONTENT_ACCESS)
	return StaticPack_QueueAccess(Category.db, -id);
#else
	(void)id;
	return true;
#endif
}

static bool Category_CommitTree(bool changed)
{
#if defined(XADMIN_CAP_CONTENT_SITEMAP) && defined(XADMIN_CAP_CONTENT_ACCESS)
	if (changed && !Sitemap_Invalidate(Category.db, "category-change")) return false;
#else
	(void)changed;
#endif
	return Category_Exec("COMMIT");
}

void Category_Save(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* form = Category_Body(req, resp);
	if (!form) return;
	const char* title = ValueText(form, "title"), *slug = ValueText(form, "slug");
	const char* titleStart = title;
	while (titleStart && *titleStart && (unsigned char)*titleStart <= 32) titleStart++;
	const char* error = !titleStart || !*titleStart || !slug || !*slug ? "title and slug are required" :
		!Category_ValidSlug(slug) ? "category slug is invalid" : NULL;
	int64 id = ValueInt(form, "id"), parentId = ValueInt(form, "parentId");
	if (parentId < 0) parentId = 0;
	bool create = id <= 0;
	CategoryPlacement placement = {0};
	xvalue* result = NULL;
	if (!error && !Category_Exec("BEGIN IMMEDIATE")) error = "could not begin category save";
	else if (!error) {
		error = Category_PlanPlacement(id, parentId, slug, &placement);
		int64 now = xrtNow();
		if (!error && !Category_SaveNode(form, &id, parentId, &placement, now)) error = "category save failed";
		if (!error && !Category_MoveChildren(id, &placement, now)) error = "descendant path rewrite failed";
		if (!error && !create && !Category_RefreshMovedAccess(id)) error = "could not queue static access refresh";
		if (!error && !Category_Audit(create ? "category.create" : "category.update", id, title, req, session))
			error = "could not write category audit";
		if (!error && !Category_CommitTree(true)) error = "could not commit category save";
		if (error) Category_Exec("ROLLBACK");
		else {
			result = ValueObject();
			if (result) {
				ValueSetInt(result, "id", id);
				ValueSetBool(result, "descendantPathsUpdated", true);
			}
		}
	}
	Category_FreePlacement(&placement);
	xrtValueRelease(form);
	Category_Reply(resp, 200, error, result);
}

void Category_Delete(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* form = Category_Body(req, resp);
	if (!form) return;
	int64 id = ValueInt(form, "id");
	xrtValueRelease(form);
	if (id <= 0) { Category_Reply(resp, 200, "id is required", NULL); return; }
	if (!Category_Exec("BEGIN IMMEDIATE")) { Category_Reply(resp, 200, "could not begin category deletion", NULL); return; }
	xvalue* row = Category_GetAdminRow(id);
	int64 children = ValueInt(row, "childCount"), contents = ValueInt(row, "contentCount");
	const char* error = !row ? "category not found" : children > 0 ? "category has child categories" :
		contents > 0 ? "category has contents" : NULL;
	xrtValueRelease(row);
	if (!error) {
		sqlite3_stmt* stmt = Category.stmt[CAT_DELETE];
		bool ok = Category_Int(stmt, 1, xrtNow()) && Category_Int(stmt, 2, id) && sqlite3_step(stmt) == SQLITE_DONE &&
			sqlite3_changes(Category.db) == 1;
		Category_Reset(stmt);
		if (!ok || !Category_Audit("category.delete", id, "delete category", req, session) || !Category_CommitTree(true))
			error = "category delete failed";
	}
	if (error) Category_Exec("ROLLBACK");
	xvalue* result = ValueObject();
	if (result) {
		if (!error) ValueSetInt(result, "id", id);
		else if (children > 0 || contents > 0) {
			ValueSetInt(result, "childCount", children);
			ValueSetInt(result, "contentCount", contents);
		}
	}
	Category_Reply(resp, 200, error, result);
}

static bool Category_ApplySort(int64 id, int64 parentId, int64 sort, int64 now, const CategoryPlacement* placement)
{
	sqlite3_stmt* stmt = Category.stmt[placement ? CAT_MOVE : CAT_SORT];
	bool bound = placement ? Category_Int(stmt, 1, parentId) && Category_Text(stmt, 2, placement->path) &&
		Category_Int(stmt, 3, placement->level) && Category_Int(stmt, 4, sort) && Category_Int(stmt, 5, now) && Category_Int(stmt, 6, id) :
		Category_Int(stmt, 1, sort) && Category_Int(stmt, 2, now) && Category_Int(stmt, 3, id);
	bool ok = bound && sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(Category.db) == 1;
	Category_Reset(stmt);
	return ok;
}

static bool Category_SortItem(const xvalue* item, xvalue* rows, size_t index, int64 now, int64* updated, int64* pathFailures)
{
	xvalue* row = ValueObject();
	if (!row) return false;
	bool move = ValueHas(item, "parentId");
	int64 id = ValueInt(item, "id"), parentId = ValueInt(item, "parentId"), sort = ValueInt(item, "sort");
	if (parentId < 0) parentId = 0;
	CategoryPlacement placement = {0};
	const char* error = xrtValueType(item) != XVALUE_OBJECT ? "invalid item" : id <= 0 ? "invalid id" : NULL;
	if (!error && move) error = Category_PlanPlacement(id, parentId, NULL, &placement);
	bool ok = true;
	if (!error) {
		ok = Category_Exec("SAVEPOINT category_sort_item");
		if (ok) {
			if (!Category_ApplySort(id, parentId, sort, now, move ? &placement : NULL)) error = "category sort failed";
			else if (move && !Category_MoveChildren(id, &placement, now)) {
				(*pathFailures)++;
				error = "descendant path rewrite failed";
			} else if (move && !Category_RefreshMovedAccess(id)) error = "could not queue static access refresh";
			if (error) ok = Category_Exec("ROLLBACK TO category_sort_item");
			ok = ok && Category_Exec("RELEASE category_sort_item");
			if (ok && !error) (*updated)++;
		}
	}
	ok = ok && ValueSetInt(row, "rowIndex", index + 1) && ValueSetInt(row, "id", id) && ValueSetInt(row, "parentId", parentId) &&
		ValueSetInt(row, "sort", sort) && ValueSetBool(row, "moveParent", move) && ValueSetBool(row, "updated", !error) &&
		ValueSetBool(row, "descendantPathsUpdated", move && !error) && ValueSetText(row, "message", error ? error : "updated") &&
		(!placement.old.path || ValueSetText(row, "oldPath", placement.old.path)) &&
		(!placement.path || ValueSetText(row, "newPath", placement.path)) && ValueArrayRef(rows, row);
	Category_FreePlacement(&placement);
	xrtValueRelease(row);
	return ok;
}

void Category_Sort(XS_ServerObject server, XS_HostObject host, XS_RequestObject req, XS_ResponseObject resp, xvalue* session)
{
	(void)server; (void)host;
	xvalue* form = Category_Body(req, resp);
	if (!form) return;
	const xvalue* items = ValueGet(form, "items");
	size_t count = ValueCount(items);
	if (xrtValueType(items) != XVALUE_ARRAY || count > (size_t)Category.maxSortRows) {
		const char* error = xrtValueType(items) != XVALUE_ARRAY ? "items is required" : "category sort rows exceeded configured limit";
		xrtValueRelease(form);
		Category_Reply(resp, 200, error, NULL);
		return;
	}
	xvalue* rows = ValueArray(), *result = ValueObject();
	bool began = rows && result && Category_Exec("BEGIN IMMEDIATE");
	bool ok = began;
	int64 updated = 0, pathFailures = 0, now = xrtNow();
	for (size_t i = 0; ok && i < count; i++)
		ok = Category_SortItem(xrtValueArrayGet(items, i), rows, i, now, &updated, &pathFailures);
	ok = ok && ValueSetInt(result, "updated", updated) && ValueSetInt(result, "descendantPathFailures", pathFailures) &&
		ValueSetInt(result, "maxSortRows", Category.maxSortRows) && ValueSetRef(result, "rows", rows) &&
		(!updated || Category_Audit("category.sort", 0, "sort categories", req, session)) && Category_CommitTree(updated > 0);
	if (began && !ok) Category_Exec("ROLLBACK");
	xrtValueRelease(rows);
	xrtValueRelease(form);
	Category_Reply(resp, 200, ok ? NULL : "category sort failed", result);
}
