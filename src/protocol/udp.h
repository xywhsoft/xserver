#ifndef XS_PROTOCOL_UDP_H
#define XS_PROTOCOL_UDP_H

/*
 * xs3 UDP 驱动（设计 §6.4）
 * xs 绑定 socket，数据报事件透传脚本 EventDgram；发送由脚本经
 * xrtNetUdpSendTo 自行处理（对端地址取自 xnetudpmessage.Remote）。
 */

#include <stdio.h>

#include "../sdk/xsbase.h"
#include "../core/config.h"
#include "../core/engine.h"
#include "../runtime/listener_slot.h"
#include "../script/script.h"

#include "../proxy/udp.h"

typedef struct XS_UdpRuntime {
	XS_ListenerSlot*	pListenerSlot;
	XS_ScriptRuntime*	pScript;
	xatomic32		tStopping;
	XS_PMap* proxy;
} XS_UdpRuntime;

static void XS_UdpOnReceive(xnetudp* pUdp, const xnetudpmessage* pMsg, ptr pData)
{
	void* runtime;
	XS_ServerGeneration* generation;

	if ( !XS_ListenerSlotAcquireConnection(pData, 0, &runtime, &generation) ) return;
	XS_UdpRuntime* r = runtime;
	if ( !xrtAtomic32Load(&r->tStopping, XMEMORY_ACQUIRE) ) {
		XS_ScriptRuntime* script = r->pScript;
		if ( script ) {
			XS_ScriptRuntime* previous = XS_ScriptEnter(script);
			script->procEventDgram(script->pHost, pUdp, pMsg);
			XS_ScriptLeave(previous);
		} else XS_PDatagramSend(r->proxy, pUdp, pMsg);
	}
	XS_GenerationConnectionRelease(generation);
}

static void XS_UdpOnClose(xnetudp* pUdp, xnetresult iResult, const xerror* pError, ptr pData)
{
	(void)iResult; (void)pError;
	XS_ListenerSlotResourceClose(pData, XS_LISTENER_RESOURCE_UDP);
	xrtNetUdpDestroy(pUdp);		/* Close 完成后释放调用方引用 */
}

static const xnetudpevents g_XS_UdpEvents = {
	NULL,			/* Open */
	XS_UdpOnReceive,
	NULL, NULL, NULL, NULL, NULL,
	XS_UdpOnClose
};

static bool XS_UdpStartEx(
	XS_ServerInfo* pServer,
	bool bStartEndpoint,
	char* sErr,
	size_t iErrCap)
{
	XS_UdpRuntime* pRuntime = (XS_UdpRuntime*)xrtCalloc(1, sizeof(XS_UdpRuntime));
	XS_HostInfo* host = pServer->DefaultHost;
	xnetaddr tAddr;
	xnetudpconfig tCfg;
	xnetudp* pUdp;

	if ( pRuntime == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	xrtAtomic32Init(&pRuntime->tStopping, 0);
	pServer->Runtime = pRuntime;
	xvalue* proxy = XS_PGet(pServer->Custom, "proxy");
	if ( !proxy ) {
		pRuntime->pScript = XS_ScriptAcquireHost(host);
		if ( !pRuntime->pScript && host->Runtime ) {
			snprintf(sErr, iErrCap, "udp server '%s' cannot acquire generation", pServer->Name);
			return false;
		}
		if ( !pRuntime->pScript || !pRuntime->pScript->procEventDgram ) {
			snprintf(sErr, iErrCap, "udp server '%s' requires script exporting EventDgram", pServer->Name);
			return false;
		}
	}
	if ( !xrtNetAddrParse(&tAddr, pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port) ) {
		snprintf(sErr, iErrCap, "udp server '%s' addr parse failed", pServer->Name);
		return false;
	}
	xrtNetUdpConfigInit(&tCfg);
	if ( pServer->RecvLimit > 0 ) {
		tCfg.ReceiveSize = pServer->RecvLimit;
	}
	if ( proxy ) {
		pRuntime->proxy = xrtCalloc(1, sizeof(*pRuntime->proxy));
		if ( host->Runtime || !pRuntime->proxy ||
		     !XS_PMapInit(pRuntime->proxy, pServer, proxy, xrtNetAddrIsUnspecified(&tAddr)) ) {
			snprintf(sErr,iErrCap,"udp server '%s' invalid proxy",pServer->Name);
			return false;
		}
		/* The listener survives reloads. Only recv_limit is immutable.
		 * Apply max_datagram on each generation after checking truncation. */
		if ( !pServer->RecvLimit ) tCfg.ReceiveSize=65507;
		if ( pRuntime->proxy->wildcard ) tCfg.ReceiveMeta=XNET_DGRAM_META_DESTINATION;
	}
	if ( bStartEndpoint ) {
		XS_ListenerSlot* slot = XS_ListenerSlotCreate(pRuntime, pServer->Generation, NULL, false);
		pRuntime->pListenerSlot = slot;
		if ( !XS_ListenerSlotResourceAdd(slot, XS_LISTENER_RESOURCE_UDP) ) {
			snprintf(sErr, iErrCap, "udp server '%s' listener slot failed", pServer->Name);
			return false;
		}
		pUdp = xrtNetUdpBind(pServer->Engine, &tAddr, 0, &tCfg, &g_XS_UdpEvents, slot);
		if ( pUdp == NULL ) {
			XS_ListenerSlotResourceCancel(slot, XS_LISTENER_RESOURCE_UDP);
			snprintf(sErr, iErrCap, "udp server '%s' bind failed (port %u)", pServer->Name, pServer->Port);
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(slot, XS_LISTENER_RESOURCE_UDP, pUdp) ) {
			snprintf(sErr, iErrCap, "udp server '%s' listener attach failed", pServer->Name);
			return false;
		}
	}
	printf("[xs] server '%s' udp %s on %s:%u\n", pServer->Name,
		bStartEndpoint ? "bound" : "prepared",
		pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port);
	return true;
}

static void XS_UdpStop(void* data)
{
	XS_UdpRuntime* pRuntime = data;
	XS_ListenerSlot* pSlot;
	XS_ListenerResources tResources;

	if ( pRuntime == NULL ) return;
	if ( xrtAtomic32Exchange(&pRuntime->tStopping, 1, XMEMORY_ACQ_REL) != 0 ) return;
	pSlot = pRuntime->pListenerSlot;
	pRuntime->pListenerSlot = NULL;
	if ( pSlot != NULL && XS_ListenerSlotBeginClose(pSlot, pRuntime, &tResources) &&
	     tResources.pUdp != NULL ) {
		xrtNetUdpClose(tResources.pUdp);	/* Close 回调里 Destroy */
		xrtNetUdpDestroy(tResources.pUdp);
	}
}

static void XS_UdpUnit(void* data)
{
	XS_UdpRuntime* pRuntime = data;
	if ( pRuntime == NULL ) return;
	if ( pRuntime->proxy ) {
		XS_PUnshare(pRuntime->proxy->group.quota);
		xrtFree(pRuntime->proxy->buckets);
		xrtFree(pRuntime->proxy);
	}
	XS_ScriptRelease(pRuntime->pScript);
	xrtFree(pRuntime);
}

#endif
