#include "media_internal.h"

bool Media_UrlSafe(const char* url)
{
	if (Media_Blank(url) || strpbrk(url, "\\\r\n\t")) return false;
	if (url[0] == '/') return true;
	return (!strncmp(url, "http://", 7) && url[7]) || (!strncmp(url, "https://", 8) && url[8]);
}

static void Media_Extension(const char* url, char ext[32])
{
	size_t end = strcspn(url, "?#"), dot = end;
	while (dot && url[dot - 1] != '/' && url[dot - 1] != '.') dot--;
	if (!dot || url[dot - 1] != '.') return;
	size_t count = 0;
	for (; dot < end && count < 31; dot++) {
		unsigned char c = (unsigned char)url[dot];
		if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
		if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) break;
		ext[count++] = (char)c;
	}
	ext[count] = '\0';
}

static const char* Media_Mime(const char* ext)
{
	static const char* const mapped[][2] = {
		{"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"png", "image/png"}, {"gif", "image/gif"}, {"webp", "image/webp"},
		{"svg", "image/svg+xml"}, {"avif", "image/avif"}, {"pdf", "application/pdf"}, {"mp4", "video/mp4"}, {"webm", "video/webm"},
		{"mp3", "audio/mpeg"}, {"wav", "audio/wav"}, {"txt", "text/plain"}
	};
	for (size_t i = 0; i < sizeof(mapped) / sizeof(*mapped); i++)
		if (!strcmp(ext, mapped[i][0])) return mapped[i][1];
	return "";
}

static bool Media_MimeAllowed(const char* mime)
{
	const char* next = Media.mimeAllow;
	size_t length = strlen(mime);
	bool configured = false;
	while (next && *next) {
		const char* first = next + strspn(next, " \t,");
		const char* end = first + strcspn(first, ",");
		next = end;
		while (end > first && (end[-1] == ' ' || end[-1] == '\t')) end--;
		if (end > first) {
			configured = true;
			if ((size_t)(end - first) == length && !strncmp(first, mime, length)) return true;
		}
	}
	return !configured;
}

static uint32 Media_BE32(const unsigned char* b)
{
	return ((uint32)b[0] << 24) | ((uint32)b[1] << 16) | ((uint32)b[2] << 8) | b[3];
}

static unsigned Media_BE16(const unsigned char* b)
{
	return (unsigned)b[0] * 256u + b[1];
}

static bool Media_JpegFrame(unsigned char code)
{
	return code >= 0xc0 && code <= 0xcf && code != 0xc4 && code != 0xc8 && code != 0xcc;
}

static bool Media_JpegSize(xfile file, uint64 size, MediaAsset* asset)
{
	unsigned char b[7];
	uint64 offset = 2;
	for (unsigned segment = 0; segment < 256 && offset + 2 < size; segment++) {
		if (!xrtSeek(file, (int64)offset, XSEEK_START, NULL) || !xrtReadFull(file, b, 2, NULL) || b[0] != 0xff) return false;
		unsigned char code = b[1];
		offset += 2;
		for (unsigned padding = 0; code == 0xff && padding < 32; padding++) {
			if (!xrtReadFull(file, &code, 1, NULL)) return false;
			offset++;
		}
		if (code == 0xff || code == 0 || code == 0xda || code == 0xd9 || !xrtReadFull(file, b, 2, NULL)) return false;
		unsigned length = Media_BE16(b);
		if (length < 2 || length > size - offset) return false;
		if (Media_JpegFrame(code)) {
			if (length < 7 || !xrtReadFull(file, b, 5, NULL)) return false;
			asset->height = Media_BE16(b + 1);
			asset->width = Media_BE16(b + 3);
			return true;
		}
		offset += length;
	}
	return false;
}

static void Media_ImageSize(xfile file, uint64 size, MediaAsset* asset)
{
	unsigned char head[24];
	size_t first = size < sizeof(head) ? (size_t)size : sizeof(head);
	if (first < 2 || !xrtReadFull(file, head, first, NULL)) return;
	if (first >= 24 && !memcmp(head, "\x89PNG\r\n\x1a\n", 8) && !memcmp(head + 12, "IHDR", 4)) {
		asset->width = Media_BE32(head + 16);
		asset->height = Media_BE32(head + 20);
	} else if (first >= 10 && (!memcmp(head, "GIF87a", 6) || !memcmp(head, "GIF89a", 6))) {
		asset->width = (unsigned)head[7] * 256u + head[6];
		asset->height = (unsigned)head[9] * 256u + head[8];
	} else if (head[0] == 0xff && head[1] == 0xd8) {
		Media_JpegSize(file, size, asset);
	}
}

static void Media_LocalMetadata(MediaAsset* asset)
{
	size_t prefix = strlen(Media.staticPrefix);
	if (strncmp(asset->url, Media.staticPrefix, prefix)) return;
	const char* relative = asset->url + prefix;
	size_t length = strcspn(relative, "?#");
	char* pathName = length && !memchr(relative, '%', length) ? xrtStrDupN(relative, length) : NULL;
	char* path = pathName ? XAdmin_PluginResourcePath(Media.handle, "static", pathName) : NULL;
	xrtFree(pathName);
	if (!path) return;
	xfileinfo info;
	if (xrtPathStat(path, false, &info) && info.Type == XFILE_TYPE_FILE && info.Size <= INT64_MAX) {
		asset->size = (int64)info.Size;
		if (Media.detect && (!Media.sizeMax || asset->size <= Media.sizeMax)) {
			xfile file = xrtOpen(path, XFILE_READ);
			if (file) {
				Media_ImageSize(file, info.Size, asset);
				xrtClose(file);
			}
		}
	}
	xrtFree(path);
}

const char* Media_ValidateAsset(const xvalue* body, MediaAsset* asset, char error[160])
{
	asset->url = XP_Text(body, "url", Media.requestMax);
	asset->title = XP_Text(body, "title", Media.requestMax);
	asset->attachment = XP_Text(body, "attachmentXid", Media.requestMax);
	asset->ext = XP_Text(body, "ext", Media.requestMax);
	asset->mime = XP_Text(body, "mime", Media.requestMax);
	asset->size = ValueInt(body, "size");
	asset->width = ValueInt(body, "width");
	asset->height = ValueInt(body, "height");
	asset->status = ValueInt(body, "status") != 0;
	asset->id = ValueInt(body, "id");
	if (Media_Blank(asset->url)) return "url is required";
	if (!Media_UrlSafe(asset->url)) return "media url must be relative, http, or https";
	if (asset->size < 0) return "media size must be non-negative";
	if (asset->width < 0 || asset->height < 0) return "media dimensions must be non-negative";
	Media_LocalMetadata(asset);
	if (Media.sizeMax > 0 && asset->size > Media.sizeMax) {
		snprintf(error, 160, "media size must be <= %lld bytes", (long long)Media.sizeMax);
		return error;
	}
	if (asset->width > Media.dimensionMax || asset->height > Media.dimensionMax) {
		snprintf(error, 160, "media dimensions must be <= %d", Media.dimensionMax);
		return error;
	}
	if (Media_Blank(asset->ext)) {
		Media_Extension(asset->url, asset->inferredExt);
		asset->ext = asset->inferredExt;
	}
	if (Media_Blank(asset->mime)) asset->mime = Media_Mime(asset->ext);
	if (!Media_MimeAllowed(asset->mime)) {
		snprintf(error, 160, "media mime is not allowed: %.100s", asset->mime);
		return error;
	}
	return NULL;
}
