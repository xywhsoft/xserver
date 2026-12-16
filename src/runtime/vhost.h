#ifndef XS_RUNTIME_VHOST_H
#define XS_RUNTIME_VHOST_H

/*
 * HTTP / WebSocket 共用的不可变虚拟主机路由表。
 *
 * 表在 server generation 候选装配期构建，发布后只读，随代释放。
 * 请求热路径不复制 Host 字符串、不拆分配置、不取得全局拓扑。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../sdk/xsbase.h"

typedef struct XS_VHostAlias {
	xstrview		tName;	/* 借用本代不可变 Host 字符串 */
	uint32			iSite;	/* 0 默认，1..HostCount 对应 Hosts[i-1] */
} XS_VHostAlias;

typedef struct XS_VHostTable {
	XS_ServerInfo*		pServer;
	uint32			iCapacity;
	XS_VHostAlias*		pAliases;
	uint32			iAliasCount;
} XS_VHostTable;

typedef enum XS_VHostResult {
	XS_VHOST_BAD_REQUEST = -1,
	XS_VHOST_NOT_FOUND = 0,
	XS_VHOST_FOUND = 1
} XS_VHostResult;

static void XS_VHostTableUnit(XS_VHostTable* pTable)
{
	xrtFree(pTable->pAliases);
	memset(pTable, 0, sizeof(*pTable));
}

static int XS_VHostCompare(const void* a, const void* b)
{
	return xrtStrCaseCompare(((const XS_VHostAlias*)a)->tName, ((const XS_VHostAlias*)b)->tName);
}

static XS_HostInfo* XS_VHostAt(const XS_VHostTable* pTable, uint32 iSite)
{
	return iSite ? pTable->pServer->Hosts[iSite - 1] : pTable->pServer->DefaultHost;
}

static bool XS_VHostAliasAdd(
	XS_VHostTable* pTable,
	uint32 iSite,
	xstrview tText,
	char* sErr,
	size_t iErrCap)
{
	xhttpauthority tAuthority;
	if ( tText.Size == 0 || !xrtHttpHostParse(tText, &tAuthority) ||
	     tAuthority.Host.Size == 0 ||
	     (tAuthority.Flags & XHTTP_AUTHORITY_HAS_PORT) != 0 ) {
		snprintf(sErr, iErrCap, "host '%s' has invalid domain alias",
			XS_VHostAt(pTable, iSite)->Name);
		return false;
	}
	if ( pTable->iAliasCount == pTable->iCapacity ) {
		uint64 n = pTable->iCapacity ? (uint64)pTable->iCapacity * 2 : 4;
		if ( n > SIZE_MAX / sizeof(XS_VHostAlias) || n > UINT32_MAX ) {
			snprintf(sErr, iErrCap, "too many virtual host aliases");
			return false;
		}
		XS_VHostAlias* p = xrtRealloc(pTable->pAliases, (size_t)n * sizeof(*p));
		if ( p == NULL ) {
			snprintf(sErr, iErrCap, "out of memory while building virtual host aliases");
			return false;
		}
		pTable->pAliases = p;
		pTable->iCapacity = (uint32)n;
	}
	pTable->pAliases[pTable->iAliasCount].tName = tAuthority.Host;
	pTable->pAliases[pTable->iAliasCount].iSite = iSite;
	pTable->iAliasCount++;
	return true;
}

static bool XS_VHostAddHost(
	XS_VHostTable* pTable,
	uint32 iSite,
	char* sErr,
	size_t iErrCap)
{
	const char* pSeg;
	XS_HostInfo* pHost = XS_VHostAt(pTable, iSite);

	if ( pHost == NULL || !pHost->Enabled ) return true;
	if ( pHost->Name == NULL || pHost->Name[0] == '\0' ) {
		snprintf(sErr, iErrCap, "enabled virtual host requires non-empty name");
		return false;
	}
	if ( pHost->Host == NULL || pHost->Host[0] == '\0' ) {
		if ( iSite != 0 ) {
			snprintf(sErr, iErrCap, "virtual host '%s' requires domain alias", pHost->Name);
			return false;
		}
		return true;
	}
	pSeg = pHost->Host;
	for ( ; ; ) {
		const char* pEnd = strchr(pSeg, ';');
		size_t iLen = pEnd != NULL ? (size_t)(pEnd - pSeg) : strlen(pSeg);
		xstrview tAlias;

		while ( iLen > 0 && (*pSeg == ' ' || *pSeg == '\t') ) {
			pSeg++;
			iLen--;
		}
		while ( iLen > 0 && (pSeg[iLen - 1] == ' ' || pSeg[iLen - 1] == '\t') ) {
			iLen--;
		}
		if ( iLen == 0 ) {
			snprintf(sErr, iErrCap, "virtual host '%s' contains empty domain alias", pHost->Name);
			return false;
		}
		tAlias = xrtStrViewN(pSeg, iLen);
		if ( !XS_VHostAliasAdd(pTable, iSite, tAlias, sErr, iErrCap) ) return false;
		if ( pEnd == NULL ) break;
		pSeg = pEnd + 1;
	}
	return true;
}

static bool XS_VHostTableBuild(
	XS_ServerInfo* pServer,
	XS_VHostTable* pTable,
	char* sErr,
	size_t iErrCap)
{
	uint32 i;

	if ( pServer == NULL || pTable == NULL || pServer->DefaultHost == NULL ) {
		snprintf(sErr, iErrCap, "invalid virtual host table input");
		return false;
	}
	memset(pTable, 0, sizeof(*pTable));
	pTable->pServer = pServer;
	for ( i = 0; i <= pServer->HostCount; i++ ) {
		if ( !XS_VHostAddHost(pTable, i, sErr, iErrCap) ) goto Failed;
	}
	if ( pTable->iAliasCount > 1 ) {
		qsort(pTable->pAliases, pTable->iAliasCount, sizeof(XS_VHostAlias), XS_VHostCompare);
		for ( i = 1; i < pTable->iAliasCount; i++ ) {
			XS_VHostAlias* p = &pTable->pAliases[i];
			if ( xrtHttpHostEqual(p[-1].tName, p->tName) ) {
				snprintf(sErr, iErrCap, "duplicate virtual host alias '%.*s' (%s and %s)",
					(int)p->tName.Size, p->tName.Data, XS_VHostAt(pTable, p[-1].iSite)->Name,
					XS_VHostAt(pTable, p->iSite)->Name);
				goto Failed;
			}
		}
	}
	return true;

Failed:
	XS_VHostTableUnit(pTable);
	return false;
}

/* HTTP Host 的等价关系与 xrtStrCaseCompare 都只折叠 ASCII 大小写。 */
static uint32 XS_VHostFind(const XS_VHostTable* pTable, xstrview tName)
{
	uint32 lo = 0, hi = pTable->iAliasCount;
	if ( hi <= 32 ) {
		for ( uint32 i = 0; i < hi; i++ )
			if ( xrtHttpHostEqual(pTable->pAliases[i].tName, tName) ) return pTable->pAliases[i].iSite;
		return 0;
	}
	while ( lo < hi ) {
		uint32 mid = lo + (hi - lo) / 2;
		int c = xrtStrCaseCompare(pTable->pAliases[mid].tName, tName);
		if ( c == 0 ) return pTable->pAliases[mid].iSite;
		if ( c < 0 ) lo = mid + 1;
		else hi = mid;
	}
	return 0;
}

static XS_VHostResult XS_VHostRouteHead(
	const XS_VHostTable* pTable,
	const xhttp1head* pHead,
	bool bRequireHost,
	XS_HostInfo** ppHost, uint32* piSite, xstrview* pPath)
{
	const xhttpfield* pField = NULL;
	xhttpauthority tHost;
	xhttptarget tTarget;
	xhttpnext eNext;

	if ( ppHost != NULL ) *ppHost = NULL;
	if ( pTable == NULL || pHead == NULL || ppHost == NULL ) return XS_VHOST_BAD_REQUEST;
	eNext = xrtHttpFieldGetUnique(pHead->Fields, pHead->FieldCount,
		XRT_STR_LITERAL("Host"), &pField);
	if ( eNext == XHTTP_NEXT_ERROR ) return XS_VHOST_BAD_REQUEST;
	if ( eNext == XHTTP_NEXT_ITEM && !xrtHttpHostParse(pField->Value, &tHost) ) {
		return XS_VHOST_BAD_REQUEST;
	}
	if ( !xrtHttpTargetParse(pHead->Method, pHead->Target, &tTarget) ) {
		return XS_VHOST_BAD_REQUEST;
	}
	if ( eNext == XHTTP_NEXT_END && bRequireHost ) return XS_VHOST_BAD_REQUEST;
	/* absolute-form/CONNECT 从 request-target 取 authority，Host 仍须合法。 */
	uint32 iSite = 0;
	if ( tTarget.Form == XHTTP_TARGET_ABSOLUTE || tTarget.Form == XHTTP_TARGET_AUTHORITY )
		iSite = XS_VHostFind(pTable, tTarget.Host.Host);
	else if ( eNext == XHTTP_NEXT_ITEM ) iSite = XS_VHostFind(pTable, tHost.Host);
	XS_HostInfo* pHost = XS_VHostAt(pTable, iSite);
	if ( pHost == NULL || !pHost->Enabled ) return XS_VHOST_NOT_FOUND;
	*ppHost = pHost;
	if ( piSite != NULL ) *piSite = iSite;
	if ( pPath != NULL ) {
		*pPath = tTarget.Path;
		if ( pPath->Size == 0 && tTarget.Form == XHTTP_TARGET_ABSOLUTE ) *pPath = XRT_STR_LITERAL("/");
	}
	return XS_VHOST_FOUND;
}

#endif
