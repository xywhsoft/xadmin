#ifndef XADMIN_NATIVE_SEO_INTERNAL_H
#define XADMIN_NATIVE_SEO_INTERNAL_H

#include "seo.h"
#include "pack_http.h"

enum SeoField { SEO_TITLE, SEO_KEYWORDS, SEO_DESCRIPTION, SEO_CANONICAL, SEO_FIELD_COUNT };
enum SeoStatement {
	SEO_LIST, SEO_UPSERT, SEO_EDIT, SEO_REMOVE, SEO_TOUCH_CONTENT, SEO_REMOVE_CONTENT, SEO_ACTIVE_CONTENT, SEO_STATEMENT_COUNT
};

typedef struct SeoTemplate {
	char* source;
	xarray parts;
} SeoTemplate;

typedef struct SeoState {
	sqlite3* db;
	sqlite3_stmt* stmt[SEO_STATEMENT_COUNT];
	const char* xid;
	int maxList;
	int maxBody;
	SeoTemplate content[SEO_FIELD_COUNT];
	SeoTemplate category[SEO_FIELD_COUNT];
} SeoState;

extern SeoState Seo;
extern const char SeoWorkbench[];

const char* Seo_Text(const xvalue* object, const char* name);
bool Seo_CanonicalSafe(const char* value);
void Seo_ReleaseTemplates(void);
bool Seo_Store(int64 id, int64 contentId, const char* const fields[SEO_FIELD_COUNT], bool active);

#endif
