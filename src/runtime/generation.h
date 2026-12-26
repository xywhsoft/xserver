#ifndef XS_RUNTIME_GENERATION_H
#define XS_RUNTIME_GENERATION_H

#include <stdio.h>
#include <string.h>

/*
 * 服务代生命周期。
 *
 * 一个 generation 初始持有一个管理引用。监听器、连接、UDP socket、
 * idle/lifecycle timer 与公开 server lease 各自持有引用，并且只在各自唯一
 * 的终态释放。退役代最后一个脚本活动结束时把 ServiceUnit 工作投递给
 * reaper；最后一个总引用结束时再投递最终析构。网络线程只完成终态记账，
 * 这里没有宽限时间或超时强制释放路径。
 */

#include "../sdk/xsbase.h"
#include "../core/limits.h"
#include "../core/checked.h"
#include "vhost.h"

typedef enum XS_GenerationPublishState {
	XS_GENERATION_PREPARING = 0,
	XS_GENERATION_PUBLISHED = 1,
	XS_GENERATION_DISCARDED = 2
} XS_GenerationPublishState;

typedef struct XS_ServerGeneration XS_ServerGeneration;
typedef struct XS_GenerationTimer XS_GenerationTimer;
typedef void (*XS_GenerationQuiesceProc)(XS_ServerGeneration* pGeneration);
typedef void (*XS_GenerationFinalizeProc)(XS_ServerGeneration* pGeneration);

typedef enum XS_GenerationReaperWork {
	XS_GENERATION_REAPER_NONE = 0,
	XS_GENERATION_REAPER_QUIESCE,
	XS_GENERATION_REAPER_FINALIZE
} XS_GenerationReaperWork;

struct XS_GenerationTimer {
	XS_GenerationTimer*	pNext;
	XS_GenerationTimer**	ppLink;	/* 指向当前节点的链头或前驱槽位 */
	XS_ServerGeneration*	pGeneration;
	void*			pOwner;		/* 通常为 XS_ScriptRuntime* */
	uint64			iId;
};

struct XS_ServerGeneration {
	volatile int32		iReferences;	/* 管理引用 1 + 所有异步资源 */
	uint64			iCookie;	/* 进程内单调唯一；TLS 选择与 Accept 绑定 */
	uint64			iRetiredAt;	/* published by tRetired == 2 */
	xatomic32		tRetired;	/* 0 active；1 正在发布终态；2 已完整发布 */
	xatomic32		tConnections;	/* 仅用于状态/测试；安全性由引用决定 */
	uint32			iConnectionLimit;
	uint64			iStreamBytes;
	xatomic32		tActivities;	/* 管理活动 1 + 连接/UDP 回调/lifecycle timer */
	xmutex*			pTimerLock;
	xnetpost		tCancelTimers;	/* 每代只启动一条取消链 */
	xatomic32		tPublishState;	/* 0 preparing, 1 published, 2 discarded */
	XS_GenerationTimer*	pTimers;	/* lifecycle timer；退役时全部取消 */
	XS_ServerInfo*		pServer;
	XS_VHostTable		tVHosts;	/* 脚本初始化前校验，发布后只读 */
	void*			pDriverRuntime;
	bool			bFreeServer;
	XS_GenerationQuiesceProc	procQuiesce;
	XS_GenerationFinalizeProc	procFinalize;
	XS_GenerationReaperWork	iReaperWork;
	XS_ServerGeneration*	pReaperNext;	/* quiesce/finalize 互斥排队 */
};

typedef struct XS_GenerationReaper {
	xmutex*		pLock;
	xcond*		pCond;
	xthread*	pThread;
	XS_ServerGeneration*	pHead;
	XS_ServerGeneration*	pTail;
	uint32		iActive;
	bool		bStopping;
} XS_GenerationReaper;

static XS_GenerationReaper g_XS_GenerationReaper;
static xatomic64 g_XS_ServerGenerationCookie;
static xatomic32 g_XS_RetiredGenerations;
static uint32 g_XS_RetiredLimit = XS_RETIRED_GENERATIONS_LIMIT;

static uint64 XS_IdleNow(void)
{
	double t = xrtTimer();
	return t > 0 ? (uint64)(t * 1000.0) : 0;
}

static bool XS_GenerationRetirementFits(uint32 iAdditional)
{
	uint32 iCurrent = xrtAtomic32Load(&g_XS_RetiredGenerations, XMEMORY_ACQUIRE);
	return iCurrent <= g_XS_RetiredLimit &&
		iAdditional <= g_XS_RetiredLimit - iCurrent;
}

static void XS_GenerationRelease(XS_ServerGeneration* pGeneration);

static void XS_GenerationReaperRun(
	XS_ServerGeneration* pGeneration,
	XS_GenerationReaperWork iWork)
{
	if ( iWork == XS_GENERATION_REAPER_QUIESCE ) {
		if ( pGeneration->procQuiesce != NULL ) {
			pGeneration->procQuiesce(pGeneration);
		}
		/* quiesce work item 自身的保活引用；若这是最后一个引用，下一项
		 * 会在当前项已经出队后重新排入 finalizer。 */
		XS_GenerationRelease(pGeneration);
	} else if ( iWork == XS_GENERATION_REAPER_FINALIZE ) {
		pGeneration->procFinalize(pGeneration);
		xrtAtomic32FetchSub(&g_XS_RetiredGenerations, 1, XMEMORY_ACQ_REL);
	}
}

static int32 XS_GenerationReaperProc(ptr pData)
{
	(void)pData;
	for ( ;; ) {
		XS_ServerGeneration* pGeneration;
		XS_GenerationReaperWork iWork;

		xrtMutexLock(g_XS_GenerationReaper.pLock);
		while ( !g_XS_GenerationReaper.bStopping &&
		        g_XS_GenerationReaper.pHead == NULL ) {
			if ( xrtCondWait(g_XS_GenerationReaper.pCond,
				g_XS_GenerationReaper.pLock) == XWAIT_ERROR ) {
				g_XS_GenerationReaper.bStopping = true;
				break;
			}
		}
		if ( g_XS_GenerationReaper.pHead == NULL &&
		     g_XS_GenerationReaper.bStopping ) {
			xrtMutexUnlock(g_XS_GenerationReaper.pLock);
			break;
		}
		pGeneration = g_XS_GenerationReaper.pHead;
		g_XS_GenerationReaper.pHead = pGeneration->pReaperNext;
		if ( g_XS_GenerationReaper.pHead == NULL ) {
			g_XS_GenerationReaper.pTail = NULL;
		}
		pGeneration->pReaperNext = NULL;
		iWork = pGeneration->iReaperWork;
		pGeneration->iReaperWork = XS_GENERATION_REAPER_NONE;
		g_XS_GenerationReaper.iActive++;
		xrtMutexUnlock(g_XS_GenerationReaper.pLock);

		XS_GenerationReaperRun(pGeneration, iWork);

		xrtMutexLock(g_XS_GenerationReaper.pLock);
		g_XS_GenerationReaper.iActive--;
		(void)xrtCondBroadcast(g_XS_GenerationReaper.pCond);
		xrtMutexUnlock(g_XS_GenerationReaper.pLock);
	}
	return 0;
}

static bool XS_GenerationReaperInit(void)
{
	memset(&g_XS_GenerationReaper, 0, sizeof(g_XS_GenerationReaper));
	xrtAtomic64Init(&g_XS_ServerGenerationCookie, 0);
	xrtAtomic32Init(&g_XS_RetiredGenerations, 0);
	g_XS_GenerationReaper.pLock = xrtMutexCreate();
	g_XS_GenerationReaper.pCond = xrtCondCreate();
	if ( g_XS_GenerationReaper.pLock == NULL ||
	     g_XS_GenerationReaper.pCond == NULL ) goto failed;
	g_XS_GenerationReaper.pThread = xrtThreadCreate(
		XS_GenerationReaperProc, NULL, 0);
	if ( g_XS_GenerationReaper.pThread == NULL ) goto failed;
	return true;

failed:
	if ( g_XS_GenerationReaper.pCond != NULL )
		xrtCondDestroy(g_XS_GenerationReaper.pCond);
	if ( g_XS_GenerationReaper.pLock != NULL )
		xrtMutexDestroy(g_XS_GenerationReaper.pLock);
	memset(&g_XS_GenerationReaper, 0, sizeof(g_XS_GenerationReaper));
	return false;
}

static void XS_GenerationReaperEnqueue(
	XS_ServerGeneration* pGeneration,
	XS_GenerationReaperWork iWork)
{
	if ( pGeneration == NULL || iWork == XS_GENERATION_REAPER_NONE ) return;
	if ( g_XS_GenerationReaper.pLock == NULL ) {
		XS_GenerationReaperRun(pGeneration, iWork);
		return;
	}
	xrtMutexLock(g_XS_GenerationReaper.pLock);
	if ( g_XS_GenerationReaper.bStopping ) {
		xrtMutexUnlock(g_XS_GenerationReaper.pLock);
		XS_GenerationReaperRun(pGeneration, iWork);
		return;
	}
	pGeneration->iReaperWork = iWork;
	pGeneration->pReaperNext = NULL;
	if ( g_XS_GenerationReaper.pTail != NULL ) {
		g_XS_GenerationReaper.pTail->pReaperNext = pGeneration;
	} else {
		g_XS_GenerationReaper.pHead = pGeneration;
	}
	g_XS_GenerationReaper.pTail = pGeneration;
	(void)xrtCondSignal(g_XS_GenerationReaper.pCond);
	xrtMutexUnlock(g_XS_GenerationReaper.pLock);
}

static void XS_GenerationReaperDrain(void)
{
	if ( g_XS_GenerationReaper.pLock == NULL ) return;
	xrtMutexLock(g_XS_GenerationReaper.pLock);
	while ( g_XS_GenerationReaper.pHead != NULL ||
	        g_XS_GenerationReaper.iActive != 0 ) {
		if ( xrtCondWait(g_XS_GenerationReaper.pCond,
			g_XS_GenerationReaper.pLock) == XWAIT_ERROR ) break;
	}
	xrtMutexUnlock(g_XS_GenerationReaper.pLock);
}

static void XS_GenerationReaperUnit(void)
{
	if ( g_XS_GenerationReaper.pLock == NULL ) return;
	XS_GenerationReaperDrain();
	xrtMutexLock(g_XS_GenerationReaper.pLock);
	g_XS_GenerationReaper.bStopping = true;
	(void)xrtCondBroadcast(g_XS_GenerationReaper.pCond);
	xrtMutexUnlock(g_XS_GenerationReaper.pLock);
	if ( g_XS_GenerationReaper.pThread != NULL ) {
		(void)xrtThreadWait(g_XS_GenerationReaper.pThread);
		xrtThreadDestroy(g_XS_GenerationReaper.pThread);
	}
	xrtCondDestroy(g_XS_GenerationReaper.pCond);
	xrtMutexDestroy(g_XS_GenerationReaper.pLock);
	memset(&g_XS_GenerationReaper, 0, sizeof(g_XS_GenerationReaper));
}

/* 为脚本诊断预留代号，重载在整批脚本编译通过后才创建实际的代。 */
static uint64 XS_GenerationNextCookie(void)
{
	uint64 cookie = xrtAtomic64FetchAdd(
		&g_XS_ServerGenerationCookie, 1, XMEMORY_RELAXED) + 1u;
	/* 0 专门表示“没有选择 cookie”；仅理论上的 2^64 回绕需要跳过。 */
	if ( cookie == 0 ) {
		cookie = xrtAtomic64FetchAdd(
			&g_XS_ServerGenerationCookie, 1, XMEMORY_RELAXED) + 1u;
	}
	return cookie;
}

static XS_ServerGeneration* XS_GenerationCreate(XS_ServerInfo* pServer, uint64 cookie)
{
	XS_ServerGeneration* pGeneration =
		(XS_ServerGeneration*)xrtCalloc(1, sizeof(XS_ServerGeneration));

	if ( pGeneration == NULL ) {
		return NULL;
	}
	if ( !xrtNetPostInit(&pGeneration->tCancelTimers) ) {
		xrtFree(pGeneration);
		return NULL;
	}
	pGeneration->pTimerLock = xrtMutexCreate();
	if ( !pGeneration->pTimerLock ) {
		xrtFree(pGeneration);
		return NULL;
	}
	pGeneration->iReferences = 1;
	xnetstreamconfig defaults;
	xrtNetStreamConfigInit(&defaults);
	pGeneration->iStreamBytes = (uint64)(pServer->RecvLimit ? pServer->RecvLimit : defaults.ReadLimit) + defaults.WriteLimit;
	pGeneration->iConnectionLimit = XS_CONNECTIONS_LIMIT_DEFAULT;
	if ( pServer->Custom != NULL ) {
		xvalue* pLimit = xrtValueObjectGet(pServer->Custom, XRT_STR_LITERAL("connection_limit"));
		int64 iLimit;
		if ( pLimit != NULL && xrtValueGetInt(pLimit, &iLimit) && iLimit > 0 && iLimit <= UINT32_MAX )
			pGeneration->iConnectionLimit = (uint32)iLimit;
	}
	pGeneration->iCookie = cookie;
	xrtAtomic32Init(&pGeneration->tRetired, 0);
	xrtAtomic32Init(&pGeneration->tConnections, 0);
	xrtAtomic32Init(&pGeneration->tActivities, 1);
	xrtAtomic32Init(&pGeneration->tPublishState, XS_GENERATION_PREPARING);
	pGeneration->pServer = pServer;
	pServer->Generation = pGeneration;
	return pGeneration;
}

static bool XS_GenerationIsPublished(const XS_ServerGeneration* pGeneration)
{
	return pGeneration != NULL &&
	       xrtAtomic32Load(&pGeneration->tPublishState, XMEMORY_ACQUIRE) == XS_GENERATION_PUBLISHED;
}

static bool XS_GenerationPublish(XS_ServerGeneration* pGeneration)
{
	uint32 expected = XS_GENERATION_PREPARING;
	return pGeneration && (xrtAtomic32CompareExchange(&pGeneration->tPublishState,
		&expected, XS_GENERATION_PUBLISHED, XMEMORY_ACQ_REL, XMEMORY_ACQUIRE) ||
		expected == XS_GENERATION_PUBLISHED);
}

static void XS_GenerationDiscard(XS_ServerGeneration* pGeneration)
{
	uint32 expected = XS_GENERATION_PREPARING;
	if ( pGeneration ) (void)xrtAtomic32CompareExchange(&pGeneration->tPublishState,
		&expected, XS_GENERATION_DISCARDED, XMEMORY_ACQ_REL, XMEMORY_ACQUIRE);
}

static bool XS_GenerationRetain(XS_ServerGeneration* pGeneration)
{
	return pGeneration != NULL && xrtRefRetain(&pGeneration->iReferences) > 0;
}

static bool XS_GenerationIsRetired(const XS_ServerGeneration* pGeneration)
{
	return pGeneration == NULL ||
	       xrtAtomic32Load(&pGeneration->tRetired, XMEMORY_ACQUIRE) != 0;
}

/* 每个活动都持有一个总引用。管理活动等到封住新增并发布退役字段后再撤销，
 * 与最后一个连接/定时器在同一计数器上交接。唯一的 1 -> 0 直接把自己的
 * 总引用转给 reaper，不能等外部 lease 归零才调用可能负责释放它的 ServiceUnit。 */
static void XS_GenerationActivityRelease(XS_ServerGeneration* pGeneration)
{
	if ( xrtAtomic32FetchSub(&pGeneration->tActivities, 1, XMEMORY_ACQ_REL) == 1 &&
	     pGeneration->procQuiesce != NULL ) {
		XS_GenerationReaperEnqueue(pGeneration, XS_GENERATION_REAPER_QUIESCE);
	} else {
		XS_GenerationRelease(pGeneration);
	}
}

static void XS_GenerationRelease(XS_ServerGeneration* pGeneration)
{
	if ( pGeneration != NULL && xrtRefRelease(&pGeneration->iReferences) == 0 ) {
		/* procFinalize 在撤销管理引用之前发布，故归零时必定可见。 */
		XS_GenerationReaperEnqueue(pGeneration, XS_GENERATION_REAPER_FINALIZE);
	}
}

/* lifecycle timer 和批量取消必须使用同一 Worker。 */
#define XS_TIMER_AFFINITY 0u

/* 调用者持有 pTimerLock。到期与取消都可能按任意顺序摘链。 */
static void XS_GenerationTimerUnlink(XS_GenerationTimer* timer)
{
	*timer->ppLink = timer->pNext;
	if ( timer->pNext ) timer->pNext->ppLink = timer->ppLink;
	timer->pGeneration = NULL;
	timer->pNext = NULL;
	timer->ppLink = NULL;
}

static uint64 XS_GenerationTimerSchedule(
	XS_ServerGeneration* pGeneration,
	int64 iTimeoutMs,
	xnettimerproc procTimer,
	ptr pData,
	void* pOwner,
	XS_GenerationTimer* pTimer)
{
	uint64 iId = 0;
	bool bReleaseFailed = false;

	if ( pGeneration == NULL || pTimer == NULL || procTimer == NULL ) {
		return 0;
	}
	xrtMutexLock(pGeneration->pTimerLock);
	if ( !XS_GenerationIsRetired(pGeneration) && XS_GenerationRetain(pGeneration) ) {
		xrtAtomic32FetchAdd(&pGeneration->tActivities, 1, XMEMORY_ACQ_REL);
		pTimer->pGeneration = pGeneration;
		pTimer->pOwner = pOwner;
		pTimer->pNext = pGeneration->pTimers;
		pTimer->ppLink = &pGeneration->pTimers;
		if ( pTimer->pNext ) pTimer->pNext->ppLink = &pTimer->pNext;
		pGeneration->pTimers = pTimer;
		iId = xrtNetEngineAfter(pGeneration->pServer->Engine, XS_TIMER_AFFINITY,
			iTimeoutMs, procTimer, pData);
		pTimer->iId = iId;
		if ( iId == 0 ) {
			XS_GenerationTimerUnlink(pTimer);
			bReleaseFailed = true;
		}
	}
	xrtMutexUnlock(pGeneration->pTimerLock);
	/* 撤销失败投递的活动及其总引用。 */
	if ( bReleaseFailed ) XS_GenerationActivityRelease(pGeneration);
	return iId;
}

/* 必须由 Timer 的唯一终态回调调用；返回其持有的 generation 引用。 */
static XS_ServerGeneration* XS_GenerationTimerFinish(XS_GenerationTimer* pTimer)
{
	XS_ServerGeneration* pGeneration;

	if ( pTimer == NULL || pTimer->pGeneration == NULL ) {
		return NULL;
	}
	pGeneration = pTimer->pGeneration;
	xrtMutexLock(pGeneration->pTimerLock);
	XS_GenerationTimerUnlink(pTimer);
	xrtMutexUnlock(pGeneration->pTimerLock);
	return pGeneration;
}

static void XS_GenerationTimerCancelOwner(XS_ServerGeneration* pGeneration, void* pOwner)
{
	XS_GenerationTimer* pTimer;

	if ( pGeneration == NULL || pOwner == NULL || pGeneration->pTimerLock == NULL ) return;
	xrtMutexLock(pGeneration->pTimerLock);
	for ( pTimer = pGeneration->pTimers; pTimer != NULL; pTimer = pTimer->pNext ) {
		if ( pTimer->pOwner == pOwner && pTimer->iId != 0 &&
		     pGeneration->pServer->Engine != NULL ) {
			(void)xrtNetEngineTimerCancel(pGeneration->pServer->Engine, pTimer->iId);
		}
	}
	xrtMutexUnlock(pGeneration->pTimerLock);
}

/* 退役封住新增定时器后，在所属 Worker 分批取消。嵌入式 Post 独立于
 * 普通命令队列。每次只复制 ID，CancelCurrent 会同步回调并释放 timer。
 * 内部 Post 可能先于外部线程的 TIMER_ADD 到达，下轮再检查尚未入堆的项。 */
static void XS_GenerationCancelTimers(xnetworker* worker, ptr data)
{
	XS_ServerGeneration* gen = data;
	for ( unsigned i = 0; i < 256; ++i ) {
		xrtMutexLock(gen->pTimerLock);
		uint64 id = gen->pTimers ? gen->pTimers->iId : 0;
		xrtMutexUnlock(gen->pTimerLock);
		if ( !id ) {
			XS_GenerationRelease(gen);
			return;
		}
		if ( !xrtNetEngineTimerCancelCurrent(gen->pServer->Engine, id) ) break;
	}
	/* 交给下一批同一个保活引用。引擎封口后由 CLOSED 回调完成终态。 */
	if ( !xrtNetPost(worker, &gen->tCancelTimers, XS_GenerationCancelTimers, gen) )
		XS_GenerationRelease(gen);
}

static bool XS_GenerationConnectionAcquire(XS_ServerGeneration* pGeneration)
{
	bool bOk = false;
	if ( pGeneration == NULL ) return false;
	/* Admission and retirement share the timer/activity gate. A retiring
	 * generation cannot observe zero activities before this acquire is visible. */
	xrtMutexLock(pGeneration->pTimerLock);
	if ( XS_GenerationIsPublished(pGeneration) && !XS_GenerationIsRetired(pGeneration) &&
	     xrtAtomic32Load(&pGeneration->tConnections, XMEMORY_RELAXED) < pGeneration->iConnectionLimit &&
	     XS_GenerationRetain(pGeneration) ) {
		xrtAtomic32FetchAdd(&pGeneration->tConnections, 1, XMEMORY_RELAXED);
		xrtAtomic32FetchAdd(&pGeneration->tActivities, 1, XMEMORY_ACQ_REL);
		bOk = true;
	}
	xrtMutexUnlock(pGeneration->pTimerLock);
	return bOk;
}

static void XS_GenerationConnectionRelease(XS_ServerGeneration* pGeneration)
{
	if ( pGeneration == NULL ) {
		return;
	}
	xrtAtomic32FetchSub(&pGeneration->tConnections, 1, XMEMORY_RELAXED);
	XS_GenerationActivityRelease(pGeneration);
}

static uint32 XS_GenerationConnectionCount(const XS_ServerGeneration* pGeneration)
{
	return pGeneration != NULL ?
		xrtAtomic32Load(&pGeneration->tConnections, XMEMORY_ACQUIRE) : 0;
}

/* 反代日志绕过 stdio 直接写 stderr。两路输出合并时，无缓冲 printf
 * 可能在一条记录中间插入其他线程的输出。先组成完整行，再一次交给 stdout。 */
static void XS_GenerationLog(const XS_ServerGeneration* gen, bool finalized)
{
	const char* name = gen->pServer && gen->pServer->Name ? gen->pServer->Name : "?";
	char local[512], *line = local;
	size_t capacity = sizeof(local), need;

	/* 为固定文本、计数和结尾预留空间。内存不足时仍保留代号与终态。 */
	if ( !XS_SizeAdd(strlen(name), 128, &need) ) name = "?";
	else if ( need > capacity ) {
		char* large = xrtMalloc(need);
		if ( large ) {
			line = large;
			capacity = need;
		} else name = "?";
	}
	unsigned long long cookie = (unsigned long long)gen->iCookie;
	int n = finalized ?
		snprintf(line, capacity, "[xs] generation finalized: server '%s' (connections=%u) cookie=%llu\n",
			name, XS_GenerationConnectionCount(gen), cookie) :
		snprintf(line, capacity, "[xs] generation quiesced: server '%s' cookie=%llu activities=0\n",
			name, cookie);
	if ( n > 0 && (size_t)n < capacity ) (void)fwrite(line, 1, (size_t)n, stdout);
	if ( line != local ) xrtFree(line);
}

static void XS_GenerationRetire(
	XS_ServerGeneration* pGeneration,
	void* pDriverRuntime,
	bool bFreeServer,
	XS_GenerationQuiesceProc procQuiesce,
	XS_GenerationFinalizeProc procFinalize)
{
	uint32 iExpected = 0;

	if ( pGeneration == NULL || procFinalize == NULL ) {
		return;
	}
	XS_GenerationDiscard(pGeneration);
	xrtMutexLock(pGeneration->pTimerLock);
	/* 先用 preparing 状态封住新 timer/activity，再发布全部终态字段。 */
	if ( !xrtAtomic32CompareExchange(&pGeneration->tRetired, &iExpected, 1,
	     XMEMORY_ACQ_REL, XMEMORY_ACQUIRE) ) {
		xrtMutexUnlock(pGeneration->pTimerLock);
		return;
	}
	pGeneration->iRetiredAt = XS_IdleNow();
	pGeneration->pDriverRuntime = pDriverRuntime;
	pGeneration->bFreeServer = bFreeServer;
	pGeneration->procQuiesce = procQuiesce;
	pGeneration->procFinalize = procFinalize;
	xrtAtomic32FetchAdd(&g_XS_RetiredGenerations, 1, XMEMORY_ACQ_REL);
	xrtAtomic32Store(&pGeneration->tRetired, 2, XMEMORY_RELEASE);
	bool cancel = pGeneration->pTimers && XS_GenerationRetain(pGeneration);
	xrtMutexUnlock(pGeneration->pTimerLock);
	if ( cancel ) {
		xnetworker* worker = xrtNetEngineWorker(pGeneration->pServer->Engine, XS_TIMER_AFFINITY);
		if ( !xrtNetPost(worker, &pGeneration->tCancelTimers,
		     XS_GenerationCancelTimers, pGeneration) ) XS_GenerationRelease(pGeneration);
	}
	XS_GenerationActivityRelease(pGeneration);	/* 撤销唯一的管理活动 */
}

#endif
