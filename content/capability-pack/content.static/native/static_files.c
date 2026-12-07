#include "static_files.h"
#include <string.h>

static const char StaticHtmlHeaders[] =
	"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n";

const char StaticRestrictedPage[] =
	"<!doctype html><html><head><meta charset=\"utf-8\">"
	"<meta name=\"robots\" content=\"noindex,nofollow\"><title>Access restricted</title></head>"
	"<body><main><h1>Access restricted</h1>"
	"<p>This content requires permission. Please sign in and open the dynamic page.</p></main></body></html>";

static xroot StaticFiles_OpenPrivate(const char* dataPath, const char* directory)
{
	xroot parent = dataPath ? xrtRootOpen(dataPath) : NULL;
	if (!parent) return NULL;
	xfileinfo info;
	bool ready = xrtRootStat(parent, directory, false, &info) ? info.Type == XFILE_TYPE_DIRECTORY :
		xrtRootDirCreate(parent, directory, 0700);
	xroot root = ready ? xrtRootOpenIn(parent, directory) : NULL;
	xrtRootClose(parent);
	return root;
}

xroot StaticFiles_Open(const char* dataPath)
{
	return StaticFiles_OpenPrivate(dataPath, "static-artifacts");
}

xroot StaticFiles_OpenArchive(const char* dataPath)
{
	return StaticFiles_OpenPrivate(dataPath, "static-legacy");
}

static bool StaticFiles_Name(const char* key, char name[STATIC_FILE_KEY_SIZE + 5])
{
	if (!key || strlen(key) != STATIC_FILE_KEY_SIZE - 1 ||
		strspn(key, "0123456789abcdef") != STATIC_FILE_KEY_SIZE - 1) return false;
	memcpy(name, key, STATIC_FILE_KEY_SIZE - 1);
	memcpy(name + STATIC_FILE_KEY_SIZE - 1, ".html", sizeof(".html"));
	return true;
}

xfile StaticFiles_Read(xroot root, const char* key, size_t size)
{
	char name[STATIC_FILE_KEY_SIZE + 5];
	if (!root || !size || size > STATIC_FILE_MAX || !StaticFiles_Name(key, name)) return NULL;
	const xfileoptions options = {.Flags = XFILE_READ | XFILE_NOFOLLOW, .Share = XFILE_SHARE_READ | XFILE_SHARE_DELETE};
	xfile file = xrtRootFileOpen(root, name, &options);
	xfileinfo info;
	if (file && (!xrtFileStat(file, &info) || info.Type != XFILE_TYPE_FILE || info.Size != size)) {
		xrtClose(file);
		file = NULL;
	}
	return file;
}

bool StaticFiles_Store(xroot root, const char* html, size_t size, char key[STATIC_FILE_KEY_SIZE])
{
	unsigned char digest[32];
	char name[STATIC_FILE_KEY_SIZE + 5];
	size_t keySize = 0;
	if (!root || !html || !size || size > STATIC_FILE_MAX || !xrtSha256(html, size, digest) ||
		!xrtHexEncode(digest, sizeof(digest), key, STATIC_FILE_KEY_SIZE, &keySize, 0) ||
		!StaticFiles_Name(key, name)) return false;

	xfile existing = StaticFiles_Read(root, key, size);
	if (existing) {
		/* A process can leave a partially written private object before the
		 * database commits. Verify identical bytes before reusing it. */
		char block[8192];
		size_t offset = 0;
		bool complete = true;
		while (complete && offset < size) {
			size_t count = size - offset < sizeof(block) ? size - offset : sizeof(block);
			size_t read = 0;
			complete = xrtReadFull(existing, block, count, &read) && read == count && !memcmp(block, html + offset, count);
			offset += count;
		}
		if (xrtClose(existing) && complete) return true;
	}
	/* The owning SQLite write transaction serializes file creation. No
	 * uncommitted object can be reached by its public URL. */
	xfileinfo info;
	if (xrtRootStat(root, name, false, &info) &&
		(info.Type != XFILE_TYPE_FILE || !xrtRootRemove(root, name))) return false;
	const xfileoptions options = {.Flags = XFILE_WRITE | XFILE_CREATE | XFILE_EXCLUSIVE | XFILE_NOFOLLOW | XFILE_SYNC,
		.Mode = 0600, .Share = XFILE_SHARE_READ};
	xfile file = xrtRootFileOpen(root, name, &options);
	if (!file) return false;
	size_t written = 0;
	bool ok = xrtWriteFull(file, html, size, &written) && written == size;
	ok = xrtClose(file) && ok;
	if (!ok) xrtRootRemove(root, name);
	return ok;
}

bool StaticFiles_Remove(xroot root, const char* key)
{
	char name[STATIC_FILE_KEY_SIZE + 5];
	xfileinfo info;
	if (!root || !StaticFiles_Name(key, name)) return false;
	if (!xrtRootStat(root, name, false, &info)) return true;
	return info.Type == XFILE_TYPE_FILE && xrtRootRemove(root, name);
}

void StaticFiles_ReplyRestricted(XS_ResponseObject resp)
{
	xsHttpReplyAuto(resp, 200, StaticHtmlHeaders, StaticRestrictedPage, sizeof(StaticRestrictedPage) - 1);
}

void StaticFiles_ReplyMissing(XS_ResponseObject resp)
{
	xsHttpReplyAuto(resp, 404, StaticHtmlHeaders, "Static artifact not found", 0);
}

void StaticFiles_ReplyError(XS_ResponseObject resp)
{
	xsHttpReplyAuto(resp, 500, StaticHtmlHeaders, "Could not read static artifact", 0);
}

static void StaticFiles_ReplyOpened(xfile file, size_t size, XS_RequestObject req, XS_ResponseObject resp)
{
	(void)req;
	if (XAdmin_ReplyStaticFile(resp, file, size, StaticHtmlHeaders) == 0) return;
	xrtClose(file);
	StaticFiles_ReplyError(resp);
}

void StaticFiles_Reply(xroot root, const char* key, size_t size, XS_RequestObject req, XS_ResponseObject resp)
{
	xfile file = StaticFiles_Read(root, key, size);
	if (file) StaticFiles_ReplyOpened(file, size, req, resp);
	else StaticFiles_ReplyMissing(resp);
}

void StaticFiles_ReplyLegacy(const char* rootPath, const char* relative, XS_RequestObject req, XS_ResponseObject resp)
{
	/* Release the root before the next generation can replace the package directory. */
	const xfileoptions options = {.Flags = XFILE_READ | XFILE_NOFOLLOW, .Share = XFILE_SHARE_READ | XFILE_SHARE_DELETE};
	xroot root = xrtRootOpen(rootPath);
	xfile file = root ? xrtRootFileOpen(root, relative, &options) : NULL;
	if (root) xrtRootClose(root);
	xfileinfo info;
	if (file && xrtFileStat(file, &info) && info.Type == XFILE_TYPE_FILE && info.Size <= STATIC_FILE_MAX)
		StaticFiles_ReplyOpened(file, (size_t)info.Size, req, resp);
	else {
		if (file) xrtClose(file);
		StaticFiles_ReplyMissing(resp);
	}
}
