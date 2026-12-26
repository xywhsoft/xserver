#ifndef XS_RUNTIME_RELOAD_H
#define XS_RUNTIME_RELOAD_H

/*
 * 热重载期望状态协调器：独立控制线程准备候选，latest-wins 合并同目标意图，
 * 极短提交栅栏内发布；旧代只由终态引用归零回收。
 */

#include <stdio.h>
#include <string.h>

#include "../sdk/xsbase.h"
#include "../core/config.h"
#include "../core/engine.h"
#include "../script/script.h"
#include "../protocol/http.h"
#include "../protocol/stream.h"
#include "../protocol/ws.h"
#include "../protocol/udp.h"
#include "../core/driver.h"
#include "../core/appnode.h"
#include "gc.h"
#include "topology.h"

typedef enum XS_ReloadKind {
	XS_RELOAD_KIND_HOST = 1,
	XS_RELOAD_KIND_SERVER,
	XS_RELOAD_KIND_ALL
} XS_ReloadKind;

typedef struct XS_ReloadSourceFile {
	struct XS_ReloadSourceFile*	pNext;
	char*				sPath;
	bytes				pData;
	size_t				iSize;
	bool				bFromVfs;
} XS_ReloadSourceFile;

typedef struct XS_ReloadIntent {
	struct XS_ReloadIntent*	pNext;
	XS_ReloadId			iId;
	XS_ReloadKind			iKind;
	char*				sServerName;
	char*				sHostName;
	bytes				pConfigData;
	size_t				iConfigSize;
	size_t				iSnapshotBytes;	/* config + distinct cached script bytes */
	XS_ReloadSourceFile*		pSources;
	uint64				iRevision;
	bool				bConfigFromVfs;
	bool				bSuperseded;
	bool				bStaging;	/* 已进入 Swap/Init 副作用区 */
	bool				bCommitted;
	char				sError[256];
} XS_ReloadIntent;

#define XS_RELOAD_PENDING_LIMIT 64u
#define XS_RELOAD_RESULT_CAPACITY 256u

#define XS_TIMER_BUCKETS 256u
typedef struct XS_ReloadCoordinator {
	xmutex*			pTimersLock;
	uint64			iNextTimer;
	struct XS_TimerWrap*	timers[XS_TIMER_BUCKETS];
	xmutex*			pLock;
	xcond*			pCond;
	xthread*		pThread;
	XS_App*			pApp;
	char*			sConfigPath;
	XS_ReloadIntent*	pPendingHead;
	XS_ReloadIntent*	pActive;
	uint32			iPendingCount;
	XS_ReloadId		iNextId;
	bool			bAccepting;
	bool			bStopping;
	bool			bJoined;
	XS_ReloadResult		arrResults[XS_RELOAD_RESULT_CAPACITY];
} XS_ReloadCoordinator;

static XS_ReloadCoordinator g_XS_Reload;
static XRT_THREAD_LOCAL XS_ReloadIntent* g_XS_ReloadCurrent = NULL;

static bool XS_ReloadServerNow(XS_App* pApp, const char* sName);
static bool XS_ReloadAllAtomicNow(XS_App* pApp);

static bool XS_ReloadStateFinal(XS_ReloadState iState)
{
	return iState == XS_RELOAD_SUCCEEDED || iState == XS_RELOAD_FAILED ||
	       iState == XS_RELOAD_SUPERSEDED || iState == XS_RELOAD_CANCELLED;
}

static XS_ReloadResult* XS_ReloadResultFindLocked(XS_ReloadId iId)
{
	XS_ReloadResult* pResult;

	if ( iId == 0 ) return NULL;
	pResult = &g_XS_Reload.arrResults[iId % XS_RELOAD_RESULT_CAPACITY];
	return pResult->Id == iId ? pResult : NULL;
}

/* latest-wins 可在一个慢 active 存在时连续产生很多终态 ticket。顺序 ID
 * 若恰好绕回 active 所在环槽，跳过该 ID，而不是无谓拒绝新的期望状态。 */
static XS_ReloadResult* XS_ReloadResultReserveLocked(XS_ReloadId* piId)
{
	XS_ReloadId iCandidate = g_XS_Reload.iNextId;
	uint32 i;

	for ( i = 0; i < XS_RELOAD_RESULT_CAPACITY; i++ ) {
		XS_ReloadResult* pSlot;

		iCandidate++;
		if ( iCandidate == 0 ) iCandidate++;
		pSlot = &g_XS_Reload.arrResults[iCandidate % XS_RELOAD_RESULT_CAPACITY];
		if ( pSlot->Id == 0 || XS_ReloadStateFinal(pSlot->State) ) {
			g_XS_Reload.iNextId = iCandidate;
			*piId = iCandidate;
			return pSlot;
		}
	}
	return NULL;
}

static void XS_ReloadResultUpdateLocked(
	XS_ReloadIntent* pIntent,
	XS_ReloadState iState,
	const char* sMessage)
{
	XS_ReloadResult* pResult;

	if ( pIntent == NULL ) return;
	pResult = XS_ReloadResultFindLocked(pIntent->iId);
	if ( pResult == NULL ) return;
	pResult->State = iState;
	pResult->Revision = pIntent->iRevision;
	if ( sMessage != NULL ) XS_CopyLabel(pResult->Message, sizeof(pResult->Message), sMessage);
}

static void XS_ReloadSourceFree(XS_ReloadSourceFile* pSource)
{
	while ( pSource != NULL ) {
		XS_ReloadSourceFile* pNext = pSource->pNext;

		xrtFree(pSource->sPath);
		XS_AppFree(pSource->pData, pSource->bFromVfs);
		xrtFree(pSource);
		pSource = pNext;
	}
}

static void XS_ReloadIntentFree(XS_ReloadIntent* pIntent)
{
	if ( pIntent == NULL ) return;
	xrtFree(pIntent->sServerName);
	xrtFree(pIntent->sHostName);
	XS_AppFree(pIntent->pConfigData, pIntent->bConfigFromVfs);
	XS_ReloadSourceFree(pIntent->pSources);
	xrtFree(pIntent);
}

static uint64 XS_ReloadHashBytes(uint64 iHash, const void* pData, size_t iSize)
{
	const uint8* pBytes = (const uint8*)pData;
	size_t i;

	if ( iHash == 0 ) iHash = UINT64_C(14695981039346656037);
	for ( i = 0; i < iSize; i++ ) {
		iHash ^= pBytes[i];
		iHash *= UINT64_C(1099511628211);
	}
	return iHash;
}

/* 每个路径只读一次。快照持有磁盘缓冲或借用进程期 VFS 缓存，
 * 同一任务内的编译共享只读视图，直到控制线程撤下 hook 并释放任务。 */
static const void* XS_ReloadReadSourceSnapshot(const char* sPath, size_t* piSize, void* pContext)
{
	XS_ReloadIntent* pIntent = (XS_ReloadIntent*)pContext;
	XS_ReloadSourceFile* pSource;

	if ( pIntent == NULL || sPath == NULL || piSize == NULL ) return NULL;
	for ( pSource = pIntent->pSources; pSource != NULL; pSource = pSource->pNext ) {
		if ( strcmp(pSource->sPath, sPath) == 0 ) break;
	}
	if ( pSource == NULL ) {
		size_t iRemaining = XS_RELOAD_SNAPSHOT_BYTES_LIMIT - pIntent->iSnapshotBytes;
		size_t iLimit = iRemaining < XS_SCRIPT_BYTES_LIMIT ? iRemaining : XS_SCRIPT_BYTES_LIMIT;
		pSource = (XS_ReloadSourceFile*)xrtCalloc(1, sizeof(XS_ReloadSourceFile));
		if ( pSource == NULL ) return NULL;
		pSource->sPath = xrtStrDup(sPath);
		if ( pSource->sPath != NULL ) {
			pSource->pData = XS_AppReadAllLimit(sPath, iLimit, &pSource->iSize, &pSource->bFromVfs);
		}
		if ( pSource->pData == NULL ) {
			XS_ReloadSourceFree(pSource);
			return NULL;
		}
		pSource->pNext = pIntent->pSources;
		pIntent->pSources = pSource;
		pIntent->iSnapshotBytes += pSource->iSize;
		pIntent->iRevision = XS_ReloadHashBytes(pIntent->iRevision,
			pSource->sPath, strlen(pSource->sPath));
		pIntent->iRevision = XS_ReloadHashBytes(pIntent->iRevision,
			pSource->pData, pSource->iSize);
	}
	*piSize = pSource->iSize;
	return pSource->pData;
}

static void XS_ReloadSetError(const char* sMessage)
{
	if ( g_XS_ReloadCurrent != NULL && sMessage != NULL ) {
		XS_CopyLabel(g_XS_ReloadCurrent->sError, sizeof(g_XS_ReloadCurrent->sError), sMessage);
	}
}

static bool XS_ReloadLoadConfig(XS_App* pFresh)
{
	if ( g_XS_ReloadCurrent != NULL && g_XS_ReloadCurrent->pConfigData != NULL ) {
		return XS_ConfigLoadMemory(g_XS_Reload.sConfigPath,
			g_XS_ReloadCurrent->pConfigData,
			g_XS_ReloadCurrent->iConfigSize, pFresh);
	}
	return XS_ConfigLoad(g_XS_Reload.sConfigPath, pFresh);
}

/* 与 Submit 共用同一把短锁，给“新意图受理”和“旧候选发布”确定线性顺序。 */
static bool XS_ReloadCommitBegin(void)
{
	XS_ReloadIntent* pIntent = g_XS_ReloadCurrent;

	if ( pIntent == NULL || g_XS_Reload.pLock == NULL ) return false;
	xrtMutexLock(g_XS_Reload.pLock);
	if ( (g_XS_Reload.bStopping && !pIntent->bStaging) ||
	     g_XS_Reload.pActive != pIntent || pIntent->bSuperseded ) {
		xrtMutexUnlock(g_XS_Reload.pLock);
		return false;
	}
	return true;
}

/* 编译前预检，Swap/Init 前在提交意图锁内复核。 */
static bool XS_ReloadCheckRetirement(uint32 iRetiring)
{
	if ( XS_GenerationRetirementFits(iRetiring) ) return true;
	XS_ReloadSetError("retired generation budget exceeded; old service unchanged");
	return false;
}

static bool XS_ReloadCanPrepareLocked(const XS_ReloadIntent* pIntent)
{
	return !g_XS_Reload.bStopping && g_XS_Reload.pActive == pIntent && !pIntent->bSuperseded;
}

/* 仅控制线程在准备阶段调用。释放短锁后才进入编译、预绑定或回滚。 */
static bool XS_ReloadCanPrepare(void)
{
	bool bOk;

	xrtMutexLock(g_XS_Reload.pLock);
	bOk = XS_ReloadCanPrepareLocked(g_XS_ReloadCurrent);
	xrtMutexUnlock(g_XS_Reload.pLock);
	return bOk;
}

/* 所有可失败的编译、校验和 endpoint 预绑定完成后才越过此线性点。
 * 此后新期望状态排在本 intent 之后，不再取消已经开始产生副作用的 Init。 */
static bool XS_ReloadStageBegin(uint32 iRetiring)
{
	XS_ReloadIntent* pIntent = g_XS_ReloadCurrent;
	bool bOk = false;

	if ( pIntent == NULL || g_XS_Reload.pLock == NULL ) return false;
	xrtMutexLock(g_XS_Reload.pLock);
	if ( XS_ReloadCanPrepareLocked(pIntent) && XS_ReloadCheckRetirement(iRetiring) ) {
		pIntent->bStaging = true;
		bOk = true;
	}
	xrtMutexUnlock(g_XS_Reload.pLock);
	return bOk;
}

static void XS_ReloadCommitEnd(bool bCommitted)
{
	if ( bCommitted && g_XS_ReloadCurrent != NULL ) g_XS_ReloadCurrent->bCommitted = true;
	xrtMutexUnlock(g_XS_Reload.pLock);
}

static bool XS_ReloadIntentDominates(
	const XS_ReloadIntent* pNew,
	const XS_ReloadIntent* pOld)
{
	if ( pNew->iKind == XS_RELOAD_KIND_ALL ) return true;
	if ( pNew->iKind == XS_RELOAD_KIND_SERVER ||
	     pNew->iKind == XS_RELOAD_KIND_HOST ) {
		return pOld->sServerName != NULL &&
		       strcmp(pNew->sServerName, pOld->sServerName) == 0 &&
		       (pOld->iKind == XS_RELOAD_KIND_SERVER || pOld->iKind == XS_RELOAD_KIND_HOST);
	}
	return false;
}

static XS_ReloadId XS_ReloadSubmit(
	XS_ReloadKind iKind,
	const char* sServerName,
	const char* sHostName)
{
	XS_ReloadIntent* pIntent;
	XS_ReloadIntent* pRemoved = NULL;
	XS_ReloadIntent** ppLink;
	XS_ReloadResult* pSlot;
	XS_ReloadId iId;

	if ( g_XS_Reload.pLock == NULL ||
	     (iKind != XS_RELOAD_KIND_ALL && sServerName == NULL) ||
	     (iKind == XS_RELOAD_KIND_HOST && sHostName == NULL) ) return 0;
	pIntent = (XS_ReloadIntent*)xrtCalloc(1, sizeof(XS_ReloadIntent));
	if ( pIntent == NULL ) return 0;
	pIntent->iKind = iKind;
	if ( sServerName != NULL ) pIntent->sServerName = xrtStrDup(sServerName);
	if ( sHostName != NULL ) pIntent->sHostName = xrtStrDup(sHostName);
	if ( (sServerName != NULL && pIntent->sServerName == NULL) ||
	     (sHostName != NULL && pIntent->sHostName == NULL) ) {
		XS_ReloadIntentFree(pIntent);
		return 0;
	}

	xrtMutexLock(g_XS_Reload.pLock);
	if ( !g_XS_Reload.bAccepting || g_XS_Reload.bStopping ) {
		xrtMutexUnlock(g_XS_Reload.pLock);
		XS_ReloadIntentFree(pIntent);
		return 0;
	}
	/* 先找首个可覆盖项或队尾。满队列只接受能释放槽位的请求，
	 * 结果票据预留成功前不要改动旧队列。 */
	ppLink = &g_XS_Reload.pPendingHead;
	while ( *ppLink && !XS_ReloadIntentDominates(pIntent, *ppLink) )
		ppLink = &(*ppLink)->pNext;
	if ( !*ppLink && g_XS_Reload.iPendingCount >= XS_RELOAD_PENDING_LIMIT ) {
		xrtMutexUnlock(g_XS_Reload.pLock);
		XS_ReloadIntentFree(pIntent);
		return 0;
	}
	pSlot = XS_ReloadResultReserveLocked(&iId);
	if ( pSlot == NULL ) {
		xrtMutexUnlock(g_XS_Reload.pLock);
		XS_ReloadIntentFree(pIntent);
		return 0;
	}
	pIntent->iId = iId;
	memset(pSlot, 0, sizeof(*pSlot));
	pSlot->Id = iId;
	pSlot->State = XS_RELOAD_ACCEPTED;
	if ( iKind == XS_RELOAD_KIND_ALL ) {
		snprintf(pSlot->Target, sizeof(pSlot->Target), "all");
	} else if ( iKind == XS_RELOAD_KIND_SERVER ) {
		snprintf(pSlot->Target, sizeof(pSlot->Target), "server:%s", sServerName);
	} else {
		snprintf(pSlot->Target, sizeof(pSlot->Target), "host:%s/%s", sServerName, sHostName);
	}
	XS_CopyLabel(pSlot->Target, sizeof(pSlot->Target), pSlot->Target);
	snprintf(pSlot->Message, sizeof(pSlot->Message), "accepted");

	/* 新意图覆盖所有尚未执行且被其作用域包含的旧意图。 */
	while ( *ppLink != NULL ) {
		XS_ReloadIntent* pOld = *ppLink;

		if ( XS_ReloadIntentDominates(pIntent, pOld) ) {
			*ppLink = pOld->pNext;
			pOld->pNext = pRemoved;
			pRemoved = pOld;
			g_XS_Reload.iPendingCount--;
			XS_ReloadResultUpdateLocked(pOld, XS_RELOAD_SUPERSEDED,
				"superseded by newer desired state");
		} else {
			ppLink = &pOld->pNext;
		}
	}
	if ( g_XS_Reload.pActive != NULL && !g_XS_Reload.pActive->bCommitted &&
	     !g_XS_Reload.pActive->bStaging &&
	     XS_ReloadIntentDominates(pIntent, g_XS_Reload.pActive) ) {
		g_XS_Reload.pActive->bSuperseded = true;
	}
	*ppLink = pIntent;
	g_XS_Reload.iPendingCount++;
	(void)xrtCondSignal(g_XS_Reload.pCond);
	xrtMutexUnlock(g_XS_Reload.pLock);
	while ( pRemoved != NULL ) {
		XS_ReloadIntent* pNext = pRemoved->pNext;

		XS_ReloadIntentFree(pRemoved);
		pRemoved = pNext;
	}
	return iId;
}

static bool XS_ReloadQueryResult(XS_ReloadId iId, XS_ReloadResult* pResult)
{
	XS_ReloadResult* pFound;

	if ( iId == 0 || pResult == NULL || g_XS_Reload.pLock == NULL ) return false;
	xrtMutexLock(g_XS_Reload.pLock);
	pFound = XS_ReloadResultFindLocked(iId);
	if ( pFound != NULL ) *pResult = *pFound;
	xrtMutexUnlock(g_XS_Reload.pLock);
	return pFound != NULL;
}

static bool XS_ReloadSnapshotConfig(XS_ReloadIntent* pIntent)
{
	pIntent->pConfigData = XS_AppReadAllLimit(g_XS_Reload.sConfigPath,
		XS_CONFIG_BYTES_LIMIT < XS_RELOAD_SNAPSHOT_BYTES_LIMIT ?
		XS_CONFIG_BYTES_LIMIT : XS_RELOAD_SNAPSHOT_BYTES_LIMIT,
		&pIntent->iConfigSize, &pIntent->bConfigFromVfs);
	if ( pIntent->pConfigData == NULL ) {
		XS_ReloadSetError("config snapshot read failed or exceeds byte limit");
		return false;
	}
	pIntent->iSnapshotBytes = pIntent->iConfigSize;
	pIntent->iRevision = XS_ReloadHashBytes(0,
		g_XS_Reload.sConfigPath, strlen(g_XS_Reload.sConfigPath));
	pIntent->iRevision = XS_ReloadHashBytes(pIntent->iRevision,
		pIntent->pConfigData, pIntent->iConfigSize);
	return true;
}

static bool XS_ReloadExecuteIntent(XS_ReloadIntent* pIntent)
{
	bool bOk = false;

	if ( pIntent->iKind == XS_RELOAD_KIND_HOST ) {
		XS_ServerInfo* pServer = xsServerFind(pIntent->sServerName);
		XS_HostInfo* pHost = pServer != NULL ? xsHostFind(pServer, pIntent->sHostName) : NULL;

		if ( pHost == NULL ) XS_ReloadSetError("reload target host not found");
		else bOk = XS_ReloadServerNow(g_XS_Reload.pApp, pIntent->sServerName);
		xsServerRelease(pServer);
	} else if ( pIntent->iKind == XS_RELOAD_KIND_SERVER ) {
		bOk = XS_ReloadServerNow(g_XS_Reload.pApp, pIntent->sServerName);
	} else {
		bOk = XS_ReloadAllAtomicNow(g_XS_Reload.pApp);
	}
	return bOk;
}

static int32 XS_ReloadThreadProc(ptr pData)
{
	(void)pData;
	for ( ;; ) {
		XS_ReloadIntent* pIntent;
		bool bOk;

		xrtMutexLock(g_XS_Reload.pLock);
		while ( !g_XS_Reload.bStopping && g_XS_Reload.pPendingHead == NULL ) {
			if ( xrtCondWait(g_XS_Reload.pCond, g_XS_Reload.pLock) == XWAIT_ERROR ) {
				g_XS_Reload.bStopping = true;
				break;
			}
		}
		if ( g_XS_Reload.bStopping ) {
			xrtMutexUnlock(g_XS_Reload.pLock);
			break;
		}
		pIntent = g_XS_Reload.pPendingHead;
		g_XS_Reload.pPendingHead = pIntent->pNext;
		pIntent->pNext = NULL;
		g_XS_Reload.iPendingCount--;
		g_XS_Reload.pActive = pIntent;
		XS_ReloadResultUpdateLocked(pIntent, XS_RELOAD_PREPARING, "preparing immutable snapshot");
		xrtMutexUnlock(g_XS_Reload.pLock);

		g_XS_ReloadCurrent = pIntent;
		XS_ScriptSetReadHook(XS_ReloadReadSourceSnapshot, pIntent);
		bOk = XS_ReloadSnapshotConfig(pIntent) && XS_ReloadExecuteIntent(pIntent);
		XS_ScriptSetReadHook(NULL, NULL);
		g_XS_ReloadCurrent = NULL;

		xrtMutexLock(g_XS_Reload.pLock);
		if ( pIntent->bSuperseded && !pIntent->bCommitted ) {
			XS_ReloadResultUpdateLocked(pIntent, XS_RELOAD_SUPERSEDED,
				"superseded before publication");
		} else if ( g_XS_Reload.bStopping && !pIntent->bCommitted ) {
			XS_ReloadResultUpdateLocked(pIntent, XS_RELOAD_CANCELLED,
				"cancelled by shutdown");
		} else if ( bOk ) {
			XS_ReloadResultUpdateLocked(pIntent, XS_RELOAD_SUCCEEDED, "active");
		} else {
			XS_ReloadResultUpdateLocked(pIntent, XS_RELOAD_FAILED,
				pIntent->sError[0] != '\0' ? pIntent->sError : "reload failed; see log");
		}
		g_XS_Reload.pActive = NULL;
		xrtMutexUnlock(g_XS_Reload.pLock);
		XS_ReloadIntentFree(pIntent);
	}
	return 0;
}

static bool XS_ReloadRuntimeInit(XS_App* pApp, const char* sConfigPath)
{
	memset(&g_XS_Reload, 0, sizeof(g_XS_Reload));
	if ( pApp == NULL || sConfigPath == NULL ) return false;
	g_XS_Reload.pTimersLock = xrtMutexCreate();
	g_XS_Reload.pLock = xrtMutexCreate();
	g_XS_Reload.pCond = xrtCondCreate();
	g_XS_Reload.sConfigPath = xrtStrDup(sConfigPath);
	g_XS_Reload.pApp = pApp;
	if ( !g_XS_Reload.pTimersLock || !g_XS_Reload.pLock || !g_XS_Reload.pCond ||
	     g_XS_Reload.sConfigPath == NULL ) goto Failed;
	g_XS_Reload.pThread = xrtThreadCreate(XS_ReloadThreadProc, NULL, 0);
	if ( g_XS_Reload.pThread == NULL ) goto Failed;
	return true;

Failed:
	if ( g_XS_Reload.pCond != NULL ) xrtCondDestroy(g_XS_Reload.pCond);
	if ( g_XS_Reload.pTimersLock ) xrtMutexDestroy(g_XS_Reload.pTimersLock);
	if ( g_XS_Reload.pLock != NULL ) xrtMutexDestroy(g_XS_Reload.pLock);
	xrtFree(g_XS_Reload.sConfigPath);
	memset(&g_XS_Reload, 0, sizeof(g_XS_Reload));
	return false;
}

static void XS_ReloadRuntimeStart(void)
{
	if ( g_XS_Reload.pLock == NULL ) return;
	xrtMutexLock(g_XS_Reload.pLock);
	if ( !g_XS_Reload.bStopping ) g_XS_Reload.bAccepting = true;
	xrtMutexUnlock(g_XS_Reload.pLock);
}

/* 停机不再发布新候选：完成已经跨过提交线性点的任务，取消其余 Active/Pending，
 * 等独立控制线程正常退出后才允许拆 listener/engine。 */
static void XS_ReloadQuiesce(void)
{
	XS_ReloadIntent* pPending;

	if ( g_XS_Reload.pLock == NULL ) return;
	xrtMutexLock(g_XS_Reload.pLock);
	if ( !g_XS_Reload.bStopping ) {
		g_XS_Reload.bAccepting = false;
		/* 停机取消准备中的任务。只有新请求覆盖才标记 bSuperseded。 */
		g_XS_Reload.bStopping = true;
	}
	pPending = g_XS_Reload.pPendingHead;
	g_XS_Reload.pPendingHead = NULL;
	g_XS_Reload.iPendingCount = 0;
	for ( XS_ReloadIntent* pIt = pPending; pIt != NULL; pIt = pIt->pNext ) {
		XS_ReloadResultUpdateLocked(pIt, XS_RELOAD_CANCELLED, "cancelled by shutdown");
	}
	(void)xrtCondBroadcast(g_XS_Reload.pCond);
	xrtMutexUnlock(g_XS_Reload.pLock);
	while ( pPending != NULL ) {
		XS_ReloadIntent* pNext = pPending->pNext;

		XS_ReloadIntentFree(pPending);
		pPending = pNext;
	}
	if ( g_XS_Reload.pThread != NULL && !g_XS_Reload.bJoined ) {
		(void)xrtThreadWait(g_XS_Reload.pThread);
		g_XS_Reload.bJoined = true;
	}
}

/* 在线换代直接继承同名服务的端口。仅删除、停用等情况需要查历史。
 * 仅控制线程访问，提交后才记录，容量按一份最大拓扑限制。 */
typedef struct XS_PortHistory {
	char* sName;
	uint16 iPort;
} XS_PortHistory;

static XS_PortHistory g_XS_PortHistory[XS_CONFIG_SERVERS_LIMIT];
static uint32 g_XS_PortCount, g_XS_PortNext;

static void XS_ReloadResolvePort(const XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
	if ( !pNew->Enabled || !pNew->PortAuto ) return;
	if ( pOld && pOld->PortAuto && pOld->PortBound ) {
		pNew->Port = pOld->PortBound;
		return;
	}
	for ( uint32 i = 0; i < g_XS_PortCount; ++i ) {
		if ( !strcmp(g_XS_PortHistory[i].sName, pNew->Name) ) {
			pNew->Port = g_XS_PortHistory[i].iPort;
			return;
		}
	}
}

static void XS_ReloadRememberPort(const XS_ServerInfo* s)
{
	if ( !s->PortAuto || !s->PortBound ) return;
	for ( uint32 i = 0; i < g_XS_PortCount; ++i ) {
		if ( !strcmp(g_XS_PortHistory[i].sName, s->Name) ) {
			g_XS_PortHistory[i].iPort = s->PortBound;
			return;
		}
	}
	char* name = xrtStrDup(s->Name);
	if ( !name ) return;
	XS_PortHistory* entry = &g_XS_PortHistory[g_XS_PortNext];
	xrtFree(entry->sName);
	entry->sName = name;
	entry->iPort = s->PortBound;
	g_XS_PortNext = (g_XS_PortNext + 1) % XS_CONFIG_SERVERS_LIMIT;
	if ( g_XS_PortCount < XS_CONFIG_SERVERS_LIMIT ) ++g_XS_PortCount;
}

static void XS_ReloadRuntimeUnit(void)
{
	XS_ReloadQuiesce();
	if ( g_XS_Reload.pThread != NULL ) xrtThreadDestroy(g_XS_Reload.pThread);
	if ( g_XS_Reload.pCond != NULL ) xrtCondDestroy(g_XS_Reload.pCond);
	if ( g_XS_Reload.pTimersLock ) xrtMutexDestroy(g_XS_Reload.pTimersLock);
	if ( g_XS_Reload.pLock != NULL ) xrtMutexDestroy(g_XS_Reload.pLock);
	xrtFree(g_XS_Reload.sConfigPath);
	memset(&g_XS_Reload, 0, sizeof(g_XS_Reload));
	for ( uint32 i = 0; i < g_XS_PortCount; ++i ) {
		xrtFree(g_XS_PortHistory[i].sName);
		g_XS_PortHistory[i].sName = NULL;
	}
	g_XS_PortCount = g_XS_PortNext = 0;
}

static bool XS_StrEq(const char* a, const char* b)
{
	if ( a == NULL || b == NULL ) {
		return a == b;
	}
	return strcmp(a, b) == 0;
}

static bool XS_ValueEquals(const xvalue* pA, const xvalue* pB)
{
	if ( pA == NULL || pB == NULL ) return pA == pB;
	return xrtValueEqual(pA, pB);
}

static bool XS_HostConfigEquals(XS_HostInfo* pA, XS_HostInfo* pB)
{
	return pA != NULL && pB != NULL && pA->Enabled == pB->Enabled &&
	       XS_StrEq(pA->Name, pB->Name) && XS_StrEq(pA->Host, pB->Host) &&
	       XS_StrEq(pA->Path, pB->Path) && XS_StrEq(pA->DevLang, pB->DevLang) &&
	       XS_StrEq(pA->DevFile, pB->DevFile) && XS_StrEq(pA->DevInc, pB->DevInc) &&
	       XS_StrEq(pA->DevLib, pB->DevLib) && XS_StrEq(pA->TlsCA, pB->TlsCA) &&
	       XS_StrEq(pA->TlsCert, pB->TlsCert) && XS_StrEq(pA->TlsKey, pB->TlsKey) &&
	       XS_ValueEquals(pA->Custom, pB->Custom);
}

/* 完整配置相等：所有预设字段和剩余 Custom 都参与，任何变更都不会静默忽略。 */
static bool XS_ServerConfigEquals(XS_ServerInfo* pA, XS_ServerInfo* pB)
{
	uint32 i;

	if ( strcmp(pA->Class, pB->Class) != 0 || !XS_StrEq(pA->Name, pB->Name) ||
	     pA->Enabled != pB->Enabled ||
	     !XS_StrEq(pA->IP, pB->IP) || !XS_StrEq(pA->IPTLS, pB->IPTLS) ||
	     pA->PortAuto != pB->PortAuto || pA->Port != pB->Port ||
	     pA->TLS != pB->TLS || pA->PortTLS != pB->PortTLS ||
	     pA->Backlog != pB->Backlog || pA->RecvLimit != pB->RecvLimit ||
	     pA->HostCount != pB->HostCount ||
	     !XS_HostConfigEquals(pA->DefaultHost, pB->DefaultHost) ||
	     !XS_ValueEquals(pA->Custom, pB->Custom) ) {
		return false;
	}
	for ( i = 0; i < pA->HostCount; i++ ) {
		if ( !XS_HostConfigEquals(pA->Hosts[i], pB->Hosts[i]) ) return false;
	}
	return true;
}

static bool XS_BindIpEquals(const char* pA, const char* pB)
{
	const char* a = (pA == NULL || pA[0] == '\0') ? "0.0.0.0" : pA;
	const char* b = (pB == NULL || pB[0] == '\0') ? "0.0.0.0" : pB;

	return strcmp(a, b) == 0;
}

static const char* XS_ServerTlsBindIp(const XS_ServerInfo* pServer)
{
	if ( pServer->IPTLS != NULL && pServer->IPTLS[0] != '\0' ) return pServer->IPTLS;
	return (pServer->IP == NULL || pServer->IP[0] == '\0') ? "0.0.0.0" : pServer->IP;
}

static bool XS_ServerEndpointEquals(
	const XS_ServerInfo* pA,
	bool bTlsA,
	const XS_ServerInfo* pB,
	bool bTlsB)
{
	const char* sIpA = bTlsA ? XS_ServerTlsBindIp(pA) : pA->IP;
	const char* sIpB = bTlsB ? XS_ServerTlsBindIp(pB) : pB->IP;
	uint16 iPortA = bTlsA ? pA->PortTLS : pA->Port;
	uint16 iPortB = bTlsB ? pB->PortTLS : pB->Port;

	return iPortA == iPortB && XS_BindIpEquals(sIpA, sIpB);
}

/* listener 创建后固化的部分必须一致，其他配置可经稳定槽位换整个 generation。
 * 调用前已为自动端口候选解析出旧代端口。 */
static bool XS_ServerCanHandoffEndpoint(XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
	return pOld->Enabled && pNew->Enabled &&
	       strcmp(pOld->Class, pNew->Class) == 0 && strcmp(pOld->Class, "custom") != 0 &&
	       XS_BindIpEquals(pOld->IP, pNew->IP) &&
	       pOld->Port == pNew->Port &&
	       pOld->TLS == pNew->TLS && pOld->Backlog == pNew->Backlog &&
	       pOld->RecvLimit == pNew->RecvLimit &&
	       (strcmp(pOld->Class,"udp") ||
	        !!XS_PGet(pOld->Custom,"proxy")==!!XS_PGet(pNew->Custom,"proxy")) &&
	       (!pOld->TLS || (pOld->PortTLS == pNew->PortTLS &&
	        XS_BindIpEquals(XS_ServerTlsBindIp(pOld), XS_ServerTlsBindIp(pNew))));
}

/* 两代不能同时绑定同一传输端点时，优先走稳定 listener 切槽。 */
static bool XS_ServerBindConflicts(XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
	bool bOldUdp = strcmp(pOld->Class, "udp") == 0 || strcmp(pOld->Class, "xrudp") == 0;
	bool bNewUdp = strcmp(pNew->Class, "udp") == 0 || strcmp(pNew->Class, "xrudp") == 0;

	if ( !pOld->Enabled || !pNew->Enabled || strcmp(pOld->Class, "custom") == 0 ||
	     strcmp(pNew->Class, "custom") == 0 ) return false;
	if ( bOldUdp != bNewUdp ) return false;
	if ( XS_ServerEndpointEquals(pOld, false, pNew, false) ) return true;
	if ( bOldUdp ) return false;
	return (pNew->TLS && XS_ServerEndpointEquals(pOld, false, pNew, true)) ||
	       (pOld->TLS && XS_ServerEndpointEquals(pOld, true, pNew, false)) ||
	       (pOld->TLS && pNew->TLS && XS_ServerEndpointEquals(pOld, true, pNew, true));
}

static bool XS_ReloadClassSupported(XS_ServerInfo* pServer, const char* sScope)
{
	if ( pServer == NULL || pServer->Class == NULL ) {
		return false;
	}
	if ( strcmp(pServer->Class, "custom") == 0 ) {
		printf("[xs] %s reload rejected for custom server '%s': "
			"raw application resources have no terminal lease\n",
			sScope, pServer->Name);
		return false;
	}
	return true;
}

static bool XS_ReloadEngineConfigCompatible(const XS_App* pCurrent, const XS_App* pFresh)
{
	if ( !XS_ValueEquals(pCurrent->Guard, pFresh->Guard) ) {
		XS_ReloadSetError("guard policy changed; restart required");
		return false;
	}
	if ( !XS_GuardReloadAllowed(pFresh) ) {
		XS_ReloadSetError("guard target missing, incompatible or unsafe diagnostic directory");
		return false;
	}
	const char* changed =
		pCurrent->StreamLimit != pFresh->StreamLimit ? "stream_limit" :
		pCurrent->StreamBufferLimit != pFresh->StreamBufferLimit ? "stream_buffer_limit" :
		pCurrent->HttpBodyLimit != pFresh->HttpBodyLimit ? "http_body_limit" :
		pCurrent->IdleTrimBytes != pFresh->IdleTrimBytes ? "idle_trim_bytes" :
		pCurrent->WsMemoryLimit != pFresh->WsMemoryLimit ? "ws_memory_limit" :
		pCurrent->RetiredLimit != pFresh->RetiredLimit ? "retired_limit" : NULL;
	if ( changed ) {
		char error[96];
		snprintf(error, sizeof(error), "engine.%s changed; restart required", changed);
		XS_ReloadSetError(error);
		return false;
	}
	if ( pCurrent->EngineWorkers == pFresh->EngineWorkers ) return true;
	XS_ReloadSetError("engine.workers changed; restart required");
	printf("[xs] reload rejected: engine.workers is process-immutable (%u -> %u); restart required\n",
		pCurrent->EngineWorkers, pFresh->EngineWorkers);
	return false;
}

static XS_HostInfo* XS_ReloadMatchOldHost(
	XS_ServerInfo* pOld,
	XS_HostInfo* pNewHost,
	uint32 iIndex)
{
	uint32 i;

	if ( pOld == NULL || pNewHost == NULL ) return NULL;
	/* DefaultHost 是协议驱动的固定回落位，即使改名也按位置交接。 */
	if ( iIndex == 0 ) return pOld->DefaultHost;
	if ( iIndex <= pOld->HostCount && XS_StrEq(pOld->Hosts[iIndex - 1]->Name, pNewHost->Name) )
		return pOld->Hosts[iIndex - 1];
	for ( i = 0; i < pOld->HostCount; i++ ) {
		if ( XS_StrEq(pOld->Hosts[i]->Name, pNewHost->Name) ) return pOld->Hosts[i];
	}
	return NULL;
}

static xvalue* XS_ReloadTakeHostSwap(XS_HostInfo* pOldHost)
{
	XS_ScriptRuntime* pScript;
	xvalue* pShared = NULL;

	if ( pOldHost == NULL ) return NULL;
	pScript = XS_ScriptAcquireHost(pOldHost);
	if ( pScript != NULL && pScript->procSwap != NULL ) {
		xvalue* pOut = NULL;
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);
		bool bExported;

		/* ABI 契约要求 Swap 只导出快照，不转移/清空旧代正在使用的状态。 */
		bExported = pScript->procSwap(pOldHost, &pOut);
		XS_ScriptLeave(pPrevious);
		if ( bExported && pOut != NULL ) {
			pShared = pOut;
		} else if ( pOut != NULL ) {
			/* false 表示未导出；实现仍写出对象时由宿主兜底释放。 */
			xrtValueRelease(pOut);
		}
	}
	XS_ScriptRelease(pScript);
	return pShared;
}

/* endpoint 已全部验证且 intent 已越过 staging 线性点后才执行旧代 Swap
 * 与候选 Init。此后的提交只包含预检过的指针/槽位切换。 */
static void XS_ReloadInitializeCandidateScripts(
	XS_ServerInfo* pServer,
	XS_ServerInfo* pOld)
{
	uint32 i;

	if ( pServer == NULL || !pServer->Enabled ) return;
	for ( i = 0; i < 1 + pServer->HostCount; i++ ) {
		XS_HostInfo* pHost = XS_ServerHostAt(pServer, i);
		XS_ScriptRuntime* pRuntime = (XS_ScriptRuntime*)pHost->Runtime;

		if ( pRuntime != NULL ) {
			XS_HostInfo* pOldHost = XS_ReloadMatchOldHost(pOld, pHost, i);

			pRuntime->pSwap = XS_ReloadTakeHostSwap(pOldHost);
			XS_ScriptInitializePrepared(pHost, pRuntime);
		}
	}
}

typedef struct XS_ReloadPlanItem {
	XS_ServerInfo*	pOld;
	XS_ServerInfo*	pNew;
	XS_VHostTable	tVHosts;
	uint64		iCookie;
	bool		bReuse;
	bool		bHandoff;
	bool		bHandedOff;
	bool		bActivated;
} XS_ReloadPlanItem;

/* 脚本和路由表在计划中私有持有，不向驱动、拓扑或回收线程发布。 */
static bool XS_ReloadPrepareScripts(XS_ReloadPlanItem* item, char* error, size_t cap)
{
	item->iCookie = XS_GenerationNextCookie();
	return XS_ServerPrepareScripts(item->pNew, &item->tVHosts, item->iCookie,
		XS_ReloadCanPrepare, error, cap);
}

static bool XS_ReloadPrepareDriver(XS_ReloadPlanItem* item, char* error, size_t cap)
{
	if ( !XS_ReloadCanPrepare() ) return false;
	XS_ServerGeneration* gen = XS_GenerationCreate(item->pNew, item->iCookie);
	if ( !gen ) {
		snprintf(error, cap, "generation create failed");
		return false;
	}
	gen->tVHosts = item->tVHosts;
	memset(&item->tVHosts, 0, sizeof(item->tVHosts));
	return XS_ServerStartPrepared(item->pNew, !item->bHandoff, error, cap);
}

static void XS_ReloadDiscardCandidate(XS_ReloadPlanItem* item)
{
	XS_ServerInfo* pServer = item->pNew;
	if ( !pServer ) return;
	XS_GenerationDiscard(pServer->Generation);
	for ( uint32 i = 0; i <= pServer->HostCount; i++ ) {
		XS_HostInfo* pHost = XS_ServerHostAt(pServer, i);
		if ( pHost->Runtime ) XS_ScriptDiscardMountedPrepared(pHost, pHost->Runtime);
	}
	if ( !pServer->Generation ) {
		/* 编译未完成，尚无异步引用或 Init，直接释放计划持有的资源。 */
		XS_VHostTableUnit(&item->tVHosts);
		XS_ConfigServerFree(pServer);
		return;
	}
	if ( pServer->Runtime ) XS_ServerDriverStop(pServer);
	if ( g_XS_ReloadCurrent && !g_XS_ReloadCurrent->bStaging )
		XS_GenerationRouteRollback(pServer->Generation);
	(void)XS_GcRetireServer(pServer, true);
}

static bool XS_ReloadServerNow(XS_App* pApp, const char* sName)
{
	XS_ServerInfo* pOld = NULL;
	XS_ServerInfo* pNew;
	XS_App tFresh = {0};
	XS_ReloadPlanItem tPlan = {0};
	xvalue* pOldRoot = NULL;
	char sErr[256];
	uint32 i;
	bool bOk = false;
	bool bHandoff = false;
	bool bTopologyChanged = false;
	bool bCommitGate = false;

	pOld = xsServerFind(sName);
	if ( pOld == NULL || !XS_ReloadClassSupported(pOld, "server") ) {
		XS_ReloadSetError(pOld == NULL ? "server not found" : "server class cannot reload online");
		xsServerRelease(pOld);
		return false;
	}
	if ( !XS_ReloadLoadConfig(&tFresh) ) {
		printf("[xs] server reload: config re-parse failed: %s\n", tFresh.ParseError);
		XS_ReloadSetError(tFresh.ParseError);
		goto Done;
	}
	if ( !XS_ReloadEngineConfigCompatible(pApp, &tFresh) ) {
		goto Done;
	}
	for ( i = 0; i < tFresh.ServerCount; i++ ) {
		if ( strcmp(tFresh.Servers[i]->Name, sName) == 0 ) break;
	}
	if ( i >= tFresh.ServerCount ) {
		printf("[xs] server reload: '%s' no longer exists (use reload-all to remove)\n", sName);
		XS_ReloadSetError("server no longer exists; use reload-all");
		goto Done;
	}
	pNew = tFresh.Servers[i];
	if ( g_XS_ReloadCurrent != NULL &&
	     g_XS_ReloadCurrent->iKind == XS_RELOAD_KIND_HOST &&
	     xsHostFind(pNew, g_XS_ReloadCurrent->sHostName) == NULL ) {
		printf("[xs] host reload: '%s/%s' no longer exists in desired config\n",
			sName, g_XS_ReloadCurrent->sHostName);
		XS_ReloadSetError("target host no longer exists in desired config");
		goto Done;
	}
	if ( strcmp(pNew->Class, "custom") == 0 ) {
		printf("[xs] server reload '%s' rejected: target custom generation has no lease boundary\n", sName);
		XS_ReloadSetError("custom server has no online terminal lease boundary");
		goto Done;
	}
	XS_ReloadResolvePort(pOld, pNew);
	bHandoff = XS_ServerCanHandoffEndpoint(pOld, pNew);
	if ( XS_ServerIsApp(pOld) && XS_ServerIsApp(pNew) )
		XS_AppWindowDiffNote(pOld, pNew);
	if ( XS_ServerBindConflicts(pOld, pNew) && !bHandoff ) {
		printf("[xs] server reload '%s' rejected: same endpoint changed an immutable listener "
			"field (class/tls/ip_tls/port_tls/backlog/recv_limit); restart or change endpoint\n", sName);
		XS_ReloadSetError("same endpoint changed immutable listener field");
		goto Done;
	}

	/* host/server 都替换一整个服务代。额度已满时避免构造、编译再丢弃候选。 */
	if ( !XS_ReloadCheckRetirement(1) ) goto Done;

	/* 转交候选所有权。未选中的配置随 tFresh 释放。 */
	tFresh.Servers[i] = NULL;
	pNew->Engine = pApp->Engine;
	sErr[0] = '\0';
	tPlan.pNew = pNew;
	tPlan.bHandoff = bHandoff;
	if ( !XS_ReloadPrepareScripts(&tPlan, sErr, sizeof(sErr)) ||
	     !XS_ReloadPrepareDriver(&tPlan, sErr, sizeof(sErr)) ) {
		if ( XS_ReloadCanPrepare() ) {
			printf("[xs] server reload '%s': candidate failed: %s; old generation unchanged\n",
				sName, sErr);
			XS_ReloadSetError(sErr);
		}
		goto Done;
	}
	/* 越过 staging、执行 Swap/Init 前再做一次无副作用槽位预检。 */
	if ( !(bHandoff ? XS_ServerDriverCanHandoff(pOld, pNew) :
	       XS_ServerDriverCanActivate(pNew)) ) {
		XS_ReloadSetError("listener preflight failed before script staging");
		goto Done;
	}
	if ( !XS_ReloadStageBegin(1) ) {
		goto Done;
	}
	XS_ReloadInitializeCandidateScripts(pNew, pOld);
	bCommitGate = XS_ReloadCommitBegin();
	if ( bCommitGate ) {
		if ( XS_TopologyWriteLock() ) {
			for ( i = 0; i < pApp->ServerCount; i++ ) {
				if ( pApp->Servers[i] == pOld ) break;
			}
			if ( i < pApp->ServerCount &&
			     (bHandoff ? XS_ServerDriverCanHandoff(pOld, pNew) :
				XS_ServerDriverCanActivate(pNew)) &&
			     (bHandoff ? XS_ServerDriverHandoff(pOld, pNew) :
				XS_ServerDriverActivate(pNew)) ) {
				if ( !bHandoff ) XS_ServerDriverDeactivate(pOld);
				pApp->Servers[i] = pNew;
				pOldRoot = XS_TopologyRootReplaceLocked(pApp, tFresh.Root);
				XS_ServerPublish(pNew);
				bTopologyChanged = true;
			}
			XS_TopologyWriteUnlock();
		}
		XS_ReloadCommitEnd(bTopologyChanged);
	}
	xrtValueRelease(pOldRoot);
	if ( !bTopologyChanged ) {
		printf("[xs] server reload '%s': topology/listener handoff failed; old generation unchanged\n",
			sName);
		if ( g_XS_ReloadCurrent != NULL && !g_XS_ReloadCurrent->bSuperseded )
			XS_ReloadSetError("topology/listener handoff failed");
		goto Done;
	}
	if ( !bHandoff ) XS_ReloadRememberPort(pOld);
	XS_ServerDriverStop(pOld);
	XS_GuardPublish(pApp);
	(void)XS_GcRetireServer(pOld, true);
	printf("[xs] server reload '%s': candidate active%s; old generation draining\n",
		sName, bHandoff ? " on retained listener" : "");
	bOk = true;

Done:
	if ( !bOk ) XS_ReloadDiscardCandidate(&tPlan);
	XS_ConfigFree(&tFresh);
	xsServerRelease(pOld);
	return bOk;
}

/* reload-all 是一份不可变配置 revision 的整批事务：所有候选先完成，任何失败
 * 都不改拓扑；最后在一个 topology 写锁内完成全部 listener handoff 和数组换槽。 */
static bool XS_ReloadAllAtomicNow(XS_App* pApp)
{
	XS_App tDesired = {0};
	XS_ServerInfo** pCurrent = NULL;
	XS_ServerInfo** pNextTopology = NULL;
	XS_ServerInfo** pOldTopology = NULL;
	XS_ReloadPlanItem* pPlan = NULL;
	enum { XS_OLD_REMOVE, XS_OLD_REPLACE, XS_OLD_HANDOFF, XS_OLD_REUSE };
	XS_NameIndex* pNames = NULL;
	unsigned char* pOldAction = NULL;
	uint32 iRetiring = 0;
	xvalue* pOldRoot = NULL;
	uint32 iCurrent = 0;
	uint32 iDesired = 0;
	uint32 i;
	uint32 j;
	bool bOk = false;
	bool bCommit = false;
	char sErr[256];

	if ( !XS_ReloadLoadConfig(&tDesired) ) {
		printf("[xs] reload all: config snapshot parse failed: %s\n", tDesired.ParseError);
		XS_ReloadSetError(tDesired.ParseError);
		goto Done;
	}
	if ( !XS_ReloadEngineConfigCompatible(pApp, &tDesired) ) {
		goto Done;
	}
	iDesired = tDesired.ServerCount;
	if ( !XS_TopologyServerSnapshot(&pCurrent, &iCurrent) ) {
		XS_ReloadSetError("cannot snapshot current topology");
		goto Done;
	}
	pPlan = (XS_ReloadPlanItem*)xrtCalloc(iDesired > 0 ? iDesired : 1,
		sizeof(XS_ReloadPlanItem));
	pNextTopology = (XS_ServerInfo**)xrtCalloc(iDesired > 0 ? iDesired : 1,
		sizeof(XS_ServerInfo*));
	pOldAction = xrtCalloc(iCurrent > 0 ? iCurrent : 1, sizeof(*pOldAction));
	if ( iCurrent ) pNames = XS_IndexNames(pCurrent, NULL, iCurrent);
	if ( !pPlan || !pNextTopology || !pOldAction || (iCurrent && !pNames) ) {
		XS_ReloadSetError("out of memory while building reload plan");
		goto Done;
	}

	for ( i = 0; i < iDesired; i++ ) {
		XS_ServerInfo* pWanted = tDesired.Servers[i];
		XS_NameIndex key = { pWanted->Name, 0 };
		XS_NameIndex* match = pNames ? bsearch(&key, pNames, iCurrent, sizeof(key), XS_NameCompare) : NULL;
		uint32 iOld = match ? match->index : iCurrent;
		XS_ServerInfo* pOld = match ? pCurrent[iOld] : NULL;
		bool bHandoff = false;
		bool bCustom = strcmp(pWanted->Class, "custom") == 0;

		pPlan[i].pOld = pOld;
		XS_ReloadResolvePort(pOld, pWanted);
		/* 活跃服务即使配置相等也可能更换了磁盘脚本。仅复用未运行或不可热更的服务。 */
		if ( pOld && (bCustom || (!pWanted->Enabled && !pOld->Enabled)) &&
		     XS_ServerConfigEquals(pOld, pWanted) ) {
			pOldAction[iOld] = XS_OLD_REUSE;
			pPlan[i].bReuse = true;
			pNextTopology[i] = pOld;
			continue;
		}
		if ( bCustom || (pOld && strcmp(pOld->Class, "custom") == 0) ) {
			printf("[xs] reload all rejected: custom server '%s' changed/added; restart required\n",
				pWanted->Name);
			XS_ReloadSetError("custom server topology/config changed; restart required");
			goto Done;
		}
		if ( pOld != NULL ) {
			bHandoff = XS_ServerCanHandoffEndpoint(pOld, pWanted);
			if ( XS_ServerIsApp(pOld) && XS_ServerIsApp(pWanted) )
				XS_AppWindowDiffNote(pOld, pWanted);
			if ( XS_ServerBindConflicts(pOld, pWanted) && !bHandoff ) {
				printf("[xs] reload all rejected: server '%s' changed immutable same-endpoint field\n",
					pWanted->Name);
				XS_ReloadSetError("same endpoint changed immutable listener field");
				goto Done;
			}
		}
		pPlan[i].bHandoff = bHandoff;
		if ( pOld ) pOldAction[iOld] = bHandoff ? XS_OLD_HANDOFF : XS_OLD_REPLACE;
	}
	for ( i = 0; i < iCurrent; i++ ) {
		if ( pOldAction[i] != XS_OLD_REUSE ) iRetiring++;
		if ( pOldAction[i] == XS_OLD_REMOVE && strcmp(pCurrent[i]->Class, "custom") == 0 ) {
			printf("[xs] reload all rejected: removing custom server '%s' requires restart\n",
				pCurrent[i]->Name);
			XS_ReloadSetError("removing custom server requires restart");
			goto Done;
		}
	}
	/* 先拒绝注定无法提交的批次；脚本初始化前 StageBegin 仍会复核。 */
	if ( !XS_ReloadCheckRetirement(iRetiring) ) goto Done;
	for ( i = 0; i < iDesired; i++ ) {
		if ( pPlan[i].bReuse ) continue;
		XS_ServerInfo* pNew = tDesired.Servers[i];
		tDesired.Servers[i] = NULL;
		pNew->Engine = pApp->Engine;
		pPlan[i].pNew = pNextTopology[i] = pNew;
		sErr[0] = 0;
		if ( !XS_ReloadPrepareScripts(&pPlan[i], sErr, sizeof(sErr)) ) goto CandidateFailed;
	}
	/* 整批编译通过后才创建代、绑定端口。尾部脚本失败不会占用退役额度。 */
	for ( i = 0; i < iDesired; i++ ) {
		if ( pPlan[i].bReuse ) continue;
		sErr[0] = 0;
		if ( !XS_ReloadPrepareDriver(&pPlan[i], sErr, sizeof(sErr)) ) goto CandidateFailed;
		if ( pPlan[i].bHandoff ) {
			if ( !XS_ServerDriverCanHandoff(pPlan[i].pOld, pPlan[i].pNew) ) break;
		} else if ( !XS_ServerDriverCanActivate(pPlan[i].pNew) ) {
			break;
		}
	}
	if ( i != iDesired ) {
		XS_ReloadSetError("listener preflight failed before script staging");
		goto Done;
	}
	if ( !XS_ReloadStageBegin(iRetiring) ) goto Done;
	for ( i = 0; i < iDesired; i++ ) {
		if ( !pPlan[i].bReuse ) {
			XS_ReloadInitializeCandidateScripts(pPlan[i].pNew, pPlan[i].pOld);
		}
	}

	if ( !XS_ReloadCommitBegin() ) goto Done;
	if ( !XS_TopologyWriteLock() ) {
		XS_ReloadCommitEnd(false);
		XS_ReloadSetError("cannot acquire topology commit lock");
		goto Done;
	}
	/* 单 controller 理论上不会变化；仍做指针级校验，防止未来入口绕过协调器。 */
	bCommit = pApp->ServerCount == iCurrent;
	for ( i = 0; bCommit && i < iCurrent; i++ ) {
		bCommit = pApp->Servers[i] == pCurrent[i];
	}
	for ( i = 0; bCommit && i < iDesired; i++ ) {
		if ( pPlan[i].bHandoff ) {
			bCommit = XS_ServerDriverCanHandoff(pPlan[i].pOld, pPlan[i].pNew);
		} else if ( !pPlan[i].bReuse ) {
			bCommit = XS_ServerDriverCanActivate(pPlan[i].pNew);
		}
	}
	for ( i = 0; bCommit && i < iDesired; i++ ) {
		if ( pPlan[i].bHandoff ) {
			bCommit = XS_ServerDriverHandoff(pPlan[i].pOld, pPlan[i].pNew);
			pPlan[i].bHandedOff = bCommit;
		} else if ( !pPlan[i].bReuse ) {
			bCommit = XS_ServerDriverActivate(pPlan[i].pNew);
			pPlan[i].bActivated = bCommit;
		}
	}
	if ( !bCommit ) {
		/* 预检后原则上不可失败；若底层仍拒绝，逆向切回所有已完成槽位。 */
		for ( j = iDesired; j > 0; j-- ) {
			uint32 k = j - 1;

			if ( pPlan[k].bActivated ) {
				XS_ServerDriverDeactivate(pPlan[k].pNew);
			}
			if ( pPlan[k].bHandedOff &&
			     !XS_ServerDriverHandoff(pPlan[k].pNew, pPlan[k].pOld) ) {
				printf("[xs] fatal: listener handoff rollback failed for '%s'\n",
					pPlan[k].pOld->Name);
			}
		}
	} else {
		/* 新 revision 解锁前先封住所有不再复用的旧端点。
		 * 后续 Stop 只做异步 Close，不再存在旧代新接入窗口。 */
		for ( i = 0; i < iCurrent; i++ ) {
			if ( pOldAction[i] != XS_OLD_REUSE && pOldAction[i] != XS_OLD_HANDOFF )
				XS_ServerDriverDeactivate(pCurrent[i]);
		}
		pOldTopology = pApp->Servers;
		pApp->Servers = pNextTopology;
		pApp->ServerCount = iDesired;
		pNextTopology = NULL;
		pOldRoot = XS_TopologyRootReplaceLocked(pApp, tDesired.Root);
		for ( i = 0; i < iDesired; i++ ) {
			if ( !pPlan[i].bReuse ) XS_ServerPublish(pPlan[i].pNew);
		}
	}
	XS_TopologyWriteUnlock();
	XS_ReloadCommitEnd(bCommit);
	if ( !bCommit ) {
		XS_ReloadSetError("atomic topology/listener commit failed");
		goto Done;
	}
	xrtValueRelease(pOldRoot);
	XS_GuardPublish(pApp);
	xrtFree(pOldTopology);
	pOldTopology = NULL;
	for ( i = 0; i < iDesired; i++ ) {
		if ( pPlan[i].bHandoff ) {
			printf("[xs] server reload '%s': candidate active on retained listener; "
				"old generation draining\n", pPlan[i].pNew->Name);
		}
	}

	/* 拓扑已切到完整新 revision；旧 listener 此后只停止接入，连接自然排空。 */
	for ( i = 0; i < iCurrent; i++ ) {
		if ( pOldAction[i] != XS_OLD_REUSE ) {
			if ( pOldAction[i] != XS_OLD_HANDOFF ) XS_ReloadRememberPort(pCurrent[i]);
			XS_ServerDriverStop(pCurrent[i]);
			(void)XS_GcRetireServer(pCurrent[i], true);
		}
	}
	printf("[xs] reload all: revision %llu active (%u servers); old generations draining\n",
		(unsigned long long)(g_XS_ReloadCurrent != NULL ? g_XS_ReloadCurrent->iRevision : 0),
		iDesired);
	bOk = true;
	goto Done;

CandidateFailed:
	if ( XS_ReloadCanPrepare() ) {
		printf("[xs] reload all: candidate '%s' failed: %s; active revision unchanged\n",
			pPlan[i].pNew->Name, sErr);
		XS_ReloadSetError(sErr);
	}
Done:
	if ( !bOk && pPlan != NULL ) {
		for ( i = 0; i < iDesired; i++ ) {
			XS_ReloadDiscardCandidate(&pPlan[i]);
		}
	}
	if ( pCurrent != NULL ) {
		for ( i = 0; i < iCurrent; i++ ) XS_TopologyServerRelease(pCurrent[i]);
	}
	xrtFree(pCurrent);
	xrtFree(pNextTopology);
	xrtFree(pOldTopology);
	xrtFree(pNames);
	xrtFree(pOldAction);
	xrtFree(pPlan);
	XS_ConfigFree(&tDesired);
	return bOk;
}

/* lifecycle timer 同时持有脚本代和服务代；取消也必须经过唯一终态回调。 */
typedef struct XS_TimerWrap {
	XS_GenerationTimer	tTimer;
	XS_TimerProc		proc;
	void*			pUserData;
	XS_ScriptRuntime*	pScript;
	uint64			id, deadline;
	struct XS_TimerWrap	*next, **prev, *pending;
	bool			cancelled;
} XS_TimerWrap;

/* 公开 ID 从登记到终态保持不变，XRT ID 只在实际投递后存在。
 * timersLock 先于 generation timer lock。锁内不执行脚本或等待发布。 */
static void XS_TimerUnlinkLocked(XS_TimerWrap* w)
{
	*w->prev = w->next;
	if ( w->next ) w->next->prev = w->prev;
}

static bool XS_TimerCancel(uint64 id)
{
	if ( !id || !g_XS_Reload.pTimersLock ) return false;
	xrtMutexLock(g_XS_Reload.pTimersLock);
	XS_TimerWrap* w = g_XS_Reload.timers[id % XS_TIMER_BUCKETS];
	while ( w && w->id != id ) w = w->next;
	bool ok = w && !w->cancelled;
	if ( ok && w->tTimer.iId ) {
		xnetengine* engine = w->tTimer.pGeneration->pServer->Engine;
		uint64 timerId = w->tTimer.iId;
		if ( xrtNetWorkerIsCurrent(xrtNetEngineWorker(engine, XS_TIMER_AFFINITY)) ) {
			/* 先保留取消权。同步终态回调会重入 timersLock 并释放 w。 */
			w->cancelled = true;
			xrtMutexUnlock(g_XS_Reload.pTimersLock);
			if ( xrtNetEngineTimerCancelCurrent(engine, timerId) ) return true;
			/* 跨线程登记可能尚未入堆，按顺序排队取消。只有本 Worker
			 * 能完成已投递的 w，排队失败时恢复可重试状态。 */
			xrtMutexLock(g_XS_Reload.pTimersLock);
		}
		ok = xrtNetEngineTimerCancel(engine, timerId);
		w->cancelled = ok;
	} else if ( ok ) w->cancelled = true;
	xrtMutexUnlock(g_XS_Reload.pTimersLock);
	return ok;
}

static void XS_TimerFire(xnetworker* pWorker, uint64 iId, xnetresult iResult, ptr pData)
{
	XS_TimerWrap* pWrap = (XS_TimerWrap*)pData;
	xrtMutexLock(g_XS_Reload.pTimersLock);
	XS_TimerUnlinkLocked(pWrap);
	xrtMutexUnlock(g_XS_Reload.pTimersLock);
	XS_ServerGeneration* pGeneration = XS_GenerationTimerFinish(&pWrap->tTimer);
	XS_ScriptRuntime* pScript = pWrap->pScript;

	(void)pWorker; (void)iId;
	if ( iResult == XNET_RESULT_OK && !XS_GenerationIsRetired(pGeneration) &&
	     !pWrap->cancelled && !XS_ScriptIsRetired(pScript) && XS_GenerationIsPublished(pGeneration) ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		pWrap->proc(pWrap->pUserData);
		XS_ScriptLeave(pPrevious);
	}
	XS_ScriptRelease(pScript);
	xrtFree(pWrap);
	XS_GenerationActivityRelease(pGeneration);
}

static bool XS_TimerSubmitLocked(XS_TimerWrap* w, XS_ServerGeneration* gen)
{
	uint64 now = XS_IdleNow();
	return XS_GenerationTimerSchedule(gen, w->deadline > now ? (int64)(w->deadline - now) : 0,
		XS_TimerFire, w, w->pScript, &w->tTimer) != 0;
}

/* 每个有 Init 定时器的脚本只分配一次。发布时整批交给所属 Worker，
 * 避免在拓扑写锁内为每个定时器占用一格普通命令队列。 */
typedef struct XS_TimerBatch {
	xnetpost post;
	XS_ServerGeneration* gen;
	XS_TimerWrap* head;
	uint64 failures;
} XS_TimerBatch;

static void XS_TimerSubmitBatch(xnetworker* worker, ptr data)
{
	XS_TimerBatch* batch = data;
	XS_ServerGeneration* gen = batch->gen;
	unsigned count = 0;
	while ( batch->head ) {
		if ( worker && count == 256 ) {
			if ( xrtNetPost(worker, &batch->post, XS_TimerSubmitBatch, batch) ) return;
			worker = NULL; /* 引擎封口，释放尚未提交的项。 */
		}
		XS_TimerWrap* w = batch->head;
		batch->head = w->pending;
		++count;
		xrtMutexLock(g_XS_Reload.pTimersLock);
		bool submit = gen && !w->cancelled && !XS_ScriptIsRetired(w->pScript) &&
			!XS_GenerationIsRetired(gen);
		bool live = worker && submit && XS_TimerSubmitLocked(w, gen);
		if ( !live ) XS_TimerUnlinkLocked(w);
		xrtMutexUnlock(g_XS_Reload.pTimersLock);
		if ( !live ) {
			if ( submit && !XS_GenerationIsRetired(gen) ) ++batch->failures;
			XS_ScriptRelease(w->pScript);
			xrtFree(w);
		}
	}
	if ( batch->failures ) fprintf(stderr, "[xs] failed to submit %llu prepared timers for '%s'\n",
		(unsigned long long)batch->failures, gen->pServer->Name);
	xrtFree(batch);
	if ( gen ) XS_GenerationRelease(gen);
}

/* 候选由控制线程独占；交接后，只有 Worker 可以摘取未投递项。
 * 已受理的每一项都持有脚本引用，额外的服务代引用覆盖整个交接期。 */
static void XS_TimerFlushPrepared(XS_ScriptRuntime* script, bool publish)
{
	XS_TimerBatch* batch = script->pPendingTimers;
	if ( !batch ) return;
	script->pPendingTimers = NULL;
	if ( publish ) {
		XS_ServerInfo* server = script->pHost->Server;
		if ( XS_GenerationRetain(server->Generation) ) {
			batch->gen = server->Generation;
			xnetworker* worker = xrtNetEngineWorker(server->Engine, XS_TIMER_AFFINITY);
			if ( xrtNetPost(worker, &batch->post, XS_TimerSubmitBatch, batch) ) return;
		}
	}
	XS_TimerSubmitBatch(NULL, batch);
}

static uint64 XS_TimerAfter(const XS_HostInfo* pOwner, uint32 ms, XS_TimerProc proc, void* data)
{
	XS_ScriptRuntime* script = g_XS_CurrentScript;
	/* 只能由回调代码所属的脚本登记。脚本线程缺少上下文时不能猜测最新代。 */
	if ( !script || !pOwner || script->pHost != pOwner || !proc ||
	     !pOwner->Server || !pOwner->Server->Engine ||
	     xrtAtomic32Load(&script->tUnitCalled, XMEMORY_ACQUIRE) || !XS_ScriptRetain(script) ) return 0;
	XS_ServerGeneration* gen = pOwner->Server->Generation;
	XS_TimerWrap* w = xrtCalloc(1, sizeof(*w));
	if ( !w ) { XS_ScriptRelease(script); return 0; }
	w->proc = proc;
	w->pUserData = data;
	w->pScript = script;
	w->deadline = XS_IdleNow() + ms;

	xrtMutexLock(g_XS_Reload.pTimersLock);
	/* 进程内 ID 单调且不复用，登记无需遍历整个冲突链。 */
	if ( g_XS_Reload.iNextTimer == UINT64_MAX ) {
		xrtMutexUnlock(g_XS_Reload.pTimersLock);
		XS_ScriptRelease(script);
		xrtFree(w);
		return 0;
	}
	uint64 id = ++g_XS_Reload.iNextTimer;
	w->id = id;
	XS_TimerWrap** bucket = &g_XS_Reload.timers[id % XS_TIMER_BUCKETS];
	w->prev = bucket;
	w->next = *bucket;
	if ( w->next ) w->next->prev = &w->next;
	*bucket = w;
	/* ServiceInit 和发布由同一控制线程串行执行，Worker 永不等待初始化。 */
	if ( !xrtAtomic32Load(&script->tInitialized, XMEMORY_ACQUIRE) ) {
		XS_TimerBatch* batch = script->pPendingTimers;
		if ( !batch ) {
			batch = xrtCalloc(1, sizeof(*batch));
			if ( batch && !xrtNetPostInit(&batch->post) ) {
				xrtFree(batch);
				batch = NULL;
			}
			script->pPendingTimers = batch;
		}
		if ( batch ) {
			w->pending = batch->head;
			batch->head = w;
		} else id = 0;
	} else if ( !XS_GenerationIsPublished(gen) || !XS_TimerSubmitLocked(w, gen) ) id = 0;
	if ( !id ) XS_TimerUnlinkLocked(w);
	xrtMutexUnlock(g_XS_Reload.pTimersLock);
	if ( !id ) { XS_ScriptRelease(script); xrtFree(w); }
	return id;
}

#endif
