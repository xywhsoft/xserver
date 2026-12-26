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

/* 只在控制路径解析。Slot 指向本代持有的槽位，交接成功后清空旧代。 */
typedef struct XS_Driver {
	bool (*Start)(XS_ServerInfo*, bool, char*, size_t);
	void (*Stop)(void*);
	void (*Unit)(void*);
	XS_ListenerSlot** Slot;
	XS_TlsTable* Tls;
} XS_Driver;

static XS_Driver XS_DriverFor(XS_ServerInfo* s)
{
	if ( XS_ClassIsHttp(s->Class) ) {
		XS_HttpRuntime* r = s->Runtime;
		return (XS_Driver){ XS_HttpStartEx, XS_HttpStop, XS_HttpUnit,
			r ? &r->pListenerSlot : NULL, r && r->bTls ? &r->tTls : NULL };
	}
	if ( !strcmp(s->Class, "tcp") ) {
		XS_TcpRuntime* r = s->Runtime;
		return (XS_Driver){ XS_TcpStartEx, XS_TcpStop, XS_TcpUnit,
			r ? &r->pListenerSlot : NULL, r && r->bTls ? &r->tTls : NULL };
	}
	if ( !strcmp(s->Class, "ws") ) {
		XS_WsRuntime* r = s->Runtime;
		return (XS_Driver){ XS_WsStartEx, XS_WsStop, XS_WsUnit,
			r ? &r->pListenerSlot : NULL, r && r->bTls ? &r->tTls : NULL };
	}
	if ( !strcmp(s->Class, "udp") ) {
		XS_UdpRuntime* r = s->Runtime;
		return (XS_Driver){ XS_UdpStartEx, XS_UdpStop, XS_UdpUnit,
			r ? &r->pListenerSlot : NULL, NULL };
	}
#ifdef XS_USE_XRUDP
	if ( !strcmp(s->Class, "xrudp") ) {
		XS_RudpRuntime* r = s->Runtime;
		return (XS_Driver){ XS_RudpStartEx, XS_RudpStop, XS_RudpUnit,
			r ? &r->Slot : NULL, NULL };
	}
#endif
#ifdef XS_USE_XMQTT
	if ( !strcmp(s->Class, "mqtt") ) {
		XS_MqttRuntime* r = s->Runtime;
		return (XS_Driver){ XS_MqttStartEx, XS_MqttStop, XS_MqttUnit,
			r ? &r->pSlot : NULL, NULL };
	}
#endif
	return (XS_Driver){0};
}

static XS_ListenerSlot* XS_ServerDriverListenerSlot(XS_ServerInfo* s)
{
	XS_Driver d = XS_DriverFor(s);
	return d.Slot ? *d.Slot : NULL;
}

static void XS_ServerDriverStop(XS_ServerInfo* s)
{
	if ( s && s->Runtime ) {
		XS_Driver d = XS_DriverFor(s);
		if ( d.Stop ) d.Stop(s->Runtime);
	}
}

static void XS_ServerDriverUnit(XS_ServerInfo* s)
{
	if ( s->Runtime ) {
		XS_Driver d = XS_DriverFor(s);
		if ( d.Unit ) d.Unit(s->Runtime);
		s->Runtime = NULL;
	}
}

static bool XS_ServerDriverHandoff(XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
	if ( !pOld || !pNew || strcmp(pOld->Class, pNew->Class) ) return false;
#ifdef XS_USE_XRUDP
	if ( !strcmp(pOld->Class, "xrudp") ) return XS_RudpHandoff(pOld->Runtime, pNew->Runtime);
#endif
#ifdef XS_USE_XMQTT
	if ( !strcmp(pOld->Class, "mqtt") ) return XS_MqttHandoff(pOld->Runtime, pNew->Runtime, pNew->Generation);
#endif
	XS_Driver from = XS_DriverFor(pOld), to = XS_DriverFor(pNew);
	if ( !from.Slot || !*from.Slot || !to.Slot || *to.Slot || !!from.Tls != !!to.Tls ) return false;
	if ( !XS_ListenerSlotHandoff(*from.Slot, pOld->Runtime, pNew->Runtime, pNew->Generation, to.Tls) )
		return false;
	*to.Slot = *from.Slot;
	*from.Slot = NULL;
	return true;
}

static bool XS_ServerDriverCanHandoff(XS_ServerInfo* pOld, XS_ServerInfo* pNew)
{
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
	return XS_ListenerSlotCanHandoff(XS_ServerDriverListenerSlot(pOld), pOld->Runtime);
}

/* 候选新端点已经 bind，但在 topology 事务提交前拒绝所有连接。 */
static bool XS_ServerDriverCanActivate(XS_ServerInfo* pServer)
{
	if ( pServer == NULL ) return false;
	if ( !pServer->Enabled ) return true;
	return XS_ListenerSlotCanActivate(XS_ServerDriverListenerSlot(pServer), pServer->Runtime);
}

static bool XS_ServerDriverActivate(XS_ServerInfo* pServer)
{
	if ( pServer == NULL ) return false;
	if ( !pServer->Enabled ) return true;
	return XS_ListenerSlotActivate(XS_ServerDriverListenerSlot(pServer), pServer->Runtime);
}

static void XS_ServerDriverDeactivate(XS_ServerInfo* pServer)
{
	if ( pServer == NULL || !pServer->Enabled ) return;
	XS_ListenerSlotDeactivate(XS_ServerDriverListenerSlot(pServer), pServer->Runtime);
}

static XS_HostInfo* XS_ServerHostAt(XS_ServerInfo* s, uint32 i)
{
	return i ? s->Hosts[i - 1] : s->DefaultHost;
}

/* 启动先建立全部代供 Init 跨服务查找。重载只挂载私有候选，由 StageBegin 后的
 * Swap/Init 启用，失败统一交给 DiscardCandidate 回收已挂载的脚本。 */
static bool XS_ServerPrepareScripts(XS_ServerInfo* s, XS_VHostTable* table, uint64 cookie,
	bool (*continueReload)(void), char* error, size_t cap)
{
	/* 启动不安装检查器。重载只在准备步骤之间退出，已挂载的部分由调用方回滚。 */
	bool initial = continueReload == NULL;
	if ( !initial && !continueReload() ) return false;
	if ( !s->Enabled ) {
		s->State = XS_RUN_STOPPED;
		for ( uint32 i = 0; i <= s->HostCount; ++i ) XS_ServerHostAt(s, i)->State = XS_RUN_STOPPED;
		return true;
	}
	XS_Driver d = XS_DriverFor(s);
	bool http = XS_ClassIsHttp(s->Class), ws = !strcmp(s->Class, "ws");
	if ( !d.Start && strcmp(s->Class, "custom") ) {
		if ( !strcmp(s->Class, "xrudp") || !strcmp(s->Class, "mqtt") )
			snprintf(error, cap, "class '%s' requires an xs build with the %s extension",
				s->Class, !strcmp(s->Class, "mqtt") ? "xmqtt" : "xrudp");
		else snprintf(error, cap, "unknown class '%s'", s->Class);
		return false;
	}
	if ( (http || ws) && !XS_VHostTableBuild(s, table, error, cap) ) return false;
	uint32 count = !strcmp(s->Class, "mqtt") ? 0 : (http || ws ? s->HostCount + 1 : 1);
	for ( uint32 i = 0; i < count; ++i ) {
		XS_HostInfo* h = XS_ServerHostAt(s, i);
		if ( !initial ) h->State = h->Enabled ? XS_RUN_STARTING : XS_RUN_STOPPED;
		if ( !h->Enabled ) continue;
		if ( (!strcmp(s->Class,"tcp") || !strcmp(s->Class,"udp")) && XS_PGet(s->Custom,"proxy") ) {
			if ( !XS_HostHasScript(h) ) continue;
			snprintf(error,cap,"server '%s' cannot combine proxy and devfile",s->Name);
			return false;
		}
		if ( !XS_HostHasScript(h) ) {
			if ( http ) continue;
			snprintf(error, cap, "class '%s' host '%s' requires devfile", s->Class, h->Name);
			return false;
		}
		if ( !initial && !continueReload() ) return false;
		XS_ScriptRuntime* script = XS_ScriptCompile(h, cookie);
		if ( !script ) {
			snprintf(error, cap, "host '%s' script compile failed", h->Name);
			return false;
		}
		if ( ws && !script->procWsText && !script->procWsBinary ) {
			snprintf(error, cap, "ws host '%s' requires script exporting WsText/WsBinary", h->Name);
			XS_ScriptDiscardCompiled(script);
			return false;
		}
		if ( initial ) XS_ScriptAttach(h, script);
		else (void)XS_ScriptMountPrepared(h, script);
	}
	return true;
}

static bool XS_ServerStartPrepared(XS_ServerInfo* s, bool bindEndpoint, char* error, size_t cap)
{
	if ( !s->Enabled ) return true;
	XS_Driver d = XS_DriverFor(s);
	if ( d.Start && !d.Start(s, bindEndpoint, error, cap) ) {
		XS_ServerDriverStop(s);
		XS_ServerDriverUnit(s);
		return false;
	}
	/* 复用监听器的候选也必须在脚本 Init 前看到实际端口。 */
	if ( d.Start ) s->PortBound = s->Port;
	s->State = XS_RUN_STARTING;
	return true;
}

static void XS_ServerPublish(XS_ServerInfo* s)
{
	for ( uint32 i = 0; i <= s->HostCount; ++i ) {
		XS_HostInfo* h = XS_ServerHostAt(s, i);
		h->State = h->Enabled && s->Enabled ? XS_RUN_RUNNING : XS_RUN_STOPPED;
	}
	if ( !XS_GenerationPublish(s->Generation) ) return;
	for ( uint32 i = 0; i <= s->HostCount; ++i ) {
		XS_ScriptRuntime* script = XS_ServerHostAt(s, i)->Runtime;
		if ( script ) XS_TimerFlushPrepared(script, true);
	}
#ifdef XS_USE_XRUDP
	if ( s->Enabled && !strcmp(s->Class, "xrudp") ) XS_RudpPublished(s->Runtime);
#endif
	s->State = s->Enabled ? XS_RUN_RUNNING : XS_RUN_STOPPED;
}

static bool XS_AssembleServers(XS_App* pApp)
{
	uint32 i;
	XS_ServerInfo* pServer;
	char sErr[256];

	/* 所有拓扑对象先建立 generation，ServiceInit 中跨 server 查找才能取得 lease。 */
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		if ( pServer->Generation == NULL && XS_GenerationCreate(pServer, XS_GenerationNextCookie()) == NULL ) {
			printf("[xs] server '%s' generation create failed\n", pServer->Name);
			return false;
		}
	}
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		sErr[0] = '\0';
		XS_ServerGeneration* gen = pServer->Generation;
		if ( !XS_ServerPrepareScripts(pServer, &gen->tVHosts, gen->iCookie, NULL, sErr, sizeof(sErr)) ||
		     !XS_ServerStartPrepared(pServer, true, sErr, sizeof(sErr)) ) {
			printf("[xs] server '%s': %s\n", pServer->Name, sErr);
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
		XS_ServerPublish(pServer);
	}
	XS_TopologyWriteUnlock();
	return true;
}

#endif
