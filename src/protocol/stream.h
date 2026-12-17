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
	XS_ServerInfo*		pServer;
	XS_HostInfo*		pHost;		/* DefaultHost：回调挂载点 */
	bool			bTls;
	XS_ListenerSlot*	pListenerSlot;
	XS_TlsTable		tTls;
	XS_ConnRegistry	tRegistry;
	XS_ServerGeneration*	pGeneration;
	XS_PGroup proxy;
} XS_TcpRuntime;

/* Custom 旋钮只读（不弹出，键仍留给应用读取）。
 * 文档化的资源上限一律为非负整数；类型错误不能静默退回默认值。 */
static bool XS_CustomReadUInt(
	xvalue* pCustom,
	const char* sKey,
	uint64* pOut,
	char* sErr,
	size_t iErrCap)
{
	xvalue* pVal = (pCustom != NULL) ? xrtValueObjectGet(pCustom, xrtStrViewN(sKey, strlen(sKey))) : NULL;
	int64 iValue = 0;

	*pOut = 0;
	if ( pVal == NULL ) return true;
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

/* 键缺失取缺省；显式 0 保留原语义（关闭），不回退缺省。 */
static bool XS_CustomReadUIntDefault(
	xvalue* pCustom,
	const char* sKey,
	uint64* pOut,
	uint64 iDefault,
	char* sErr,
	size_t iErrCap)
{
	xvalue* pVal = (pCustom != NULL) ? xrtValueObjectGet(pCustom,
		xrtStrViewN(sKey, strlen(sKey))) : NULL;

	if ( pVal == NULL ) {
		*pOut = iDefault;
		return true;
	}
	return XS_CustomReadUInt(pCustom, sKey, pOut, sErr, iErrCap);
}

/* recv_limit 是缓冲硬上限；当它小于 xrt 默认单次读取块时，同步缩小
 * ReadSize，避免一份合法的小上限配置在底层只报泛化 listen failed。 */
static void XS_StreamApplyReceiveLimit(xnetstreamconfig* pConfig, size_t iLimit)
{
	if ( pConfig == NULL || iLimit == 0 ) return;
	pConfig->ReadLimit = iLimit;
	if ( pConfig->ReadSize > iLimit ) pConfig->ReadSize = iLimit;
}

static void XS_TcpConnView(XS_ConnRecord* pRecord, XS_StreamConn* pConn)
{
	pConn->tcp = pRecord->pTcp;
	pConn->tls = pRecord->pTls;
}

/* 先做连接准入，再分配协议记录。tReg 是 HTTP/WS 的首成员。 */
static void* XS_StreamNew(XS_ListenerSlot* pSlot, xnetstream* pTcp, xtlsstream* pTls,
	size_t iSize, void** ppRuntime)
{
	XS_ServerGeneration* pGeneration;
	if ( !(pTls ? XS_TlsAcquireConnection(pSlot, pTls, ppRuntime, &pGeneration) :
		XS_ListenerSlotAcquireConnection(pSlot, 0, ppRuntime, &pGeneration)) ) return NULL;
	if ( g_XS_StreamBudget.Limit && !XS_ByteBudgetReserve(&g_XS_StreamBudget, 1) ) {
		XS_GenerationConnectionRelease(pGeneration);
		return NULL;
	}
	bool reserved = !g_XS_StreamBuffers.Limit ||
		XS_ByteBudgetReserve(&g_XS_StreamBuffers, pGeneration->iStreamBytes);
	XS_ConnRecord* pRecord = reserved ? xrtCalloc(1, iSize) : NULL;
	if ( !pRecord ) {
		if ( reserved && g_XS_StreamBuffers.Limit )
			(void)XS_ByteBudgetRelease(&g_XS_StreamBuffers, pGeneration->iStreamBytes);
		if ( g_XS_StreamBudget.Limit ) (void)XS_ByteBudgetRelease(&g_XS_StreamBudget, 1);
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
	if ( g_XS_StreamBuffers.Limit ) (void)XS_ByteBudgetRelease(&g_XS_StreamBuffers, pGeneration->iStreamBytes);
	if ( g_XS_StreamBudget.Limit ) (void)XS_ByteBudgetRelease(&g_XS_StreamBudget, 1);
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

/* —— 明文流事件 shim —— */

static void XS_TcpOnOpen(xnetstream* pStream, ptr pData)
{
	XS_ConnRecord* pRecord = (XS_ConnRecord*)pData;
	XS_StreamConn tConn;
	XS_ScriptRuntime* pScript;

	if ( !XS_TcpRecordRetain(pRecord) ) return;
	if ( xrtNetStreamRef(pStream) == NULL ) {
		XS_TcpRecordRelease(pRecord);
		return;
	}
	pScript = pRecord->pScript;

	XS_RegistryTouch(pRecord);
	if ( pScript != NULL && pScript->procEventOpen != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		XS_TcpConnView(pRecord, &tConn);
		pScript->procEventOpen(pRecord->pHost, &tConn);
		XS_ScriptLeave(pPrevious);
	}
	xrtNetStreamDestroy(pStream);
	XS_TcpRecordRelease(pRecord);
}

static void XS_TcpOnRead(xnetstream* pStream, xnetbuf* pBuffer, ptr pData)
{
	XS_ConnRecord* pRecord = (XS_ConnRecord*)pData;
	XS_StreamConn tConn;
	XS_ScriptRuntime* pScript;

	if ( !XS_TcpRecordRetain(pRecord) ) return;
	if ( xrtNetStreamRef(pStream) == NULL ) {
		XS_TcpRecordRelease(pRecord);
		return;
	}
	pScript = pRecord->pScript;

	XS_RegistryTouch(pRecord);
	if ( pScript != NULL && pScript->procEventData != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		XS_TcpConnView(pRecord, &tConn);
		pScript->procEventData(pRecord->pHost, &tConn, pBuffer);
		XS_ScriptLeave(pPrevious);
	}
	xrtNetStreamDestroy(pStream);
	XS_TcpRecordRelease(pRecord);
}

static void XS_TcpOnEnd(xnetstream* pStream, ptr pData)
{
	(void)pData;
	(void)xrtNetStreamClose(pStream);
}

static void XS_TcpOnClose(xnetstream* pStream, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_ConnRecord* pRecord = (XS_ConnRecord*)pData;
	XS_StreamConn tConn;
	XS_ScriptRuntime* pScript = pRecord->pScript;

	if ( pScript != NULL && pScript->procEventClose != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		XS_TcpConnView(pRecord, &tConn);
		pScript->procEventClose(pRecord->pHost, &tConn, iResult, pError);
		XS_ScriptLeave(pPrevious);
	}
	XS_RegistryRemove(pRecord->pRegistry, pRecord);
	xrtNetStreamDestroy(pStream);
	XS_TcpRecordRelease(pRecord);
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
	XS_ConnRecord* pRecord = (XS_ConnRecord*)pData;
	XS_StreamConn tConn;
	XS_ScriptRuntime* pScript;

	if ( !XS_TcpRecordRetain(pRecord) ) return;
	if ( xrtTlsStreamRef(pStream) == NULL ) {
		XS_TcpRecordRelease(pRecord);
		return;
	}
	pScript = pRecord->pScript;

	XS_RegistryTouch(pRecord);
	if ( pScript != NULL && pScript->procEventOpen != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		XS_TcpConnView(pRecord, &tConn);
		pScript->procEventOpen(pRecord->pHost, &tConn);
		XS_ScriptLeave(pPrevious);
	}
	xrtTlsStreamDestroy(pStream);
	XS_TcpRecordRelease(pRecord);
}

static void XS_TlsOnRead(xtlsstream* pStream, const xnetbuf* pBuffer, ptr pData)
{
	XS_ConnRecord* pRecord = (XS_ConnRecord*)pData;
	XS_StreamConn tConn;
	XS_ScriptRuntime* pScript;

	if ( !XS_TcpRecordRetain(pRecord) ) return;
	if ( xrtTlsStreamRef(pStream) == NULL ) {
		XS_TcpRecordRelease(pRecord);
		return;
	}
	pScript = pRecord->pScript;

	XS_RegistryTouch(pRecord);
	if ( pScript != NULL && pScript->procEventData != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		XS_TcpConnView(pRecord, &tConn);
		pScript->procEventData(pRecord->pHost, &tConn, (xnetbuf*)pBuffer);	/* 仅 Peek；tcps 消费走 xrtTlsStreamConsume */
		XS_ScriptLeave(pPrevious);
	}
	xrtTlsStreamDestroy(pStream);
	XS_TcpRecordRelease(pRecord);
}

static void XS_TlsOnEnd(xtlsstream* pStream, ptr pData)
{
	(void)pData;
	(void)xrtTlsStreamClose(pStream);
}

static void XS_TlsOnClose(xtlsstream* pStream, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_ConnRecord* pRecord = (XS_ConnRecord*)pData;
	XS_StreamConn tConn;
	XS_ScriptRuntime* pScript = pRecord->pScript;

	if ( pScript != NULL && pScript->procEventClose != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		XS_TcpConnView(pRecord, &tConn);
		pScript->procEventClose(pRecord->pHost, &tConn, iResult, pError);
		XS_ScriptLeave(pPrevious);
	}
	XS_RegistryRemove(pRecord->pRegistry, pRecord);
	xrtTlsStreamDestroy(pStream);
	XS_TcpRecordRelease(pRecord);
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
	xnetaddr tAddr;
	xnetaddr tTlsAddr;
	uint64 iIdle = 0;

	if ( pRuntime == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	pRuntime->pServer = pServer;
	pRuntime->pHost = pServer->DefaultHost;
	pRuntime->pGeneration = (XS_ServerGeneration*)pServer->Generation;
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
	if ( !xrtNetAddrParse(&tAddr, pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port) ) {
		snprintf(sErr, iErrCap, "tcp server '%s' addr parse failed", pServer->Name);
		return false;
	}
	if ( pServer->TLS && !xrtNetAddrParse(&tTlsAddr,
		pServer->IPTLS ? pServer->IPTLS : (pServer->IP ? pServer->IP : "0.0.0.0"),
		pServer->PortTLS) ) {
		snprintf(sErr, iErrCap, "tcps server '%s' tls addr parse failed", pServer->Name);
		return false;
	}
	if ( !XS_RegistryInit(&pRuntime->tRegistry) ) {
		snprintf(sErr, iErrCap, "registry init failed");
		return false;
	}
	if ( !XS_CustomReadUIntDefault(pServer->Custom, "idle_timeout", &iIdle,
		XS_IDLE_TIMEOUT_DEFAULT_MS, sErr, iErrCap) ) return false;
	if ( !XS_CustomReadUInt(pServer->Custom, "retire_timeout", &pRuntime->tRegistry.iRetireMs,
		sErr, iErrCap) ) return false;
	pRuntime->tRegistry.iIdleMs = iIdle;

	if ( pServer->TLS ) {
		if ( XS_TlsSharedContext() == NULL ) {
			snprintf(sErr, iErrCap, "tls context create failed");
			return false;
		}
		if ( !XS_TlsTableBuild(pServer, &pRuntime->tTls, sErr, iErrCap) ) return false;
		if ( pRuntime->tTls.iCount == 0 ) {
			snprintf(sErr, iErrCap, "tcps server '%s' has no tls_cert/tls_key host", pServer->Name);
			return false;
		}
		pRuntime->bTls = true;
	}
	if ( bStartEndpoint ) {
		pRuntime->pListenerSlot = XS_ListenerSlotCreate(pRuntime, pRuntime->pGeneration,
			pRuntime->bTls ? (void*)&pRuntime->tTls : NULL, false);
		if ( pRuntime->pListenerSlot == NULL ) {
			snprintf(sErr, iErrCap, "tcp listener slot create failed");
			return false;
		}
	}

	if ( bStartEndpoint ) {
		xnetlistenconfig tListen;
		xnetlistener* pListener;

		xrtNetListenConfigInit(&tListen);
		tListen.Address = tAddr;
		tListen.ReuseAddress = true;	/* Windows 默认独占，快速重绑 */
		tListen.ExclusiveAddress = false;	/* 与 ReuseAddress 互斥（配置校验） */
		if ( pServer->Backlog > 0 ) {
			tListen.Backlog = (int)pServer->Backlog;
		}
		XS_StreamApplyReceiveLimit(&tListen.Stream, pServer->RecvLimit);
		if ( !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_PLAIN) ) {
			return false;
		}
		pListener = xrtNetListen(pServer->Engine, &tListen,
			&g_XS_TcpListenerEvents, &g_XS_TcpStreamEvents, pRuntime->pListenerSlot);
		if ( pListener == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_PLAIN);
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			const xerror* pErr = xrtGetError();
			snprintf(sErr, iErrCap, "tcp server '%s' listen failed (port %u): %s", pServer->Name,
				pServer->Port, pErr != NULL ? xrtErrorMessage(pErr) : "unknown");
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_PLAIN, pListener) ) {
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			snprintf(sErr, iErrCap, "tcp server '%s' listener closed during start",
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
		tTlsListen.Tls.Identity = pRuntime->tTls.pEntries[0].pIdentity;	/* 无 SNI 回落 */
		tTlsListen.Tls.Select = XS_TlsSlotSelect;
		tTlsListen.Tls.SelectContext = pRuntime->pListenerSlot;
		if ( !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_TLS) ) {
			return false;
		}
		pTlsListener = xrtTlsListenerStart(pServer->Engine, &tTlsListen,
			&g_XS_TlsListenerEvents, NULL, pRuntime->pListenerSlot);
		if ( pTlsListener == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_TLS);
			snprintf(sErr, iErrCap, "tcps server '%s' listen failed (port %u)", pServer->Name, pServer->PortTLS);
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_TLS, pTlsListener) ) {
			snprintf(sErr, iErrCap, "tcps server '%s' listener closed during start",
				pServer->Name);
			return false;
		}
	}

	XS_RegistryWatch(&pRuntime->tRegistry, NULL);
	printf("[xs] server '%s' tcp%s %s on %s:%u", pServer->Name,
		pRuntime->bTls ? "+tcps" : "",
		bStartEndpoint ? "bound" : "prepared",
		pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port);
	if ( pRuntime->bTls ) {
		printf(" and %s:%u", pServer->IPTLS ? pServer->IPTLS :
			(pServer->IP ? pServer->IP : "0.0.0.0"), pServer->PortTLS);
	}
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
