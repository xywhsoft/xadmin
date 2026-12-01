#include "comment_internal.h"
#include <ctype.h>

static bool Comment_Blank(const char* value)
{
	return !value || value[strspn(value, " \t\r\n")] == '\0';
}

static bool Comment_Control(const char* text)
{
	for (const unsigned char* p = (const unsigned char*)text; p && *p; p++) if (*p < 32 || *p == 127) return true;
	return false;
}

static bool Comment_Contains(xstrview text, xstrview token, bool exact)
{
	if (exact) return xrtStrCaseEqual(text, token);
	if (text.Size < token.Size) return false;
	for (size_t i = 0; i <= text.Size - token.Size; i++)
		if (xrtStrCaseEqual(xrtStrViewN(text.Data + i, token.Size), token)) return true;
	return false;
}

static bool Comment_Matches(const char* list, const char* text, bool exact)
{
	const char* separators = ",;|\r\n";
	if (Comment_Blank(list) || Comment_Blank(text)) return false;
	xstrview input = xrtStrView(text);
	for (const char* p = list; *p;) {
		p += strspn(p, separators);
		const char* end = p + strcspn(p, separators);
		const char* start = p;
		p = end;
		while (start < end && isspace((unsigned char)*start)) start++;
		while (start < end && isspace((unsigned char)end[-1])) end--;
		if (start < end && Comment_Contains(input, xrtStrViewN(start, (size_t)(end - start)), exact)) return true;
	}
	return false;
}

unsigned Comment_LinkCount(const char* text)
{
	unsigned count = 0;
	for (const char* p = text; p && (p = strchr(p, 'h')) != NULL; p++)
		if (!strncmp(p, "http://", 7) || !strncmp(p, "https://", 8)) count++;
	return count;
}

static int64 Comment_StartedAt(const xvalue* body)
{
	int64 time = ValueInt(body, "startedAt");
	if (time <= 0) time = ValueInt(body, "commentStartedAt");
	if (time <= 0) return 0;
	if (time >= 50000000000000LL && time < 100000000000000LL) return time;
	if (time < 100000000000LL) time *= 1000;
	else if (time >= 100000000000000LL) time /= 1000;
	xtime native;
	return xrtTimeFromUnixMs(time, &native) ? native : 0;
}

const char* Comment_CheckSubmission(const xvalue* body, const char* author, const char* text, const char* agent, int64 now)
{
	const char* honey[] = {"honeypot", "_hp", "website"};
	for (size_t i = 0; i < sizeof(honey) / sizeof(*honey); i++)
		if (!Comment_Blank(ValueText(body, honey[i]))) return "spam rejected";
	if (Comment_Blank(text)) return "contentId and body are required";
	size_t length = strlen(text);
	if (length < (size_t)CommentConfig.minBody) return "comment body is too short";
	if (length > (size_t)CommentConfig.maxBody) return "comment body is too long";
	if (strlen(author) > (size_t)CommentConfig.maxAuthor) return "comment author name is too long";
	if (Comment_Control(author)) return "comment author contains control char";
	if (!Comment_Blank(CommentConfig.allowedAuthors) && !Comment_Matches(CommentConfig.allowedAuthors, author, true))
		return "comment author is not in allow list";
	if (Comment_Matches(CommentConfig.blockedAuthors, author, true)) return "comment author is blocked";
	if (agent && strlen(agent) > (size_t)CommentConfig.maxAgent) return "comment userAgent is too long";
	if (Comment_Control(agent)) return "comment userAgent contains control char";
	if (Comment_Matches(CommentConfig.blockedAgents, agent, false)) return "comment userAgent is blocked";
	int64 started = Comment_StartedAt(body);
	if (CommentConfig.minSeconds && started > 0 && started <= now && now - started < (int64)CommentConfig.minSeconds * 1000)
		return "comment submitted too quickly";
	if (CommentConfig.maxLinks && Comment_LinkCount(text) > (unsigned)CommentConfig.maxLinks) return "comment link count exceeds configured limit";
	if (Comment_Matches(CommentConfig.blockedBody, text, false)) return "comment body blocked by phrase list";
	return NULL;
}

int Comment_Risk(const char* text, const char* agent, size_t length, unsigned links, char flags[128])
{
	const struct { bool match; const char* flag; int score; } risks[] = {
		{length < (size_t)CommentConfig.minBody, "too_short", 25},
		{length > (size_t)CommentConfig.maxBody, "too_long", 25},
		{CommentConfig.maxLinks > 0 && links > (unsigned)CommentConfig.maxLinks, "too_many_links", 45},
		{links > 0 && (!CommentConfig.maxLinks || links <= (unsigned)CommentConfig.maxLinks), "has_links", 10},
		{Comment_Matches(CommentConfig.blockedBody, text, false), "blocked_body_phrase", 60},
		{Comment_Matches(CommentConfig.blockedAgents, agent, false), "blocked_user_agent", 50}
	};
	int score = 0;
	size_t used = 0;
	flags[0] = '\0';
	for (size_t i = 0; i < sizeof(risks) / sizeof(*risks); i++) {
		if (!risks[i].match) continue;
		int added = snprintf(flags + used, 128 - used, "%s%s", used ? "," : "", risks[i].flag);
		if (added < 0 || (size_t)added >= 128 - used) break;
		used += (size_t)added;
		score += risks[i].score;
	}
	if (!used) strcpy(flags, "normal");
	return score > 100 ? 100 : score;
}

bool Comment_SecretHash(const char* token, char out[65])
{
	unsigned char digest[32];
	if (!token || strlen(token) != 32 || !xrtSha256(token, 32, digest)) return false;
	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < sizeof(digest); i++) {
		out[i * 2] = hex[digest[i] >> 4];
		out[i * 2 + 1] = hex[digest[i] & 15];
	}
	out[64] = '\0';
	return true;
}

bool Comment_OwnsGuest(const char* stored, const char* token)
{
	char hash[65];
	if (!stored || strlen(stored) != 64 || !Comment_SecretHash(token, hash)) return false;
	volatile unsigned char difference = 0;
	for (size_t i = 0; i < 64; i++) difference |= (unsigned char)(stored[i] ^ hash[i]);
	return difference == 0;
}

int64 Comment_MemberId(const xvalue* session)
{
	int64 id = ValueInt(session, "memberID");
	if (id <= 0) id = ValueInt(session, "memberId");
	if (id <= 0) id = ValueInt(session, "id");
	return id;
}
