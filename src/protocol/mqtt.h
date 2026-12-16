#ifndef XS_PROTOCOL_MQTT_H
#define XS_PROTOCOL_MQTT_H

#ifdef XS_USE_XMQTT

#include <xmqtt/server.h>
#include "stream.h"

typedef struct XS_MqttBroker {
	volatile int32 iReferences;
	xmqttserver* pServer;
	xmqttserverconfig tConfig;
	char* sUsername;
	char* sPassword;
	size_t iPasswordBytes;
} XS_MqttBroker;

typedef struct XS_MqttRuntime {
	XS_ListenerSlot* pSlot;
	XS_MqttBroker* pBroker;
} XS_MqttRuntime;

/* Broker 回调只引用 Broker 自己的配置；保留监听器换代时可独立回收 XS 旧代。 */
static xmqttserverpermission XS_MqttAuthorize(
	xmqttversion iVersion, const xmqttconnectpacket* pConnect, ptr pData)
{
	const XS_MqttBroker* pBroker = pData;
	unsigned char iMismatch = 0;
	size_t i;
	(void)iVersion;

	if ( !pConnect->HasUsername || !pConnect->HasPassword ||
	     !xrtStrEqual(pConnect->Username, xrtStrView(pBroker->sUsername)) ||
	     pConnect->Password.Size != pBroker->iPasswordBytes ) return XMQTT_SERVER_DENY;
	for ( i = 0; i < pBroker->iPasswordBytes; i++ ) {
		iMismatch |= (unsigned char)pBroker->sPassword[i] ^ pConnect->Password.Data[i];
	}
	return iMismatch == 0 ? XMQTT_SERVER_ALLOW : XMQTT_SERVER_DENY;
}

static bool XS_MqttConfigure(XS_MqttBroker* pBroker, const XS_ServerInfo* pServer,
	const xnetaddr* pAddress, char* sErr, size_t iErrCap)
{
	xvalue* pOptions = xrtValueObjectGet(pServer->Custom, XRT_STR_LITERAL("mqtt"));
	xmqttserverconfig* pConfig = &pBroker->tConfig;
	xvalue* pLimit = xrtValueObjectGet(pServer->Custom, XRT_STR_LITERAL("connection_limit"));
	uint32 iConnectionLimit = ((const XS_ServerGeneration*)pServer->Generation)->iConnectionLimit;
	xvalue* pUser;
	xvalue* pEnv;
	xvalue* pAllow311;
	xstrview tUser, tEnv;
	char* sEnv;

	(void)xmqttServerConfigInit(pConfig);
	if ( pLimit != NULL || iConnectionLimit < pConfig->MaxConnections ) {
		pConfig->MaxConnections = iConnectionLimit;
	}
	if ( pServer->RecvLimit != 0 ) {
		if ( pServer->RecvLimit < 2 || pServer->RecvLimit > XMQTT_PACKET_MAX_BYTES ) {
			snprintf(sErr, iErrCap, "mqtt recv_limit out of range (2..%u)", XMQTT_PACKET_MAX_BYTES);
			return false;
		}
		pConfig->Codec.MaxPacketBytes = pServer->RecvLimit;
	}
	if ( pOptions != NULL && xrtValueType(pOptions) != XVALUE_OBJECT ) {
		snprintf(sErr, iErrCap, "field 'mqtt' expect object");
		return false;
	}
	pUser = pOptions != NULL ? xrtValueObjectGet(pOptions, XRT_STR_LITERAL("username")) : NULL;
	pEnv = pOptions != NULL ? xrtValueObjectGet(pOptions, XRT_STR_LITERAL("password_env")) : NULL;
	pAllow311 = pOptions != NULL ? xrtValueObjectGet(pOptions, XRT_STR_LITERAL("allow_311")) : NULL;
	if ( pAllow311 != NULL && !xrtValueGetBool(pAllow311, &pConfig->Allow311) ) {
		snprintf(sErr, iErrCap, "field 'mqtt.allow_311' expect bool");
		return false;
	}
	if ( pUser == NULL && pEnv == NULL ) {
		if ( xrtNetAddrIsLoopback(pAddress) ) return true;
		snprintf(sErr, iErrCap, "mqtt server '%s' requires authentication outside loopback", pServer->Name);
		return false;
	}
	if ( pUser == NULL || !xrtValueGetString(pUser, &tUser) || tUser.Size == 0 ||
	     tUser.Size > UINT16_MAX || !xmqttUtf8StringCheck(tUser, XMQTT_UTF8_REJECT_DISALLOWED, NULL) ||
	     pEnv == NULL || !xrtValueGetString(pEnv, &tEnv) || tEnv.Size == 0 ||
	     !XS_TextValid(tEnv.Data, tEnv.Size, XS_CONFIG_STRING_LIMIT) ||
	     memchr(tEnv.Data, '=', tEnv.Size) != NULL ) {
		snprintf(sErr, iErrCap, "mqtt authentication requires valid username and password_env strings");
		return false;
	}
	pBroker->sUsername = xrtStrDupN(tUser.Data, tUser.Size);
	sEnv = xrtStrDupN(tEnv.Data, tEnv.Size);
	if ( pBroker->sUsername == NULL || sEnv == NULL ) {
		xrtFree(sEnv);
		snprintf(sErr, iErrCap, "out of memory preparing mqtt authentication");
		return false;
	}
	pBroker->sPassword = xrtEnvGet(sEnv);
	xrtFree(sEnv);
	if ( pBroker->sPassword != NULL ) pBroker->iPasswordBytes = strlen(pBroker->sPassword);
	if ( pBroker->iPasswordBytes == 0 || pBroker->iPasswordBytes > UINT16_MAX ) {
		snprintf(sErr, iErrCap, "mqtt password environment variable must contain 1..65535 bytes");
		return false;
	}
	pConfig->Authorize = XS_MqttAuthorize;
	pConfig->User = pBroker;
	return true;
}

static void XS_MqttBrokerRelease(XS_MqttBroker* pBroker)
{
	if ( pBroker == NULL || xrtRefRelease(&pBroker->iReferences) != 0 ) return;
	if ( pBroker->pServer != NULL ) {
		/* Unit runs on an owner/reaper thread. All Accept callbacks holding this
		 * Broker have returned. WaitFor also retires Broker-owned streams/timers. */
		(void)xmqttServerClose(pBroker->pServer);
		if ( xmqttServerWaitFor(pBroker->pServer, XRT_WAIT_FOREVER) != XWAIT_OK ||
		     !xmqttServerDestroy(pBroker->pServer) ) {
			fputs("[xs] mqtt broker failed to retire\n", stderr);
			abort();
		}
	}
	if ( pBroker->sPassword != NULL ) xrtSecureZero(pBroker->sPassword, pBroker->iPasswordBytes);
	xrtFree(pBroker->sPassword);
	xrtFree(pBroker->sUsername);
	xrtFree(pBroker);
}

static bool XS_MqttOnAccept(xnetlistener* pListener, xnetstream* pStream, ptr pData)
{
	XS_MqttRuntime* pRuntime;
	XS_ServerGeneration* pGeneration;
	bool bAttached;
	(void)pListener;
	if ( !XS_ListenerSlotAcquireConnection(pData, 0, (void**)&pRuntime, &pGeneration) ) return false;
	bAttached = xmqttServerAttach(pRuntime->pBroker->pServer, pStream);
	/* This lease only protects the handoff into XRT. The Broker owns and
	 * counts the stream after Attach, independently of the XS generation. */
	XS_GenerationConnectionRelease(pGeneration);
	return bAttached;
}

static void XS_MqttOnListenerClose(xnetlistener* pListener, ptr pData)
{
	XS_ListenerSlotResourceClose(pData, XS_LISTENER_RESOURCE_PLAIN);
	xrtNetListenerDestroy(pListener);
}

static const xnetlistenerevents g_XS_MqttListenerEvents = {
	.Accept = XS_MqttOnAccept,
	.Close = XS_MqttOnListenerClose
};

static bool XS_MqttStartEx(XS_ServerInfo* pServer, bool bStartEndpoint,
	char* sErr, size_t iErrCap)
{
	xnetlistenconfig tListen;
	xnetlistener* pListener;
	XS_MqttRuntime* pRuntime = xrtCalloc(1, sizeof(*pRuntime));

	if ( pRuntime == NULL ) goto OutOfMemory;
	pServer->Runtime = pRuntime;
	pRuntime->pBroker = xrtCalloc(1, sizeof(*pRuntime->pBroker));
	if ( pRuntime->pBroker == NULL ) goto OutOfMemory;
	pRuntime->pBroker->iReferences = 1;

	xrtNetListenConfigInit(&tListen);
	if ( !xrtNetAddrParse(&tListen.Address, pServer->IP, pServer->Port) ) {
		snprintf(sErr, iErrCap, "mqtt server '%s' invalid listen address", pServer->Name);
		return false;
	}
	if ( !XS_MqttConfigure(pRuntime->pBroker, pServer, &tListen.Address, sErr, iErrCap) ) return false;
	if ( !bStartEndpoint ) return true;
	if ( !xmqttServerCreate(pServer->Engine, &pRuntime->pBroker->tConfig, &pRuntime->pBroker->pServer) ) {
		snprintf(sErr, iErrCap, "mqtt server '%s' broker create failed", pServer->Name);
		return false;
	}
	pRuntime->pSlot = XS_ListenerSlotCreate(pRuntime, pServer->Generation, NULL, false);
	if ( !XS_ListenerSlotResourceAdd(pRuntime->pSlot, XS_LISTENER_RESOURCE_PLAIN) ) {
		snprintf(sErr, iErrCap, "mqtt server '%s' listener slot create failed", pServer->Name);
		return false;
	}
	tListen.ReuseAddress = true;
	tListen.ExclusiveAddress = false;
	if ( pServer->Backlog > 0 ) tListen.Backlog = (int)pServer->Backlog;
	XS_StreamApplyReceiveLimit(&tListen.Stream, pRuntime->pBroker->tConfig.Codec.MaxPacketBytes);
	pListener = xrtNetListen(pServer->Engine, &tListen, &g_XS_MqttListenerEvents, NULL, pRuntime->pSlot);
	if ( pListener == NULL ) {
		const xerror* pError = xrtGetError();
		XS_ListenerSlotResourceCancel(pRuntime->pSlot, XS_LISTENER_RESOURCE_PLAIN);
		snprintf(sErr, iErrCap, "mqtt server '%s' listen failed (port %u): %s", pServer->Name,
			pServer->Port, pError != NULL ? xrtErrorMessage(pError) : "unknown");
		return false;
	}
	if ( !XS_ListenerSlotResourceAttach(pRuntime->pSlot, XS_LISTENER_RESOURCE_PLAIN, pListener) ) {
		snprintf(sErr, iErrCap, "mqtt server '%s' listener closed during start", pServer->Name);
		return false;
	}
	printf("[xs] server '%s' mqtt bound on %s:%u\n", pServer->Name, pServer->IP, pServer->Port);
	return true;

OutOfMemory:
	snprintf(sErr, iErrCap, "out of memory preparing mqtt server '%s'", pServer->Name);
	return false;
}

static bool XS_MqttCanHandoff(const XS_MqttRuntime* pOld, const XS_MqttRuntime* pNew)
{
	const XS_MqttBroker* a = pOld->pBroker;
	const XS_MqttBroker* b = pNew->pBroker;
	return a->pServer != NULL && b->pServer == NULL &&
	       a->tConfig.MaxConnections == b->tConfig.MaxConnections &&
	       a->tConfig.Codec.MaxPacketBytes == b->tConfig.Codec.MaxPacketBytes &&
	       a->tConfig.Allow311 == b->tConfig.Allow311 &&
	       ((a->sUsername == NULL && b->sUsername == NULL) ||
	        (a->sUsername != NULL && b->sUsername != NULL && strcmp(a->sUsername, b->sUsername) == 0 &&
	         strcmp(a->sPassword, b->sPassword) == 0));
}

static bool XS_MqttHandoff(XS_MqttRuntime* pOld, XS_MqttRuntime* pNew, XS_ServerGeneration* pGeneration)
{
	XS_MqttBroker* pBroker = pOld->pBroker;
	if ( !XS_MqttCanHandoff(pOld, pNew) || xrtRefRetain(&pBroker->iReferences) <= 0 ) return false;
	if ( !XS_ListenerSlotHandoff(pOld->pSlot, pOld, pNew, pGeneration, NULL) ) {
		XS_MqttBrokerRelease(pBroker);
		return false;
	}
	XS_MqttBrokerRelease(pNew->pBroker);
	pNew->pBroker = pBroker;
	pNew->pSlot = pOld->pSlot;
	pOld->pSlot = NULL;
	return true;
}

static void XS_MqttStop(void* data)
{
	XS_MqttRuntime* pRuntime = data;
	XS_ListenerResources tResources = {0};
	XS_ListenerSlot* pSlot;
	xnetlistener* pListener;
	if ( pRuntime == NULL || pRuntime->pSlot == NULL ) return;
	pSlot = pRuntime->pSlot;
	pRuntime->pSlot = NULL;
	if ( XS_ListenerSlotBeginClose(pSlot, pRuntime, &tResources) ) {
		pListener = tResources.pPlain;
		if ( pListener != NULL ) {
			(void)xrtNetListenerClose(pListener);
			xrtNetListenerDestroy(pListener);
		}
	}
	(void)xmqttServerClose(pRuntime->pBroker->pServer);
}

static void XS_MqttUnit(void* data)
{
	XS_MqttRuntime* pRuntime = data;
	if ( pRuntime == NULL ) return;
	XS_MqttBrokerRelease(pRuntime->pBroker);
	xrtFree(pRuntime);
}

#endif
#endif
