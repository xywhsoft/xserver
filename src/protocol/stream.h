#ifndef XS_PROTOCOL_STREAM_H
#define XS_PROTOCOL_STREAM_H

/*
 * xs3 TCP / TCP+TLS 驱动（设计 §6.3）
 * - xs 建监听（含 tcps：host 证书 → SNI 身份表），流事件透传脚本回调
 * - 连接生命周期由 xs 持有（Accept 接管 → 注册表 → Close 时 Destroy）
 * - Custom 旋钮：idle_timeout（毫秒，server Custom，缺省 XS_IDLE_TIMEOUT_DEFAULT_MS，
 *   显式 0 关闭）——超时连接 graceful Close（复用注册表扫描；正式按代 drain 随重载工作包）
 */

#include <stdio.h>
#include <string.h>

#include "../sdk/xsbase.h"
#include "../core/config.h"
#include "../core/engine.h"
#include "../core/tls.h"
#include "../runtime/registry.h"
#include "../script/script.h"

#include "../proxy/io.h"

typedef struct XS_TcpRuntime {
	XS_HostInfo*		pHost;		/* DefaultHost：回调挂载点 */
	XS_ListenerSlot*	pListenerSlot;
	XS_TlsTable		tTls;
	XS_ConnRegistry	tRegistry;
	XS_PGroup proxy;
} XS_TcpRuntime;

/* Custom 旋钮只读（不弹出，键仍留给应用读取）。
 * 文档化的资源上限一律为非负整数；类型错误不能静默退回默认值。 */
static bool XS_CustomReadUIntDefault(
	xvalue* pCustom,
	const char* sKey,
	uint64* pOut,
	uint64 iDefault,
	char* sErr,
	size_t iErrCap)
{
	xvalue* pVal = (pCustom != NULL) ? xrtValueObjectGet(pCustom, xrtStrViewN(sKey, strlen(sKey))) : NULL;
	int64 iValue = 0;

	/* 只有缺失时才取默认值，显式 0 仍可关闭超时。 */
	*pOut = pVal ? 0 : iDefault;
	if ( !pVal ) return true;
	if ( !xrtValueGetInt(pVal, &iValue) ) {
		snprintf(sErr, iErrCap, "custom field '%s' expect int", sKey);
		return false;
	}
	if ( iValue < 0 ) {
		snprintf(sErr, iErrCap, "custom field '%s' expect non-negative int", sKey);
		return false;
	}
	*pOut = (uint64)iValue;
	return true;
}

/* idle_timeout 缺省值（毫秒）：未配置即保护，显式 0 才是关闭。 */
#define XS_IDLE_TIMEOUT_DEFAULT_MS	UINT64_C(120000)

static bool XS_CustomReadUInt(
	xvalue* pCustom,
	const char* sKey,
	uint64* pOut,
	char* sErr,
	size_t iErrCap)
{
	return XS_CustomReadUIntDefault(pCustom, sKey, pOut, 0, sErr, iErrCap);
}

/* recv_limit 是缓冲硬上限；当它小于 xrt 默认单次读取块时，同步缩小
 * ReadSize，避免一份合法的小上限配置在底层只报泛化 listen failed。 */
static void XS_StreamApplyReceiveLimit(xnetstreamconfig* pConfig, size_t iLimit)
{
	if ( pConfig == NULL || iLimit == 0 ) return;
	pConfig->ReadLimit = iLimit;
	if ( pConfig->ReadSize > iLimit ) pConfig->ReadSize = iLimit;
}

/* TCP、HTTP 和 WS 在启动时借用此配置。复用旧监听的候选也要校验地址，
 * 并按相同的 ReadLimit 准备协议驱动，但不创建槽位。 */
typedef struct XS_StreamEndpoint {
	const char* protocol;
	XS_ServerInfo* server;
	XS_TlsTable* identities;
	const xnetlistenerevents* listenerEvents;
	const xnetstreamevents* streamEvents;
	const xtlslistenerevents* tlsEvents;
	xnetlistenconfig listen;
	xnetaddr tlsAddress;
} XS_StreamEndpoint;

static bool XS_StreamPrepare(XS_StreamEndpoint* ep, char* error, size_t cap)
{
	XS_ServerInfo* s = ep->server;
	const char* ip = s->IP ? s->IP : "0.0.0.0";
	xrtNetListenConfigInit(&ep->listen);
	if ( !xrtNetAddrParse(&ep->listen.Address, ip, s->Port) ) {
		snprintf(error, cap, "%s server '%s' addr parse failed", ep->protocol, s->Name);
		return false;
	}
	if ( s->TLS && !xrtNetAddrParse(&ep->tlsAddress, s->IPTLS ? s->IPTLS : ip, s->PortTLS) ) {
		snprintf(error, cap, "%ss server '%s' tls addr parse failed", ep->protocol, s->Name);
		return false;
	}
	ep->listen.ReuseAddress = true;
	ep->listen.ExclusiveAddress = false;
	if ( s->Backlog > 0 ) ep->listen.Backlog = (int)s->Backlog;
	XS_StreamApplyReceiveLimit(&ep->listen.Stream, s->RecvLimit);
	return true;
}

static bool XS_StreamTimeouts(XS_ConnRegistry* reg, xvalue* custom, char* error, size_t cap)
{
	return XS_CustomReadUIntDefault(custom, "idle_timeout", &reg->iIdleMs,
		XS_IDLE_TIMEOUT_DEFAULT_MS, error, cap) &&
		XS_CustomReadUInt(custom, "retire_timeout", &reg->iRetireMs, error, cap);
}

/* 先把槽位交给驱动。创建失败撤销资源引用，后续失败由统一的 Stop
 * 回收空槽或已经启动的监听，异步终态则由 Close 回调归还引用。 */
static bool XS_StreamListenPlain(const XS_StreamEndpoint* ep, XS_ListenerSlot** target,
	char* error, size_t cap)
{
	XS_ServerInfo* s = ep->server;
	XS_ListenerSlot* slot = XS_ListenerSlotCreate(s->Runtime, s->Generation,
		s->TLS ? ep->identities : NULL, false);
	*target = slot;
	if ( !slot ) {
		snprintf(error, cap, "%s listener slot create failed", ep->protocol);
		return false;
	}
	if ( !XS_ListenerSlotResourceAdd(slot, XS_LISTENER_RESOURCE_PLAIN) ) return false;
	xnetlistener* listener = xrtNetListen(s->Engine, &ep->listen,
		ep->listenerEvents, ep->streamEvents, slot);
	if ( !listener ) {
		const xerror* cause = xrtGetError();
		snprintf(error, cap, "%s server '%s' listen failed (port %u): %s",
			ep->protocol, s->Name, s->Port, cause ? xrtErrorMessage(cause) : "unknown");
		XS_ListenerSlotResourceCancel(slot, XS_LISTENER_RESOURCE_PLAIN);
		return false;
	}
	if ( !XS_ListenerSlotResourceAttach(slot, XS_LISTENER_RESOURCE_PLAIN, listener) ) {
		snprintf(error, cap, "%s server '%s' listener closed during start", ep->protocol, s->Name);
		return false;
	}
	if ( !s->Port ) {
		/* app 的系统分配端口只查询一次。Close 也在槽锁下撤销句柄。 */
		xnetaddr local;
		xrtMutexLock(slot->pLock);
		bool ok = slot->arrResources[XS_LISTENER_RESOURCE_PLAIN] &&
			xrtNetListenerLocal(listener, &local) && local.Port;
		xrtMutexUnlock(slot->pLock);
		if ( !ok ) {
			snprintf(error, cap, "%s server '%s' cannot query bound port", ep->protocol, s->Name);
			return false;
		}
		s->Port = local.Port;
	}
	return true;
}

/* TLS 复用明文的监听策略，独立选择地址和上下文。调用方保留 context 所有权。 */
static bool XS_StreamListenTls(const XS_StreamEndpoint* ep, XS_ListenerSlot* slot,
	xtlscontext* context, char* error, size_t cap)
{
	XS_ServerInfo* s = ep->server;
	xtlslistenerconfig config;
	xrtTlsListenerConfigInit(&config);
	config.Listen = ep->listen;
	config.Listen.Address = ep->tlsAddress;
	config.Tls.Context = context;
	config.Tls.Identity = ep->identities->pEntries[0].pIdentity;
	config.Tls.Select = XS_TlsSlotSelect;
	config.Tls.SelectContext = slot;
	if ( !XS_ListenerSlotResourceAdd(slot, XS_LISTENER_RESOURCE_TLS) ) return false;
	xtlslistener* listener = xrtTlsListenerStart(s->Engine, &config, ep->tlsEvents, NULL, slot);
	if ( !listener ) {
		XS_ListenerSlotResourceCancel(slot, XS_LISTENER_RESOURCE_TLS);
		snprintf(error, cap, "%ss server '%s' listen failed (port %u)", ep->protocol, s->Name, s->PortTLS);
		return false;
	}
	if ( !XS_ListenerSlotResourceAttach(slot, XS_LISTENER_RESOURCE_TLS, listener) ) {
		snprintf(error, cap, "%ss server '%s' listener closed during start", ep->protocol, s->Name);
		return false;
	}
	return true;
}

/* 交接监听时也必须先为新代准备完整的证书表。 */
static bool XS_StreamStart(const XS_StreamEndpoint* ep, XS_ListenerSlot** slot,
	bool bindEndpoint, char* error, size_t cap)
{
	XS_ServerInfo* s = ep->server;
	if ( s->TLS ) {
		bool contextReady = XS_TlsSharedContext() != NULL;
		if ( contextReady && !XS_TlsTableBuild(s, ep->identities, error, cap) ) return false;
		if ( !contextReady || !ep->identities->iCount ) {
			if ( strcmp(ep->protocol, "tcp") )
				snprintf(error, cap, "%ss server '%s' has no usable tls identity", ep->protocol, s->Name);
			else if ( contextReady )
				snprintf(error, cap, "tcps server '%s' has no tls_cert/tls_key host", s->Name);
			else snprintf(error, cap, "tls context create failed");
			return false;
		}
	}
	return !bindEndpoint || XS_StreamListenPlain(ep, slot, error, cap);
}

static void XS_StreamLogEndpoint(const XS_StreamEndpoint* ep, bool bound)
{
	XS_ServerInfo* s = ep->server;
	const char* ip = s->IP ? s->IP : "0.0.0.0";
	const char* state = bound ? "bound" : "prepared";
	if ( s->TLS ) {
		printf("[xs] server '%s' %s+%ss %s on %s:%u and %s:%u", s->Name,
			ep->protocol, ep->protocol, state, ip, s->Port, s->IPTLS ? s->IPTLS : ip, s->PortTLS);
	} else {
		printf("[xs] server '%s' %s %s on %s:%u", s->Name, ep->protocol, state, ip, s->Port);
	}
}

/* 先做连接准入，再分配协议记录。tReg 是 HTTP/WS 的首成员。 */
static void* XS_StreamNew(XS_ListenerSlot* pSlot, xnetstream* pTcp, xtlsstream* pTls,
	size_t iSize, void** ppRuntime)
{
	XS_ServerGeneration* pGeneration;
	if ( !(pTls ? XS_TlsAcquireConnection(pSlot, pTls, ppRuntime, &pGeneration) :
		XS_ListenerSlotAcquireConnection(pSlot, 0, ppRuntime, &pGeneration)) ) return NULL;
	bool reserved = XS_StreamReserve(pGeneration->iStreamBytes);
	XS_ConnRecord* pRecord = reserved ? xrtCalloc(1, iSize) : NULL;
	if ( !pRecord ) {
		if ( reserved ) XS_StreamRefund(pGeneration->iStreamBytes, false);
		XS_GenerationConnectionRelease(pGeneration);
		return NULL;
	}
	pRecord->iReferences = 1;
	pRecord->pGeneration = pGeneration;
	pRecord->pTcp = pTcp;
	pRecord->pTls = pTls;
	return pRecord;
}

static bool XS_StreamBind(XS_ConnRegistry* pRegistry, XS_ConnRecord* r, const xtlsstreamevents* pEvents)
{
	if ( !XS_RegistryAdd(pRegistry, r) ) return false;
	if ( r->pTls ? xrtTlsStreamSetEvents(r->pTls, pEvents, r) : xrtNetStreamSetData(r->pTcp, r) )
		return true;
	XS_RegistryRemove(pRegistry, r);
	return false;
}

static void XS_StreamFree(XS_ConnRecord* r)
{
	XS_ScriptRuntime* pScript = r->pScript;
	XS_ServerGeneration* pGeneration = r->pGeneration;
	xrtFree(r);
	XS_StreamRefund(pGeneration->iStreamBytes, false);
	XS_ScriptRelease(pScript);
	XS_GenerationConnectionRelease(pGeneration);
}

/* 终态可能在发送 API 内同步重入。记录所有权由 Close 撤销，但脚本、
 * generation 与记录本身必须活到所有在途回调退出。 */
static bool XS_TcpRecordRetain(XS_ConnRecord* pRecord)
{
	return pRecord != NULL && xrtRefRetain(&pRecord->iReferences) > 0;
}

static void XS_TcpRecordRelease(XS_ConnRecord* pRecord)
{
	if ( pRecord && xrtRefRelease(&pRecord->iReferences) == 0 ) XS_StreamFree(pRecord);
}

#include "../proxy/tcp.h"

/* Open / Read 借用记录和流，回调内允许同步 Close。流引用在各自的
 * 入口持有，守卫仍能按入口名区分明文和 TLS。 */
static inline void XS_TcpDispatch(XS_ConnRecord* r, bool open, xnetbuf* buffer, const char* callback)
{
	XS_ScriptRuntime* script = r->pScript;
	XS_RegistryTouch(r);
	if ( !script || (open ? !script->procEventOpen : !script->procEventData) ) return;

	XS_ScriptRuntime* previous = XS_ScriptEnterAt(script, callback);
	XS_StreamConn conn = { r->pTcp, r->pTls };
	if ( open ) script->procEventOpen(r->pHost, &conn);
	else script->procEventData(r->pHost, &conn, buffer);
	XS_ScriptLeave(previous);
}

static inline void XS_TcpClosed(XS_ConnRecord* r, xnetresult result,
	const xerror* error, const char* callback)
{
	XS_ScriptRuntime* script = r->pScript;
	if ( script && script->procEventClose ) {
		XS_ScriptRuntime* previous = XS_ScriptEnterAt(script, callback);
		XS_StreamConn conn = { r->pTcp, r->pTls };
		script->procEventClose(r->pHost, &conn, result, error);
		XS_ScriptLeave(previous);
	}
	XS_RegistryRemove(r->pRegistry, r);
}

/* —— 明文流事件 shim —— */

static void XS_TcpOnOpen(xnetstream* pStream, ptr pData)
{
	if ( !XS_TcpRecordRetain(pData) ) return;
	if ( !xrtNetStreamRef(pStream) ) {
		XS_TcpRecordRelease(pData);
		return;
	}
	XS_TcpDispatch(pData, true, NULL, __func__);
	xrtNetStreamDestroy(pStream);
	XS_TcpRecordRelease(pData);
}

static void XS_TcpOnRead(xnetstream* pStream, xnetbuf* pBuffer, ptr pData)
{
	if ( !XS_TcpRecordRetain(pData) ) return;
	if ( !xrtNetStreamRef(pStream) ) {
		XS_TcpRecordRelease(pData);
		return;
	}
	XS_TcpDispatch(pData, false, pBuffer, __func__);
	xrtNetStreamDestroy(pStream);
	XS_TcpRecordRelease(pData);
}

static void XS_TcpOnEnd(xnetstream* pStream, ptr pData)
{
	(void)pData;
	(void)xrtNetStreamClose(pStream);
}

static void XS_TcpOnClose(xnetstream* pStream, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_TcpClosed(pData, iResult, pError, __func__);
	xrtNetStreamDestroy(pStream);
	XS_TcpRecordRelease(pData);
}

static const xnetstreamevents g_XS_TcpStreamEvents = {
	NULL,			/* Open 由 Accept 侧触发语义替代：见下，Accept 后手动补发 */
	XS_TcpOnRead,
	XS_TcpOnEnd,		/* peer FIN → 唯一 Close 终态 */
	NULL, NULL, NULL,	/* HighWater / LowWater / Drain */
	XS_TcpOnClose
};

static const xtlsstreamevents g_XS_TlsStreamEvents;

static bool XS_TcpAccept(XS_ListenerSlot* pSlot, xnetstream* pTcp, xtlsstream* pTls)
{
	void* runtime;
	XS_ConnRecord* r = XS_StreamNew(pSlot, pTcp, pTls, sizeof(*r), &runtime);
	if ( !r ) return false;
	XS_TcpRuntime* pRuntime = runtime;
	r->pHost = pRuntime->pHost;
	if ( pRuntime->proxy.quota ) {
		if ( XS_PRelayAccept(pRuntime,r) ) return true;
		XS_TcpRecordRelease(r);
		return false;
	}
	r->pScript = XS_ScriptAcquireHost(r->pHost);
	if ( !r->pScript || !XS_StreamBind(&pRuntime->tRegistry, r, &g_XS_TlsStreamEvents) ) {
		XS_TcpRecordRelease(r);
		return false;
	}
	if ( pTcp ) XS_TcpOnOpen(pTcp, r); /* 明文事件表的 Open 留空，TLS 由库触发。 */
	return true;
}

static bool XS_TcpOnAccept(xnetlistener* pListener, xnetstream* pStream, ptr pData)
{
	(void)pListener;
	return XS_TcpAccept(pData, pStream, NULL);
}

static void XS_TcpOnListenerClose(xnetlistener* pListener, ptr pData)
{
	XS_ListenerSlot* pSlot = (XS_ListenerSlot*)pData;

	XS_ListenerSlotResourceClose(pSlot, XS_LISTENER_RESOURCE_PLAIN);
	xrtNetListenerDestroy(pListener);
}

static const xnetlistenerevents g_XS_TcpListenerEvents = {
	XS_TcpOnAccept,
	NULL,			/* Error */
	XS_TcpOnListenerClose
};

/* —— tcps 流事件 shim（buffer 为 const 视图，消费走 xrtTlsStreamConsume）—— */

static void XS_TlsOnOpen(xtlsstream* pStream, ptr pData)
{
	if ( !XS_TcpRecordRetain(pData) ) return;
	if ( !xrtTlsStreamRef(pStream) ) {
		XS_TcpRecordRelease(pData);
		return;
	}
	XS_TcpDispatch(pData, true, NULL, __func__);
	xrtTlsStreamDestroy(pStream);
	XS_TcpRecordRelease(pData);
}

static void XS_TlsOnRead(xtlsstream* pStream, const xnetbuf* pBuffer, ptr pData)
{
	if ( !XS_TcpRecordRetain(pData) ) return;
	if ( !xrtTlsStreamRef(pStream) ) {
		XS_TcpRecordRelease(pData);
		return;
	}
	XS_TcpDispatch(pData, false, (xnetbuf*)pBuffer, __func__);
	xrtTlsStreamDestroy(pStream);
	XS_TcpRecordRelease(pData);
}

static void XS_TlsOnEnd(xtlsstream* pStream, ptr pData)
{
	(void)pData;
	(void)xrtTlsStreamClose(pStream);
}

static void XS_TlsOnClose(xtlsstream* pStream, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_TcpClosed(pData, iResult, pError, __func__);
	xrtTlsStreamDestroy(pStream);
	XS_TcpRecordRelease(pData);
}

static const xtlsstreamevents g_XS_TlsStreamEvents = {
	XS_TlsOnOpen,
	XS_TlsOnRead,
	XS_TlsOnEnd, NULL, NULL,
	XS_TlsOnClose,
	NULL			/* Ticket */
};

static bool XS_TlsOnAccept(xtlslistener* pListener, xtlsstream* pStream, ptr pData)
{
	(void)pListener;
	return XS_TcpAccept(pData, NULL, pStream);
}

static void XS_TlsOnListenerClose(xtlslistener* pListener, ptr pData)
{
	XS_ListenerSlot* pSlot = (XS_ListenerSlot*)pData;

	XS_ListenerSlotResourceClose(pSlot, XS_LISTENER_RESOURCE_TLS);
	xrtTlsListenerDestroy(pListener);
}

static const xtlslistenerevents g_XS_TlsListenerEvents = {
	XS_TlsOnAccept,
	XS_TlsHandshakeError,
	NULL,			/* Error */
	XS_TlsOnListenerClose
};

/* —— 启动 / 停止 —— */

static bool XS_TcpStartEx(
	XS_ServerInfo* pServer,
	bool bStartEndpoint,
	char* sErr,
	size_t iErrCap)
{
	XS_TcpRuntime* pRuntime = (XS_TcpRuntime*)xrtCalloc(1, sizeof(XS_TcpRuntime));
	XS_ScriptRuntime* pScript = (XS_ScriptRuntime*)pServer->DefaultHost->Runtime;

	if ( pRuntime == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	pRuntime->pHost = pServer->DefaultHost;
	pServer->Runtime = pRuntime;

	xvalue* proxy=XS_PGet(pServer->Custom,"proxy");
	if ( proxy ) {
		if ( pScript || !XS_PKeys(proxy,"endpoint max_connections connect_timeout") ||
		     !XS_PTarget(&pRuntime->proxy,pServer,proxy,false) ) {
			snprintf(sErr,iErrCap,"tcp server '%s' invalid proxy",pServer->Name);
			return false;
		}
	} else if ( pScript == NULL || pScript->procEventData == NULL ) {
		snprintf(sErr, iErrCap, "tcp server '%s' requires script exporting EventData", pServer->Name);
		return false;
	}
	XS_StreamEndpoint endpoint = {
		.protocol = "tcp", .server = pServer, .identities = &pRuntime->tTls,
		.listenerEvents = &g_XS_TcpListenerEvents, .streamEvents = &g_XS_TcpStreamEvents,
		.tlsEvents = &g_XS_TlsListenerEvents
	};
	if ( !XS_StreamPrepare(&endpoint, sErr, iErrCap) ) return false;
	if ( !XS_RegistryInit(&pRuntime->tRegistry) ) {
		snprintf(sErr, iErrCap, "registry init failed");
		return false;
	}
	if ( !XS_StreamTimeouts(&pRuntime->tRegistry, pServer->Custom, sErr, iErrCap) ) return false;

	if ( !XS_StreamStart(&endpoint, &pRuntime->pListenerSlot, bStartEndpoint, sErr, iErrCap) )
		return false;
	if ( bStartEndpoint && pServer->TLS &&
	     !XS_StreamListenTls(&endpoint, pRuntime->pListenerSlot, XS_TlsSharedContext(), sErr, iErrCap) )
		return false;

	XS_RegistryWatch(&pRuntime->tRegistry, NULL);
	XS_StreamLogEndpoint(&endpoint, bStartEndpoint);
	printf("%s\n", pRuntime->tRegistry.iIdleMs > 0 ? " (idle protected)" : "");
	return true;
}

/* 只有控制线程停止监听。已取得代引用但尚未登记的连接由 RegistryAdd 拒绝。 */
static void XS_StreamStop(void* pRuntime, XS_ListenerSlot** ppSlot, XS_ConnRegistry* pReg)
{
	XS_ListenerResources tResources;
	XS_ListenerSlot* pSlot = *ppSlot;

	XS_RegistryStopAccepting(pReg);
	*ppSlot = NULL;
	if ( pSlot != NULL && XS_ListenerSlotBeginClose(pSlot, pRuntime, &tResources) ) {
		if ( tResources.pPlain != NULL ) {
			xrtNetListenerClose(tResources.pPlain);
			xrtNetListenerDestroy(tResources.pPlain);
		}
		if ( tResources.pTls != NULL ) {
			xrtTlsListenerClose(tResources.pTls);
			xrtTlsListenerDestroy(tResources.pTls);
		}
	}
}

static void XS_TcpStop(void* data)
{
	XS_TcpRuntime* pRuntime = data;
	if ( pRuntime ) XS_StreamStop(pRuntime, &pRuntime->pListenerSlot, &pRuntime->tRegistry);
}

static void XS_TcpUnit(void* data)
{
	XS_TcpRuntime* pRuntime = data;
	if ( pRuntime == NULL ) {
		return;
	}
	XS_PUnshare(pRuntime->proxy.quota);
	XS_RegistryUnit(&pRuntime->tRegistry);
	XS_TlsTableUnit(&pRuntime->tTls);
	if ( pRuntime->pListenerSlot != NULL ) {
		XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
		pRuntime->pListenerSlot = NULL;
	}
	xrtFree(pRuntime);
}

#endif
