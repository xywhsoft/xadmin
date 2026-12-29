#include "xs_plugin.h"
#include <sqlite3.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "value_util.h"
#include "util.h"
#define xrtFileGetAll(p, n) ((char*)xrtFileReadAll(p, n))
#define PM_HOUR_US (3600LL * 1000000)

static str Managed_CopyStrN(const char* s, size_t n)
{
	str out;
	if (!s || !n) return xrtStrDup("");
	out = (str)xrtMalloc(n + 1);
	if (!out) return xrtStrDup("");
	memcpy(out, s, n);
	out[n] = '\0';
	return out;
}


typedef struct {
	int iCollectInterval;
	int iHistoryRetentionDays;
} PMConfigState;

typedef struct {
	float cpu;
	float memory;
	int64 memory_total;
	int64 memory_used;
	float network_tx;
	float network_rx;
	float disk_read;
	float disk_write;
	int64 timestamp;
} PMData;

static XAdminPluginHandle G_PMHandle = NULL;
static sqlite3* G_PMMainDb = NULL;
static const char* G_PMXid = NULL;
static const char* G_PMRootPath = NULL;
static const char* G_PMDataPath = NULL;
static const char* G_PMPrivateDbPath = NULL;
static PMConfigState G_PMConfig = { 3, 30 };

static PMData G_PMLastData = {0};
static double G_PMLastTime = 0;
static int64 G_PMLastNetTx = 0;
static int64 G_PMLastNetRx = 0;
static int64 G_PMLastDiskRead = 0;
static int64 G_PMLastDiskWrite = 0;
/* The host serializes lifecycle and request callbacks for this image. The
 * collector shares the stop predicate, config and latest sample under this lock. */
static xthread* G_PMThread = NULL;
static xmutex* G_PMLock = NULL;
static xcond* G_PMWake = NULL;
static bool G_PMStopping = false;

static const char* G_PMSchemaSql =
	"CREATE TABLE IF NOT EXISTS performance ("
	"id INTEGER PRIMARY KEY AUTOINCREMENT,"
	"cpu REAL NOT NULL,"
	"memory REAL NOT NULL,"
	"memory_total INTEGER NOT NULL,"
	"memory_used INTEGER NOT NULL,"
	"network_tx REAL NOT NULL,"
	"network_rx REAL NOT NULL,"
	"disk_read REAL NOT NULL,"
	"disk_write REAL NOT NULL,"
	"timestamp INTEGER NOT NULL"
	");"
	"CREATE INDEX IF NOT EXISTS idx_perf_timestamp ON performance(timestamp);";

XADMIN_EXPORT void XAdmin_PluginSetGlobalData(int idx, void* ptr)
{
	if ( idx == XADMIN_GLOBAL_MAIN_DB ) {
		G_PMMainDb = (sqlite3*)ptr;
	} else if ( idx == XADMIN_GLOBAL_PLUGIN_XID ) {
		G_PMXid = (const char*)ptr;
	} else if ( idx == XADMIN_GLOBAL_PLUGIN_ROOT_PATH ) {
		G_PMRootPath = (const char*)ptr;
	} else if ( idx == XADMIN_GLOBAL_PLUGIN_DATA_PATH ) {
		G_PMDataPath = (const char*)ptr;
	} else if ( idx == XADMIN_GLOBAL_PLUGIN_PRIVATE_DB_PATH ) {
		G_PMPrivateDbPath = (const char*)ptr;
	}
}

void PM_SendJson(XS_ResponseObject objResp, xvalue* tblData)
{
	size_t iSize = 0;
	str sJson = xrtJsonStringify(tblData, false, &iSize);
	if ( sJson ) {
		xsHttpReplyAuto(objResp, 200, "Content-Type: application/json\r\n", sJson, iSize);
		xrtFree(sJson);
	} else xsHttpReplyAuto(objResp, 500, "Content-Type: application/json\r\n", "{\"result\":false}", 0);
	xrtValueRelease(tblData);
}

xvalue* PM_CreateResult(bool bResult, const char* sMessage)
{
	xvalue* tblRet = ValueObject();
	if ( !tblRet || !ValueSetBool(tblRet, "result", bResult) ||
		(sMessage && !ValueSetText(tblRet, "message", sMessage)) ) {
		xrtValueRelease(tblRet);
		return NULL;
	}
	return tblRet;
}

void PM_SendError(XS_ResponseObject objResp, const char* sMessage)
{
	PM_SendJson(objResp, PM_CreateResult(false, sMessage));
}

bool PM_SendAssetHtml(XS_ResponseObject objResp, const char* sFileName)
{
	str sPath;
	ptr pData;
	size_t iSize = 0;

	if ( (G_PMRootPath == NULL) || (sFileName == NULL) ) return false;
	sPath = xrtPathJoin(G_PMRootPath, (str)sFileName);
	if ( (sPath == NULL) || !xrtFileExists(sPath) ) {
		if ( sPath ) xrtFree(sPath);
		return false;
	}
	pData = xrtFileGetAll(sPath, &iSize);
	xrtFree(sPath);
	if ( pData == NULL ) return false;
	xsHttpReplyAuto(objResp, 200, "Content-Type: text/html; charset=utf-8\r\n", pData, iSize);
	xrtFree(pData);
	return true;
}

static bool PM_OpenDb(sqlite3** ppDb, int flags)
{
	sqlite3* pDb = NULL;
	int iRet;
	if ( ppDb ) *ppDb = NULL;
	if ( (ppDb == NULL) || (G_PMPrivateDbPath == NULL) || (G_PMPrivateDbPath[0] == '\0') ) return false;
	iRet = sqlite3_open_v2(G_PMPrivateDbPath, &pDb, flags | SQLITE_OPEN_FULLMUTEX, NULL);
	if ( iRet != SQLITE_OK ) {
		if ( pDb ) sqlite3_close(pDb);
		return false;
	}
	sqlite3_busy_timeout(pDb, 3000);
	*ppDb = pDb;
	return true;
}

void PM_CloseDb(sqlite3* pDb)
{
	if ( pDb ) sqlite3_close(pDb);
}

bool PM_EnsureSchema()
{
	sqlite3* pDb = NULL;
	char* sError = NULL;
	if ( !PM_OpenDb(&pDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) ) return false;
	if ( sqlite3_exec(pDb, G_PMSchemaSql, NULL, NULL, &sError) != SQLITE_OK ) {
		if ( sError ) sqlite3_free(sError);
		PM_CloseDb(pDb);
		return false;
	}
	if ( sError ) sqlite3_free(sError);
	PM_CloseDb(pDb);
	return true;
}

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
/* XS 的 Win64 TCC 不带 iphlpapi.h。行表按完整 MIB_IFROW 步长遍历。
 * 适配器按 Next 遍历，只声明读到的前缀，缓冲大小由 GetAdaptersInfo 返回。 */
typedef unsigned long DWORD_; typedef unsigned char BYTE_; typedef unsigned short WCHAR_;
typedef struct { WCHAR_ wszName[256]; DWORD_ dwIndex, dwType, dwMtu, dwSpeed, dwPhysAddrLen;
	BYTE_ bPhysAddr[8]; DWORD_ dwAdminStatus, dwOperStatus, dwLastChange, dwInOctets,
	dwInUcastPkts, dwInNUcastPkts, dwInDiscards, dwInErrors, dwInUnknownProtos,
	dwOutOctets, dwOutUcastPkts, dwOutNUcastPkts, dwOutDiscards, dwOutErrors,
	dwOutQLen, dwDescrLen; BYTE_ bDescr[256]; } MIB_IFROW;
typedef struct { DWORD_ dwNumEntries; MIB_IFROW table[1]; } MIB_IFTABLE_;
typedef struct PMAdapterInfo {
	struct PMAdapterInfo* Next;
	DWORD_ ComboIndex;
	char AdapterName[260], Description[132];
	UINT AddressLength;
	BYTE_ Address[8];
	DWORD_ Index;
	UINT Type, DhcpEnabled;
	void* CurrentIpAddress;
	struct { void* Next; char IpAddress[16]; } IpAddressList;
} IP_ADAPTER_INFO_;
#define IF_TYPE_ETHERNET_CSMACD 6
#define MIB_IF_OPER_STATUS_CONNECTED 4
#define MIB_IF_OPER_STATUS_OPERATIONAL 5
__declspec(dllimport) unsigned long long __stdcall GetTickCount64(void);
__declspec(dllimport) DWORD_ __stdcall GetIfTable(MIB_IFTABLE_* pIfTable, DWORD_* pdwSize, int bOrder);
__declspec(dllimport) DWORD_ __stdcall GetAdaptersInfo(IP_ADAPTER_INFO_* pAdapterInfo, DWORD_* pOutBufLen);
#pragma comment(lib, "iphlpapi")

#ifndef IF_TYPE_IEEE80211
#define IF_TYPE_IEEE80211 71
#endif

#ifndef PROCESSOR_ARCHITECTURE_ARM64
#define PROCESSOR_ARCHITECTURE_ARM64 12
#endif

static float PM_GetCPUUsage()
{
	static ULARGE_INTEGER s_lastIdle = {0};
	static ULARGE_INTEGER s_lastKernel = {0};
	static ULARGE_INTEGER s_lastUser = {0};
	static BOOL s_bFirst = true;

	FILETIME idleTime, kernelTime, userTime;
	ULARGE_INTEGER idle, kernel, user;
	ULONGLONG idleDiff, kernelDiff, userDiff, totalDiff;
	float cpuUsage;

	if ( !GetSystemTimes(&idleTime, &kernelTime, &userTime) ) return 0.0f;

	idle.LowPart = idleTime.dwLowDateTime;
	idle.HighPart = idleTime.dwHighDateTime;
	kernel.LowPart = kernelTime.dwLowDateTime;
	kernel.HighPart = kernelTime.dwHighDateTime;
	user.LowPart = userTime.dwLowDateTime;
	user.HighPart = userTime.dwHighDateTime;

	if ( s_bFirst ) {
		s_lastIdle = idle;
		s_lastKernel = kernel;
		s_lastUser = user;
		s_bFirst = false;
		return 0.0f;
	}

	idleDiff = idle.QuadPart - s_lastIdle.QuadPart;
	kernelDiff = kernel.QuadPart - s_lastKernel.QuadPart;
	userDiff = user.QuadPart - s_lastUser.QuadPart;
	totalDiff = kernelDiff + userDiff;

	s_lastIdle = idle;
	s_lastKernel = kernel;
	s_lastUser = user;

	if ( totalDiff == 0 ) return 0.0f;
	cpuUsage = (float)(totalDiff - idleDiff) * 100.0f / (float)totalDiff;
	return cpuUsage;
}

static void PM_GetMemoryInfo(int64* pTotal, int64* pUsed)
{
	MEMORYSTATUSEX memInfo;
	memInfo.dwLength = sizeof(MEMORYSTATUSEX);
	GlobalMemoryStatusEx(&memInfo);
	*pTotal = (int64)memInfo.ullTotalPhys;
	*pUsed = (int64)(memInfo.ullTotalPhys - memInfo.ullAvailPhys);
}

static MIB_IFTABLE_* PM_Interfaces(void)
{
	DWORD_ bytes = 0;
	if ( GetIfTable(NULL, &bytes, false) != ERROR_INSUFFICIENT_BUFFER ) return NULL;
	MIB_IFTABLE_* table = (MIB_IFTABLE_*)xrtMalloc(bytes);
	if ( table && GetIfTable(table, &bytes, false) == NO_ERROR ) return table;
	xrtFree(table);
	return NULL;
}

static bool PM_Connected(const MIB_IFROW* row)
{
	return (row->dwType == IF_TYPE_ETHERNET_CSMACD || row->dwType == IF_TYPE_IEEE80211) &&
		(row->dwOperStatus == MIB_IF_OPER_STATUS_OPERATIONAL || row->dwOperStatus == MIB_IF_OPER_STATUS_CONNECTED);
}

static void PM_GetNetworkStats(int64* pTx, int64* pRx)
{
	MIB_IFTABLE_* table = PM_Interfaces();
	*pTx = *pRx = 0;
	for ( DWORD_ i = 0; table && i < table->dwNumEntries; i++ ) {
		MIB_IFROW* row = &table->table[i];
		if ( !PM_Connected(row) ) continue;
		*pTx += row->dwOutOctets;
		*pRx += row->dwInOctets;
	}
	xrtFree(table);
}

static void PM_GetDiskIOStats(int64* pRead, int64* pWrite)
{
	*pRead = 0;
	*pWrite = 0;
}

static int PM_GetDiskList(str** ppMounts, int64** ppTotals, int64** ppUseds, int64** ppAvailables)
{
	int iCount = 0;
	DWORD drives = GetLogicalDrives();
	int i;
	str* pMounts = (str*)xrtMalloc(sizeof(str) * 26);
	int64* pTotals = (int64*)xrtMalloc(sizeof(int64) * 26);
	int64* pUseds = (int64*)xrtMalloc(sizeof(int64) * 26);
	int64* pAvailables = (int64*)xrtMalloc(sizeof(int64) * 26);

	for ( i = 0; i < 26; i++ ) {
		if ( drives & (1 << i) ) {
			char root[4] = {(char)('A' + i), ':', '\\', '\0'};
			ULARGE_INTEGER freeBytes, totalBytes, totalFree;
			if ( GetDiskFreeSpaceExA(root, &freeBytes, &totalBytes, &totalFree) ) {
				pMounts[iCount] = xrtFormat("%c:", 'A' + i);
				pTotals[iCount] = (int64)totalBytes.QuadPart;
				pAvailables[iCount] = (int64)freeBytes.QuadPart;
				pUseds[iCount] = (int64)(totalBytes.QuadPart - totalFree.QuadPart);
				iCount++;
			}
		}
	}

	*ppMounts = pMounts;
	*ppTotals = pTotals;
	*ppUseds = pUseds;
	*ppAvailables = pAvailables;
	return iCount;
}

#else

#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <sys/utsname.h>

static float PM_GetCPUUsage()
{
	static long long s_lastTotal = 0, s_lastIdle = 0;
	FILE* file = fopen("/proc/stat", "r");
	char buffer[256];
	long long user, nice, system, idle, iowait, irq, softirq, steal;
	long long total, totalDiff, idleDiff;
	float percent;

	if ( !file ) return 0.0f;
	fgets(buffer, sizeof(buffer), file);
	fclose(file);

	sscanf(buffer, "cpu %lld %lld %lld %lld %lld %lld %lld %lld",
		&user, &nice, &system, &idle, &iowait, &irq, &softirq, &steal);

	total = user + nice + system + idle + iowait + irq + softirq + steal;

	if ( s_lastTotal != 0 ) {
		totalDiff = total - s_lastTotal;
		idleDiff = idle - s_lastIdle;
		percent = (float)(totalDiff - idleDiff) / (float)totalDiff * 100.0f;
		s_lastTotal = total;
		s_lastIdle = idle;
		return percent;
	}

	s_lastTotal = total;
	s_lastIdle = idle;
	return 0.0f;
}

static void PM_GetMemoryInfo(int64* pTotal, int64* pUsed)
{
	struct sysinfo si;
	if ( sysinfo(&si) == 0 ) {
		*pTotal = (int64)si.totalram * si.mem_unit;
		*pUsed = (int64)(si.totalram - si.freeram - si.bufferram) * si.mem_unit;
	}
}

static void PM_GetNetworkStats(int64* pTx, int64* pRx)
{
	FILE* file = fopen("/proc/net/dev", "r");
	char buffer[256];
	int64 totalRx = 0, totalTx = 0;

	if ( !file ) { *pTx = 0; *pRx = 0; return; }

	fgets(buffer, sizeof(buffer), file);
	fgets(buffer, sizeof(buffer), file);

	while ( fgets(buffer, sizeof(buffer), file) ) {
		char iface[32];
		int64 rxBytes, txBytes;
		if ( sscanf(buffer, "%s %lld %*d %*d %*d %*d %*d %*d %*d %lld", iface, &rxBytes, &txBytes) == 3 ) {
			if ( strstr(iface, "lo:") == NULL ) {
				totalRx += rxBytes;
				totalTx += txBytes;
			}
		}
	}
	fclose(file);
	*pRx = totalRx;
	*pTx = totalTx;
}

static void PM_GetDiskIOStats(int64* pRead, int64* pWrite)
{
	FILE* file = fopen("/proc/diskstats", "r");
	char buffer[256];
	int64 totalRead = 0, totalWrite = 0;

	if ( !file ) { *pRead = 0; *pWrite = 0; return; }

	while ( fgets(buffer, sizeof(buffer), file) ) {
		int major, minor;
		char dev[32];
		long long reads, writes;

		if ( sscanf(buffer, "%d %d %s %*d %*d %lld %*d %*d %*d %lld", &major, &minor, dev, &reads, &writes) == 5 ) {
			if ( major >= 8 && strlen(dev) <= 4 ) {
				totalRead += reads * 512;
				totalWrite += writes * 512;
			}
		}
	}
	fclose(file);
	*pRead = totalRead;
	*pWrite = totalWrite;
}

static int PM_GetDiskList(str** ppMounts, int64** ppTotals, int64** ppUseds, int64** ppAvailables)
{
	FILE* file = fopen("/proc/mounts", "r");
	int iCount = 0;
	char buffer[512];
	str* pMounts;
	int64* pTotals;
	int64* pUseds;
	int64* pAvailables;

	if ( !file ) { *ppMounts = NULL; *ppTotals = NULL; *ppUseds = NULL; *ppAvailables = NULL; return 0; }

	pMounts = (str*)xrtMalloc(sizeof(str) * 32);
	pTotals = (int64*)xrtMalloc(sizeof(int64) * 32);
	pUseds = (int64*)xrtMalloc(sizeof(int64) * 32);
	pAvailables = (int64*)xrtMalloc(sizeof(int64) * 32);

	while ( fgets(buffer, sizeof(buffer), file) && iCount < 32 ) {
		char dev[128], mount[256], type[32];
		if ( sscanf(buffer, "%s %s %s", dev, mount, type) == 3 ) {
			if ( strncmp(dev, "/dev/", 5) == 0 &&
				(strcmp(type, "ext4") == 0 || strcmp(type, "ext3") == 0 ||
				strcmp(type, "xfs") == 0 || strcmp(type, "btrfs") == 0) ) {
				struct statvfs vfs;
				if ( statvfs(mount, &vfs) == 0 ) {
					pMounts[iCount] = xrtStrDup(mount);
					pTotals[iCount] = (int64)(vfs.f_blocks * vfs.f_frsize);
					pAvailables[iCount] = (int64)(vfs.f_bavail * vfs.f_frsize);
					pUseds[iCount] = (int64)((vfs.f_blocks - vfs.f_bfree) * vfs.f_frsize);
					iCount++;
				}
			}
		}
	}
	fclose(file);

	*ppMounts = pMounts;
	*ppTotals = pTotals;
	*ppUseds = pUseds;
	*ppAvailables = pAvailables;
	return iCount;
}

#endif

static void PM_CollectData(PMData* pData)
{
	/* Rates use monotonic seconds. Stored samples and history cutoffs use Unix microseconds. */
	double now = xrtTimer();
	float timeDiff = (float)(now - G_PMLastTime);
	int64 netTx, netRx, diskRead, diskWrite;

	pData->timestamp = XAdmin_UnixNowUs();
	pData->cpu = PM_GetCPUUsage();

	PM_GetMemoryInfo(&pData->memory_total, &pData->memory_used);
	pData->memory = pData->memory_total > 0 ? (float)pData->memory_used / (float)pData->memory_total * 100.0f : 0.0f;

	PM_GetNetworkStats(&netTx, &netRx);
	if ( G_PMLastTime > 0 && timeDiff > 0 && G_PMLastNetTx > 0 && G_PMLastNetRx > 0 ) {
		int64 txDiff = netTx - G_PMLastNetTx;
		int64 rxDiff = netRx - G_PMLastNetRx;
		if ( txDiff >= 0 && rxDiff >= 0 ) {
			pData->network_tx = (float)txDiff / timeDiff / 1024.0f / 1024.0f;
			pData->network_rx = (float)rxDiff / timeDiff / 1024.0f / 1024.0f;
		} else {
			pData->network_tx = 0.0f;
			pData->network_rx = 0.0f;
		}
	} else {
		pData->network_tx = 0.0f;
		pData->network_rx = 0.0f;
	}
	G_PMLastNetTx = netTx;
	G_PMLastNetRx = netRx;

	PM_GetDiskIOStats(&diskRead, &diskWrite);
	if ( G_PMLastTime > 0 && timeDiff > 0 && G_PMLastDiskRead > 0 && G_PMLastDiskWrite > 0 ) {
		int64 readDiff = diskRead - G_PMLastDiskRead;
		int64 writeDiff = diskWrite - G_PMLastDiskWrite;
		if ( readDiff >= 0 && writeDiff >= 0 ) {
			pData->disk_read = (float)readDiff / timeDiff / 1024.0f / 1024.0f;
			pData->disk_write = (float)writeDiff / timeDiff / 1024.0f / 1024.0f;
		} else {
			pData->disk_read = 0.0f;
			pData->disk_write = 0.0f;
		}
	} else {
		pData->disk_read = 0.0f;
		pData->disk_write = 0.0f;
	}
	G_PMLastDiskRead = diskRead;
	G_PMLastDiskWrite = diskWrite;

	G_PMLastTime = now;
}

static int32 PM_CollectThread(ptr param)
{
	int iCleanupCounter = 0;
	(void)param;

	xrtMutexLock(G_PMLock);
	while ( !G_PMStopping ) {
		int iRetentionDays = G_PMConfig.iHistoryRetentionDays;
		PMData data;
		sqlite3* pDb;
		sqlite3_stmt* stmt;
		double iWaitStart;

		xrtMutexUnlock(G_PMLock);
		memset(&data, 0, sizeof(data));
		PM_CollectData(&data);
		xrtMutexLock(G_PMLock);
		if ( G_PMStopping ) break;
		G_PMLastData = data;
		xrtMutexUnlock(G_PMLock);

		if ( PM_OpenDb(&pDb, SQLITE_OPEN_READWRITE) ) {
			if ( sqlite3_prepare_v2(pDb,
				"INSERT INTO performance (cpu, memory, memory_total, memory_used, network_tx, network_rx, disk_read, disk_write, timestamp) "
				"VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);",
				-1, &stmt, NULL) == SQLITE_OK ) {
				sqlite3_bind_double(stmt, 1, data.cpu);
				sqlite3_bind_double(stmt, 2, data.memory);
				sqlite3_bind_int64(stmt, 3, data.memory_total);
				sqlite3_bind_int64(stmt, 4, data.memory_used);
				sqlite3_bind_double(stmt, 5, data.network_tx);
				sqlite3_bind_double(stmt, 6, data.network_rx);
				sqlite3_bind_double(stmt, 7, data.disk_read);
				sqlite3_bind_double(stmt, 8, data.disk_write);
				sqlite3_bind_int64(stmt, 9, data.timestamp);
				sqlite3_step(stmt);
				sqlite3_finalize(stmt);
			}
			PM_CloseDb(pDb);
		}

		iCleanupCounter++;
		if ( iCleanupCounter >= 600 ) {
			int64 iCutoff = XAdmin_UnixNowUs() - iRetentionDays * 24 * PM_HOUR_US;
			str sSQL = xrtFormat("DELETE FROM performance WHERE timestamp < %lld;", iCutoff);
			if ( PM_OpenDb(&pDb, SQLITE_OPEN_READWRITE) ) {
				sqlite3_exec(pDb, sSQL, NULL, NULL, NULL);
				PM_CloseDb(pDb);
			}
			xrtFree(sSQL);
			iCleanupCounter = 0;
		}

		iWaitStart = xrtTimer();
		xrtMutexLock(G_PMLock);
		while ( !G_PMStopping ) {
			/* Recompute against the same monotonic baseline on config changes
			 * and spurious wakeups. Neither wake is itself a sample request. */
			int64 iRemaining = XAdmin_DeadlineRemainingMs(iWaitStart + G_PMConfig.iCollectInterval);
			xwaitresult result;
			if ( iRemaining == 0 ) break;
			result = xrtCondWaitFor(G_PMWake, G_PMLock, iRemaining);
			if ( result != XWAIT_OK && result != XWAIT_TIMEOUT ) {
				xrtMutexUnlock(G_PMLock);
				printf("[perfmon][error] collector wait failed\n");
				return -1;
			}
		}
	}
	xrtMutexUnlock(G_PMLock);
	return 0;
}

static bool PM_StartCollectThread(void)
{
	if ( G_PMThread ) return true;
	/* No collector can observe the predicate until after creation. */
	G_PMStopping = false;
	G_PMThread = xrtThreadCreate(PM_CollectThread, NULL, 0);
	return G_PMThread != NULL;
}

static void PM_StopCollectThread(void)
{
	if ( !G_PMThread ) return;
	xrtMutexLock(G_PMLock);
	G_PMStopping = true;
	xrtCondSignal(G_PMWake);
	xrtMutexUnlock(G_PMLock);

	/* Destroy only releases the handle; Wait joins the plugin callback. A
	 * void stop/unload callback cannot veto image destruction on join failure. */
	if ( xrtThreadWait(G_PMThread) != XWAIT_OK ) {
		fprintf(stderr, "[perfmon][error] cannot confirm collector exit; refusing unsafe unload\n");
		abort();
	}
	xrtThreadDestroy(G_PMThread);
	G_PMThread = NULL;
}

#ifdef _WIN32

static void PM_SetAdapterInfo(xvalue* data, const MIB_IFROW* row)
{
	if ( row->dwPhysAddrLen != 6 ) return;
	const BYTE_* mac = row->bPhysAddr;
	char text[18];
	snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	ValueSetText(data, "mac_address", text);

	DWORD_ bytes = 0;
	if ( GetAdaptersInfo(NULL, &bytes) != ERROR_BUFFER_OVERFLOW ) return;
	IP_ADAPTER_INFO_* list = (IP_ADAPTER_INFO_*)xrtMalloc(bytes);
	if ( list && GetAdaptersInfo(list, &bytes) == NO_ERROR ) {
		for ( IP_ADAPTER_INFO_* a = list; a; a = a->Next ) {
			if ( a->AddressLength == 6 && !memcmp(a->Address, mac, 6) ) {
				ValueSetText(data, "ip_address", a->IpAddressList.IpAddress);
				break;
			}
		}
	}
	xrtFree(list);
}

static void PM_GetServerInfo(xvalue* tblData)
{
	char computerName[256];
	DWORD size;
	SYSTEM_INFO sysInfo;
	HKEY hKey;
	char cpuName[256];
	DWORD bufSize;
	HMODULE hNtdll;
	typedef LONG (WINAPI *RtlGetVersionFunc)(PRTL_OSVERSIONINFOW);
	RTL_OSVERSIONINFOW ovi = {0};

	ValueSetText(tblData, "os_type", (str)"Windows");

	size = sizeof(computerName);
	if ( GetComputerNameA(computerName, &size) ) {
		ValueSetOwnedText(tblData, "hostname", Managed_CopyStrN(computerName, strlen((char*)computerName)));
	} else {
		ValueSetText(tblData, "hostname", (str)"Unknown");
	}

	GetSystemInfo(&sysInfo);
	ValueSetInt(tblData, "cpu_cores", sysInfo.dwNumberOfProcessors);

	switch ( sysInfo.wProcessorArchitecture ) {
		case PROCESSOR_ARCHITECTURE_AMD64:
			ValueSetText(tblData, "architecture", (str)"x64"); break;
		case PROCESSOR_ARCHITECTURE_INTEL:
			ValueSetText(tblData, "architecture", (str)"x86"); break;
		case PROCESSOR_ARCHITECTURE_ARM:
			ValueSetText(tblData, "architecture", (str)"ARM"); break;
		case PROCESSOR_ARCHITECTURE_ARM64:
			ValueSetText(tblData, "architecture", (str)"ARM64"); break;
		default:
			ValueSetText(tblData, "architecture", (str)"Unknown"); break;
	}

	hNtdll = GetModuleHandleA("ntdll.dll");
	if ( hNtdll ) {
		RtlGetVersionFunc pRtlGetVersion = (RtlGetVersionFunc)GetProcAddress(hNtdll, "RtlGetVersion");
		if ( pRtlGetVersion ) {
			ovi.dwOSVersionInfoSize = sizeof(RTL_OSVERSIONINFOW);
			pRtlGetVersion(&ovi);
			if ( ovi.dwMajorVersion == 10 && ovi.dwBuildNumber >= 22000 ) {
				ValueSetOwnedText(tblData, "os_version", xrtFormat("Windows 11 (Build %d)", ovi.dwBuildNumber));
			} else if ( ovi.dwMajorVersion == 10 ) {
				ValueSetOwnedText(tblData, "os_version", xrtFormat("Windows 10 (Build %d)", ovi.dwBuildNumber));
			} else if ( ovi.dwMajorVersion == 6 && ovi.dwMinorVersion == 3 ) {
				ValueSetText(tblData, "os_version", (str)"Windows 8.1");
			} else if ( ovi.dwMajorVersion == 6 && ovi.dwMinorVersion == 2 ) {
				ValueSetText(tblData, "os_version", (str)"Windows 8");
			} else if ( ovi.dwMajorVersion == 6 && ovi.dwMinorVersion == 1 ) {
				ValueSetText(tblData, "os_version", (str)"Windows 7");
			} else {
				ValueSetOwnedText(tblData, "os_version", xrtFormat("Windows %d.%d (Build %d)", ovi.dwMajorVersion, ovi.dwMinorVersion, ovi.dwBuildNumber));
			}
			ValueSetOwnedText(tblData, "kernel_version", xrtFormat("%d.%d.%d", ovi.dwMajorVersion, ovi.dwMinorVersion, ovi.dwBuildNumber));
		}
	}

	if ( RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &hKey) == ERROR_SUCCESS ) {
		bufSize = sizeof(cpuName);
		if ( RegQueryValueExA(hKey, "ProcessorNameString", NULL, NULL, (LPBYTE)cpuName, &bufSize) == ERROR_SUCCESS ) {
			char* start = cpuName;
			while ( *start == ' ' ) start++;
			ValueSetOwnedText(tblData, "cpu_model", Managed_CopyStrN(start, strlen(start)));
		} else {
			ValueSetText(tblData, "cpu_model", (str)"Unknown");
		}
		RegCloseKey(hKey);
	} else {
		ValueSetText(tblData, "cpu_model", (str)"Unknown");
	}

	ValueSetInt(tblData, "uptime", (int64)(GetTickCount64() / 1000));

	MIB_IFTABLE_* table = PM_Interfaces();
	for ( DWORD_ i = 0; table && i < table->dwNumEntries; i++ ) {
		if ( PM_Connected(&table->table[i]) ) {
			PM_SetAdapterInfo(tblData, &table->table[i]);
			break;
		}
	}
	xrtFree(table);
}

#else

static void PM_GetServerInfo(xvalue* tblData)
{
	char hostname[256];
	int cpuCores;
	struct utsname uts;
	FILE* file;
	char buffer[256];

	ValueSetText(tblData, "os_type", (str)"Linux");

	if ( gethostname(hostname, sizeof(hostname)) == 0 ) {
		ValueSetOwnedText(tblData, "hostname", Managed_CopyStrN(hostname, strlen(hostname)));
	} else {
		ValueSetText(tblData, "hostname", (str)"Unknown");
	}

	cpuCores = (int)sysconf(_SC_NPROCESSORS_ONLN);
	ValueSetInt(tblData, "cpu_cores", cpuCores);

	if ( uname(&uts) == 0 ) {
		ValueSetOwnedText(tblData, "architecture", Managed_CopyStrN(uts.machine, strlen(uts.machine)));
		ValueSetOwnedText(tblData, "kernel_version", Managed_CopyStrN(uts.release, strlen(uts.release)));
	} else {
		ValueSetText(tblData, "architecture", (str)"Unknown");
		ValueSetText(tblData, "kernel_version", (str)"Unknown");
	}

	file = fopen("/etc/os-release", "r");
	if ( file ) {
		while ( fgets(buffer, sizeof(buffer), file) ) {
			if ( strncmp(buffer, "PRETTY_NAME=", 12) == 0 ) {
				char* start = buffer + 12;
				char* end;
				if ( *start == '"' ) start++;
				end = strchr(start, '"');
				if ( end ) *end = '\0';
				end = strchr(start, '\n');
				if ( end ) *end = '\0';
				ValueSetOwnedText(tblData, "os_version", Managed_CopyStrN(start, strlen(start)));
				break;
			}
		}
		fclose(file);
	}
	if ( ValueText(tblData, "os_version") == NULL ) {
		ValueSetText(tblData, "os_version", (str)"Linux");
	}

	file = fopen("/proc/cpuinfo", "r");
	if ( file ) {
		while ( fgets(buffer, sizeof(buffer), file) ) {
			if ( strncmp(buffer, "model name", 10) == 0 ) {
				char* colon = strchr(buffer, ':');
				if ( colon ) {
					char* start = colon + 1;
					char* end;
					while ( *start == ' ' || *start == '\t' ) start++;
					end = strchr(start, '\n');
					if ( end ) *end = '\0';
					ValueSetOwnedText(tblData, "cpu_model", Managed_CopyStrN(start, strlen(start)));
					break;
				}
			}
		}
		fclose(file);
	}
	if ( ValueText(tblData, "cpu_model") == NULL ) {
		ValueSetText(tblData, "cpu_model", (str)"Unknown");
	}

	{
		struct sysinfo si;
		if ( sysinfo(&si) == 0 ) {
			ValueSetInt(tblData, "uptime", (int64)si.uptime);
		}
	}

	{
		char defaultIface[32] = {0};
		file = fopen("/proc/net/route", "r");
		if ( file ) {
			fgets(buffer, sizeof(buffer), file);
			while ( fgets(buffer, sizeof(buffer), file) ) {
				char iface[32];
				unsigned long destination;
				if ( sscanf(buffer, "%s %lx", iface, &destination) == 2 ) {
					if ( destination == 0 && strcmp(iface, "lo") != 0 ) {
						strncpy(defaultIface, iface, sizeof(defaultIface) - 1);
						break;
					}
				}
			}
			fclose(file);
		}

		if ( strlen(defaultIface) == 0 ) {
			if ( access("/sys/class/net/eth0", F_OK) == 0 ) strcpy(defaultIface, "eth0");
			else if ( access("/sys/class/net/ens33", F_OK) == 0 ) strcpy(defaultIface, "ens33");
			else if ( access("/sys/class/net/ens32", F_OK) == 0 ) strcpy(defaultIface, "ens32");
		}

		if ( strlen(defaultIface) > 0 ) {
			char macPath[256];
			snprintf(macPath, sizeof(macPath), "/sys/class/net/%s/address", defaultIface);
			file = fopen(macPath, "r");
			if ( file ) {
				char macAddr[32];
				if ( fgets(macAddr, sizeof(macAddr), file) ) {
					char* end = strchr(macAddr, '\n');
					if ( end ) *end = '\0';
					{
						char* p;
						for ( p = macAddr; *p; p++ ) *p = toupper(*p);
					}
					ValueSetOwnedText(tblData, "mac_address", Managed_CopyStrN(macAddr, strlen(macAddr)));
				}
				fclose(file);
			}

			{
				int sock = socket(AF_INET, SOCK_DGRAM, 0);
				if ( sock >= 0 ) {
					struct ifreq ifr;
					memset(&ifr, 0, sizeof(ifr));
					strncpy(ifr.ifr_name, defaultIface, IFNAMSIZ - 1);
					if ( ioctl(sock, SIOCGIFADDR, &ifr) == 0 ) {
						struct sockaddr_in* addr = (struct sockaddr_in*)&ifr.ifr_addr;
						char* ipStr = inet_ntoa(addr->sin_addr);
						if ( ipStr ) {
							ValueSetOwnedText(tblData, "ip_address", Managed_CopyStrN(ipStr, strlen(ipStr)));
						}
					}
					close(sock);
				}
			}
		}
	}

	if ( ValueText(tblData, "ip_address") == NULL ) {
		ValueSetText(tblData, "ip_address", (str)"Unknown");
	}
	if ( ValueText(tblData, "mac_address") == NULL ) {
		ValueSetText(tblData, "mac_address", (str)"Unknown");
	}
}

#endif

void PM_Req_ViewDashboard(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if ( !PM_SendAssetHtml(objResp, "page/dashboard.html") ) {
		xsHttpReplyAuto(objResp, 500, "Content-Type: text/plain\r\n", "page not found", 0);
	}
}

void PM_Req_ViewDetail(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	(void)objServer; (void)objHost; (void)objReq; (void)objSession;
	if ( !PM_SendAssetHtml(objResp, "page/performance.html") ) {
		xsHttpReplyAuto(objResp, 500, "Content-Type: text/plain\r\n", "page not found", 0);
	}
}

void PM_Req_ApiCurrent(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	PMData data;
	xvalue* tblRet; xvalue* tblData;

	(void)objServer; (void)objHost; (void)objReq; (void)objSession;

	xrtMutexLock(G_PMLock);
	data = G_PMLastData;
	xrtMutexUnlock(G_PMLock);

	tblRet = PM_CreateResult(true, NULL);
	tblData = ValueObject();
	ValueSetFloat(tblData, "cpu", data.cpu);
	ValueSetFloat(tblData, "memory", data.memory);
	ValueSetInt(tblData, "memory_total", data.memory_total);
	ValueSetInt(tblData, "memory_used", data.memory_used);
	ValueSetFloat(tblData, "network_tx", data.network_tx);
	ValueSetFloat(tblData, "network_rx", data.network_rx);
	ValueSetFloat(tblData, "disk_read", data.disk_read);
	ValueSetFloat(tblData, "disk_write", data.disk_write);
	ValueSetInt(tblData, "timestamp", data.timestamp);
	ValueSetOwn(tblRet, "data", tblData);
	PM_SendJson(objResp, tblRet);
}

void PM_Req_ApiDisk(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	str* pMounts = NULL;
	int64* pTotals = NULL;
	int64* pUseds = NULL;
	int64* pAvailables = NULL;
	int iCount, i;
	xvalue* tblRet; xvalue* arrData;

	(void)objServer; (void)objHost; (void)objReq; (void)objSession;

	iCount = PM_GetDiskList(&pMounts, &pTotals, &pUseds, &pAvailables);

	tblRet = PM_CreateResult(true, NULL);
	arrData = ValueArray();
	for ( i = 0; i < iCount; i++ ) {
		xvalue* tblDisk = ValueObject();
		ValueSetText(tblDisk, "mount", pMounts[i]);
		ValueSetInt(tblDisk, "total", pTotals[i]);
		ValueSetInt(tblDisk, "used", pUseds[i]);
		ValueSetInt(tblDisk, "available", pAvailables[i]);
		ValueArrayOwn(arrData, tblDisk);
	}
	ValueSetOwn(tblRet, "data", arrData);
	PM_SendJson(objResp, tblRet);

	for ( i = 0; i < iCount; i++ ) xrtFree(pMounts[i]);
	xrtFree(pMounts);
	xrtFree(pTotals);
	xrtFree(pUseds);
	xrtFree(pAvailables);
}

void PM_Req_ApiHistory(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	char period[256] = {0};
	int hours = 1, iLimit = 60;
	sqlite3* pDb = NULL;
	sqlite3_stmt* stmt = NULL;
	int rc = SQLITE_ERROR;

	(void)objServer; (void)objHost; (void)objSession;

	xsReqQueryValue(objReq, "period", period, sizeof(period));
	if ( !strcmp(period, "6h") ) { hours = 6; iLimit = 72; }
	else if ( !strcmp(period, "24h") ) { hours = 24; iLimit = 96; }
	else if ( !strcmp(period, "7d") ) { hours = 7 * 24; iLimit = 168; }
	else if ( !strcmp(period, "30d") ) { hours = 30 * 24; iLimit = 720; }

	xvalue* arrData = ValueArray();
	if ( arrData && PM_OpenDb(&pDb, SQLITE_OPEN_READONLY) && sqlite3_prepare_v2(pDb,
		"SELECT cpu, memory, network_tx, network_rx, disk_read, disk_write, timestamp "
		"FROM performance WHERE timestamp >= ? ORDER BY timestamp DESC LIMIT ?", -1, &stmt, NULL) == SQLITE_OK &&
		sqlite3_bind_int64(stmt, 1, XAdmin_UnixNowUs() - hours * PM_HOUR_US) == SQLITE_OK &&
		sqlite3_bind_int(stmt, 2, iLimit) == SQLITE_OK ) {
		while ( (rc = sqlite3_step(stmt)) == SQLITE_ROW ) {
			xvalue* row = ValueObject();
			if ( !row || !ValueSetFloat(row, "cpu", (float)sqlite3_column_double(stmt, 0)) ||
				!ValueSetFloat(row, "memory", (float)sqlite3_column_double(stmt, 1)) ||
				!ValueSetFloat(row, "network_tx", (float)sqlite3_column_double(stmt, 2)) ||
				!ValueSetFloat(row, "network_rx", (float)sqlite3_column_double(stmt, 3)) ||
				!ValueSetFloat(row, "disk_read", (float)sqlite3_column_double(stmt, 4)) ||
				!ValueSetFloat(row, "disk_write", (float)sqlite3_column_double(stmt, 5)) ||
				!ValueSetInt(row, "timestamp", sqlite3_column_int64(stmt, 6)) ) {
				xrtValueRelease(row);
				break;
			}
			if ( !ValueArrayOwn(arrData, row) ) break;
		}
	}
	if ( sqlite3_finalize(stmt) != SQLITE_OK ) rc = SQLITE_ERROR;
	PM_CloseDb(pDb);
	xvalue* result = rc == SQLITE_DONE ? PM_CreateResult(true, NULL) : NULL;
	if ( result && ValueSetRef(result, "data", arrData) ) PM_SendJson(objResp, result);
	else {
		xrtValueRelease(result);
		PM_SendError(objResp, "Performance history unavailable");
	}
	xrtValueRelease(arrData);
}

void PM_Req_ApiServerInfo(XS_ServerObject objServer, XS_HostObject objHost, XS_RequestObject objReq, XS_ResponseObject objResp, xvalue* objSession)
{
	xvalue* tblRet; xvalue* tblData;

	(void)objServer; (void)objHost; (void)objReq; (void)objSession;

	tblRet = PM_CreateResult(true, NULL);
	tblData = ValueObject();
	PM_GetServerInfo(tblData);
	ValueSetOwn(tblRet, "data", tblData);
	PM_SendJson(objResp, tblRet);
}

int PM_OnLoad(XAdminPluginHandle* out_handle)
{
	G_PMLock = xrtMutexCreate();
	if ( !G_PMLock ) return -1;
	G_PMWake = xrtCondCreate();
	if ( !G_PMWake ) {
		xrtMutexDestroy(G_PMLock);
		G_PMLock = NULL;
		return -1;
	}
	if ( out_handle ) G_PMHandle = *out_handle;
	return 0;
}

int PM_OnInstall(XAdminPluginHandle handle)
{
	(void)handle;
	return PM_EnsureSchema() ? 0 : -1;
}

int PM_OnStart(XAdminPluginHandle handle)
{
	XAdminMenuDecl menu;
	XAdminRouteDecl route;
	int iAuthGroupId = 0;
	int iAuthId = 0;
	XAdminAuthGroupDecl authGroup;
	XAdminAuthDecl auth;

	G_PMHandle = handle;

	if ( !PM_EnsureSchema() ) return -1;

	memset(&authGroup, 0, sizeof(authGroup));
	authGroup.scope = XADMIN_AUTH_SCOPE_ADMIN;
	authGroup.name = "Performance Monitor";
	authGroup.description = "System performance monitoring permissions";
	authGroup.sort = 300000;
	if ( XAdmin_RegisterAuthGroup(handle, &authGroup, &iAuthGroupId, NULL) != 0 ) return -1;

	memset(&auth, 0, sizeof(auth));
	auth.scope = XADMIN_AUTH_SCOPE_ADMIN;
	auth.group_id = iAuthGroupId;
	auth.name = "perfmon.view";
	auth.description = "View performance monitoring data";
	auth.sort = 300001;
	if ( XAdmin_RegisterAuth(handle, &auth, &iAuthId, NULL) != 0 ) return -1;

	memset(&route, 0, sizeof(route));
	route.path = "/admin/view/plugin/perfmon";
	route.proc = PM_Req_ViewDashboard;
	route.need_auth = true;
	route.admin_only = true;
	route.auth_id = iAuthId;
	if ( XAdmin_RegisterRoute(handle, &route, NULL) != 0 ) return -1;

	memset(&route, 0, sizeof(route));
	route.path = "/admin/view/plugin/perfmon/detail";
	route.proc = PM_Req_ViewDetail;
	route.need_auth = true;
	route.admin_only = true;
	route.auth_id = iAuthId;
	if ( XAdmin_RegisterRoute(handle, &route, NULL) != 0 ) return -1;

	memset(&route, 0, sizeof(route));
	route.path = "/admin/api/plugin/perfmon/current";
	route.proc = PM_Req_ApiCurrent;
	route.need_auth = true;
	route.admin_only = true;
	route.auth_id = iAuthId;
	if ( XAdmin_RegisterRoute(handle, &route, NULL) != 0 ) return -1;

	memset(&route, 0, sizeof(route));
	route.path = "/admin/api/plugin/perfmon/disk";
	route.proc = PM_Req_ApiDisk;
	route.need_auth = true;
	route.admin_only = true;
	route.auth_id = iAuthId;
	if ( XAdmin_RegisterRoute(handle, &route, NULL) != 0 ) return -1;

	memset(&route, 0, sizeof(route));
	route.path = "/admin/api/plugin/perfmon/history";
	route.proc = PM_Req_ApiHistory;
	route.need_auth = true;
	route.admin_only = true;
	route.auth_id = iAuthId;
	if ( XAdmin_RegisterRoute(handle, &route, NULL) != 0 ) return -1;

	memset(&route, 0, sizeof(route));
	route.path = "/admin/api/plugin/perfmon/serverinfo";
	route.proc = PM_Req_ApiServerInfo;
	route.need_auth = true;
	route.admin_only = true;
	route.auth_id = iAuthId;
	if ( XAdmin_RegisterRoute(handle, &route, NULL) != 0 ) return -1;

	memset(&menu, 0, sizeof(menu));
	menu.title = "Perf Monitor";
	menu.icon = "layui-icon layui-icon-chart";
	menu.type = 1;
	menu.open_type = "_iframe";
	menu.href = "/admin/view/plugin/perfmon";
	menu.sort = 300;
	menu.visible = true;
	menu.remark = "System performance monitoring";
	if ( XAdmin_RegisterMenu(handle, &menu, NULL, NULL) != 0 ) return -1;

	memset(&menu, 0, sizeof(menu));
	menu.title = "Perf Detail";
	menu.icon = "layui-icon layui-icon-chart-screen";
	menu.type = 1;
	menu.open_type = "_iframe";
	menu.href = "/admin/view/plugin/perfmon/detail";
	menu.sort = 301;
	menu.visible = true;
	menu.remark = "Detailed performance charts";
	if ( XAdmin_RegisterMenu(handle, &menu, NULL, NULL) != 0 ) return -1;

	/* Do not launch until all other fallible startup work has succeeded. */
	if ( !PM_StartCollectThread() ) return -1;

	printf("[perfmon] started\n");
	return 0;
}

int PM_OnConfigChanged(XAdminPluginHandle handle, xvalue* new_cfg)
{
	PMConfigState config = { 3, 30 };
	(void)handle;
	if ( new_cfg && (xrtValueType(new_cfg) == XVALUE_OBJECT) ) {
		int64 iVal = ValueInt(new_cfg, "collectInterval");
		if ( iVal >= 1 && iVal <= 60 ) config.iCollectInterval = (int)iVal;
		iVal = ValueInt(new_cfg, "historyRetentionDays");
		if ( iVal >= 1 && iVal <= 365 ) config.iHistoryRetentionDays = (int)iVal;
	}
	xrtMutexLock(G_PMLock);
	G_PMConfig = config;
	xrtCondSignal(G_PMWake);
	xrtMutexUnlock(G_PMLock);
	return 0;
}

int PM_OnHealthCheck(XAdminPluginHandle handle, XAdminHealthReport* out_report)
{
	(void)handle;
	if ( out_report ) {
		out_report->status_code = 0;
		out_report->message = "ok";
	}
	return 0;
}

void PM_OnStop(XAdminPluginHandle handle)
{
	(void)handle;
	PM_StopCollectThread();
	G_PMHandle = NULL;
	printf("[perfmon] stopped\n");
}

void PM_OnUnload(XAdminPluginHandle handle)
{
	(void)handle;
	PM_StopCollectThread();
	if ( G_PMWake ) {
		xrtCondDestroy(G_PMWake);
		G_PMWake = NULL;
	}
	if ( G_PMLock ) {
		xrtMutexDestroy(G_PMLock);
		G_PMLock = NULL;
	}
	G_PMHandle = NULL;
	G_PMMainDb = NULL;
	G_PMXid = NULL;
	G_PMRootPath = NULL;
	G_PMDataPath = NULL;
	G_PMPrivateDbPath = NULL;
}

static XAdminPluginDescriptor G_PMPlugin = {
	XADMIN_ABI_VERSION,
	sizeof(XAdminPluginDescriptor),
	"perfmon",
	"1.0.0",
	"Performance Monitor",
	PM_OnLoad,
	PM_OnInstall,
	PM_OnStart,
	PM_OnConfigChanged,
	PM_OnHealthCheck,
	PM_OnStop,
	PM_OnUnload
};

XADMIN_DECLARE_PLUGIN(G_PMPlugin)
