#include "media_internal.h"

#define MEDIA_MAX_BODY_REFS 4096u

typedef struct MediaLink { int64 id, position; } MediaLink;

static const xvalue* Media_Field(const xvalue* data, const char* name, const char* alias)
{
	const xvalue* value = ValueGet(data, name);
	return value ? value : ValueGet(data, alias);
}

static int64 Media_Id(const xvalue* value)
{
	int64 id = 0;
	if (xrtValueGetInt(value, &id)) return id;
	const char* text = ValueTextOf(value);
	return text && xrtIntParse(xrtStrView(text), 10, XNUMBER_PARSE_SPACE, &id) ? id : 0;
}

static bool Media_AddLink(xarray* links, int64 id)
{
	if (id <= 0) return true;
	MediaLink link = {id, links->Count + 1};
	return links->Count < MEDIA_MAX_BODY_REFS && xrtArrayPush(links, &link);
}

static bool Media_ParseLinks(const xvalue* value, xarray* links)
{
	if (xrtValueType(value) == XVALUE_ARRAY) {
		if (ValueCount(value) > MEDIA_MAX_BODY_REFS) return false;
		for (size_t i = 0; i < ValueCount(value); i++)
			if (!Media_AddLink(links, Media_Id(xrtValueArrayGet(value, i)))) return false;
		return true;
	}
	const char* text = ValueTextOf(value);
	if (!text) return xrtValueType(value) == XVALUE_NULL || !value;
	text += strspn(text, " \t\r\n");
	if (*text == '[') {
		xvalue* list = xrtJsonParse(xrtStrView(text));
		bool ok = xrtValueType(list) == XVALUE_ARRAY && Media_ParseLinks(list, links);
		xrtValueRelease(list);
		return ok;
	}
	while (*text) {
		const char* end = strchr(text, ',');
		size_t length = end ? (size_t)(end - text) : strlen(text);
		int64 id = 0;
		if (xrtIntParse(xrtStrViewN(text, length), 10, XNUMBER_PARSE_SPACE, &id) && !Media_AddLink(links, id)) return false;
		if (!end) break;
		text = end + 1;
	}
	return true;
}

static char* Media_LinksText(const xvalue* value)
{
	xarray links = {0};
	xstrbuf text = {0};
	bool ok = xrtArrayInit(&links, sizeof(MediaLink)) && Media_ParseLinks(value, &links);
	for (size_t i = 0; ok && i < links.Count; i++) {
		const MediaLink* link = xrtArrayGet(&links, i);
		ok = xrtStrBufAppendFormat(&text, i ? ",%lld" : "%lld", (long long)link->id);
	}
	char* result = ok ? text.Size ? xrtStrBufTake(&text) : xrtStrDup("") : NULL;
	xrtStrBufFree(&text);
	xrtArrayUnit(&links);
	return result;
}

static bool Media_RestoreOmitted(ContentMutation* change, bool cover, bool body)
{
	if (change->id <= 0 || (!cover && !body)) return true;
	sqlite3_stmt* stmt = Media.sql[MEDIA_STORED_REFS];
	xstrbuf ids = {0};
	int64 coverId = 0;
	bool ok = Pack_BindInt(stmt, 1, change->id);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char* type = (const char*)sqlite3_column_text(stmt, 1);
		int64 id = sqlite3_column_int64(stmt, 0);
		if (cover && !coverId && !strcmp(type, "cover")) coverId = id;
		if (body && !strcmp(type, "body")) ok = xrtStrBufAppendFormat(&ids, ids.Size ? ",%lld" : "%lld", (long long)id);
	}
	Pack_Reset(stmt);
	ok = ok && rc == SQLITE_DONE;
	if (ok && (coverId || ids.Size)) {
		xvalue* data = Content_EditMutationData(change);
		ok = data && (!coverId || ValueSetInt(data, "cover_media_id", coverId)) &&
			(!ids.Size || ValueSetText(data, "media_ids", ids.Data));
	}
	xrtStrBufFree(&ids);
	return ok;
}

const char* Media_PrepareWrite(sqlite3* db, ContentMutation* change)
{
	if (change->kind != CONTENT_SAVE_ITEM || change->stateWrite) return NULL;
	if (db != Media.db) return "media connection is not available";
	if (change->origin != CONTENT_MUTATION_RESTORE &&
		!Media_RestoreOmitted(change, !Media_Field(change->data, "cover_media_id", "coverMediaId"),
		!Media_Field(change->data, "media_ids", "mediaIds"))) return "could not preserve media references";
	const xvalue* cover = ValueGet(change->data, "coverMediaId");
	const xvalue* body = Media_Field(change->data, "media_ids", "mediaIds");
	const xvalue* alias = ValueGet(change->data, "mediaIds");
	bool copyCover = cover && !ValueHas(change->data, "cover_media_id");
	bool copyBody = body && (!ValueHas(change->data, "media_ids") || xrtValueType(body) == XVALUE_ARRAY);
	bool normalizeAlias = xrtValueType(alias) == XVALUE_ARRAY;
	bool sameBody = body == alias;
	if (!copyCover && !copyBody && !normalizeAlias) return NULL;
	xvalue* data = Content_EditMutationData(change);
	if (!data) return "could not prepare media fields";
	if (copyCover && !ValueSetInt(data, "cover_media_id", Media_Id(cover))) return "could not prepare cover media id";
	if (!copyBody && !normalizeAlias) return NULL;
	char* text = copyBody && xrtValueType(body) == XVALUE_ARRAY ? Media_LinksText(body) : NULL;
	bool ok = !copyBody || (xrtValueType(body) == XVALUE_ARRAY ? text && ValueSetText(data, "media_ids", text) :
		ValueSetRef(data, "media_ids", body));
	if (ok && normalizeAlias) {
		if (!sameBody || !text) {
			xrtFree(text);
			text = Media_LinksText(alias);
		}
		ok = text && ValueSetText(data, "mediaIds", text);
	}
	xrtFree(text);
	return ok ? NULL : "invalid media body references";
}

static int Media_CompareLink(const void* left, const void* right)
{
	const MediaLink* a = left, *b = right;
	return a->id != b->id ? (a->id < b->id ? -1 : 1) : a->position < b->position ? -1 : a->position != b->position;
}

static bool Media_ExistingLinks(int64 content, const char* type, xarray* links)
{
	sqlite3_stmt* stmt = Media.sql[MEDIA_LINKS];
	bool ok = Pack_BindInt(stmt, 1, content) && Pack_BindText(stmt, 2, type);
	int rc = SQLITE_ERROR;
	while (ok && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		MediaLink existing = {sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1)};
		ok = xrtArrayPush(links, &existing);
	}
	Pack_Reset(stmt);
	return ok && rc == SQLITE_DONE;
}

static bool Media_EditLink(int64 content, const char* type, const MediaLink* link, int64 now, bool remove)
{
	sqlite3_stmt* stmt = Media.sql[remove ? MEDIA_LINK_REMOVE : MEDIA_LINK_SET];
	return Pack_Done(stmt, Pack_BindInt(stmt, 1, link->id) && Pack_BindInt(stmt, 2, content) && Pack_BindText(stmt, 3, type) &&
		(remove || (Pack_BindInt(stmt, 4, now) && Pack_BindInt(stmt, 5, link->position))));
}

static bool Media_SyncLinks(int64 content, const char* type, xarray* wanted, bool cover)
{
	if (cover && wanted->Count) ((MediaLink*)wanted->Data)[0].position = 0;
	if (wanted->Count > 1 && !xrtArraySort(wanted, Media_CompareLink)) return false;
	xarray existing = {0};
	bool ok = xrtArrayInit(&existing, sizeof(MediaLink)) && Media_ExistingLinks(content, type, &existing);
	MediaLink* before = (MediaLink*)existing.Data;
	MediaLink* after = (MediaLink*)wanted->Data;
	int64 now = 0;
	size_t i = 0, j = 0;
	while (ok && (i < existing.Count || j < wanted->Count)) {
		/* Sorted duplicates retain their first position. */
		if (j && j < wanted->Count && after[j - 1].id == after[j].id) { j++; continue; }
		if (i < existing.Count && (j == wanted->Count || before[i].id < after[j].id)) {
			ok = Media_EditLink(content, type, &before[i++], 0, true);
			continue;
		}
		bool same = i < existing.Count && before[i].id == after[j].id;
		if (!same || before[i].position != after[j].position) {
			if (!now) now = xrtNow();
			ok = Media_EditLink(content, type, &after[j], now, false);
		}
		if (same) i++;
		j++;
	}
	xrtArrayUnit(&existing);
	return ok;
}

const char* Media_AfterWrite(sqlite3* db, const ContentMutation* change)
{
	if (change->stateWrite && !change->preparedData) return NULL;
	if (db != Media.db) return "media connection is not available";
	if (change->kind == CONTENT_REMOVE_ITEM) {
		sqlite3_stmt* clear = Media.sql[MEDIA_LINK_CLEAR];
		return Pack_Done(clear, Pack_BindInt(clear, 1, change->id)) ? NULL : "could not remove media references";
	}
	const xvalue* cover = Media_Field(change->data, "cover_media_id", "coverMediaId");
	const xvalue* body = Media_Field(change->data, "media_ids", "mediaIds");
	bool restore = change->origin == CONTENT_MUTATION_RESTORE;
	if (!cover && !body && !restore) return NULL;
	xarray links = {0};
	bool ok = xrtArrayInit(&links, sizeof(MediaLink));
	if (ok && (cover || restore)) ok = Media_AddLink(&links, Media_Id(cover)) && Media_SyncLinks(change->id, "cover", &links, true);
	xrtArrayClear(&links);
	if (ok && (body || restore)) ok = Media_ParseLinks(body, &links) && Media_SyncLinks(change->id, "body", &links, false);
	xrtArrayUnit(&links);
	return ok ? NULL : "could not sync media references";
}
