#ifndef XADMIN_NATIVE_REDIRECT_INTERNAL_H
#define XADMIN_NATIVE_REDIRECT_INTERNAL_H

#include "redirect.h"
#include "pack_http.h"
#include "route_rules.h"

#define REDIRECT_PATH_CAPACITY 768
#define REDIRECT_RETURN_COLUMNS "id,source_path,target_url,status_code,hit_count,last_hit_time"

extern const char RedirectWorkbench[];

enum RedirectStatement {
	REDIRECT_LIST_COUNT, REDIRECT_LIST_ROWS, REDIRECT_SOURCE, REDIRECT_CHAIN,
	REDIRECT_INSERT, REDIRECT_EDIT, REDIRECT_UPSERT, REDIRECT_DELETE, REDIRECT_RETARGET,
	REDIRECT_STATEMENT_COUNT
};

typedef struct RedirectInput {
	char source[REDIRECT_PATH_CAPACITY];
	const char* target;
	int code;
	bool enabled;
} RedirectInput;

extern struct RedirectState {
	sqlite3* db;
	sqlite3_stmt* stmt[REDIRECT_STATEMENT_COUNT];
	ContentPublicQuery hit;
	int hitPath;
	int hitTime;
	char* prefixOption;
	char* prefix;
	int maxList;
	int maxImport;
	int maxBody;
	bool pretty;
} Redirect;

bool Redirect_NormalizePath(const char* input, char path[REDIRECT_PATH_CAPACITY]);
bool Redirect_SafeTarget(const char* input, size_t size);
const char* Redirect_Parse(const xvalue* input, RedirectInput* rule);
const char* Redirect_Warning(const RedirectInput* rule, const xvalue* batch);
bool Redirect_Write(enum RedirectStatement operation, const RedirectInput* rule, int64 owner, int64* id);

#endif
