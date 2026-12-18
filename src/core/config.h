#ifndef XS_CORE_CONFIG_H
#define XS_CORE_CONFIG_H

/*
 * xs3 配置装载与数据模型实现
 * 设计依据：docs/设计.md §4（数据模型）§5（配置文件）
 *
 * 规则：
 *   - 预设字段弹出进结构体（严格类型，不符即失败并指名字段）
 *   - 对象剩余部分整体留作 Custom（同一 xvalue，零深拷贝）
 *   - 结构键（services / host_default / hosts）以 xrtValueObjectTake 移交，
 *     子树由 XS_App.Taken 持有 —— 注意 xrtValueObjectRemove 会销毁子树，
 *     只能用于已拷贝完的标量键
 *   - Backlog/RecvLimit 为 0 表示装配时用 xrt 默认值
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../sdk/xsbase.h"
#include "checked.h"
#include "limits.h"

#if defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 33)
#include <malloc.h>
#define XS_HAS_IDLE_TRIM 1
#endif
#endif

/* 诊断字段只供显示。源文本可能已被上游的定长缓冲截断，
 * 复制时保留最长的完整 UTF-8 前缀，也可原地修剪 snprintf 的输出。 */
static void XS_CopyLabel(char* dest, size_t capacity, const char* text)
{
	size_t n = 0, invalid;
	if ( !capacity ) return;
	while ( n < capacity - 1 && text[n] ) ++n;
	if ( !xrtUtf8Valid(xrtStrViewN(text, n), &invalid) ) n = invalid;
	if ( dest != text ) memcpy(dest, text, n);
	dest[n] = '\0';
}

/* 宿主侧应用状态（契约结构体之外的装配信息，不进 ABI） */
struct XS_AcmeConfig;				/* acme.h 稍后给出完整定义 */
typedef struct XS_App {
	char			ParseError[512];	/* 装载失败原因 */
	xvalue*			Root;			/* xs.json 根对象（弹掉 services 后即根 Custom） */
	int64			StreamLimit;
	int64			StreamBufferLimit;
	int64			HttpBodyLimit;
	int64			IdleTrimBytes;
	int64			RetiredLimit;
	int64			WsMemoryLimit;
	uint32			EngineWorkers;		/* 0 = xrt 默认 */
	xvalue*			Guard;			/* immutable process supervision policy */
	uint32			ServerCount;
	XS_ServerInfo**		Servers;
	xnetengine*		Engine;			/* 引擎装配后由 engine.h 回填 */
	uint32			TakenCount;		/* 持有的独立 xvalue 子树（services/hosts/...） */
	xvalue**			Taken;
	struct XS_AcmeConfig*	Acme;			/* 根级 acme 节（acme.h 解析） */
} XS_App;

/* 一次 reload 解析得到的不可变配置 revision。reload-all 的多个新
 * generation 共享同一棵配置树；最后一个 generation 终态后才整体释放。 */
typedef struct XS_ConfigRevision {
	volatile int32		iReferences;
	XS_App			App;
} XS_ConfigRevision;

/* Configuration depends on the SDK path contract, not engine.h's private TU. */

/* ============================================================
 * 文件系统路径归一化：相对路径按配置文件所在目录解析为绝对路径
 * ============================================================ */

static bool XS_ConfigResolveField(const char** psField, cstr sBaseDir,
	const char* sKey, char* sErr, size_t iErrCap)
{
	str sAbs;

	if ( psField == NULL || *psField == NULL || (*psField)[0] == '\0' ) return true;
	if ( strlen(*psField) > XS_PATH_BYTES_LIMIT ) goto too_long;
	if ( xrtPathIsAbs(*psField) ) return true;
	sAbs = xrtPathJoin(sBaseDir, *psField);
	if ( sAbs == NULL ) {
		snprintf(sErr, iErrCap, "out of memory resolving field '%s'", sKey);
		return false;
	}
	if ( strlen(sAbs) > XS_PATH_BYTES_LIMIT ) {
		xrtFree(sAbs);
		goto too_long;
	}
	xrtFree((void*)*psField);
	*psField = sAbs;
	return true;
too_long:
	snprintf(sErr, iErrCap, "field '%s' path too long", sKey);
	return false;
}

static bool XS_ConfigResolvePathList(const char** psField, cstr sBaseDir,
	const char* sKey, char* sErr, size_t iErrCap)
{
	const char* p;
	str sResult = NULL;
	size_t iUsed = 0;
	if ( psField == NULL || *psField == NULL || (*psField)[0] == '\0' ) return true;
	for ( p = *psField; *p != '\0'; ) {
		const char* pEnd = strchr(p, ';');
		size_t iSize = pEnd != NULL ? (size_t)(pEnd - p) : strlen(p);
		if ( iSize != 0 ) {
			const char* sPart = xrtStrDupN(p, iSize);
			str sNew;
			size_t iNext;
			if ( sPart == NULL ) goto allocation_failed;
			if ( !XS_ConfigResolveField(&sPart, sBaseDir, sKey, sErr, iErrCap) ) {
				xrtFree((void*)sPart); xrtFree(sResult); return false;
			}
			if ( !XS_SizeAdd(iUsed, strlen(sPart) + (iUsed != 0 ? 1u : 0u), &iNext) ||
			     iNext > XS_CONFIG_STRING_LIMIT ) {
				xrtFree((void*)sPart); xrtFree(sResult);
				snprintf(sErr, iErrCap, "field '%s' path list too long", sKey); return false;
			}
			sNew = xrtRealloc(sResult, iNext + 1u);
			if ( sNew == NULL ) { xrtFree((void*)sPart); goto allocation_failed; }
			sResult = sNew;
			if ( iUsed != 0 ) sResult[iUsed++] = ';';
			memcpy(sResult + iUsed, sPart, strlen(sPart) + 1u);
			iUsed = iNext;
			xrtFree((void*)sPart);
		}
		if ( pEnd == NULL ) break;
		p = pEnd + 1;
	}
	if ( sResult == NULL && (sResult = xrtStrDup("")) == NULL ) goto allocation_failed;
	xrtFree((void*)*psField);
	*psField = sResult;
	return true;
allocation_failed:
	xrtFree(sResult);
	snprintf(sErr, iErrCap, "out of memory resolving field '%s'", sKey);
	return false;
}

static bool XS_ConfigResolveHostPaths(XS_HostInfo* pHost, cstr sBaseDir,
	char* sErr, size_t iErrCap)
{
	if ( pHost == NULL ) return true;
#define XS_RESOLVE_FIELD(member, key) \
	if ( !XS_ConfigResolveField(&pHost->member, sBaseDir, key, sErr, iErrCap) ) return false
	XS_RESOLVE_FIELD(Path, "path");
	XS_RESOLVE_FIELD(DevFile, "devfile");
	if ( !XS_ConfigResolvePathList(&pHost->DevInc, sBaseDir, "dev_inc", sErr, iErrCap) ) return false;
	if ( !XS_ConfigResolvePathList(&pHost->DevLib, sBaseDir, "dev_lib", sErr, iErrCap) ) return false;
	XS_RESOLVE_FIELD(TlsCA, "tls_ca");
	XS_RESOLVE_FIELD(TlsCert, "tls_cert");
	XS_RESOLVE_FIELD(TlsKey, "tls_key");
#undef XS_RESOLVE_FIELD
	return true;
}

/* ============================================================
 * 内部：预设标量字段提取（严格类型；标量键 Remove 即弃）
 * 注意：XRT_STR_LITERAL 仅可用于字符串字面量（sizeof 求长），
 * 运行时键名必须走 strlen 构造视图
 * ============================================================ */

static xstrview XS_ConfigKey(const char* sKey)
{
	return xrtStrViewN(sKey, strlen(sKey));
}

/* Keep private upstream CAs relative to the same file as site certificates. */
static bool XS_ConfigResolveUpstreams(XS_ServerInfo* s,cstr base)
{
	if ( !XS_ClassIsHttp(s->Class) || !s->Custom ) return true;
	xvalue* groups=xrtValueObjectGet(s->Custom,XS_ConfigKey("upstreams"));
	if ( !groups || xrtValueType(groups)!=XVALUE_OBJECT ) return true;
	for ( size_t i=0;i<xrtValueCount(groups);++i ) {
		xstrview key, path;
		xvalue* group=xrtValueObjectAt(groups,i,&key);
		xvalue* ca=xrtValueObjectGet(group,XS_ConfigKey("ca"));
		if ( !ca ) continue;
		if ( !xrtValueGetString(ca,&path) || !path.Size || !XS_TextValid(path.Data,path.Size,4095) )
			return false;
		str name=xrtStrDupN(path.Data,path.Size);
		if ( !name ) return false;
		if ( xrtPathIsAbs(name) ) { xrtFree(name); continue; }
		str full=xrtPathJoin(base,name);
		xrtFree(name);
		if ( !full ) return false;
		xvalue* value=xrtValueString(xrtStrView(full));
		xrtFree(full);
		if ( !value ) return false;
		bool ok=xrtValueObjectSetTake(group,XS_ConfigKey("ca"),&value);
		if ( value ) xrtValueRelease(value);
		if ( !ok ) return false;
	}
	return true;
}

static bool XS_ConfigTakeBool(xvalue* pObj, const char* sKey, bool* pOut, char* sErr, size_t iErrCap)
{
	xvalue* pVal = xrtValueObjectGet(pObj, XS_ConfigKey(sKey));

	/* 缺省值由调用方预设（如 Enabled=true / TLS=false），此处不写 */
	if ( pVal == NULL ) {
		return true;
	}
	if ( !xrtValueGetBool(pVal, pOut) ) {
		snprintf(sErr, iErrCap, "field '%s' expect bool", sKey);
		return false;
	}
	(void)xrtValueObjectRemove(pObj, XS_ConfigKey(sKey));
	return true;
}

static bool XS_ConfigTakeInt(xvalue* pObj, const char* sKey, int64* pOut, char* sErr, size_t iErrCap)
{
	xvalue* pVal = xrtValueObjectGet(pObj, XS_ConfigKey(sKey));

	*pOut = 0;		/* 缺省值 */
	if ( pVal == NULL ) {
		return true;
	}
	if ( !xrtValueGetInt(pVal, pOut) ) {
		snprintf(sErr, iErrCap, "field '%s' expect int", sKey);
		return false;
	}
	(void)xrtValueObjectRemove(pObj, XS_ConfigKey(sKey));
	return true;
}

static bool XS_ConfigTakeString(xvalue* pObj, const char* sKey, const char** pOut, char* sErr, size_t iErrCap)
{
	xvalue* pVal = xrtValueObjectGet(pObj, XS_ConfigKey(sKey));
	xstrview tView;
	str sCopy;

	if ( pVal == NULL ) {
		return true;
	}
	if ( !xrtValueGetString(pVal, &tView) ) {
		snprintf(sErr, iErrCap, "field '%s' expect string", sKey);
		return false;
	}
	if ( !XS_TextValid(tView.Data, tView.Size, XS_CONFIG_STRING_LIMIT) ) {
		snprintf(sErr, iErrCap, "field '%s' string too long or contains NUL", sKey);
		return false;
	}
	sCopy = xrtStrDupN(tView.Data, tView.Size);
	if ( sCopy == NULL ) {
		snprintf(sErr, iErrCap, "out of memory reading field '%s'", sKey);
		return false;
	}
	xrtFree((void*)*pOut);
	*pOut = sCopy;
	(void)xrtValueObjectRemove(pObj, XS_ConfigKey(sKey));
	return true;
}

#include "acme.h"		/* 根级 acme 节解析 + 自动续签守护（XS_USE_XACME 门控） */

/* 追踪一棵 Take 得到 / 新建的子树，卸载时统一释放 */
static bool XS_ConfigTrack(XS_App* pApp, xvalue* pValue)
{
	xvalue** pNew;

	if ( pApp->TakenCount == UINT32_MAX ) return false;
	pNew = (xvalue**)xrtRealloc(pApp->Taken,
		sizeof(xvalue*) * ((size_t)pApp->TakenCount + 1u));

	if ( pNew == NULL ) {
		return false;
	}
	pApp->Taken = pNew;
	pApp->Taken[pApp->TakenCount++] = pValue;
	return true;
}

/* ============================================================
 * 内部：host / server 解析
 * ============================================================ */

static void XS_ConfigHostFree(XS_HostInfo* pHost)
{
	if ( pHost == NULL ) {
		return;
	}
	xrtFree((void*)pHost->Name);
	xrtFree((void*)pHost->Host);
	xrtFree((void*)pHost->Path);
	xrtFree((void*)pHost->DevLang);
	xrtFree((void*)pHost->DevFile);
	xrtFree((void*)pHost->TlsCA);
	xrtFree((void*)pHost->TlsCert);
	xrtFree((void*)pHost->TlsKey);
	xrtFree((void*)pHost->DevInc);
	xrtFree((void*)pHost->DevLib);
	if ( pHost->RuntimeLock != NULL ) {
		xrtMutexDestroy((xmutex*)pHost->RuntimeLock);
		pHost->RuntimeLock = NULL;
	}
	xrtFree(pHost);
}

/* pObj 为该 host 的配置对象（预设键弹出后剩余部分即 Custom） */
static bool XS_ConfigParseHost(xvalue* pObj, XS_HostInfo* pHost, XS_ServerInfo* pServer, char* sErr, size_t iErrCap)
{
	pHost->Enabled = true;
	pHost->Server = pServer;
	pHost->State = XS_RUN_STARTING;
	pHost->Custom = pObj;
	pHost->RuntimeLock = xrtMutexCreate();
	if ( pHost->RuntimeLock == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}

	if ( !XS_ConfigTakeBool(pObj, "enabled", &pHost->Enabled, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "name", &pHost->Name, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "host", &pHost->Host, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "path", &pHost->Path, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "devlang", &pHost->DevLang, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "devfile", &pHost->DevFile, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "tls_ca", &pHost->TlsCA, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "tls_cert", &pHost->TlsCert, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "tls_key", &pHost->TlsKey, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "dev_inc", &pHost->DevInc, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "dev_lib", &pHost->DevLib, sErr, iErrCap) ) return false;
	return true;
}

static bool XS_ConfigClassValid(const char* sClass)
{
	return sClass != NULL && (
		strcmp(sClass, "http") == 0 || strcmp(sClass, "app") == 0 ||
		strcmp(sClass, "ws") == 0 ||
		strcmp(sClass, "tcp") == 0 || strcmp(sClass, "udp") == 0 || strcmp(sClass, "xrudp") == 0 ||
		strcmp(sClass, "mqtt") == 0 || strcmp(sClass, "custom") == 0 );
}

static void XS_ConfigServerFree(XS_ServerInfo* pServer)
{
	uint32 i;

	if ( pServer == NULL ) {
		return;
	}
	xrtFree((void*)pServer->Class);
	xrtFree((void*)pServer->Name);
	xrtFree((void*)pServer->IP);
	xrtFree((void*)pServer->IPTLS);
	XS_ConfigHostFree(pServer->DefaultHost);
	if ( pServer->Hosts != NULL ) {
		for ( i = 0; i < pServer->HostCount; i++ ) {
			XS_ConfigHostFree(pServer->Hosts[i]);
		}
	}
	xrtFree(pServer->Hosts);
	xrtFree(pServer);
}

/* 只排序临时索引，脚本可见的配置顺序不变。 */
typedef struct XS_NameIndex {
	const char* name;
	uint32 index;
} XS_NameIndex;

static int XS_NameCompare(const void* a, const void* b)
{
	return strcmp(((const XS_NameIndex*)a)->name, ((const XS_NameIndex*)b)->name);
}

static XS_NameIndex* XS_IndexNames(XS_ServerInfo** servers, XS_HostInfo** hosts, uint32 count)
{
	XS_NameIndex* names = xrtCalloc(count, sizeof(*names));
	if ( !names ) return NULL;
	for ( uint32 i = 0; i < count; ++i ) {
		names[i].name = servers ? servers[i]->Name : hosts[i]->Name;
		names[i].index = i;
	}
	qsort(names, count, sizeof(*names), XS_NameCompare);
	return names;
}

static bool XS_UniqueNames(XS_ServerInfo** servers, XS_HostInfo** hosts,
	uint32 count, char* error, size_t cap)
{
	if ( count < 2 ) return true;
	XS_NameIndex* names = XS_IndexNames(servers, hosts, count);
	if ( !names ) {
		snprintf(error, cap, "out of memory indexing names");
		return false;
	}
	for ( uint32 i = 1; i < count; ++i ) {
		if ( !strcmp(names[i-1].name, names[i].name) ) {
			snprintf(error, cap, "duplicate %s name '%s'", servers ? "server" : "host", names[i].name);
			xrtFree(names);
			return false;
		}
	}
	xrtFree(names);
	return true;
}

static bool XS_ConfigParseServer(XS_App* pApp, xvalue* pObj, XS_ServerInfo* pServer, char* sErr, size_t iErrCap)
{
	xvalue* pHostDefault;
	xvalue* pHosts;
	xvalue* pHostObj;
	int64 iVal;
	bool bHasPortTls;
	uint32 i;

	pServer->Enabled = true;
	pServer->State = XS_RUN_STARTING;
	pServer->Custom = pObj;
	pServer->DefaultHost = (XS_HostInfo*)xrtCalloc(1, sizeof(XS_HostInfo));
	if ( pServer->DefaultHost == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}

	/* 服务级脚本字段：作为 DefaultHost 的缺省来源（host_default 优先覆盖） */
	if ( !XS_ConfigTakeString(pObj, "devlang", &pServer->DefaultHost->DevLang, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "devfile", &pServer->DefaultHost->DevFile, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "path", &pServer->DefaultHost->Path, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "dev_inc", &pServer->DefaultHost->DevInc, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "dev_lib", &pServer->DefaultHost->DevLib, sErr, iErrCap) ) return false;

	if ( !XS_ConfigTakeBool(pObj, "enabled", &pServer->Enabled, sErr, iErrCap) ) return false;
	if ( !XS_ConfigTakeString(pObj, "class", &pServer->Class, sErr, iErrCap) ) return false;
	if ( !XS_ConfigClassValid(pServer->Class) ) {
		snprintf(sErr, iErrCap, "field 'class' must be http/app/ws/tcp/udp/xrudp/mqtt/custom");
		return false;
	}
	if ( !XS_ConfigTakeString(pObj, "name", &pServer->Name, sErr, iErrCap) ) return false;
	if ( pServer->Name == NULL || pServer->Name[0] == '\0' ) {
		snprintf(sErr, iErrCap, "field 'name' required");
		return false;
	}
	if ( !XS_ConfigTakeString(pObj, "ip", &pServer->IP, sErr, iErrCap) ) return false;
	/* app 和 MQTT 默认只监听回环。 */
	if ( pServer->IP == NULL &&
	     (strcmp(pServer->Class, "app") == 0 || strcmp(pServer->Class, "mqtt") == 0) ) {
		pServer->IP = xrtStrDup("127.0.0.1");
		if ( pServer->IP == NULL ) {
			snprintf(sErr, iErrCap, "out of memory reading field 'ip'");
			return false;
		}
	}
	if ( !XS_ConfigTakeBool(pObj, "tls", &pServer->TLS, sErr, iErrCap) ) return false;
	if ( strcmp(pServer->Class, "mqtt") == 0 ) {
		if ( pServer->TLS ) {
			snprintf(sErr, iErrCap, "class 'mqtt' supports plain TCP only");
			return false;
		}
		if ( pServer->DefaultHost->DevFile != NULL ||
		     xrtValueObjectGet(pObj, XRT_STR_LITERAL("host_default")) != NULL ||
		     xrtValueObjectGet(pObj, XRT_STR_LITERAL("hosts")) != NULL ) {
			snprintf(sErr, iErrCap, "class 'mqtt' does not use devfile or virtual hosts");
			return false;
		}
	}
	if ( !XS_ConfigTakeInt(pObj, "backlog", &iVal, sErr, iErrCap) ) return false;
	if ( iVal < 0 || iVal > 0x7FFFFFFF ) {
		snprintf(sErr, iErrCap, "field 'backlog' out of range");
		return false;
	}
	pServer->Backlog = (uint32)iVal;
	if ( !XS_ConfigTakeInt(pObj, "recv_limit", &iVal, sErr, iErrCap) ) return false;
	if ( iVal < 0 || (uint64)iVal > (uint64)SIZE_MAX ) {
		snprintf(sErr, iErrCap, "field 'recv_limit' out of range");
		return false;
	}
	pServer->RecvLimit = (size_t)iVal;
	{
		xvalue* pLimit = xrtValueObjectGet(pObj, XRT_STR_LITERAL("connection_limit"));
		if ( pLimit != NULL && (!xrtValueGetInt(pLimit, &iVal) || iVal < 1 || (uint64)iVal > UINT32_MAX) ) {
			snprintf(sErr, iErrCap, "field 'connection_limit' expect integer in range 1..4294967295");
			return false;
		}
	}
	if ( strcmp(pServer->Class, "udp") == 0 && pServer->RecvLimit > 65535u ) {
		snprintf(sErr, iErrCap, "field 'recv_limit' exceeds UDP datagram limit 65535");
		return false;
	}

	if ( strcmp(pServer->Class, "custom") != 0 ) {
		if ( !XS_ConfigTakeInt(pObj, "port", &iVal, sErr, iErrCap) ) return false;
		/* app/xrudp port 0 = OS 自动分配；其余类 1-65535 */
		if ( iVal < 0 || iVal > 65535
			|| (iVal == 0 && strcmp(pServer->Class, "app") != 0 && strcmp(pServer->Class, "xrudp") != 0) ) {
			snprintf(sErr, iErrCap, "field 'port' required (1-65535%s) for class '%s'",
				(strcmp(pServer->Class, "app") == 0 || strcmp(pServer->Class, "xrudp") == 0) ? " or 0 (auto)" : "",
				pServer->Class);
			return false;
		}
		pServer->Port = (uint16)iVal;
		if ( pServer->TLS ) {
			const char* sPlainIp;
			const char* sTlsIp;

			if ( strcmp(pServer->Class, "udp") == 0 || strcmp(pServer->Class, "xrudp") == 0 ) {
				snprintf(sErr, iErrCap, "field 'tls' not supported on %s", pServer->Class);
				return false;
			}
			bHasPortTls = xrtValueObjectGet(pObj, XRT_STR_LITERAL("port_tls")) != NULL;
			if ( !XS_ConfigTakeInt(pObj, "port_tls", &iVal, sErr, iErrCap) ) return false;
			if ( bHasPortTls && (iVal <= 0 || iVal > 65535) ) {
				snprintf(sErr, iErrCap, "field 'port_tls' out of range (1-65535)");
				return false;
			}
			pServer->PortTLS = bHasPortTls ? (uint16)iVal : 443;
			if ( !XS_ConfigTakeString(pObj, "ip_tls", &pServer->IPTLS, sErr, iErrCap) ) return false;
			sPlainIp = (pServer->IP == NULL || pServer->IP[0] == '\0') ? "0.0.0.0" : pServer->IP;
			sTlsIp = (pServer->IPTLS == NULL || pServer->IPTLS[0] == '\0') ? sPlainIp : pServer->IPTLS;
			if ( pServer->PortTLS == pServer->Port && strcmp(sPlainIp, sTlsIp) == 0 ) {
				snprintf(sErr, iErrCap,
					"plain and tls listeners for server '%s' must use different endpoints",
					pServer->Name);
				return false;
			}
		}
	}

	/* DefaultHost：恒存在。host_default 以 Take 移交后覆盖服务级缺省。 */
	pHostDefault = xrtValueObjectTake(pObj, XRT_STR_LITERAL("host_default"));
	if ( pHostDefault != NULL ) {
		if ( !XS_ConfigTrack(pApp, pHostDefault) ) {
			xrtValueRelease(pHostDefault);
			snprintf(sErr, iErrCap, "out of memory");
			return false;
		}
		if ( xrtValueType(pHostDefault) != XVALUE_OBJECT ) {
			snprintf(sErr, iErrCap, "field 'host_default' expect object");
			return false;
		}
		if ( !XS_ConfigParseHost(pHostDefault, pServer->DefaultHost, pServer, sErr, iErrCap) ) return false;
	} else {
		/* 合成 DefaultHost：基础字段在此补齐（XS_ConfigParseHost 未经过） */
		pServer->DefaultHost->Enabled = true;
		pServer->DefaultHost->Server = pServer;
		pServer->DefaultHost->State = XS_RUN_STARTING;
		pServer->DefaultHost->Custom = xrtValueObject();	/* 空 Custom，恒为对象 */
		pServer->DefaultHost->RuntimeLock = xrtMutexCreate();
		if ( pServer->DefaultHost->Custom == NULL ) {
			snprintf(sErr, iErrCap, "out of memory");
			return false;
		}
		if ( !XS_ConfigTrack(pApp, pServer->DefaultHost->Custom) ) {
			xrtValueRelease(pServer->DefaultHost->Custom);
			pServer->DefaultHost->Custom = NULL;
			snprintf(sErr, iErrCap, "out of memory");
			return false;
		}
		if ( pServer->DefaultHost->RuntimeLock == NULL ) {
			snprintf(sErr, iErrCap, "out of memory");
			return false;
		}
	}
	if ( pServer->DefaultHost->Name == NULL ) {
		pServer->DefaultHost->Name = xrtStrDupN("default", 7);
	}
	if ( pServer->DefaultHost->Name == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	if ( pServer->DefaultHost->Name[0] == '\0' ) {
		snprintf(sErr, iErrCap, "host_default field 'name' must not be empty");
		return false;
	}

	/* hosts[]：以 Take 移交后逐个解析 */
	pHosts = xrtValueObjectTake(pObj, XRT_STR_LITERAL("hosts"));
	if ( pHosts != NULL ) {
		if ( !XS_ConfigTrack(pApp, pHosts) ) {
			xrtValueRelease(pHosts);
			snprintf(sErr, iErrCap, "out of memory");
			return false;
		}
		if ( xrtValueType(pHosts) != XVALUE_ARRAY ) {
			snprintf(sErr, iErrCap, "field 'hosts' expect array");
			return false;
		}
		if ( xrtValueCount(pHosts) > XS_CONFIG_HOSTS_LIMIT ) {
			snprintf(sErr, iErrCap, "field 'hosts' has too many entries");
			return false;
		}
		{
			uint32 iHostCount = (uint32)xrtValueCount(pHosts);

			if ( iHostCount > 0 ) {
				XS_HostInfo** pHostArray =
					(XS_HostInfo**)xrtCalloc(iHostCount, sizeof(XS_HostInfo*));

				if ( pHostArray == NULL ) {
					snprintf(sErr, iErrCap, "out of memory");
					return false;
				}
				/* 指针与数量同时发布；失败清理永远看到一个可遍历状态。 */
				pServer->Hosts = pHostArray;
				pServer->HostCount = iHostCount;
			}
		}
		if ( pServer->HostCount > 0 ) {
			for ( i = 0; i < pServer->HostCount; i++ ) {
				pHostObj = xrtValueArrayGet(pHosts, i);
				if ( pHostObj == NULL || xrtValueType(pHostObj) != XVALUE_OBJECT ) {
					snprintf(sErr, iErrCap, "field 'hosts[%u]' expect object", i);
					return false;
				}
				pServer->Hosts[i] = (XS_HostInfo*)xrtCalloc(1, sizeof(XS_HostInfo));
				if ( pServer->Hosts[i] == NULL ) {
					snprintf(sErr, iErrCap, "out of memory");
					return false;
				}
				if ( !XS_ConfigParseHost(pHostObj, pServer->Hosts[i], pServer, sErr, iErrCap) ) {
					return false;
				}
			}
		}
	}
	/* host name 是 reload/API 键，必须在 server generation 内唯一。 */
	for ( i = 0; i < pServer->HostCount; i++ ) {
		XS_HostInfo* pHost = pServer->Hosts[i];

		if ( pHost->Name == NULL || pHost->Name[0] == '\0' ) {
			snprintf(sErr, iErrCap, "field 'hosts[%u].name' required", i);
			return false;
		}
		if ( strcmp(pHost->Name, pServer->DefaultHost->Name) == 0 ) {
			snprintf(sErr, iErrCap, "duplicate host name '%s'", pHost->Name);
			return false;
		}
		if ( pHost->Enabled &&
		     (XS_ClassIsHttp(pServer->Class) || strcmp(pServer->Class, "ws") == 0) &&
		     (pHost->Host == NULL || pHost->Host[0] == '\0') ) {
			snprintf(sErr, iErrCap,
				"virtual host '%s' requires non-empty field 'host'", pHost->Name);
			return false;
		}
	}
	return XS_UniqueNames(NULL, pServer->Hosts, pServer->HostCount, sErr, iErrCap);
}

/* ============================================================
 * 装载 / 释放 / 打印
 * ============================================================ */

/* 从已经解析出的根构造独立配置快照；成功后 Root 所有权归 pApp。 */
static bool XS_ConfigBuild(const char* sSource, xvalue* pRoot, XS_App* pApp)
{
	xvalue* pServices;
	xvalue* pEngine;
	xvalue* pServerObj;
	int64 iWorkers = 0;
	uint32 iServerCount;
	uint32 i, j;

	memset(pApp, 0, sizeof(XS_App));
	if ( pRoot == NULL || xrtValueType(pRoot) != XVALUE_OBJECT ) {
		const xerror* pErr = xrtGetError();
		xjsonlocation tLocation;
		if ( pRoot == NULL && pErr != NULL && xrtJsonErrorLocation(pErr, &tLocation) ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError),
				"parse '%.180s' failed at line %llu, column %llu: %.220s",
				sSource != NULL ? sSource : "<memory>", (unsigned long long)tLocation.Line,
				(unsigned long long)tLocation.Column, xrtErrorMessage(pErr));
			return false;
		}
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "parse '%.200s' failed: %.240s",
			sSource != NULL ? sSource : "<memory>",
			pRoot == NULL && pErr != NULL ? xrtErrorMessage(pErr) : "root expect object");
		if ( pRoot != NULL ) xrtValueRelease(pRoot);
		return false;
	}
	pApp->Root = pRoot;
	pApp->Guard = xrtValueObjectTake(pRoot, XRT_STR_LITERAL("guard"));

	/* 根级 engine 旋钮：进程级 worker 和跨代资源上限，其余留在根 Custom */
	pEngine = xrtValueObjectGet(pRoot, XRT_STR_LITERAL("engine"));
	if ( pEngine != NULL ) {
		if ( xrtValueType(pEngine) != XVALUE_OBJECT ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError),
				"field 'engine' expect object");
			return false;
		}
		if ( !XS_ConfigTakeInt(pEngine, "workers", &iWorkers, pApp->ParseError, sizeof(pApp->ParseError)) ) {
			return false;
		}
		if ( iWorkers < 0 || iWorkers > 1024 ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError),
				"field 'engine.workers' expect integer in range 0..1024");
			return false;
		}
		pApp->EngineWorkers = (uint32)iWorkers;
		struct { const char* key; int64* out; } limits[] = {
			{ "stream_limit", &pApp->StreamLimit },
			{ "stream_buffer_limit", &pApp->StreamBufferLimit },
			{ "http_body_limit", &pApp->HttpBodyLimit },
			{ "idle_trim_bytes", &pApp->IdleTrimBytes },
			{ "ws_memory_limit", &pApp->WsMemoryLimit },
			{ "retired_limit", &pApp->RetiredLimit }
		};
		for ( size_t k = 0; k < sizeof(limits)/sizeof(limits[0]); ++k ) {
			if ( !XS_ConfigTakeInt(pEngine, limits[k].key, limits[k].out,
				pApp->ParseError, sizeof(pApp->ParseError)) ) return false;
			if ( *limits[k].out < 0 ) {
				snprintf(pApp->ParseError, sizeof(pApp->ParseError), "engine.%s must be non-negative", limits[k].key);
				return false;
			}
		}
#ifndef XS_HAS_IDLE_TRIM
		if ( pApp->IdleTrimBytes ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError), "engine.idle_trim_bytes requires Linux glibc 2.33+");
			return false;
		}
#endif
		if ( pApp->RetiredLimit > UINT32_MAX ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError), "engine.retired_limit out of range");
			return false;
		}
	}

	/* 根级 acme 节：证书自动续签配置（acme.h；无 xacme 扩展时恒空） */
	if ( !XS_AcmeRootParse(pRoot, &pApp->Acme,
		pApp->ParseError, sizeof(pApp->ParseError)) ) {
		return false;
	}

	/* services：以 Take 移交（各 server 的 Custom 指向其中对象） */
	pServices = xrtValueObjectTake(pRoot, XRT_STR_LITERAL("services"));
	if ( pServices == NULL ) {
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "field 'services' expect array");
		return false;
	}
	if ( !XS_ConfigTrack(pApp, pServices) ) {
		xrtValueRelease(pServices);
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "out of memory");
		return false;
	}
	if ( xrtValueType(pServices) != XVALUE_ARRAY ) {
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "field 'services' expect array");
		return false;
	}
	if ( xrtValueCount(pServices) > XS_CONFIG_SERVERS_LIMIT ) {
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "field 'services' has too many entries");
		return false;
	}
	iServerCount = (uint32)xrtValueCount(pServices);
	if ( iServerCount > 0 ) {
		pApp->Servers = (XS_ServerInfo**)xrtCalloc(iServerCount, sizeof(XS_ServerInfo*));
		if ( pApp->Servers == NULL ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError), "out of memory");
			return false;
		}
		/* 仅在槽位数组可见后发布数量；失败快照可由 XS_ConfigFree 安全清理。 */
		pApp->ServerCount = iServerCount;
		for ( i = 0; i < pApp->ServerCount; i++ ) {
			pServerObj = xrtValueArrayGet(pServices, i);
			if ( pServerObj == NULL || xrtValueType(pServerObj) != XVALUE_OBJECT ) {
				snprintf(pApp->ParseError, sizeof(pApp->ParseError), "field 'services[%u]' expect object", i);
				return false;
			}
			pApp->Servers[i] = (XS_ServerInfo*)xrtCalloc(1, sizeof(XS_ServerInfo));
			if ( pApp->Servers[i] == NULL ||
			     !XS_ConfigParseServer(pApp, pServerObj, pApp->Servers[i], pApp->ParseError, sizeof(pApp->ParseError)) ) {
				if ( pApp->ParseError[0] == '\0' ) {
					snprintf(pApp->ParseError, sizeof(pApp->ParseError), "out of memory");
				}
				return false;
			}
		}
	}
	if ( !XS_UniqueNames(pApp->Servers, NULL, pApp->ServerCount,
		pApp->ParseError, sizeof(pApp->ParseError)) ) return false;
	/* 文件系统路径按配置文件所在目录归一化为绝对路径：配置目录自包含
	 * （demo 目录可整体搬移）。旧式"配置与可执行文件同目录"的写法两个
	 * 基准重合，语义不变。归一化后消费侧不再回落可执行文件目录。 */
	{
		str sBase = sSource != NULL ? xrtPathParent(sSource) : xrtStrDup(xsAppPath());
		if ( sBase == NULL ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError), "out of memory resolving config directory");
			return false;
		}

		if ( sBase[0] == '\0' ) {
			xrtFree(sBase);
			sBase = xrtStrDup(xsAppPath());
		} else if ( !xrtPathIsAbs(sBase) ) {
			str sAbs = xrtPathJoin(xsAppPath(), sBase);

			xrtFree(sBase);
			sBase = sAbs;
		}
		if ( sBase == NULL ) {
			snprintf(pApp->ParseError, sizeof(pApp->ParseError), "out of memory resolving config directory");
			return false;
		}
		{
			for ( i = 0; i < pApp->ServerCount; i++ ) {
				XS_ServerInfo* pServer = pApp->Servers[i];

				if ( !XS_ConfigResolveUpstreams(pServer,sBase) ) {
					snprintf(pApp->ParseError,sizeof(pApp->ParseError),"invalid upstreams CA path");
					xrtFree(sBase);
					return false;
				}
				if ( !XS_ConfigResolveHostPaths(pServer->DefaultHost, sBase,
					pApp->ParseError, sizeof(pApp->ParseError)) ) { xrtFree(sBase); return false; }
				for ( j = 0; j < pServer->HostCount; j++ ) {
					if ( !XS_ConfigResolveHostPaths(pServer->Hosts[j], sBase,
						pApp->ParseError, sizeof(pApp->ParseError)) ) { xrtFree(sBase); return false; }
				}
			}
			xrtFree(sBase);
		}
	}
	return true;
}

/* reload coordinator 先冻结文件字节，并让一个 intent 只解析出一个共享的
 * ConfigRevision，避免同一次 reconcile 内不同 server 观察到不同的 xs.json。 */
static bool XS_ConfigLoadMemory(
	const char* sSource,
	const void* pData,
	size_t iSize,
	XS_App* pApp)
{
	xstrview tText;

	if ( pData == NULL || pApp == NULL ) return false;
	if ( !XS_TextValid((const char*)pData, iSize, XS_CONFIG_BYTES_LIMIT) ) {
		memset(pApp, 0, sizeof(*pApp));
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "config contains NUL or exceeds byte limit");
		return false;
	}
	tText = xrtStrViewN((const char*)pData, iSize);
	return XS_ConfigBuild(sSource, xrtJsonParse(tText), pApp);
}

static bool XS_ConfigLoad(const char* sPath, XS_App* pApp)
{
	bytes pData;
	size_t iSize = 0;
	bool bOk;
	if ( sPath == NULL || pApp == NULL ) return false;
	memset(pApp, 0, sizeof(*pApp));
	pData = xrtFileReadAllLimit(sPath, XS_CONFIG_BYTES_LIMIT, &iSize);
	if ( pData == NULL ) {
		snprintf(pApp->ParseError, sizeof(pApp->ParseError), "config read failed or exceeds byte limit");
		return false;
	}
	bOk = XS_ConfigLoadMemory(sPath, pData, iSize, pApp);
	xrtFree(pData);
	return bOk;
}

static void XS_ConfigFree(XS_App* pApp)
{
	uint32 i;

	if ( pApp == NULL ) {
		return;
	}
	if ( pApp->Servers != NULL ) {
		for ( i = 0; i < pApp->ServerCount; i++ ) {
			XS_ServerInfo* pServer = pApp->Servers[i];

			/* 动态重载后的 server 由其配置快照拥有；根 XS_App 只借用槽位。 */
			if ( pServer != NULL &&
			     (pServer->ConfigOwner == NULL || pServer->ConfigOwner == (void*)pApp) ) {
				XS_ConfigServerFree(pServer);
			}
		}
	}
	xrtFree(pApp->Servers);
	for ( i = 0; i < pApp->TakenCount; i++ ) {
		xrtValueRelease(pApp->Taken[i]);
	}
	xrtFree(pApp->Taken);
	if ( pApp->Acme != NULL ) {
		XS_AcmeConfigFree(pApp->Acme);
		xrtFree(pApp->Acme);
		pApp->Acme = NULL;
	}
	xrtValueRelease(pApp->Guard);
	pApp->Guard = NULL;
	if ( pApp->Root ) {
		xrtValueRelease(pApp->Root);
	}
	memset(pApp, 0, sizeof(XS_App));
}

/* 把局部解析结果转成引用计数 revision。成功后 pFresh 被清空。 */
static XS_ConfigRevision* XS_ConfigRevisionTake(XS_App* pFresh)
{
	XS_ConfigRevision* pRevision;

	if ( pFresh == NULL ) return NULL;
	pRevision = (XS_ConfigRevision*)xrtCalloc(1, sizeof(XS_ConfigRevision));
	if ( pRevision == NULL ) return NULL;
	pRevision->iReferences = 1;
	pRevision->App = *pFresh;
	memset(pFresh, 0, sizeof(*pFresh));
	return pRevision;
}

static bool XS_ConfigRevisionRetain(XS_ConfigRevision* pRevision)
{
	return pRevision != NULL && xrtRefRetain(&pRevision->iReferences) > 0;
}

static void XS_ConfigRevisionRelease(XS_ConfigRevision* pRevision)
{
	uint32 i;

	if ( pRevision == NULL || xrtRefRelease(&pRevision->iReferences) != 0 ) return;
	/* 根 XS_App 会跳过从动态 revision 借入的 server；revision 自己终态时
	 * 则把本 revision 的对象临时标成本 App 所有，再复用统一释放器。 */
	for ( i = 0; i < pRevision->App.ServerCount; i++ ) {
		XS_ServerInfo* pServer = pRevision->App.Servers[i];

		if ( pServer != NULL && pServer->ConfigOwner == pRevision ) {
			pServer->ConfigOwner = &pRevision->App;
		}
	}
	XS_ConfigFree(&pRevision->App);
	xrtFree(pRevision);
}

static void XS_ConfigDump(const XS_App* pApp)
{
	uint32 i;
	XS_ServerInfo* pServer;

	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pServer = pApp->Servers[i];
		printf("[xs] server '%s' class=%s %s:%u tls=%s %s\n",
			pServer->Name, pServer->Class,
			pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port,
			pServer->TLS ? "on" : "off",
			pServer->Enabled ? "enabled" : "disabled");
		printf("[xs]   default-host '%s', %u additional hosts\n", pServer->DefaultHost->Name, pServer->HostCount);
	}
}

#endif
