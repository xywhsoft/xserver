#ifndef XS_RUNTIME_REGISTRY_H
#define XS_RUNTIME_REGISTRY_H

/* HTTP/TCP/WS 连接按代登记。管理链只借用 registry，Unit 摘表后才能释放。
 * 主线程负责 idle 与停机，换代只停止接入；终态仍由各协议 Close 回调记账。 */
#include <stdio.h>

#include "../sdk/xsbase.h"
#include "generation.h"
#include "byte_budget.h"

typedef struct XS_ScriptRuntime XS_ScriptRuntime;

typedef struct XS_ConnRecord {
	struct XS_ConnRecord*	pNext;
	struct XS_ConnRecord**	ppLink;		/* 指向引用自己的头指针或前驱 next */
	volatile int32		iReferences;	/* 连接所有权 1 + 正在执行的协议回调 */
	XS_HostInfo*		pHost;
	struct XS_ConnRegistry*	pRegistry;
	XS_ServerGeneration*	pGeneration;
	XS_ScriptRuntime*	pScript;
	xnetstream*		pTcp;		/* 与 pTls 二选一 */
	xtlsstream*		pTls;
	xatomic64		tLastActive;	/* 单调毫秒，跨 worker 原子快照 */
	xatomic32		tApplicationIdle; /* 接管协议由应用负责心跳及空闲期限 */
} XS_ConnRecord;

typedef struct XS_ConnRegistry {
	xmutex*			pLock;
	XS_ConnRecord*		pHead;
	bool			bClosing;
	uint64			iIdleMs;
	uint64			iNextSweep;
	void			(*procClose)(XS_ConnRecord*);
	struct XS_ConnRegistry*	pNext;
	struct XS_ConnRegistry** ppLink;
} XS_ConnRegistry;

static XS_ByteBudget g_XS_StreamBudget;
static XS_ByteBudget g_XS_WsBudget;
static xmutex* g_XS_RegistryLock;
static XS_ConnRegistry* g_XS_Registries;

static uint64 XS_IdleNow(void)
{
	double t = xrtTimer();
	return t > 0 ? (uint64)(t * 1000.0) : 0;
}

/* 仅在驱动完整装配后登记。锁顺序为管理链 → 单代，网络回调只取单代锁。 */
static void XS_RegistryWatch(XS_ConnRegistry* pReg,
	void (*procClose)(XS_ConnRecord*))
{
	pReg->procClose = procClose;
	xrtMutexLock(g_XS_RegistryLock);
	pReg->ppLink = &g_XS_Registries;
	pReg->pNext = g_XS_Registries;
	if ( pReg->pNext != NULL ) pReg->pNext->ppLink = &pReg->pNext;
	g_XS_Registries = pReg;
	xrtMutexUnlock(g_XS_RegistryLock);
}

static bool XS_RegistryInit(XS_ConnRegistry* pReg)
{
	memset(pReg, 0, sizeof(*pReg));
	pReg->pLock = xrtMutexCreate();
	return pReg->pLock != NULL;
}

static bool XS_RegistryAdd(XS_ConnRegistry* pReg, XS_ConnRecord* pRecord)
{
	bool bAdded = false;

	if ( pReg == NULL || pReg->pLock == NULL || pRecord == NULL ) return false;
	xrtMutexLock(pReg->pLock);
	if ( !pReg->bClosing ) {
		xrtAtomic64Init(&pRecord->tLastActive, pReg->iIdleMs ? XS_IdleNow() : 0);
		xrtAtomic32Init(&pRecord->tApplicationIdle, 0);
		pRecord->pRegistry = pReg;
		pRecord->pNext = pReg->pHead;
		pRecord->ppLink = &pReg->pHead;
		if ( pRecord->pNext != NULL ) pRecord->pNext->ppLink = &pRecord->pNext;
		pReg->pHead = pRecord;
		bAdded = true;
	}
	xrtMutexUnlock(pReg->pLock);
	return bAdded;
}

static void XS_RegistryRemove(XS_ConnRegistry* pReg, XS_ConnRecord* pRecord)
{
	if ( pReg == NULL || pReg->pLock == NULL || pRecord == NULL ) return;
	xrtMutexLock(pReg->pLock);
	if ( pRecord->pRegistry == pReg && pRecord->ppLink != NULL ) {
		*pRecord->ppLink = pRecord->pNext;
		if ( pRecord->pNext != NULL ) pRecord->pNext->ppLink = pRecord->ppLink;
		pRecord->ppLink = NULL;
		pRecord->pNext = NULL;
	}
	xrtMutexUnlock(pReg->pLock);
}

static void XS_RegistryTouch(XS_ConnRecord* pRecord)
{
	if ( !pRecord->pRegistry->iIdleMs ) return;
	uint64 tNow = XS_IdleNow();
	if ( tNow ) xrtAtomic64Store(&pRecord->tLastActive, tNow, XMEMORY_RELAXED);
}

static void XS_RegistryStopAccepting(XS_ConnRegistry* pReg)
{
	if ( pReg->pLock == NULL ) return;
	xrtMutexLock(pReg->pLock);
	pReg->bClosing = true;
	xrtMutexUnlock(pReg->pLock);
}

/* 只从主线程调用。跨线程 Close/Abort 投递到所属 worker，锁内保持句柄有效。
 * 接管连接的 idle 由应用负责，停机仍由宿主统一收口。 */
typedef enum { XS_SWEEP_IDLE, XS_SWEEP_CLOSE, XS_SWEEP_ABORT } XS_SweepMode;

static uint32 XS_RegistryPoll(XS_SweepMode eMode)
{
	bool bShutdown = eMode != XS_SWEEP_IDLE;
	uint64 tNow = XS_IdleNow();
	uint32 iWait = 100;

	if ( g_XS_RegistryLock == NULL ) return iWait;
	xrtMutexLock(g_XS_RegistryLock);
	for ( XS_ConnRegistry* p = g_XS_Registries; p != NULL; p = p->pNext ) {
		if ( !bShutdown ) {
			if ( p->iIdleMs == 0 || tNow == 0 ) continue;
			if ( p->iNextSweep > tNow ) {
				uint64 iLeft = p->iNextSweep - tNow;
				if ( iLeft < iWait ) iWait = (uint32)iLeft;
				continue;
			}
			uint64 iInterval = p->iIdleMs / 2;
			if ( iInterval < 10 ) iInterval = 10;
			if ( iInterval > 1000 ) iInterval = 1000;
			p->iNextSweep = tNow + iInterval;
			if ( iInterval < iWait ) iWait = (uint32)iInterval;
		}
		xrtMutexLock(p->pLock);
		if ( bShutdown ) p->bClosing = true;
		for ( XS_ConnRecord* r = p->pHead; r != NULL; r = r->pNext ) {
			bool bAbort = eMode == XS_SWEEP_ABORT;
			if ( !bShutdown ) {
				uint64 tLast = xrtAtomic64Load(&r->tLastActive, XMEMORY_RELAXED);
				if ( !tLast ) {
					(void)xrtAtomic64CompareExchange(&r->tLastActive, &tLast, tNow, XMEMORY_RELAXED, XMEMORY_RELAXED);
					continue;
				}
				if ( tNow <= tLast || tNow - tLast <= p->iIdleMs ||
				     xrtAtomic32Load(&r->tApplicationIdle, XMEMORY_ACQUIRE) ) continue;
				bAbort = tNow - tLast - p->iIdleMs >= XS_STREAM_DRAIN_MS;
			}
			if ( p->procClose != NULL ) p->procClose(r);
			else if ( bAbort && r->pTcp ) (void)xrtNetStreamAbort(r->pTcp);
			else if ( bAbort && r->pTls ) (void)xrtTlsStreamAbort(r->pTls);
			else if ( r->pTcp != NULL ) (void)xrtNetStreamClose(r->pTcp);
			else if ( r->pTls != NULL ) (void)xrtTlsStreamClose(r->pTls);
		}
		xrtMutexUnlock(p->pLock);
	}
	xrtMutexUnlock(g_XS_RegistryLock);
	return iWait;
}

/* 停机期间不再有新登记。慢读端可能永远不排空发送队列，宽限后只中止传输；
 * Close 终态、脚本引用、外借 lease 和引擎仍按原协议等待。 */
static void XS_RegistryDrain(void)
{
	uint32 iLeft = XS_STREAM_DRAIN_MS;
	for ( ;; ) {
		bool bPending = false;
		xrtMutexLock(g_XS_RegistryLock);
		for ( XS_ConnRegistry* p = g_XS_Registries; p && !bPending; p = p->pNext ) {
			xrtMutexLock(p->pLock);
			bPending = p->pHead != NULL;
			xrtMutexUnlock(p->pLock);
		}
		xrtMutexUnlock(g_XS_RegistryLock);
		if ( !bPending ) return;
		if ( !iLeft ) break;
		uint32 iSleep = iLeft > 50 ? 50 : iLeft;
		xrtSleep(iSleep);
		iLeft -= iSleep;
	}
	printf("[xs] stream drain deadline reached, aborting pending transports\n");
	(void)XS_RegistryPoll(XS_SWEEP_ABORT);
}

static void XS_RegistryUnit(XS_ConnRegistry* pReg)
{
	xrtMutexLock(g_XS_RegistryLock);
	if ( pReg->ppLink != NULL ) {
		*pReg->ppLink = pReg->pNext;
		if ( pReg->pNext != NULL ) pReg->pNext->ppLink = pReg->ppLink;
	}
	xrtMutexUnlock(g_XS_RegistryLock);
	if ( pReg->pLock != NULL ) xrtMutexDestroy(pReg->pLock);
}

#endif
