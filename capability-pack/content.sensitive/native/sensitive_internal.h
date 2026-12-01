#ifndef XADMIN_NATIVE_SENSITIVE_INTERNAL_H
#define XADMIN_NATIVE_SENSITIVE_INTERNAL_H

#include "sensitive.h"
#include "pack_http.h"

enum SensitiveMode { SENSITIVE_SUBSTRING, SENSITIVE_ASCII_WORD, SENSITIVE_CJK_LOOSE };
enum SensitiveStrategy { SENSITIVE_BLOCK, SENSITIVE_REPLACE, SENSITIVE_MARK, SENSITIVE_LOG };
enum SensitiveScope { SENSITIVE_CONTENT = 1, SENSITIVE_COMMENT = 2, SENSITIVE_CHECK = 4, SENSITIVE_ALL = 7 };
enum SensitiveStatement {
	SENSITIVE_RULES, SENSITIVE_ADD, SENSITIVE_UPDATE, SENSITIVE_REMOVE, SENSITIVE_DUPLICATE,
	SENSITIVE_WORD_COUNT, SENSITIVE_WORD_LIST, SENSITIVE_HIT, SENSITIVE_LOG_LIST,
	SENSITIVE_WORD_STATS, SENSITIVE_LOG_STATS, SENSITIVE_RECENT, SENSITIVE_TOP_WORDS, SENSITIVE_TOP_GROUPS,
	SENSITIVE_CLEAN, SENSITIVE_STATEMENT_COUNT
};

typedef struct SensitiveRule {
	int64 id;
	int64 level;
	char* word;
	char* replacement;
	uint32 length;
	uint32 next;
	uint32 seen;
	unsigned scope;
} SensitiveRule;

typedef struct SensitiveDictionary {
	xarray rules;
	xarray nodes;
	xarray edges;
	uint32 root[256];
	uint32 epoch;
} SensitiveDictionary;

typedef struct SensitiveHit {
	uint32 rule;
	uint32 field;
} SensitiveHit;

extern struct SensitiveState {
	sqlite3* db;
	sqlite3_stmt* stmt[SENSITIVE_STATEMENT_COUNT];
	SensitiveDictionary* dictionary;
	xvalue* configuredFields;
	xarray fields;
	char* defaultReplacement;
	enum SensitiveMode mode;
	enum SensitiveStrategy strategy;
	int maxWord;
	int maxHits;
	int maxCheck;
	int maxList;
	int maxCleanup;
	int maxBody;
	int maxImport;
	int retentionDays;
	int recentDays;
	SensitiveHit* hits;
	size_t hitCount;
	char error[384];
} Sensitive;

extern const char SensitiveWorkbench[];
extern const char* const SensitiveModeNames[];

SensitiveDictionary* Sensitive_BuildDictionary(void);
void Sensitive_FreeDictionary(SensitiveDictionary* dictionary);
unsigned Sensitive_Scope(const char* scope);
size_t Sensitive_SkipLoose(xstrview text, size_t offset);
bool Sensitive_Scan(const xvalue* input, unsigned scope);
bool Sensitive_ReplaceFields(xvalue* edited, unsigned scope);
bool Sensitive_WriteHits(const char* target, int64 id);
int64 Sensitive_DaysAgo(int days);

#endif
