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
	XS_ScriptRuntime*	pScript;	/* 借用本代脚本，连接引用归还后才允许卸载 */
	xnetstream*		pTcp;		/* 与 pTls 二选一 */
	xtlsstream*		pTls;
	xatomic64		tLastActive;	/* 单调毫秒，跨 worker 原子快照 */
	xatomic32		tProxyIdle;	/* 0 busy, 1 between proxy requests, 2 draining */
	xatomic32		tApplicationIdle; /* 接管协议由应用负责心跳及空闲期限 */
} XS_ConnRecord;

typedef struct XS_ConnRegistry {
	xmutex*			pLock;
	XS_ConnRecord*		pHead;
	bool			bClosing;
	uint64			iIdleMs, iRetireMs;
	uint64			iNextSweep;
	uint32			iInterval, iRetireInterval;
	bool			bScanning;
	XS_ConnRecord*		pCursor;
	bool			(*procExpired)(XS_ConnRecord*, uint64 now, uint64* last);
	xwsstream*		(*procWsRef)(XS_ConnRecord*);
	struct XS_ConnRegistry*	pNext;
	struct XS_ConnRegistry** ppLink;
} XS_ConnRegistry;

static XS_ByteBudget g_XS_StreamBudget, g_XS_StreamBuffers;
static XS_ByteBudget g_XS_HttpBodies, g_XS_WsBudget;
static xatomic64 g_XS_StreamShortage; /* 仅用于请求回收空闲上游，不替代准入计数 */
static xmutex* g_XS_RegistryLock;
static XS_ConnRegistry* g_XS_Registries;
static XS_ConnRegistry* g_XS_Scan;	/* 主线程游标，Unit 在管理锁内修正 */

/* 进程额度由前端和上游共用。一次拒绝只请求腾出当前缺口，并发重试取
 * 最大缺口，避免一次排队把所有组的连接池清空。仅缺连接名额时用 1 表示。 */
static bool XS_StreamReserve(uint64 bytes)
{
	uint64 limit = g_XS_StreamBuffers.Limit;
	if ( limit && bytes > limit ) return false;
	if ( !g_XS_StreamBudget.Limit || XS_ByteBudgetReserve(&g_XS_StreamBudget, 1) ) {
		if ( !limit || XS_ByteBudgetReserve(&g_XS_StreamBuffers, bytes) ) return true;
		if ( g_XS_StreamBudget.Limit ) XS_ByteBudgetRelease(&g_XS_StreamBudget, 1);
	}
	uint64 available = limit ? limit - xrtAtomic64Load(&g_XS_StreamBuffers.Used, XMEMORY_RELAXED) : 0;
	uint64 need = limit && bytes > available ? bytes - available : 1;
	uint64 old = xrtAtomic64Load(&g_XS_StreamShortage, XMEMORY_RELAXED);
	while ( old < need && !xrtAtomic64CompareExchange(&g_XS_StreamShortage, &old, need,
		XMEMORY_RELAXED, XMEMORY_RELAXED) ) {}
	return false;
}

/* 自然关闭的流和准备逐出的空闲上游共同抵扣缺口。逐出只认领一次，
 * 传输终态才归还真正的连接和缓冲额度。 */
static bool XS_StreamCoverShortage(uint64 bytes)
{
	uint64 need = xrtAtomic64Load(&g_XS_StreamShortage, XMEMORY_RELAXED);
	while ( need ) {
		uint64 left = need > bytes ? need - bytes : 0;
		if ( xrtAtomic64CompareExchange(&g_XS_StreamShortage, &need, left,
			XMEMORY_RELAXED, XMEMORY_RELAXED) ) return true;
	}
	return false;
}

static void XS_StreamRefund(uint64 bytes, bool claimed)
{
	if ( !g_XS_StreamBudget.Limit && !g_XS_StreamBuffers.Limit ) return;
	if ( !claimed ) XS_StreamCoverShortage(bytes);
	if ( g_XS_StreamBuffers.Limit ) XS_ByteBudgetRelease(&g_XS_StreamBuffers, bytes);
	if ( g_XS_StreamBudget.Limit ) XS_ByteBudgetRelease(&g_XS_StreamBudget, 1);
}

static void XS_RegistryInterval(uint32* interval, uint64 ms)
{
	if ( !ms ) return;
	ms /= 4;
	if ( ms < 10 ) ms = 10;
	if ( ms > 1000 ) ms = 1000;
	if ( !*interval || ms < *interval ) *interval = (uint32)ms;
}

/* 仅在驱动完整装配后登记。锁顺序为管理链 → 单代，网络回调只取单代锁。 */
static void XS_RegistryWatch(XS_ConnRegistry* pReg,
	xwsstream* (*procWsRef)(XS_ConnRecord*))
{
	pReg->procWsRef = procWsRef;
	XS_RegistryInterval(&pReg->iInterval, pReg->iIdleMs);
	XS_RegistryInterval(&pReg->iRetireInterval, pReg->iRetireMs);
	/* 仅在旧代需要更密集的扫描时切换周期。 */
	if ( pReg->iInterval && pReg->iInterval <= pReg->iRetireInterval )
		pReg->iRetireInterval = 0;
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
		xrtAtomic32Init(&pRecord->tProxyIdle, 0);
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
		if ( pReg->pCursor == pRecord ) pReg->pCursor = pRecord->pNext;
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

/* 队列从有待发数据变为空也是一次写进度。后续空扫描不续期，
 * 若 Worker 在本轮扫描中更新了时间，保留并采用它的新值。 */
static void XS_RegistryWriteDrained(XS_ConnRecord* r, uint64 now, uint64* last, uint64* blockedSince)
{
	if ( !*blockedSince ) return;
	*blockedSince = 0;
	if ( *last && *last < now && xrtAtomic64CompareExchange(&r->tLastActive,
	     last, now, XMEMORY_RELAXED, XMEMORY_RELAXED) ) *last = now;
}

static void XS_RegistryStopAccepting(XS_ConnRegistry* pReg)
{
	if ( pReg->pLock == NULL ) return;
	xrtMutexLock(pReg->pLock);
	pReg->bClosing = true;
	xrtMutexUnlock(pReg->pLock);

	/* 停接入先于发布退役时间。周期和下一次扫描时刻由管理锁保护，
	 * 此处不持有单代锁，避免与主线程的扫描顺序相反。 */
	if ( pReg->iRetireInterval ) {
		xrtMutexLock(g_XS_RegistryLock);
		pReg->iInterval = pReg->iRetireInterval;
		pReg->iNextSweep = 0;
		xrtMutexUnlock(g_XS_RegistryLock);
	}
}

typedef enum { XS_SWEEP_IDLE, XS_SWEEP_CLOSE, XS_SWEEP_ABORT } XS_SweepMode;

static XS_SweepMode XS_RegistryDue(XS_ConnRegistry* p, XS_ConnRecord* r, uint64 now)
{
	/* 正常关闭仍可能等待发送或 TLS 应答。继续检查其他期限，
	 * 避免退役时给已经排空中的连接重新计算宽限期。 */
	XS_SweepMode due = XS_SWEEP_IDLE;
	XS_ServerGeneration* gen = r->pGeneration;
	if ( gen && xrtAtomic32Load(&gen->tRetired, XMEMORY_ACQUIRE) == 2 ) {
		uint64 age = now >= gen->iRetiredAt ? now - gen->iRetiredAt : 0;
		if ( p->iRetireMs && age >= p->iRetireMs ) {
			if ( age - p->iRetireMs >= XS_STREAM_DRAIN_MS ) return XS_SWEEP_ABORT;
			due = XS_SWEEP_CLOSE;
		}
		/* 只有反代响应完成后才与下一个请求争用。普通连接不写入状态，
		 * 读到空闲后仍须确认 Worker 没有先取走这个请求边界。 */
		uint32 phase = xrtAtomic32Load(&r->tProxyIdle, XMEMORY_ACQUIRE);
		if ( (phase == 1 && xrtAtomic32CompareExchange(&r->tProxyIdle, &phase, 2,
		     XMEMORY_ACQ_REL, XMEMORY_ACQUIRE)) || phase == 2 ) {
			if ( age >= XS_STREAM_DRAIN_MS ) return XS_SWEEP_ABORT;
			due = XS_SWEEP_CLOSE;
		}
	}
	if ( xrtAtomic32Load(&r->tApplicationIdle, XMEMORY_ACQUIRE) ) return due;
	/* 协议可用传输进度补充本轮的活动时间。队列排空时按快照更新，供下一轮使用。 */
	uint64 last = p->iIdleMs ? xrtAtomic64Load(&r->tLastActive, XMEMORY_RELAXED) : 0;
	bool expired = p->procExpired && p->procExpired(r, now, &last);
	if ( !expired ) {
		if ( !p->iIdleMs ) return due;
		if ( !last ) {
			(void)xrtAtomic64CompareExchange(&r->tLastActive, &last, now, XMEMORY_RELAXED, XMEMORY_RELAXED);
			return due;
		}
		if ( now <= last || now - last <= p->iIdleMs ) return due;
		/* 扫描期间 Worker 可能已续期。新活动只撤销空闲超时，保留退役决定。 */
		if ( xrtAtomic64Load(&r->tLastActive, XMEMORY_RELAXED) > last ) return due;
	}
	/* 协议检查期间接管完成后，超时也已转交应用。 */
	if ( xrtAtomic32Load(&r->tApplicationIdle, XMEMORY_ACQUIRE) ) return due;
	return expired || now - last - p->iIdleMs >= XS_STREAM_DRAIN_MS ? XS_SWEEP_ABORT : XS_SWEEP_CLOSE;
}

/* 只由主线程扫描。每批最多检查 128 条、带出 32 个独立强引用。
 * 解锁后不访问代或记录，避免向 worker 投递以及终态回调阻塞登记/摘表。 */
static uint32 XS_RegistryPoll(XS_SweepMode mode)
{
	struct Target { xwsstream* ws; xtlsstream* tls; xnetstream* tcp; bool abort; } batch[32];
	uint64 now = XS_IdleNow();
	uint32 wait = 100;

	if ( !g_XS_RegistryLock ) return wait;
	xrtMutexLock(g_XS_RegistryLock);
	g_XS_Scan = g_XS_Registries;
	while ( g_XS_Scan ) {
		XS_ConnRegistry* p = g_XS_Scan;
		unsigned n = 0;
		if ( mode == XS_SWEEP_IDLE && !p->bScanning ) {
			g_XS_Scan = p->pNext;
			/* 服务可能在主线程休眠中退役。保留唤醒上限，尚未退役时
			 * 不为退役期限或反代连接的排空单独遍历连接表。 */
			if ( p->iRetireInterval && p->iRetireInterval < wait ) wait = p->iRetireInterval;
			if ( !p->iInterval || !now ) continue;
			if ( p->iNextSweep > now ) {
				uint64 left = p->iNextSweep - now;
				if ( left < wait ) wait = (uint32)left;
				continue;
			}
			p->iNextSweep = now + p->iInterval;
			if ( p->iInterval < wait ) wait = p->iInterval;
		}
		xrtMutexLock(p->pLock);
		if ( mode != XS_SWEEP_IDLE ) p->bClosing = true;
		if ( !p->bScanning ) p->pCursor = p->pHead;
		for ( unsigned i = 0; i < 128 && n < 32 && p->pCursor; ++i ) {
			XS_ConnRecord* r = p->pCursor;
			p->pCursor = r->pNext;
			XS_SweepMode due = mode == XS_SWEEP_IDLE ? XS_RegistryDue(p, r, now) : mode;
			if ( due == XS_SWEEP_IDLE ) continue;
			/* 登记锁保护传输句柄。仅跳过已经开始排空的正常关闭。
			 * Worker 尚未开始关闭时仍可重试，到期中止和 WS 始终继续。 */
			if ( due == XS_SWEEP_CLOSE && !p->procWsRef ) {
				if ( r->pTcp && xrtNetStreamState(r->pTcp) == XNET_STREAM_CLOSING ) continue;
				if ( r->pTls && xrtTlsStreamState(r->pTls) == XTLS_STREAM_CLOSING ) continue;
			}
			struct Target* t = &batch[n++];
			t->abort = due == XS_SWEEP_ABORT || p->procWsRef != NULL;
			t->ws = p->procWsRef ? p->procWsRef(r) : NULL;
			t->tls = !t->ws && r->pTls ? xrtTlsStreamRef(r->pTls) : NULL;
			t->tcp = !t->ws && r->pTcp ? xrtNetStreamRef(r->pTcp) : NULL;
		}
		p->bScanning = p->pCursor != NULL;
		g_XS_Scan = p->bScanning ? p : p->pNext;
		xrtMutexUnlock(p->pLock);
		xrtMutexUnlock(g_XS_RegistryLock);
		for ( unsigned i = 0; i < n; ++i ) {
			struct Target* t = &batch[i];
			if ( t->ws ) {
				(void)xrtWsStreamAbort(t->ws);
				xrtWsStreamDestroy(t->ws);
			} else if ( t->tls ) {
				if ( t->abort ) (void)xrtTlsStreamAbort(t->tls);
				else (void)xrtTlsStreamClose(t->tls);
				xrtTlsStreamDestroy(t->tls);
			} else if ( t->tcp ) {
				if ( t->abort ) (void)xrtNetStreamAbort(t->tcp);
				else (void)xrtNetStreamClose(t->tcp);
				xrtNetStreamDestroy(t->tcp);
			}
		}
		xrtMutexLock(g_XS_RegistryLock);
	}
	xrtMutexUnlock(g_XS_RegistryLock);
	return wait;
}

/* 停机期间不再有新登记。慢读端可能永远不排空发送队列，宽限后只中止传输；
 * Close 终态、脚本引用、外借 lease 和引擎仍按原协议等待。 */
static void XS_RegistryDrain(void)
{
	uint64 start = XS_IdleNow();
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
		uint64 now = XS_IdleNow();
		if ( start && now >= start && now - start > XS_STREAM_DRAIN_MS - iLeft )
			iLeft = now - start >= XS_STREAM_DRAIN_MS ? 0 : XS_STREAM_DRAIN_MS - (uint32)(now - start);
	}
	printf("[xs] stream drain deadline reached, aborting pending transports\n");
	(void)XS_RegistryPoll(XS_SWEEP_ABORT);
}

static void XS_RegistryUnit(XS_ConnRegistry* pReg)
{
	xrtMutexLock(g_XS_RegistryLock);
	if ( g_XS_Scan == pReg ) g_XS_Scan = pReg->pNext;
	if ( pReg->ppLink != NULL ) {
		*pReg->ppLink = pReg->pNext;
		if ( pReg->pNext != NULL ) pReg->pNext->ppLink = pReg->ppLink;
	}
	xrtMutexUnlock(g_XS_RegistryLock);
	if ( pReg->pLock != NULL ) xrtMutexDestroy(pReg->pLock);
}

#endif
