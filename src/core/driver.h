#ifndef XS_CORE_DRIVER_H
#define XS_CORE_DRIVER_H

/*
 * 单 server 驱动启停抽象：启动装配、停机收口、四阶段停机与在线重建共用。
 * 依赖各协议驱动的 Start/Stop/Unit（protocol 头文件）。
 */

#include <stdio.h>
#include <string.h>

#include "config.h"
#include "engine.h"
#include "../protocol/http.h"
#include "../protocol/stream.h"
#include "../protocol/ws.h"
#include "../protocol/udp.h"
#include "../protocol/xrudp.h"
#include "../protocol/mqtt.h"

static void XS_ServerDriverUnit(XS_ServerInfo* pServer);

/* 单 server 驱动启停（启动装配与在线重建共用） */
static bool XS_ServerDriverStartEx(
	XS_ServerInfo* pServer,
	bool bStartEndpoint,
	bool bAcceptEndpoint,
	char* sErr,
	size_t iErrCap)
{
	if ( pServer->Generation == NULL && XS_GenerationCreate(pServer) == NULL ) {
		snprintf(sErr, iErrCap, "server '%s' generation create failed", pServer->Name);
		return false;
	}
	if ( strcmp(pServer->Class, "custom") == 0 ) {
		pServer->State = XS_RUN_RUNNING;
		printf("[xs] server '%s' custom ready (manual assembly)\n", pServer->Name);
		return true;
	}
	if ( XS_ClassIsHttp(pServer->Class) ) {
		if ( XS_HttpStartEx(pServer, bStartEndpoint, bAcceptEndpoint, sErr, iErrCap) ) return true;
		XS_HttpStop((XS_HttpRuntime*)pServer->Runtime);
		XS_ServerDriverUnit(pServer);
		return false;
	}
	if ( strcmp(pServer->Class, "tcp") == 0 ) {
		if ( XS_TcpStartEx(pServer, bStartEndpoint, bAcceptEndpoint, sErr, iErrCap) ) return true;
		XS_TcpStop((XS_TcpRuntime*)pServer->Runtime);
		XS_ServerDriverUnit(pServer);
		return false;
	}
	if ( strcmp(pServer->Class, "ws") == 0 ) {
		if ( XS_WsStartEx(pServer, bStartEndpoint, bAcceptEndpoint, sErr, iErrCap) ) return true;
		XS_WsStop((XS_WsRuntime*)pServer->Runtime);
		XS_ServerDriverUnit(pServer);
		return false;
	}
	if ( strcmp(pServer->Class, "udp") == 0 ) {
		if ( XS_UdpStartEx(pServer, bStartEndpoint, bAcceptEndpoint, sErr, iErrCap) ) return true;
		XS_UdpStop((XS_UdpRuntime*)pServer->Runtime);
		XS_ServerDriverUnit(pServer);
		return false;
	}
	if ( strcmp(pServer->Class, "xrudp") == 0 ) {
#ifdef XS_USE_XRUDP
		if ( XS_RudpStartEx(pServer, bStartEndpoint, bAcceptEndpoint, sErr, iErrCap) ) return true;
		XS_RudpStop((XS_RudpRuntime*)pServer->Runtime);
		XS_ServerDriverUnit(pServer);
#else
		snprintf(sErr, iErrCap, "class 'xrudp' requires an xs build with the xrudp extension");
#endif
		return false;
	}
	if ( strcmp(pServer->Class, "mqtt") == 0 ) {
#ifdef XS_USE_XMQTT
		if ( XS_MqttStartEx(pServer, bStartEndpoint, bAcceptEndpoint, sErr, iErrCap) ) return true;
		XS_MqttStop(pServer->Runtime);
		XS_ServerDriverUnit(pServer);
#else
		snprintf(sErr, iErrCap, "class 'mqtt' requires an xs build with the xmqtt extension");
#endif
		return false;
	}
	snprintf(sErr, iErrCap, "unknown class '%s'", pServer->Class);
	return false;
}

static XS_ListenerSlot* XS_ServerDriverListenerSlot(
	XS_ServerInfo* pServer,
	void** ppExpectedRuntime)
{
	if ( ppExpectedRuntime != NULL ) *ppExpectedRuntime = NULL;
	if ( pServer == NULL || pServer->Runtime == NULL || ppExpectedRuntime == NULL ) return NULL;
	if ( XS_ClassIsHttp(pServer->Class) ) {
		XS_HttpRuntime* pRuntime = (XS_HttpRuntime*)pServer->Runtime;
		*ppExpectedRuntime = pRuntime;
		return pRuntime->pListenerSlot;
	}
	if ( strcmp(pServer->Class, "tcp") == 0 ) {
		XS_TcpRuntime* pRuntime = (XS_TcpRuntime*)pServer->Runtime;
		*ppExpectedRuntime = pRuntime;
		return pRuntime->pListenerSlot;
	}
	if ( strcmp(pServer->Class, "ws") == 0 ) {
		XS_WsRuntime* pRuntime = (XS_WsRuntime*)pServer->Runtime;
		*ppExpectedRuntime = pRuntime;
		return pRuntime->pListenerSlot;
	}
	if ( strcmp(pServer->Class, "udp") == 0 ) {
		XS_UdpRuntime* pRuntime = (XS_UdpRuntime*)pServer->Runtime;
		*ppExpectedRuntime = pRuntime;
		return pRuntime->pListenerSlot;
	}
#ifdef XS_USE_XRUDP
	if ( strcmp(pServer->Class, "xrudp") == 0 ) {
		XS_RudpRuntime* runtime = pServer->Runtime;
		*ppExpectedRuntime = runtime;
		return runtime->Slot;
	}
#endif
#ifdef XS_USE_XMQTT
	if ( strcmp(pServer->Class, "mqtt") == 0 ) {
		XS_MqttRuntime* pRuntime = pServer->Runtime;
		*ppExpectedRuntime = pRuntime;
		return pRuntime->pSlot;
	}
#endif
	return NULL;
}

static bool XS_ServerDriverHandoff(XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
	if ( pOld == NULL || pNew == NULL || strcmp(pOld->Class, pNew->Class) != 0 ) return false;
	if ( XS_ClassIsHttp(pOld->Class) ) {
		return XS_HttpHandoff((XS_HttpRuntime*)pOld->Runtime, (XS_HttpRuntime*)pNew->Runtime);
	}
	if ( strcmp(pOld->Class, "tcp") == 0 ) {
		return XS_TcpHandoff((XS_TcpRuntime*)pOld->Runtime, (XS_TcpRuntime*)pNew->Runtime);
	}
	if ( strcmp(pOld->Class, "ws") == 0 ) {
		return XS_WsHandoff((XS_WsRuntime*)pOld->Runtime, (XS_WsRuntime*)pNew->Runtime);
	}
	if ( strcmp(pOld->Class, "udp") == 0 ) {
		return XS_UdpHandoff((XS_UdpRuntime*)pOld->Runtime, (XS_UdpRuntime*)pNew->Runtime);
	}
#ifdef XS_USE_XRUDP
	if ( strcmp(pOld->Class, "xrudp") == 0 ) return XS_RudpHandoff(pOld->Runtime, pNew->Runtime);
#endif
#ifdef XS_USE_XMQTT
	if ( strcmp(pOld->Class, "mqtt") == 0 ) return XS_MqttHandoff(pOld->Runtime, pNew->Runtime, pNew->Generation);
#endif
	return false;
}

static bool XS_ServerDriverCanHandoff(XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
	XS_ListenerSlot* pSlot;
	void* pExpected = NULL;

	if ( pOld == NULL || pNew == NULL || pOld->Runtime == NULL || pNew->Runtime == NULL ||
	     strcmp(pOld->Class, pNew->Class) != 0 ) return false;
#ifdef XS_USE_XRUDP
	if ( strcmp(pOld->Class, "xrudp") == 0 && !XS_RudpCanHandoff(pOld->Runtime, pNew->Runtime) ) return false;
#endif
#ifdef XS_USE_XMQTT
	if ( strcmp(pOld->Class, "mqtt") == 0 && !XS_MqttCanHandoff(pOld->Runtime, pNew->Runtime) ) {
		printf("[xs] mqtt server '%s' cannot change broker settings on a retained listener\n", pOld->Name);
		return false;
	}
#endif
	pSlot = XS_ServerDriverListenerSlot(pOld, &pExpected);
	return XS_ListenerSlotCanHandoff(pSlot, pExpected);
}

/* 候选新端点已经 bind，但在 topology 事务提交前拒绝所有连接。 */
static bool XS_ServerDriverCanActivate(XS_ServerInfo* pServer)
{
	XS_ListenerSlot* pSlot;
	void* pExpected = NULL;

	if ( pServer == NULL ) return false;
	if ( !pServer->Enabled ) return true;
	pSlot = XS_ServerDriverListenerSlot(pServer, &pExpected);
	return XS_ListenerSlotCanActivate(pSlot, pExpected);
}

static bool XS_ServerDriverActivate(XS_ServerInfo* pServer)
{
	XS_ListenerSlot* pSlot;
	void* pExpected = NULL;

	if ( pServer == NULL ) return false;
	if ( !pServer->Enabled ) return true;
	pSlot = XS_ServerDriverListenerSlot(pServer, &pExpected);
	return XS_ListenerSlotActivate(pSlot, pExpected);
}

static void XS_ServerDriverDeactivate(XS_ServerInfo* pServer)
{
	XS_ListenerSlot* pSlot;
	void* pExpected = NULL;

	if ( pServer == NULL || !pServer->Enabled ) return;
	pSlot = XS_ServerDriverListenerSlot(pServer, &pExpected);
	XS_ListenerSlotDeactivate(pSlot, pExpected);
}

static void XS_ServerDriverStop(XS_ServerInfo* pServer)
{
	if ( pServer == NULL ) return;
	if ( strcmp(pServer->Class, "tcp") == 0 ) {
		XS_TcpStop((XS_TcpRuntime*)pServer->Runtime);
	} else if ( XS_ClassIsHttp(pServer->Class) ) {
		XS_HttpStop((XS_HttpRuntime*)pServer->Runtime);
	} else if ( strcmp(pServer->Class, "ws") == 0 ) {
		XS_WsStop((XS_WsRuntime*)pServer->Runtime);
	} else if ( strcmp(pServer->Class, "udp") == 0 ) {
		XS_UdpStop((XS_UdpRuntime*)pServer->Runtime);
	}
#ifdef XS_USE_XRUDP
	else if ( strcmp(pServer->Class, "xrudp") == 0 ) XS_RudpStop(pServer->Runtime);
#endif
#ifdef XS_USE_XMQTT
	else if ( strcmp(pServer->Class, "mqtt") == 0 ) XS_MqttStop(pServer->Runtime);
#endif
}

/* 脚本协议的已接入连接仅在进程退出时主动关闭，MQTT 连接由 Broker 收口。 */
static void XS_ServerDriverCloseConnections(XS_ServerInfo* pServer)
{
	if ( pServer == NULL || pServer->Runtime == NULL ) return;
	if ( strcmp(pServer->Class, "tcp") == 0 ) {
		XS_TcpCloseConnections((XS_TcpRuntime*)pServer->Runtime);
	} else if ( XS_ClassIsHttp(pServer->Class) ) {
		XS_HttpCloseConnections((XS_HttpRuntime*)pServer->Runtime);
	} else if ( strcmp(pServer->Class, "ws") == 0 ) {
		XS_WsCloseConnections((XS_WsRuntime*)pServer->Runtime);
	}
}

static void XS_ServerDriverUnit(XS_ServerInfo* pServer)
{
	if ( strcmp(pServer->Class, "tcp") == 0 ) {
		XS_TcpUnit((XS_TcpRuntime*)pServer->Runtime);
	} else if ( XS_ClassIsHttp(pServer->Class) ) {
		XS_HttpUnit((XS_HttpRuntime*)pServer->Runtime);
	} else if ( strcmp(pServer->Class, "ws") == 0 ) {
		XS_WsUnit((XS_WsRuntime*)pServer->Runtime);
	} else if ( strcmp(pServer->Class, "udp") == 0 ) {
		XS_UdpUnit((XS_UdpRuntime*)pServer->Runtime);
	}
#ifdef XS_USE_XRUDP
	else if ( strcmp(pServer->Class, "xrudp") == 0 ) XS_RudpUnit(pServer->Runtime);
#endif
#ifdef XS_USE_XMQTT
	else if ( strcmp(pServer->Class, "mqtt") == 0 ) XS_MqttUnit(pServer->Runtime);
#endif
	pServer->Runtime = NULL;
}

static bool XS_HostHasScript(XS_HostInfo* pHost)
{
	return pHost->DevFile != NULL && pHost->DevFile[0] != '\0' &&
	       (pHost->DevLang == NULL || strcmp(pHost->DevLang, "c") == 0);
}

static bool XS_ServerScriptsLoad(XS_ServerInfo* pServer)
{
	if ( strcmp(pServer->Class, "mqtt") == 0 ) return true;
#ifndef XS_USE_XRUDP
	if ( strcmp(pServer->Class, "xrudp") == 0 ) {
		printf("[xs] class 'xrudp' requires an xs build with the xrudp extension\n");
		return false;
	}
#endif
	bool bVirtualHosts = XS_ClassIsHttp(pServer->Class) ||
		strcmp(pServer->Class, "ws") == 0;
	uint32 iCount = bVirtualHosts ? pServer->HostCount + 1 : 1;
	uint32 i;

	if ( bVirtualHosts ) {
		XS_VHostTable tCheck;
		char sErr[256];

		if ( !XS_VHostTableBuild(pServer, &tCheck, sErr, sizeof(sErr)) ) {
			printf("[xs] server '%s' virtual host config invalid: %s\n",
				pServer->Name, sErr);
			return false;
		}
		XS_VHostTableUnit(&tCheck);
	}

	for ( i = 0; i < iCount; i++ ) {
		XS_HostInfo* pHost = i == 0 ? pServer->DefaultHost : pServer->Hosts[i - 1];

		if ( pHost == NULL || !pHost->Enabled ) continue;
		if ( XS_HostHasScript(pHost) ) {
			if ( XS_ScriptLoad(pHost) ) continue;
		} else if ( XS_ClassIsHttp(pServer->Class) ) {
			continue;	/* HTTP host 可以是纯静态站点 */
		} else {
			printf("[xs] server '%s' host '%s' class %s requires devfile\n",
				pServer->Name, pHost->Name != NULL ? pHost->Name : "?",
				pServer->Class);
		}
		/* 失败时撤销本 server 已经挂载的脚本，不留半装配代。 */
		while ( i > 0 ) {
			XS_HostInfo* pLoaded;

			i--;
			pLoaded = i == 0 ? pServer->DefaultHost : pServer->Hosts[i - 1];
			if ( pLoaded != NULL ) XS_ScriptUnitHost(pLoaded);
		}
		return false;
	}
	return true;
}

static bool XS_AssembleServers(XS_App* pApp)
{
	uint32 i;
	XS_ServerInfo* pServer;
	char sErr[256];

	/* 所有拓扑对象先建立 generation，ServiceInit 中跨 server 查找才能取得 lease。 */
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		if ( pServer->Generation == NULL && XS_GenerationCreate(pServer) == NULL ) {
			printf("[xs] server '%s' generation create failed\n", pServer->Name);
			return false;
		}
	}
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		sErr[0] = '\0';
		if ( !pServer->Enabled ) {
			pServer->State = XS_RUN_STOPPED;
			pServer->DefaultHost->State = XS_RUN_STOPPED;
			printf("[xs] server '%s' disabled, skipped\n", pServer->Name);
			continue;
		}
		/* 脚本先行：HTTP/WS 编译每个启用 host；HTTP 可纯静态，WS 必须有脚本。 */
		if ( !XS_ServerScriptsLoad(pServer) ) return false;

		if ( XS_ServerDriverStartEx(pServer, true, false, sErr, sizeof(sErr)) ) {
			pServer->State = XS_RUN_STARTING;
		} else {
			printf("[xs] %s\n", sErr);
			return false;
		}
	}
	/* 所有 listener 都先以 bound/not-accepting 状态存在；一次写侧提交统一
	 * 开放端点并发布 generation，任何 Accept 只会看到完整启动拓扑。 */
	if ( !XS_TopologyWriteLock() ) return false;
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		if ( pServer->Enabled && strcmp(pServer->Class, "custom") != 0 &&
		     !XS_ServerDriverCanActivate(pServer) ) break;
	}
	if ( i != pApp->ServerCount ) {
		XS_TopologyWriteUnlock();
		printf("[xs] server '%s' initial listener activation precheck failed\n",
			pApp->Servers[i]->Name);
		return false;
	}
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		if ( pServer->Enabled && strcmp(pServer->Class, "custom") != 0 &&
		     !XS_ServerDriverActivate(pServer) ) break;
	}
	if ( i != pApp->ServerCount ) {
		uint32 j;

		for ( j = 0; j < i; j++ ) {
			XS_ServerInfo* pActivated = pApp->Servers[j];

			if ( pActivated->Enabled && strcmp(pActivated->Class, "custom") != 0 ) {
				XS_ServerDriverDeactivate(pActivated);
			}
		}
		XS_TopologyWriteUnlock();
		printf("[xs] server '%s' initial listener activation failed\n",
			pApp->Servers[i]->Name);
		return false;
	}
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		(void)XS_GenerationPublish((XS_ServerGeneration*)pServer->Generation);
#ifdef XS_USE_XRUDP
		if ( pServer->Enabled && strcmp(pServer->Class, "xrudp") == 0 ) XS_RudpPublished(pServer->Runtime);
#endif
		pServer->DefaultHost->State = pServer->Enabled && pServer->DefaultHost->Enabled ?
			XS_RUN_RUNNING : XS_RUN_STOPPED;
		for ( uint32 j = 0; j < pServer->HostCount; j++ ) {
			pServer->Hosts[j]->State = pServer->Enabled && pServer->Hosts[j]->Enabled ?
				XS_RUN_RUNNING : XS_RUN_STOPPED;
		}
		pServer->State = pServer->Enabled ? XS_RUN_RUNNING : XS_RUN_STOPPED;
	}
	XS_TopologyWriteUnlock();
	return true;
}

#endif
