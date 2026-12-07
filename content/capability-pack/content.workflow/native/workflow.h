#ifndef XADMIN_CONTENT_WORKFLOW_H
#define XADMIN_CONTENT_WORKFLOW_H

#include "content_pack.h"

bool Workflow_Configure(const xvalue* options);
bool Workflow_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Workflow_Stop(void);
const char* Workflow_AfterWrite(sqlite3* db, const ContentMutation* mutation);

void Workflow_Action(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Workflow_Log(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Workflow_Todo(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Workflow_Notifications(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Workflow_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Workflow_RunDue(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Workflow_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

extern const char WorkflowWorkbench[];
#endif
