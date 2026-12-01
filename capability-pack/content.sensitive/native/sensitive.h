#ifndef XADMIN_NATIVE_SENSITIVE_H
#define XADMIN_NATIVE_SENSITIVE_H

#include "content_pack.h"

bool Sensitive_Configure(const xvalue* options);
bool Sensitive_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Sensitive_Stop(void);
const char* Sensitive_PrepareWrite(sqlite3* db, ContentMutation* mutation);
const char* Sensitive_AfterWrite(sqlite3* db, const ContentMutation* mutation);

/* A blocked comment records only its hit log before any comment rows are written. */
typedef enum SensitiveCommentEffect {
	SENSITIVE_COMMENT_UNCHANGED, SENSITIVE_COMMENT_EDITED, SENSITIVE_COMMENT_REVIEW, SENSITIVE_COMMENT_BLOCKED
} SensitiveCommentEffect;
const char* Sensitive_PrepareComment(sqlite3* db, xvalue* body, SensitiveCommentEffect* effect);
bool Sensitive_RecordComment(sqlite3* db, int64 id);

void Sensitive_Check(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_Words(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_SaveWord(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_DeleteWord(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_ImportWords(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_Logs(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_Cleanup(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Sensitive_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

#endif
