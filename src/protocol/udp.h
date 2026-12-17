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
	XS_ServerInfo*		pServer;
	XS_HostInfo*		pHost;		/* DefaultHost：回调挂载点 */
	XS_ListenerSlot*	pListenerSlot;
	XS_ServerGeneration*	pGeneration;
	XS_ScriptRuntime*	pScript;
	xatomic32		tStopping;
	XS_PMap proxy;
} XS_UdpRuntime;

static void XS_UdpOnReceive(xnetudp* pUdp, const xnetudpmessage* pMsg, ptr pData)
{
	XS_ListenerSlot* pSlot = (XS_ListenerSlot*)pData;
	XS_UdpRuntime* pRuntime = NULL;
	XS_ServerGeneration* pGeneration = NULL;
	XS_ScriptRuntime* pScript;

	if ( !XS_ListenerSlotAcquireConnection(pSlot, 0, (void**)&pRuntime, &pGeneration) ) return;
	if ( xrtAtomic32Load(&pRuntime->tStopping, XMEMORY_ACQUIRE) != 0 ) {
		XS_GenerationConnectionRelease(pGeneration);
		return;
	}
	pScript = pRuntime->pScript;
	if ( pRuntime->proxy.buckets ) XS_PDatagramSend(&pRuntime->proxy,pUdp,pMsg);
	else if ( pScript != NULL && pScript->procEventDgram != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		pScript->procEventDgram(pRuntime->pHost, pUdp, pMsg);
		XS_ScriptLeave(pPrevious);
	}
	XS_GenerationConnectionRelease(pGeneration);
}

static void XS_UdpOnClose(xnetudp* pUdp, xnetresult iResult, const xerror* pError, ptr pData)
{
	XS_ListenerSlot* pSlot = (XS_ListenerSlot*)pData;

	(void)iResult; (void)pError;
	XS_ListenerSlotResourceClose(pSlot, XS_LISTENER_RESOURCE_UDP);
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
	XS_ScriptRuntime* pScript = (XS_ScriptRuntime*)pServer->DefaultHost->Runtime;
	xnetaddr tAddr;
	xnetudpconfig tCfg;
	xnetudp* pUdp;

	if ( pRuntime == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	pRuntime->pServer = pServer;
	pRuntime->pHost = pServer->DefaultHost;
	pRuntime->pGeneration = (XS_ServerGeneration*)pServer->Generation;
	xrtAtomic32Init(&pRuntime->tStopping, 0);
	pServer->Runtime = pRuntime;
	xvalue* proxy=XS_PGet(pServer->Custom,"proxy");
	if ( !proxy && (pScript == NULL || pScript->procEventDgram == NULL) ) {
		snprintf(sErr, iErrCap, "udp server '%s' requires script exporting EventDgram", pServer->Name);
		return false;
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
		if ( pScript || !XS_PMapInit(&pRuntime->proxy,pServer,proxy,xrtNetAddrIsUnspecified(&tAddr)) ) {
			snprintf(sErr,iErrCap,"udp server '%s' invalid proxy",pServer->Name);
			return false;
		}
		/* The listener survives reloads. Only recv_limit is immutable.
		 * Apply max_datagram on each generation after checking truncation. */
		if ( !pServer->RecvLimit ) tCfg.ReceiveSize=65507;
		if ( pRuntime->proxy.wildcard ) tCfg.ReceiveMeta=XNET_DGRAM_META_DESTINATION;
	} else pRuntime->pScript = XS_ScriptAcquireHost(pServer->DefaultHost);
	if ( !proxy && pRuntime->pScript == NULL ) {
		snprintf(sErr, iErrCap, "udp server '%s' cannot acquire generation", pServer->Name);
		return false;
	}
	if ( bStartEndpoint ) {
		pRuntime->pListenerSlot = XS_ListenerSlotCreate(pRuntime, pRuntime->pGeneration,
			NULL, false);
		if ( pRuntime->pListenerSlot == NULL ||
		     !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
			XS_LISTENER_RESOURCE_UDP) ) {
			snprintf(sErr, iErrCap, "udp server '%s' listener slot failed", pServer->Name);
			return false;
		}
		pUdp = xrtNetUdpBind(pServer->Engine, &tAddr, 0, &tCfg,
			&g_XS_UdpEvents, pRuntime->pListenerSlot);
		if ( pUdp == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_UDP);
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			snprintf(sErr, iErrCap, "udp server '%s' bind failed (port %u)", pServer->Name, pServer->Port);
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
			XS_LISTENER_RESOURCE_UDP, pUdp) ) {
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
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

	if ( pRuntime == NULL ) {
		return;
	}
	if ( xrtAtomic32Exchange(&pRuntime->tStopping, 1, XMEMORY_ACQ_REL) != 0 ) return;
	pSlot = pRuntime->pListenerSlot;
	pRuntime->pListenerSlot = NULL;
	if ( pSlot != NULL && XS_ListenerSlotBeginClose(pSlot, pRuntime, &tResources) &&
	     tResources.pUdp != NULL ) {
		xrtNetUdpClose((xnetudp*)tResources.pUdp);	/* Close 回调里 Destroy */
		xrtNetUdpDestroy((xnetudp*)tResources.pUdp);
	}
}

static void XS_UdpUnit(void* data)
{
	XS_UdpRuntime* pRuntime = data;
	if ( pRuntime == NULL ) return;
	XS_PUnshare(pRuntime->proxy.group.quota);
	xrtFree(pRuntime->proxy.group.lanes);
	xrtFree(pRuntime->proxy.buckets);
	XS_ScriptRelease(pRuntime->pScript);
	if ( pRuntime->pListenerSlot != NULL ) {
		XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
		pRuntime->pListenerSlot = NULL;
	}
	xrtFree(pRuntime);
}

#endif
