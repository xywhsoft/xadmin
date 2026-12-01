#ifndef XADMIN_CONTENT_STATIC_FILES_H
#define XADMIN_CONTENT_STATIC_FILES_H

#include "xs_plugin.h"

#define STATIC_FILE_KEY_SIZE 65
#define STATIC_FILE_MAX (16u * 1024u * 1024u)

/* Generated HTML objects are private and immutable. Only a committed
 * artifact record can make an object reachable through its public URL. */
xroot StaticFiles_Open(const char* dataPath);
xroot StaticFiles_OpenArchive(const char* dataPath);
bool StaticFiles_Store(xroot root, const char* html, size_t size, char key[STATIC_FILE_KEY_SIZE]);
xfile StaticFiles_Read(xroot root, const char* key, size_t size);
bool StaticFiles_Remove(xroot root, const char* key);
void StaticFiles_Reply(xroot root, const char* key, size_t size, XS_RequestObject req, XS_ResponseObject resp);
void StaticFiles_ReplyLegacy(const char* rootPath, const char* relative, XS_RequestObject req, XS_ResponseObject resp);
void StaticFiles_ReplyRestricted(XS_ResponseObject resp);
void StaticFiles_ReplyMissing(XS_ResponseObject resp);
void StaticFiles_ReplyError(XS_ResponseObject resp);

extern const char StaticRestrictedPage[];

#endif
