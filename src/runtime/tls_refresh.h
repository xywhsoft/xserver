#ifndef XS_RUNTIME_TLS_REFRESH_H
#define XS_RUNTIME_TLS_REFRESH_H

#include "../core/tls.h"
#include "../core/driver.h"
#include "topology.h"
#include "listener_slot.h"

/* 建表期间只借用配置。提交时按 topology → slot 锁序重新确认当前代，
 * 交换 runtime 内嵌表的内容。握手已独立持有身份，旧表可在锁外立即销毁。 */
XRT_API bool xsTlsRefresh(const char* sServerName, char* sErr, size_t iErrCap)
{
	char sFallback[128];
	XS_ServerInfo* pServer;
	XS_TlsTable tNext = {0};
	bool bOK = false;

	if ( !sErr || !iErrCap ) {
		sErr = sFallback;
		iErrCap = sizeof(sFallback);
	}
	sErr[0] = '\0';
	if ( !sServerName || !*sServerName ) {
		snprintf(sErr, iErrCap, "tls refresh: server name required");
		return false;
	}
	pServer = XS_TopologyServerAcquire(sServerName);
	if ( !pServer ) {
		snprintf(sErr, iErrCap, "tls refresh: server '%s' not found", sServerName);
		return false;
	}
	if ( !pServer->TLS || !XS_GenerationIsPublished(pServer->Generation) ) {
		snprintf(sErr, iErrCap, "tls refresh: no active TLS endpoint for '%s'", sServerName);
		goto Done;
	}
	if ( !XS_TlsTableBuild(pServer, &tNext, sErr, iErrCap) ) goto Done;
	if ( !tNext.iCount ) {
		snprintf(sErr, iErrCap, "tls refresh: no usable identity for '%s'", sServerName);
		goto Done;
	}

	if ( !XS_TopologyReadLock() ) {
		snprintf(sErr, iErrCap, "tls refresh: topology lock failed");
		goto Done;
	}
	if ( !xrtAtomic32Load(&g_XS_TopologyStopping, XMEMORY_ACQUIRE) &&
	     XS_TopologyFindLocked(g_XS_TopologyApp, sServerName) == pServer ) {
		XS_Driver d = XS_DriverFor(pServer);
		XS_ListenerSlot* pSlot = d.Slot ? *d.Slot : NULL;
		if ( pSlot && d.Tls ) {
			xrtMutexLock(pSlot->pLock);
			if ( pSlot->bOwner && pSlot->bAccepting && !pSlot->bClosing &&
			     pSlot->pGeneration == pServer->Generation &&
			     pSlot->pRuntime == pServer->Runtime && pSlot->pTlsContext == d.Tls ) {
				XS_TlsTable tOld = *d.Tls;
				*d.Tls = tNext;
				tNext = tOld;
				bOK = true;
			}
			xrtMutexUnlock(pSlot->pLock);
		}
	}
	XS_TopologyReadUnlock();
	if ( !bOK ) snprintf(sErr, iErrCap, "tls refresh: listener changed or stopped for '%s'", sServerName);

Done:
	XS_TlsTableUnit(&tNext);
	XS_TopologyServerRelease(pServer);
	return bOK;
}

#endif /* XS_RUNTIME_TLS_REFRESH_H */
