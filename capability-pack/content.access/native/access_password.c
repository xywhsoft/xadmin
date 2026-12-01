#include "access_internal.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>

static bool Access_EqualHash(const char* left, const char* right)
{
	if (!left || !right) return false;
	size_t length = strlen(left);
	if (strlen(right) != length) return false;
	volatile unsigned char difference = 0;
	for (size_t i = 0; i < length; i++) difference |= (unsigned char)(left[i] ^ right[i]);
	return difference == 0;
}

static char* Access_HashPassword(int64 target, const char* salt, const char* input, int rounds)
{
	char user[48];
	snprintf(user, sizeof(user), "content.access.%lld", (long long)target);
	char* hash = ServerHashPassword(user, salt, input);
	for (int i = 1; hash && i < rounds; i++) {
		char* next = ServerHashPassword(user, salt, hash);
		xrtFree(hash);
		hash = next;
	}
	return hash;
}

char* Access_EncodePassword(int64 target, const char* input)
{
	if (Access_Blank(input)) return NULL;
	char* salt = Util_Token();
	char* hash = salt ? Access_HashPassword(target, salt, input, Access.rounds) : NULL;
	char* stored = hash ? xrtFormat("xsha256i:%lld:%d:%s:%s", (long long)target, Access.rounds, salt, hash) : NULL;
	xrtFree(hash);
	xrtFree(salt);
	return stored;
}

bool Access_MatchPassword(int64 target, const char* stored, const char* input)
{
	if (Access_Blank(stored) || Access_Blank(input)) return false;
	bool iterated = !strncmp(stored, "xsha256i:", 9);
	if (iterated || !strncmp(stored, "xsha256:", 8)) {
		const char* next = strchr(stored + (iterated ? 9 : 8), ':');
		if (!next) return false;
		int rounds = 1;
		const char* salt = next + 1;
		if (iterated) {
			char* tail;
			long parsed = strtol(salt, &tail, 10);
			if (tail == salt || *tail != ':' || parsed < 1 || parsed > 2000) return false;
			rounds = (int)parsed;
			salt = tail + 1;
		}
		const char* hash = strchr(salt, ':');
		if (!hash || hash == salt || hash - salt > 512) return false;
		char saltText[513];
		memcpy(saltText, salt, (size_t)(hash - salt));
		saltText[hash - salt] = '\0';
		char* computed = Access_HashPassword(target, saltText, input, rounds);
		bool matches = Access_EqualHash(computed, hash + 1);
		xrtFree(computed);
		return matches;
	}
	if (!strncmp(stored, "xrt64:", 6)) {
		unsigned long long hash = xrtHash64(input, (uint32)strlen(input));
		hash ^= (unsigned long long)target * 11400714819323198485ull;
		char computed[64];
		snprintf(computed, sizeof(computed), "xrt64:%lld:%016llx", (long long)target, hash);
		return Access_EqualHash(computed, stored);
	}
	return Access_EqualHash(input, stored);
}
