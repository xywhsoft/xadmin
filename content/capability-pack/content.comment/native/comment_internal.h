#ifndef XADMIN_NATIVE_COMMENT_INTERNAL_H
#define XADMIN_NATIVE_COMMENT_INTERNAL_H

#include "comment.h"
#include "plugin_support.h"

enum CommentStatus { COMMENT_PENDING = 0, COMMENT_APPROVED = 1, COMMENT_REJECTED = 2 };
enum CommentStatement {
	COMMENT_READ_LIST, COMMENT_READ_COUNTS, COMMENT_CREATE_THREAD, COMMENT_READ_THREAD,
	COMMENT_READ_PARENT, COMMENT_DUPLICATE, COMMENT_IP_LIMIT, COMMENT_INSERT, COMMENT_ADD_COUNTS,
	COMMENT_FIND, COMMENT_SET_STATUS, COMMENT_SET_DELETED, COMMENT_AUDIT, COMMENT_NOTIFY,
	COMMENT_QUEUE_ROWS, COMMENT_STAT_TOTALS, COMMENT_STAT_RISK,
	COMMENT_AUDIT_LIST, COMMENT_AUDIT_ITEM, COMMENT_AUDIT_FILTER, COMMENT_NOTIFY_LIST, COMMENT_NOTIFY_FILTER,
	COMMENT_STATEMENT_COUNT
};

typedef struct CommentOptions {
	bool publicPost;
	bool autoApprove;
	int maxRequestBytes, maxAuthor, maxAgent, maxBody, minBody, minSeconds, maxLinks;
	int maxPublic, maxAdmin, recentDays, maxDepth, duplicateSeconds, ipSeconds, ipLimit;
	char* allowedAuthors;
	char* blockedAuthors;
	char* blockedBody;
	char* blockedAgents;
} CommentOptions;

typedef struct CommentChange {
	int64 id;
	int64 contentId;
	int64 now;
	int status;
	const char* action;
	const char* event;
	const char* message;
	const char* auditAction;
	XS_RequestObject request;
	xvalue* session;
} CommentChange;

extern CommentOptions CommentConfig;
extern sqlite3* CommentDb;
extern sqlite3_stmt* CommentStmt[COMMENT_STATEMENT_COUNT];
extern const char CommentWorkbench[];
extern char* CommentCreatePath;

bool Comment_Exec(const char* sql);
bool Comment_Commit(bool ok);
bool Comment_Int(sqlite3_stmt* stmt, int index, int64 value);
bool Comment_Text(sqlite3_stmt* stmt, int index, const char* value);
void Comment_Reset(sqlite3_stmt* stmt);
bool Comment_Done(sqlite3_stmt* stmt, bool bound);
int Comment_Limit(XS_RequestObject req, int max);
bool Comment_Method(XS_RequestObject req, XS_ResponseObject resp, int method);
xvalue* Comment_Body(XS_RequestObject req, XS_ResponseObject resp);
void Comment_SendJson(XS_ResponseObject resp, int status, char* json, size_t size);
void Comment_Reply(XS_ResponseObject resp, int status, xvalue* result, const char* message, bool success);
bool Comment_Time(xvalue* row, const char* key, int64 time);
bool Comment_Counters(int64 contentId, int total, int visible, int64 now);
bool Comment_Notify(const CommentChange* change, const char* body);
bool Comment_RecordAudit(const CommentChange* change);
const char* Comment_Change(CommentChange* change, bool remove, bool ownerOnly, const char* token);
bool Comment_ChangeResult(xvalue* result, bool audited);

const char* Comment_CheckSubmission(const xvalue* body, const char* author, const char* text, const char* agent, int64 now);
unsigned Comment_LinkCount(const char* text);
int Comment_Risk(const char* text, const char* agent, size_t length, unsigned links, char flags[128]);
bool Comment_SecretHash(const char* token, char out[65]);
bool Comment_OwnsGuest(const char* stored, const char* token);
int64 Comment_MemberId(const xvalue* session);
xvalue* Comment_ReadRows(int64 contentId, int limit);

#endif
