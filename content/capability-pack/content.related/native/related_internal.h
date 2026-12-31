#ifndef XADMIN_NATIVE_RELATED_INTERNAL_H
#define XADMIN_NATIVE_RELATED_INTERNAL_H

#include "related.h"
#include "pack_http.h"

#define RELATED_RULE_MAX 20
#define RELATED_PEERS_MAX 50
#define RELATED_FORMULA "categoryScore=(limit-rank)*categoryWeight; tagScore=sharedTagCount*tagWeight; topicScore=sharedTopicCount*topicWeight"

enum RelatedStatement {
	RELATED_EXISTS, RELATED_SAVE, RELATED_EDIT, RELATED_REMOVE,
	RELATED_ADMIN_LIST, RELATED_ADMIN_SOURCE, RELATED_ADMIN_TARGET, RELATED_TOTALS, RELATED_TYPES,
	RELATED_SOURCE, RELATED_RETIRE_SOURCE, RELATED_SOURCE_RULE, RELATED_RETIRE_ITEM, RELATED_ITEM_RELATION,
#ifdef XADMIN_CAP_CONTENT_CATEGORY
	RELATED_CANDIDATES, RELATED_REVERSE, RELATED_RECENT, RELATED_SOURCES, RELATED_STORE_RULE,
	RELATED_RETIRE_DIFFERENT, RELATED_DIFFERENT_RULE,
#endif
	RELATED_STATEMENT_COUNT
};

typedef struct RelatedTargetQuery {
	ContentPublicQuery query;
	int sourceIndex;
	int limitIndex;
} RelatedTargetQuery;

typedef struct RelatedState {
	sqlite3* db;
	sqlite3_stmt* stmt[RELATED_STATEMENT_COUNT];
	RelatedTargetQuery publicTarget;
	RelatedTargetQuery adminTarget;
	int ruleLimit, publishLimit, maxPublic, maxAdmin, maxSources, maxBody;
	int categoryWeight, tagWeight, topicWeight;
	bool previouslyPublished;
	int64 previousCategory;
} RelatedState;

extern RelatedState Related;
extern const char RelatedWorkbench[];

bool Related_ReadTargets(int64 source, int limit, XS_RequestObject req, xvalue* session, bool admin, xvalue* rows);
bool Related_Weights(xvalue* output);
bool Related_Audit(int64 id, const char* action, const char* summary, XS_RequestObject req, xvalue* session);

#endif
