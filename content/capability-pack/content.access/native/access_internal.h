#ifndef XADMIN_CONTENT_ACCESS_INTERNAL_H
#define XADMIN_CONTENT_ACCESS_INTERNAL_H

#include "access.h"
#include <string.h>

static bool Access_Blank(const char* value)
{
	return !value || value[strspn(value, " \t\r\n")] == '\0';
}

typedef struct AccessOptions {
	int rounds;
	int maxPassword;
	int maxBody;
	int maxRows;
	int64 maxLevel;
	bool allowQueryLevel;
	char* paidKey;
} AccessOptions;

extern AccessOptions Access;

bool Access_Owns(AccessReader* reader, int64 content);
xvalue* Access_ReadInfo(int64 id, AccessReader* reader);
bool Access_OpenPolicy(sqlite3* db);
void Access_ClosePolicy(void);
char* Access_EncodePassword(int64 target, const char* input);
bool Access_MatchPassword(int64 target, const char* stored, const char* input);
void Access_Reply(XS_ResponseObject response, int status, xvalue* result, const char* error);

#endif
