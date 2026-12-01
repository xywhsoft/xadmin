#ifndef XADMIN_CONTENT_MEDIA_INTERNAL_H
#define XADMIN_CONTENT_MEDIA_INTERNAL_H

#include "media.h"
#include "pack_http.h"

typedef enum MediaQuery {
	MEDIA_ADMIN_ALL, MEDIA_ADMIN_MIME, MEDIA_ADMIN_STATUS, MEDIA_ADMIN_MIME_STATUS,
	MEDIA_REF_ALL, MEDIA_REF_ONE, MEDIA_DETAILS_ADMIN, MEDIA_DETAILS_PUBLIC,
	MEDIA_LINKS, MEDIA_LINK_SET, MEDIA_LINK_REMOVE, MEDIA_LINK_CLEAR, MEDIA_STORED_REFS,
	MEDIA_INSERT, MEDIA_UPDATE, MEDIA_DELETE, MEDIA_STATUS, MEDIA_HAS_REFS, MEDIA_QUERY_COUNT
} MediaQuery;

typedef struct MediaState {
	sqlite3* db;
	sqlite3_stmt* sql[MEDIA_QUERY_COUNT];
	ContentPublicQuery publicList, publicDetail;
	int listRefParam, listLimitParam, detailRefParam, detailIdParam;
	int listMax, refMax, detailMax, publicRefMax, batchMax, requestMax, dimensionMax;
	int64 sizeMax;
	bool detect;
	char* mimeAllow;
	char* staticPrefix;
	XAdminPluginHandle handle;
} MediaState;

typedef struct MediaAsset {
	const char* attachment, *title, *url, *mime, *ext;
	char inferredExt[32];
	int64 id, size, width, height, status;
} MediaAsset;

extern MediaState Media;

#define MEDIA_ROW "m.id,m.attachment_xid,m.title,m.url,m.mime,m.ext,m.size,m.width,m.height,m.status,m.create_time,m.update_time"
#define MEDIA_REF_COUNT "(SELECT COUNT(*) FROM content_media_ref WHERE media_id=m.id)"

bool Media_PreparePublic(void);
const char* Media_ValidateAsset(const xvalue* body, MediaAsset* asset, char error[160]);
bool Media_Blank(const char* value);
bool Media_UrlSafe(const char* url);
bool Media_Audit(int64 id, const char* action, const char* subject, const char* details, XS_RequestObject req, xvalue* session);

#endif
