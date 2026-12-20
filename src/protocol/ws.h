#ifndef XS_PROTOCOL_WS_H
#define XS_PROTOCOL_WS_H

/*
 * xs3 WebSocket 驱动（设计 §6.2）
 * ws 建监听（含 wss），HTTP 升级移交范式：
 *   XS_HttpParseHead → xrtWsUpgradeRequestCheck → 101（ResponseWrite）
 *   → 消费请求头 → xrtWsStreamAttach(prefix=0) → 脚本 Ws* 回调
 * 消息按整条投递（MessageBegin/Data/End 累积，上限 ws_message_limit）。
 * 连接生命周期由 xs 持有（Close 时 WsStreamDestroy）。
 */

#include <stdio.h>
#include <string.h>

#include "../sdk/xsbase.h"
#include "../core/config.h"
#include "../core/engine.h"
#include "../core/tls.h"
#include "../runtime/vhost.h"
#include "../script/script.h"
#include "http.h"
#include "../runtime/byte_budget.h"

#define XS_WS_MAX_FIELDS		16
#define XS_WS_MESSAGE_RETAIN_LIMIT	(256 * 1024)

/* 分片可逐级借用缓冲。各档独立交接，仍共享每个 Worker 的保留上限。 */
#define XS_WS_CACHE_SLOTS 4
typedef struct XS_WsCacheSlot {
	unsigned char*	data;
	xatomic32	capacity;	/* 0 空闲槽，1..256 KiB 已发布，UINT32_MAX 正在取走 */
} XS_WsCacheSlot;

typedef struct XS_WsCache {
	XS_WsCacheSlot slots[XS_WS_CACHE_SLOTS];
	/* 上一行的最后一个热字段和下一行的首字段至少相隔一个缓存行。 */
	uint8 reserved[XRT_QUEUE_CACHE_SPAN - sizeof(xatomic32)];
} XS_WsCache;

_Static_assert(sizeof(XS_WsCache) - offsetof(XS_WsCache, slots[XS_WS_CACHE_SLOTS-1].capacity) >= XRT_QUEUE_CACHE_SPAN,
	"WS worker cache slots must not share a cache line");

static unsigned XS_WsCacheIndex(size_t capacity)
{
	return capacity <= 1024 ? 0 : capacity <= 2048 ? 1 : capacity <= 4096 ? 2 : 3;
}

typedef struct XS_WsRuntime {
	XS_ServerInfo*		pServer;
	bool			bTls;
	XS_ListenerSlot*	pListenerSlot;
	XS_TlsTable		tTls;
	xhttp1limits		tLimits;
	size_t			iReceiveLimit;	/* 握手期线路硬边界，防止 ReadLimit 满后永久 MORE */
	str			sProtocol;	/* ws_protocol 旋钮（可空） */
	uint64			iMessageLimit;	/* effective limit shared with the native stream */
	XS_ByteBudget		tMessageBudget;
	XS_WsCache*		pCaches;
	uint32			iCacheCount;
	size_t			iCacheLimit;
	XS_ConnRegistry		tRegistry;
	XS_ServerGeneration*	pGeneration;
} XS_WsRuntime;

typedef struct XS_WsConn {
	XS_ConnRecord		tReg;	/* 首成员，供注册表关闭回调使用 */
	XS_WsRuntime*		pRuntime;
	xwsstream*		pWs;
	/* 升级后请求头不再使用，原字段表存放短消息，不增加每连接常驻空间。 */
	union {
		struct {
			xhttp1head	head;
			xhttpfield	fields[XS_WS_MAX_FIELDS];
		} handshake;
		struct {
			size_t		limit;
			size_t		firstTarget;
			unsigned char	bytes[XS_WS_MAX_FIELDS * sizeof(xhttpfield)];
		} message;
	};
	/* 消息累积器 */
	XS_WsCache*		pCache;
	unsigned char*		pMsg;
	union {
		size_t		iHeadChecked;	/* 升级前已检查的请求头字节数 */
		size_t		iMsgSize;	/* 升级后由 MessageBegin 重新置零 */
	};
	size_t			iMsgCap;
	uint8			iMsgOpcode;
	bool			bUpgradeStarted;
	bool			bHandshakeDone;
	bool			bSkipMessage;
} XS_WsConn;

static xwsstream* XS_WsRef(XS_ConnRecord* pRecord)
{
	xwsstream* ws = ((XS_WsConn*)pRecord)->pWs;
	return ws ? xrtWsStreamRef(ws) : NULL;
}

/* 保留缓冲计入单代额度，所有缓存合计至少留出一条最大消息的空间。
 * 启用跨代总预算时不缓存，避免空闲代阻止其他服务接收消息。 */
static void XS_WsCacheInit(XS_WsRuntime* rt)
{
	if ( g_XS_WsBudget.Limit ) return;
	uint32 n = xrtNetEngineWorkerCount(rt->pServer->Engine);
	if ( !n ) return;
	uint64 limit = (rt->tMessageBudget.Limit - rt->iMessageLimit) / n;
	/* 缓存只接收放不进内联区的消息。 */
	size_t inlineSize = sizeof(((XS_WsConn*)0)->message.bytes);
	if ( limit <= inlineSize || rt->iMessageLimit <= inlineSize ) return;
	rt->pCaches = xrtCalloc(n, sizeof(*rt->pCaches));
	if ( !rt->pCaches ) return;
	for ( uint32 i = 0; i < n; ++i )
		for ( unsigned j = 0; j < XS_WS_CACHE_SLOTS; ++j )
			xrtAtomic32Init(&rt->pCaches[i].slots[j].capacity, 0);
	rt->iCacheCount = n;
	rt->iCacheLimit = limit > XS_WS_MESSAGE_RETAIN_LIMIT ? XS_WS_MESSAGE_RETAIN_LIMIT : (size_t)limit;
}

static bool XS_WsConnRetain(XS_WsConn* pConn)
{
	return pConn != NULL && xrtRefRetain(&pConn->tReg.iReferences) > 0;
}

static void XS_WsRelease(XS_WsRuntime* pRuntime, size_t iBytes)
{
	(void)XS_ByteBudgetRelease(&pRuntime->tMessageBudget, iBytes);
	if ( g_XS_WsBudget.Limit ) (void)XS_ByteBudgetRelease(&g_XS_WsBudget, iBytes);
}

/* 只有所属 Worker 发布缓冲。读者独占槽位后才读取指针，取出前禁止重新发布。
 * 跨线程回收和本地复用竞争同一个槽位，失败时不等待。 */
static unsigned char* XS_WsTakeCache(XS_WsCacheSlot* cache, size_t minimum, size_t limit, size_t* capacity)
{
	uint32 cap = xrtAtomic32Load(&cache->capacity, XMEMORY_RELAXED);
	if ( cap < minimum || cap > limit || cap == UINT32_MAX || !xrtAtomic32CompareExchange(&cache->capacity,
	     &cap, UINT32_MAX, XMEMORY_ACQUIRE, XMEMORY_RELAXED) ) return NULL;
	unsigned char* data = cache->data;
	cache->data = NULL;
	*capacity = cap;
	xrtAtomic32Store(&cache->capacity, 0, XMEMORY_RELEASE);
	return data;
}

static bool XS_WsClearCache(XS_WsRuntime* rt, XS_WsCacheSlot* cache)
{
	size_t capacity;
	unsigned char* data = XS_WsTakeCache(cache, 1, SIZE_MAX, &capacity);
	if ( !data ) return false;
	xrtFree(data);
	XS_WsRelease(rt, capacity);
	return true;
}

/* 额度不足时从大到小归还，每回收一块就重试。 */
static uint64 XS_WsReclaim(XS_WsRuntime* rt, XS_WsCache* cache, size_t minimum, size_t preferred)
{
	for ( unsigned i = XS_WS_CACHE_SLOTS; i > 0; --i ) {
		if ( !XS_WsClearCache(rt, &cache->slots[i-1]) ) continue;
		uint64 granted = XS_ByteBudgetReserveRange(&rt->tMessageBudget, minimum, preferred);
		if ( granted ) return granted;
	}
	return 0;
}

/* 两层额度都只要求能容纳当前消息。进程额度较小时退回单代多预留的部分。 */
static size_t XS_WsReserve(XS_WsConn* c, size_t iMinimum, size_t iPreferred)
{
	XS_WsRuntime* rt = c->pRuntime;
	XS_ByteBudget* service = &rt->tMessageBudget;
	uint64 granted = XS_ByteBudgetReserveRange(service, iMinimum, iPreferred);
	/* 只在额度不足时回收，优先归还本地空闲块，够用即停。 */
	if ( !granted && c->pCache ) {
		granted = XS_WsReclaim(rt, c->pCache, iMinimum, iPreferred);
		for ( uint32 i = 0; !granted && i < rt->iCacheCount; ++i ) {
			XS_WsCache* cache = &rt->pCaches[i];
			if ( cache != c->pCache ) granted = XS_WsReclaim(rt, cache, iMinimum, iPreferred);
		}
	}
	if ( !granted || !g_XS_WsBudget.Limit ) return (size_t)granted;
	uint64 shared = XS_ByteBudgetReserveRange(&g_XS_WsBudget, iMinimum, granted);
	if ( shared < granted ) (void)XS_ByteBudgetRelease(service, granted - shared);
	return (size_t)shared;
}

static void XS_WsMessageFree(XS_WsConn* pConn)
{
	if ( !pConn->iMsgCap ) return;
	if ( pConn->pMsg != pConn->message.bytes ) xrtFree(pConn->pMsg);
	XS_WsRelease(pConn->pRuntime, pConn->iMsgCap);
	pConn->pMsg = NULL;
	pConn->iMsgCap = 0;
	pConn->iMsgSize = 0;
}

/* 只有所属 Worker 增加保留容量，其他线程只能取走。正在取走的槽按占满处理。 */
static bool XS_WsKeepBuffer(XS_WsConn* c)
{
	XS_WsCache* cache = c->pCache;
	if ( !cache || c->iMsgCap > c->pRuntime->iCacheLimit ) return false;
	unsigned index = XS_WsCacheIndex(c->iMsgCap);
	XS_WsCacheSlot* slot = &cache->slots[index];
	uint32 existing = xrtAtomic32Load(&slot->capacity, XMEMORY_ACQUIRE);
	if ( existing >= c->iMsgCap ) return false;
	size_t left = c->pRuntime->iCacheLimit - c->iMsgCap;
	for ( unsigned i = 0; i < XS_WS_CACHE_SLOTS; ++i ) {
		if ( i == index ) continue;
		uint32 cap = xrtAtomic32Load(&cache->slots[i].capacity, XMEMORY_RELAXED);
		if ( cap > left ) return false;
		left -= cap;
	}
	/* 同档短块会让后续较长消息每次重新分配。确认放得下后再替换，
	 * 若其他 Worker 已在回收旧块，本次直接释放新块。 */
	if ( existing && !XS_WsClearCache(c->pRuntime, slot) ) return false;
	slot->data = c->pMsg;
	xrtAtomic32Store(&slot->capacity, (uint32)c->iMsgCap, XMEMORY_RELEASE);
	return true;
}

/* 消息投递完毕或前缀已迁入更大的缓冲。扩容时还要保留 iMsgSize。 */
static void XS_WsRecycleBuffer(XS_WsConn* c)
{
	if ( c->pMsg != c->message.bytes ) {
		if ( XS_WsKeepBuffer(c) ) return;
		xrtFree(c->pMsg);
	}
	XS_WsRelease(c->pRuntime, c->iMsgCap);
}

static void XS_WsReturnMessage(XS_WsConn* c)
{
	if ( c->iMsgCap ) XS_WsRecycleBuffer(c);
	c->pMsg = NULL;
	c->iMsgCap = 0;
	c->iMsgSize = 0;
}

static void XS_WsConnRelease(XS_WsConn* pConn)
{
	if ( !pConn || xrtRefRelease(&pConn->tReg.iReferences) != 0 ) return;
	XS_WsMessageFree(pConn);
	XS_StreamFree(&pConn->tReg);
}

static bool XS_WsNetCallbackEnter(XS_WsConn* pConn, xnetstream* pStream)
{
	if ( !XS_WsConnRetain(pConn) ) return false;
	if ( xrtNetStreamRef(pStream) != NULL ) return true;
	XS_WsConnRelease(pConn);
	return false;
}

static void XS_WsNetCallbackLeave(XS_WsConn* pConn, xnetstream* pStream)
{
	xrtNetStreamDestroy(pStream);
	XS_WsConnRelease(pConn);
}

static bool XS_WsTlsCallbackEnter(XS_WsConn* pConn, xtlsstream* pStream)
{
	if ( !XS_WsConnRetain(pConn) ) return false;
	if ( xrtTlsStreamRef(pStream) != NULL ) return true;
	XS_WsConnRelease(pConn);
	return false;
}

static void XS_WsTlsCallbackLeave(XS_WsConn* pConn, xtlsstream* pStream)
{
	xrtTlsStreamDestroy(pStream);
	XS_WsConnRelease(pConn);
}

static bool XS_WsStreamCallbackEnter(XS_WsConn* pConn, xwsstream* pStream)
{
	if ( !XS_WsConnRetain(pConn) ) return false;
	if ( xrtWsStreamRef(pStream) != NULL ) return true;
	XS_WsConnRelease(pConn);
	return false;
}

static void XS_WsStreamCallbackLeave(XS_WsConn* pConn, xwsstream* pStream)
{
	xrtWsStreamDestroy(pStream);
	XS_WsConnRelease(pConn);
}

/* ============================================================
 * 握手：HTTP 请求 → 101 → Attach
 * ============================================================ */

static bool XS_WsSendRaw(XS_WsConn* pConn, const void* pData, size_t iSize)
{
	size_t iWritten = 0;

	if ( pConn->tReg.pTls != NULL ) {
		return xrtTlsStreamSend(pConn->tReg.pTls, pData, iSize, &iWritten) == XTLS_OK &&
		       iWritten == iSize;
	}
	return xrtNetStreamSend(pConn->tReg.pTcp, pData, iSize) == XNET_RESULT_OK;
}

static void XS_WsReject(XS_WsConn* pConn, uint16 iStatus)
{
	char arrHead[512];
	xhttpfield arrFields[1];
	size_t iSize = 0;
	xhttpversion eVersion = pConn->handshake.head.Version == XHTTP_VERSION_1_0 ?
		XHTTP_VERSION_1_0 : XHTTP_VERSION_1_1;

	arrFields[0].Name = XRT_STR_LITERAL("Content-Length");
	arrFields[0].Value = XRT_STR_LITERAL("0");
	if ( xrtHttp1ResponseWrite(eVersion, iStatus, xrtHttpStatusText(iStatus),
		arrFields, 1, arrHead, sizeof(arrHead), &iSize) ) {
		(void)XS_WsSendRaw(pConn, arrHead, iSize);
	}
	if ( pConn->tReg.pTls != NULL ) {
		(void)xrtTlsStreamClose(pConn->tReg.pTls);
	} else {
		(void)xrtNetStreamClose(pConn->tReg.pTcp);
	}
}

static bool XS_WsConsumeHandshake(XS_WsConn* pConn)
{
	if ( pConn->tReg.pTls != NULL ) {
		return xrtTlsStreamConsume(pConn->tReg.pTls, pConn->handshake.head.Bytes);
	}
	return xrtNetStreamConsume(pConn->tReg.pTcp, pConn->handshake.head.Bytes) ==
		pConn->handshake.head.Bytes;
}

static const xwsstreamevents g_XS_WsStreamEvents;	/* 前向声明（定义在事件段） */

static void XS_WsAttach(XS_WsConn* pConn, const xwsupgrade* pUpgrade, const char* pHead, size_t iSize);

/* 请求和协商结果仍借用接收缓冲，先写好 101，再移交传输。 */
static void XS_WsUpgrade(XS_WsConn* pConn)
{
	XS_WsRuntime* pRuntime = pConn->pRuntime;
	XS_HostInfo* pHost = NULL;
	XS_ScriptRuntime* pScript = NULL;
	XS_VHostResult eRoute;
	xwsupgradeserverconfig tSrvCfg;
	xwsupgrade tUpgrade;
	xhttpfield arrFields[XWS_UPGRADE_RESPONSE_FIELDS_MAX];
	size_t iCount = 0;
	char arrHead[512];
	char* pHead = arrHead;
	size_t iCapacity = sizeof(arrHead);
	size_t iSize = 0;
	xstrview reason = XRT_STR_LITERAL("Switching Protocols");

	memset(&tSrvCfg, 0, sizeof(tSrvCfg));
	if ( pRuntime->sProtocol != NULL ) {
		tSrvCfg.Protocols = xrtStrView(pRuntime->sProtocol);
	}
	if ( !xrtWsUpgradeRequestCheck(&pConn->handshake.head, &tSrvCfg, &tUpgrade) ) {
		XS_WsReject(pConn, 400);
		return;
	}
	eRoute = XS_VHostRouteHead(&pRuntime->pGeneration->tVHosts, &pConn->handshake.head, true, &pHost, NULL, NULL);
	if ( eRoute != XS_VHOST_FOUND ) {
		XS_WsReject(pConn, eRoute == XS_VHOST_BAD_REQUEST ? 400 : 404);
		return;
	}
	pScript = XS_ScriptAcquireHost(pHost);
	if ( pScript == NULL ||
	     (pScript->procWsText == NULL && pScript->procWsBinary == NULL) ) {
		XS_ScriptRelease(pScript);
		XS_WsReject(pConn, 503);
		return;
	}
	/* upgrade 是 WS 连接的唯一路由点；此后 host+脚本一直固定到 Close。 */
	pConn->tReg.pHost = pHost;
	pConn->tReg.pScript = pScript;
	if ( !xrtWsUpgradeResponseFields(xrtStrViewN(tUpgrade.Accept, strlen(tUpgrade.Accept)),
		tUpgrade.Protocol, xrtStrViewN(tUpgrade.Extensions, tUpgrade.ExtensionSize),
		arrFields, XWS_UPGRADE_RESPONSE_FIELDS_MAX, &iCount) ) {
		XS_WsReject(pConn, 500);
		return;
	}
	/* 常规握手直接写入栈缓冲。协商出可变长度的字段时先量出完整响应，
	 * 仅长响应临时分配，长度受请求头字段上限约束。 */
	if ( tUpgrade.Protocol.Size || tUpgrade.ExtensionSize ) {
		if ( !xrtHttp1ResponseWrite(XHTTP_VERSION_1_1, 101, reason,
			arrFields, iCount, NULL, 0, &iSize) ) {
			XS_WsReject(pConn, 500);
			return;
		}
		if ( iSize > iCapacity ) {
			iCapacity = iSize;
			pHead = xrtMalloc(iCapacity);
			if ( !pHead ) {
				XS_WsReject(pConn, 500);
				return;
			}
		}
	}
	if ( xrtHttp1ResponseWrite(XHTTP_VERSION_1_1, 101, reason, arrFields, iCount,
		pHead, iCapacity, &iSize) ) {
		XS_WsAttach(pConn, &tUpgrade, pHead, iSize);
	} else {
		XS_WsReject(pConn, 500);
	}
	if ( pHead != arrHead ) xrtFree(pHead);
}

/* 无论移交成功与否，调用方都负责释放临时响应缓冲。 */
static void XS_WsAttach(XS_WsConn* pConn, const xwsupgrade* pUpgrade, const char* pHead, size_t iSize)
{
	XS_WsRuntime* pRuntime = pConn->pRuntime;
	xwsstreamconfig tStreamCfg;
	xwsstream* pWs;
	xwsstream* pWsGuard;

	xrtWsStreamConfigInit(&tStreamCfg);
	if ( !xrtWsUpgradeStreamConfig(&tStreamCfg, XWS_ROLE_SERVER, pUpgrade) ) {
		XS_WsReject(pConn, 500);
		return;
	}
	if ( pRuntime->iMessageLimit > 0 ) {
		tStreamCfg.MessageLimit = pRuntime->iMessageLimit;
	}
	/* 先消费 HTTP 前缀，再以 prefix=0 移交。这使 Attach 失败不会留下
	 * 已换事件却无 Close 回调的半接管传输。 */
	if ( !XS_WsConsumeHandshake(pConn) ) {
		XS_WsReject(pConn, 500);
		return;
	}
	if ( pConn->tReg.pTls != NULL ) {
		pWs = xrtWsStreamAttachTls(pConn->tReg.pTls, 0,
			&tStreamCfg, &g_XS_WsStreamEvents, pConn);
	} else {
		pWs = xrtWsStreamAttach(pConn->tReg.pTcp, 0,
			&tStreamCfg, &g_XS_WsStreamEvents, pConn);
	}
	if ( pWs == NULL ) {
		XS_WsReject(pConn, 500);
		return;
	}
	xrtMutexLock(pRuntime->tRegistry.pLock);
	pConn->pWs = pWs;
	pConn->bHandshakeDone = true;
	xrtMutexUnlock(pRuntime->tRegistry.pLock);
	pWsGuard = xrtWsStreamRef(pWs);
	if ( pWsGuard == NULL ) {
		(void)xrtWsStreamAbort(pWs);
		return;
	}
	if ( pRuntime->pCaches ) {
		uint32 i = xrtNetWorkerIndex(xrtWsStreamWorker(pWsGuard));
		if ( i < pRuntime->iCacheCount ) pConn->pCache = &pRuntime->pCaches[i];
	}
	/* Attach 已成功后只能走 WS 终态；101 发送失败时不再发第二个 HTTP 响应。 */
	if ( !XS_WsSendRaw(pConn, pHead, iSize) ) {
		(void)xrtWsStreamAbort(pWsGuard);
		xrtWsStreamDestroy(pWsGuard);
		return;
	}
	{
		XS_ScriptRuntime* pScript = pConn->tReg.pScript;

		if ( pScript != NULL && pScript->procWsOpen != NULL ) {
			XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

			pScript->procWsOpen(pConn->tReg.pHost, pWs);
			XS_ScriptLeave(pPrevious);
		}
	}
	xrtWsStreamDestroy(pWsGuard);
}

/* ============================================================
 * 传输事件（握手期）
 * ============================================================ */

static void XS_WsHandshakeRead(XS_WsConn* pConn, const xnetbuf* pBuffer)
{
	XS_WsRuntime* rt = pConn->pRuntime;
	xhttp1errorinfo err = {0};

	XS_RegistryTouch(&pConn->tReg);
	if ( pConn->bHandshakeDone || pConn->bUpgradeStarted ) return;

	size_t avail = xrtNetBufSize(pBuffer);
	if ( !avail ) return;
	xnetspan span;
	xtlsstream* tls = pConn->tReg.pTls;
	xhttp1status status = XS_HttpParseHead(pBuffer, tls, avail, pConn->iHeadChecked,
		&pConn->handshake.head, &rt->tLimits, &err, &span);
	if ( status == XHTTP1_MORE ) {
		pConn->iHeadChecked = avail;
		/* 接收缓冲和 HTTP 请求头任一达到上限，都不能再等下一字节。 */
		if ( avail >= rt->iReceiveLimit || avail >= rt->tLimits.MaxHead ) XS_WsReject(pConn, 431);
		/* 明文尚未消费，需要显式请求下一次 TLS 读取。 */
		else if ( tls && !xrtTlsStreamReadMore(tls) ) XS_WsReject(pConn, 400);
		return;
	}
	if ( status != XHTTP1_READY ) {
		XS_WsReject(pConn, status == XHTTP1_FIELDS ? 431 : XS_HttpHeadErrorStatus(err.Code));
		return;
	}
	pConn->bUpgradeStarted = true;
	XS_WsUpgrade(pConn);
}

static void XS_WsOnRead(xnetstream* pStream, xnetbuf* pBuffer, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;

	if ( !XS_WsNetCallbackEnter(pConn, pStream) ) return;
	XS_WsHandshakeRead(pConn, pBuffer);
	XS_WsNetCallbackLeave(pConn, pStream);
}

static void XS_WsOnEnd(xnetstream* pStream, ptr pData)
{
	(void)pData;
	(void)xrtNetStreamClose(pStream);
}

static void XS_WsOnClose(xnetstream* pStream, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;

	(void)iResult; (void)pError;
	if ( !pConn->bHandshakeDone ) {
		XS_RegistryRemove(pConn->tReg.pRegistry, &pConn->tReg);
		xrtNetStreamDestroy(pStream);
		XS_WsConnRelease(pConn);
	}
	/* 已握手：由 WS 层 Close 事件统一回收 */
}

static const xnetstreamevents g_XS_WsTransportEvents = {
	NULL, XS_WsOnRead, XS_WsOnEnd, NULL, NULL, NULL, XS_WsOnClose
};

static void XS_WsTlsOnRead(xtlsstream* pStream, const xnetbuf* pBuffer, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;

	if ( !XS_WsTlsCallbackEnter(pConn, pStream) ) return;
	XS_WsHandshakeRead(pConn, pBuffer);
	XS_WsTlsCallbackLeave(pConn, pStream);
}

static void XS_WsTlsOnEnd(xtlsstream* pStream, ptr pData)
{
	(void)pData;
	(void)xrtTlsStreamClose(pStream);
}

static void XS_WsTlsOnClose(xtlsstream* pStream, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;

	(void)iResult; (void)pError;
	if ( !pConn->bHandshakeDone ) {
		XS_RegistryRemove(pConn->tReg.pRegistry, &pConn->tReg);
		xrtTlsStreamDestroy(pStream);
		XS_WsConnRelease(pConn);
	}
}

static const xtlsstreamevents g_XS_WsTlsTransportEvents = {
	NULL, XS_WsTlsOnRead, XS_WsTlsOnEnd, NULL, NULL, XS_WsTlsOnClose, NULL
};

/* ============================================================
 * WS 流事件（消息整条投递）
 * ============================================================ */

static void XS_WsOnMessageBegin(xwsstream* pStream, const xwsmessageinfo* pInfo, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;

	if ( !XS_WsStreamCallbackEnter(pConn, pStream) ) return;
	XS_RegistryTouch(&pConn->tReg);
	pConn->iMsgSize = 0;
	pConn->iMsgOpcode = pInfo->Opcode;
	/* 单帧且没有扩展变换时，线路长度就是最终长度。这里只限制扩容，
	 * 收到实际数据才申请。多帧或压缩消息仍按服务上限逐段累积。 */
	pConn->message.limit = (size_t)pConn->pRuntime->iMessageLimit;
	pConn->message.firstTarget = 0;
	if ( !(pInfo->Flags & (XWS_MESSAGE_EXTENDED | XWS_MESSAGE_COMPRESSED)) ) {
		/* 掩码解码会把同一帧拆成多次回调。首次上堆时优先容纳一个小帧，
		 * 避免并发消息各占半帧额度。长帧只提示前 4 KiB，额度不足可缩减。 */
		pConn->message.firstTarget = pInfo->PayloadSize < 4096 ? (size_t)pInfo->PayloadSize : 4096;
		if ( (pInfo->Flags & XWS_MESSAGE_END) && pInfo->PayloadSize < pConn->message.limit )
			pConn->message.limit = (size_t)pInfo->PayloadSize;
	}
	/* 脚本在升级时固定。未导出对应回调时只由 xrt 解析并校验消息。 */
	XS_ScriptRuntime* script = pConn->tReg.pScript;
	pConn->bSkipMessage = !script ||
		!((pInfo->Opcode == XWS_OPCODE_TEXT && script->procWsText) ||
		  (pInfo->Opcode == XWS_OPCODE_BINARY && script->procWsBinary));
	XS_WsStreamCallbackLeave(pConn, pStream);
}

/* 消息已无法投递，先归还累积缓冲。对端可能迟迟不确认关闭。 */
static void XS_WsRejectMessage(XS_WsConn* pConn, xwsstream* pStream, uint16 code, xstrview reason)
{
	pConn->bSkipMessage = true;
	XS_WsMessageFree(pConn);
	(void)xrtWsStreamClose(pStream, code, reason);
}

/* 只在新数据超出当前容量时调用。短消息按已接收字节计费，
 * 超过字段表空间后将前缀和对应额度一起移交到堆缓冲。 */
static bool XS_WsGrowMessage(XS_WsConn* c, xwsstream* stream, size_t needed)
{
	XS_WsRuntime* rt = c->pRuntime;
	unsigned char* local = c->message.bytes;
	if ( needed <= sizeof(c->message.bytes) ) {
		size_t extra = needed - c->iMsgCap;
		if ( !XS_WsReserve(c, extra, extra) ) {
			XS_WsRejectMessage(c, stream, 1013, XRT_STR_LITERAL("message memory budget"));
			return false;
		}
		c->pMsg = local;
		c->iMsgCap = needed;
		return true;
	}

	/* 收齐时只需实际长度。仍要累积时从内联区大小起步，
	 * 避免刚超过内联区的分片一次占用 4 KiB。 */
	size_t cap = needed;
	if ( needed < c->message.limit ) {
		cap = c->iMsgCap;
		if ( cap < sizeof(c->message.bytes) ) cap = sizeof(c->message.bytes);
		size_t target = needed > c->message.firstTarget ? needed : c->message.firstTarget;
		while ( cap < target ) {
			if ( cap > SIZE_MAX / 2 ) {
				cap = needed;
				break;
			}
			cap *= 2u;
		}
		if ( cap > c->message.limit ) cap = c->message.limit;
	}
	if ( c->pCache && needed <= rt->iCacheLimit ) {
		size_t capacity;
		/* 一次收齐可直接复用更大的空闲块。还要等后续数据时，
		 * 借用的容量不能超过本次从头扩容的目标。 */
		size_t limit = needed == c->message.limit ? SIZE_MAX : cap;
		XS_WsCacheSlot* slot = &c->pCache->slots[XS_WsCacheIndex(cap)];
		unsigned char* cached = XS_WsTakeCache(slot, needed, limit, &capacity);
		if ( cached ) {
			if ( c->iMsgCap ) {
				memcpy(cached, c->pMsg, c->iMsgSize);
				XS_WsRecycleBuffer(c);
			}
			c->pMsg = cached;
			c->iMsgCap = capacity;
			return true;
		}
	}

	size_t extra = XS_WsReserve(c, needed - c->iMsgCap, cap - c->iMsgCap);
	if ( !extra ) {
		XS_WsRejectMessage(c, stream, 1013, XRT_STR_LITERAL("message memory budget"));
		return false;
	}
	cap = c->iMsgCap + extra;
	bool fromLocal = c->pMsg == local;
	unsigned char* data = xrtRealloc(fromLocal ? NULL : c->pMsg, cap);
	if ( !data ) {
		XS_WsRelease(rt, extra);
		XS_WsRejectMessage(c, stream, 1011, XRT_STR_LITERAL("oom"));
		return false;
	}
	if ( fromLocal ) memcpy(data, local, c->iMsgSize);
	c->pMsg = data;
	c->iMsgCap = cap;
	return true;
}

static void XS_WsOnMessageData(xwsstream* pStream, xbytesview Data, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;

	if ( !XS_WsStreamCallbackEnter(pConn, pStream) ) return;
	XS_RegistryTouch(&pConn->tReg);
	if ( pConn->bSkipMessage || !Data.Size ) goto Done;
	size_t limit = pConn->message.limit;
	if ( pConn->iMsgSize > limit || Data.Size > limit - pConn->iMsgSize ) {
		XS_WsRejectMessage(pConn, pStream, 1009, XRT_STR_LITERAL("message too big"));
		goto Done;
	}
	size_t needed = pConn->iMsgSize + Data.Size;
	if ( needed > pConn->iMsgCap && !XS_WsGrowMessage(pConn, pStream, needed) ) goto Done;
	memcpy(pConn->pMsg + pConn->iMsgSize, Data.Data, Data.Size);
	pConn->iMsgSize = needed;
Done:
	XS_WsStreamCallbackLeave(pConn, pStream);
}

static void XS_WsOnMessageEnd(xwsstream* pStream, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;
	XS_ScriptRuntime* pScript;

	if ( !XS_WsStreamCallbackEnter(pConn, pStream) ) return;
	pScript = pConn->tReg.pScript;
	XS_RegistryTouch(&pConn->tReg);
	if ( !pConn->bSkipMessage ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		if ( pConn->iMsgOpcode == XWS_OPCODE_TEXT ) {
			pScript->procWsText(pConn->tReg.pHost, pStream,
				xrtStrViewN((cstr)pConn->pMsg, pConn->iMsgSize));
		} else {
			xbytesview tData;

			tData.Data = pConn->pMsg;
			tData.Size = pConn->iMsgSize;
			pScript->procWsBinary(pConn->tReg.pHost, pStream, tData);
		}
		XS_ScriptLeave(pPrevious);
	}
	XS_WsReturnMessage(pConn);
	XS_WsStreamCallbackLeave(pConn, pStream);
}

static void XS_WsOnPing(xwsstream* pStream, xbytesview Payload, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;
	XS_ScriptRuntime* pScript;

	if ( !XS_WsStreamCallbackEnter(pConn, pStream) ) return;
	pScript = pConn->tReg.pScript;
	XS_RegistryTouch(&pConn->tReg);
	if ( pScript != NULL && pScript->procWsPing != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		pScript->procWsPing(pConn->tReg.pHost, pStream, Payload);
		XS_ScriptLeave(pPrevious);
	}
	XS_WsStreamCallbackLeave(pConn, pStream);
}

static void XS_WsOnPong(xwsstream* pStream, xbytesview Payload, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;
	XS_ScriptRuntime* pScript;

	if ( !XS_WsStreamCallbackEnter(pConn, pStream) ) return;
	pScript = pConn->tReg.pScript;
	XS_RegistryTouch(&pConn->tReg);
	if ( pScript != NULL && pScript->procWsPong != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		pScript->procWsPong(pConn->tReg.pHost, pStream, Payload);
		XS_ScriptLeave(pPrevious);
	}
	XS_WsStreamCallbackLeave(pConn, pStream);
}

static void XS_WsOnWsClose(xwsstream* pStream, const xwsstreamclose* pClose, ptr pData)
{
	XS_WsConn* pConn = (XS_WsConn*)pData;
	XS_ScriptRuntime* pScript = pConn->tReg.pScript;

	if ( pScript != NULL && pScript->procWsClose != NULL ) {
		uint16 iCode = 0;
		xstrview tReason = {0};
		XS_ScriptRuntime* pPrevious;

		if ( pClose != NULL ) {
			iCode = pClose->RemoteCode != 0 ? pClose->RemoteCode : pClose->LocalCode;
			tReason = pClose->Reason;
		}
		pPrevious = XS_ScriptEnter(pScript);
		pScript->procWsClose(pConn->tReg.pHost, pStream, iCode, tReason);
		XS_ScriptLeave(pPrevious);
	}
	/* 先出活动表，避免 idle/停机线程对已经 Destroy 的 WS 句柄再次 Abort。 */
	XS_RegistryRemove(pConn->tReg.pRegistry, &pConn->tReg);
	xrtWsStreamDestroy(pStream);	/* 附带关闭并回收底层传输 */
	XS_WsConnRelease(pConn);
}

static const xwsstreamevents g_XS_WsStreamEvents = {
	XS_WsOnMessageBegin,
	XS_WsOnMessageData,
	XS_WsOnMessageEnd,
	XS_WsOnPing,
	XS_WsOnPong,
	NULL,			/* Backpressure */
	NULL,			/* Writable */
	NULL,			/* Drain */
	NULL,			/* Error */
	XS_WsOnWsClose
};

/* ============================================================
 * 接入 shim
 * ============================================================ */

static bool XS_WsAccept(XS_ListenerSlot* pSlot, xnetstream* pTcp, xtlsstream* pTls)
{
	void* runtime;
	XS_WsConn* r = XS_StreamNew(pSlot, pTcp, pTls, sizeof(*r), &runtime);
	if ( !r ) return false;
	XS_WsRuntime* pRuntime = runtime;
	r->pRuntime = pRuntime;
	xrtHttp1HeadInit(&r->handshake.head, r->handshake.fields, XS_WS_MAX_FIELDS);
	if ( !XS_StreamBind(&pRuntime->tRegistry, &r->tReg, &g_XS_WsTlsTransportEvents) ) {
		XS_WsConnRelease(r);
		return false;
	}
	return true;
}

static bool XS_WsOnAccept(xnetlistener* pListener, xnetstream* pStream, ptr pData)
{
	(void)pListener;
	return XS_WsAccept(pData, pStream, NULL);
}

static const xnetlistenerevents g_XS_WsListenerEvents = {
	XS_WsOnAccept, NULL, XS_TcpOnListenerClose
};

static bool XS_WsTlsOnAccept(xtlslistener* pListener, xtlsstream* pStream, ptr pData)
{
	(void)pListener;
	return XS_WsAccept(pData, NULL, pStream);
}

static const xtlslistenerevents g_XS_WsTlsListenerEvents = {
	XS_WsTlsOnAccept, XS_TlsHandshakeError, NULL, XS_TlsOnListenerClose
};

/* ============================================================
 * 启动 / 停止
 * ============================================================ */

static bool XS_WsStartEx(
	XS_ServerInfo* pServer,
	bool bStartEndpoint,
	char* sErr,
	size_t iErrCap)
{
	XS_WsRuntime* pRuntime = (XS_WsRuntime*)xrtCalloc(1, sizeof(XS_WsRuntime));
	xhttp1limits tDef;
	xnetlistenconfig tNetDef;
	xnetaddr tAddr;
	xnetaddr tTlsAddr;
	uint64 iVal = 0;

	if ( pRuntime == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	pRuntime->pServer = pServer;
	pRuntime->pGeneration = (XS_ServerGeneration*)pServer->Generation;
	if ( !XS_RegistryInit(&pRuntime->tRegistry) ) {
		xrtFree(pRuntime);
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	pServer->Runtime = pRuntime;

	{
		uint32 i;

		for ( i = 0; i <= pServer->HostCount; i++ ) {
			XS_HostInfo* pHost = i == 0 ? pServer->DefaultHost : pServer->Hosts[i - 1];
			XS_ScriptRuntime* pScript;

			if ( pHost == NULL || !pHost->Enabled ) continue;
			pScript = (XS_ScriptRuntime*)pHost->Runtime;
			if ( pScript == NULL ||
			     (pScript->procWsText == NULL && pScript->procWsBinary == NULL) ) {
				snprintf(sErr, iErrCap,
					"ws host '%s/%s' requires script exporting WsText/WsBinary",
					pServer->Name, pHost->Name != NULL ? pHost->Name : "?");
				return false;
			}
		}
	}
	if ( !xrtNetAddrParse(&tAddr, pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port) ) {
		snprintf(sErr, iErrCap, "ws server '%s' addr parse failed", pServer->Name);
		return false;
	}
	if ( pServer->TLS && !xrtNetAddrParse(&tTlsAddr,
		pServer->IPTLS ? pServer->IPTLS : (pServer->IP ? pServer->IP : "0.0.0.0"),
		pServer->PortTLS) ) {
		snprintf(sErr, iErrCap, "wss server '%s' tls addr parse failed", pServer->Name);
		return false;
	}
	xrtHttp1LimitsInit(&tDef);
	pRuntime->tLimits = tDef;
	xrtNetListenConfigInit(&tNetDef);
	pRuntime->iReceiveLimit = pServer->RecvLimit > 0 ?
		pServer->RecvLimit : tNetDef.Stream.ReadLimit;
	if ( pRuntime->tLimits.MaxFields > XS_WS_MAX_FIELDS ) {
		pRuntime->tLimits.MaxFields = XS_WS_MAX_FIELDS;
	}
	if ( !XS_CustomReadUInt(pServer->Custom, "ws_message_limit", &iVal,
		sErr, iErrCap) ) return false;
	pRuntime->iMessageLimit = iVal;
	if ( pRuntime->iMessageLimit == 0 ) {
		xwsstreamconfig tDefault;
		xrtWsStreamConfigInit(&tDefault);
		pRuntime->iMessageLimit = tDefault.MessageLimit;
	}
	if ( pRuntime->iMessageLimit > SIZE_MAX ) {
		snprintf(sErr, iErrCap, "ws_message_limit exceeds addressable memory"); return false;
	}
	if ( !XS_CustomReadUIntDefault(pServer->Custom, "ws_memory_limit", &iVal,
		XS_WS_MEMORY_LIMIT_DEFAULT, sErr, iErrCap) ) return false;
	if ( iVal < pRuntime->iMessageLimit || iVal > SIZE_MAX ) {
		snprintf(sErr, iErrCap, "ws_memory_limit must cover ws_message_limit and fit size_t"); return false;
	}
	XS_ByteBudgetInit(&pRuntime->tMessageBudget, iVal);
	XS_WsCacheInit(pRuntime);
	if ( !XS_CustomReadUIntDefault(pServer->Custom, "idle_timeout", &iVal,
		XS_IDLE_TIMEOUT_DEFAULT_MS, sErr, iErrCap) ) return false;
	if ( !XS_CustomReadUInt(pServer->Custom, "retire_timeout", &pRuntime->tRegistry.iRetireMs,
		sErr, iErrCap) ) return false;
	pRuntime->tRegistry.iIdleMs = iVal;
	{
		if ( pServer->Custom != NULL ) {
			xvalue* pVal = xrtValueObjectGet(pServer->Custom,
				xrtStrViewN("ws_protocol", strlen("ws_protocol")));
			xstrview tView;

			if ( pVal != NULL ) {
				if ( !xrtValueGetString(pVal, &tView) ) {
					snprintf(sErr, iErrCap, "custom field 'ws_protocol' expect string");
					return false;
				}
				if ( tView.Size > 0 && !xrtWsProtocolsValid(tView) ) {
					snprintf(sErr, iErrCap, "custom field 'ws_protocol' is invalid");
					return false;
				}
				if ( tView.Size > 0 ) {
					pRuntime->sProtocol = xrtStrDupN(tView.Data, tView.Size);
					if ( pRuntime->sProtocol == NULL ) {
						snprintf(sErr, iErrCap, "out of memory reading ws_protocol");
						return false;
					}
				}
			}
		}
	}

	if ( pServer->TLS ) {
		if ( XS_TlsSharedContext() == NULL ||
		     !XS_TlsTableBuild(pServer, &pRuntime->tTls, sErr, iErrCap) ||
		     pRuntime->tTls.iCount == 0 ) {
			if ( sErr[0] == '\0' ) {
				snprintf(sErr, iErrCap,
					"wss server '%s' has no usable tls identity", pServer->Name);
			}
			return false;
		}
		pRuntime->bTls = true;
	}
	if ( bStartEndpoint ) {
		pRuntime->pListenerSlot = XS_ListenerSlotCreate(pRuntime, pRuntime->pGeneration,
			pRuntime->bTls ? (void*)&pRuntime->tTls : NULL, false);
		if ( pRuntime->pListenerSlot == NULL ) {
			snprintf(sErr, iErrCap, "ws listener slot create failed");
			return false;
		}
	}

	if ( bStartEndpoint ) {
		xnetlistenconfig tListen;
		xnetlistener* pListener;

		xrtNetListenConfigInit(&tListen);
		tListen.Address = tAddr;
		tListen.ReuseAddress = true;
		tListen.ExclusiveAddress = false;
		if ( pServer->Backlog > 0 ) {
			tListen.Backlog = (int)pServer->Backlog;
		}
		XS_StreamApplyReceiveLimit(&tListen.Stream, pServer->RecvLimit);
		if ( !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_PLAIN) ) return false;
		pListener = xrtNetListen(pServer->Engine, &tListen,
			&g_XS_WsListenerEvents, &g_XS_WsTransportEvents, pRuntime->pListenerSlot);
		if ( pListener == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_PLAIN);
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			const xerror* pErr = xrtGetError();
			snprintf(sErr, iErrCap, "ws server '%s' listen failed (port %u): %s",
				pServer->Name, pServer->Port, pErr ? xrtErrorMessage(pErr) : "unknown");
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_PLAIN, pListener) ) {
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			snprintf(sErr, iErrCap, "ws server '%s' listener closed during start",
				pServer->Name);
			return false;
		}
	}
	if ( bStartEndpoint && pServer->TLS ) {
		xtlslistenerconfig tTlsListen;
		xtlscontext* pContext = XS_TlsSharedContext();
		xtlslistener* pTlsListener;

		xrtTlsListenerConfigInit(&tTlsListen);
		tTlsListen.Listen.Address = tTlsAddr;
		tTlsListen.Listen.ReuseAddress = true;
		tTlsListen.Listen.ExclusiveAddress = false;
		if ( pServer->Backlog > 0 ) {
			tTlsListen.Listen.Backlog = (int)pServer->Backlog;
		}
		XS_StreamApplyReceiveLimit(&tTlsListen.Listen.Stream, pServer->RecvLimit);
		tTlsListen.Tls.Context = pContext;
		tTlsListen.Tls.Identity = pRuntime->tTls.pEntries[0].pIdentity;
		tTlsListen.Tls.Select = XS_TlsSlotSelect;
		tTlsListen.Tls.SelectContext = pRuntime->pListenerSlot;
		if ( !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_TLS) ) return false;
		pTlsListener = xrtTlsListenerStart(pServer->Engine, &tTlsListen,
			&g_XS_WsTlsListenerEvents, NULL, pRuntime->pListenerSlot);
		if ( pTlsListener == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_TLS);
			snprintf(sErr, iErrCap, "wss server '%s' listen failed (port %u)", pServer->Name, pServer->PortTLS);
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_TLS, pTlsListener) ) {
			snprintf(sErr, iErrCap, "wss server '%s' listener closed during start",
				pServer->Name);
			return false;
		}
	}
	XS_RegistryWatch(&pRuntime->tRegistry, XS_WsRef);
	printf("[xs] server '%s' ws%s %s on %s:%u", pServer->Name,
		pRuntime->bTls ? "+wss" : "",
		bStartEndpoint ? "bound" : "prepared",
		pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port);
	if ( pRuntime->bTls ) {
		printf(" and %s:%u", pServer->IPTLS ? pServer->IPTLS :
			(pServer->IP ? pServer->IP : "0.0.0.0"), pServer->PortTLS);
	}
	printf("%s%s\n",
		pRuntime->sProtocol != NULL ? " (subprotocol required)" : "",
		pRuntime->tRegistry.iIdleMs > 0 ? " (idle protected)" : "");
	return true;
}

static void XS_WsStop(void* data)
{
	XS_WsRuntime* pRuntime = data;
	if ( pRuntime ) XS_StreamStop(pRuntime, &pRuntime->pListenerSlot, &pRuntime->tRegistry);
}

static void XS_WsUnit(void* data)
{
	XS_WsRuntime* pRuntime = data;
	if ( pRuntime == NULL ) {
		return;
	}
	for ( uint32 i = 0; i < pRuntime->iCacheCount; ++i )
		for ( unsigned j = 0; j < XS_WS_CACHE_SLOTS; ++j )
			XS_WsClearCache(pRuntime, &pRuntime->pCaches[i].slots[j]);
	xrtFree(pRuntime->pCaches);
	xrtFree(pRuntime->sProtocol);
	XS_TlsTableUnit(&pRuntime->tTls);
	if ( pRuntime->pListenerSlot != NULL ) {
		XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
		pRuntime->pListenerSlot = NULL;
	}
	XS_RegistryUnit(&pRuntime->tRegistry);
	xrtFree(pRuntime);
}

#endif
