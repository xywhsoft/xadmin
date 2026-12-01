#ifndef XADMIN_CONTENT_FORM_H
#define XADMIN_CONTENT_FORM_H

#include "content_pack.h"

bool Form_Configure(const xvalue* config);
bool Form_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Form_Stop(void);

void Form_Submit(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_List(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_Save(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_Delete(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_SubmissionList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_SubmissionExport(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_SubmissionStatus(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_SubmissionStats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_NotificationList(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_NotificationStatus(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_NotificationStats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_NotificationReplay(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Form_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

extern const char FormWorkbench[];

#endif
