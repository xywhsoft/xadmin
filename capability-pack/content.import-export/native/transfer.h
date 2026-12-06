#ifndef XADMIN_CONTENT_TRANSFER_H
#define XADMIN_CONTENT_TRANSFER_H

#include "content_pack.h"

bool Transfer_Configure(const xvalue* config);
bool Transfer_Start(sqlite3* db, XAdminPluginHandle handle, const char* xid);
void Transfer_Stop(void);
void Transfer_Ready(void);

void Transfer_Preview(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Import(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Stage(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_StageDownload(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_ImportJobs(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Replay(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Export(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_FieldPlan(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_ExportJobs(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Download(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Stats(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);
void Transfer_Page(XS_ServerObject, XS_HostObject, XS_RequestObject, XS_ResponseObject, xvalue*);

extern const char TransferWorkbench[];

#endif
