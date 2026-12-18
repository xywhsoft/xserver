#ifndef XS_SCRIPT_SCRIPT_H
#define XS_SCRIPT_SCRIPT_H

/*
 * xs3 脚本运行时：devfile 读取（xrt fs，UTF-8）→ VFS 内存挂载 → TCC 编译
 * → 符号解析 → ServiceInit。卸载时 ServiceUnit → tcc_delete。
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../sdk/xsbase.h"
#include "../runtime/generation.h"
#include "../core/xs_appfile.h"
#include "../core/xs_vfs.h"
#include "tcc_host.h"

typedef struct XS_ScriptRuntime {
	TCCState*			pTcc;
	uint64			tGeneration;	/* 代际（热重载语义见设计 §10） */
	xvalue*			pSwap;		/* 旧代 ServiceSwap 导出、新代 xsSwapTake 取走 */
	XS_HostInfo*		pHost;
	XS_GScript*		diagnostic;
	volatile int32		iReferences;	/* host 所有权 1 + 连接/定时器引用 */
	xatomic32		tRetired;	/* 退役后拒绝新增脚本资源 */
	xatomic32		tInitialized;	/* 候选是否已经执行 Init；决定失败补偿是否调用 Unit */
	xatomic32		tUnitCalled;	/* ServiceUnit 全生命周期至多一次 */
	xatomic32		tOwnerReleased;	/* host owner 引用至多撤销一次 */
	struct XS_TimerBatch*	pPendingTimers;	/* Init 内登记，发布后投递 */
	XS_ServiceInitProc		procInit;
	XS_ServiceUnitProc		procUnit;
	XS_ServiceSwapProc		procSwap;
	/* 协议回调（按服务类按需导出） */
	XS_RequestProc			procRequest;
	XS_EventOpenProc		procEventOpen;
	XS_EventDataProc		procEventData;
	XS_EventCloseProc		procEventClose;
	XS_EventDgramProc		procEventDgram;
	XS_WsOpenProc			procWsOpen;
	XS_WsTextProc			procWsText;
	XS_WsBinaryProc			procWsBinary;
	XS_WsPingProc			procWsPing;
	XS_WsPongProc			procWsPong;
	XS_WsCloseProc			procWsClose;
#ifdef XS_USE_XRUDP
	XS_RudpReadyProc		procRudpReady;
	XS_RudpAuthorizeProc	procRudpAuthorize;
	XS_RudpOpenProc		procRudpOpen;
	XS_RudpChangedProc	procRudpChanged;
	XS_RudpStreamChangedProc	procRudpStreamChanged;
	XS_RudpCloseProc		procRudpClose;
#endif
} XS_ScriptRuntime;

/* 让脚本内创建的定时器绑定“正在执行的旧代”，而不是可变的 host->Runtime。 */
static XRT_THREAD_LOCAL XS_ScriptRuntime* g_XS_CurrentScript = NULL;

/* reload controller 可为一次 reconcile 安装线程局部源码快照读取器。返回缓冲
 * 始终由调用方释放；启动路径未安装 hook 时仍直接读取文件。 */
typedef bytes (*XS_ScriptReadHookProc)(const char* sPath, size_t* piSize, void* pContext);
static XRT_THREAD_LOCAL XS_ScriptReadHookProc g_XS_ScriptReadHook = NULL;
static XRT_THREAD_LOCAL void* g_XS_ScriptReadContext = NULL;

static void XS_ScriptSetReadHook(XS_ScriptReadHookProc procRead, void* pContext)
{
	g_XS_ScriptReadHook = procRead;
	g_XS_ScriptReadContext = pContext;
}

static void XS_GTrackCallback(XS_ScriptRuntime* script, XS_ScriptRuntime* context, const char* callback);
static void XS_GRegisterScript(XS_ScriptRuntime* script, const char* path, unsigned char* digest);

#define XS_ScriptEnter(runtime) XS_ScriptEnterAt((runtime),__func__)
static XS_ScriptRuntime* XS_ScriptEnterAt(XS_ScriptRuntime* pRuntime, const char* callback)
{
	XS_ScriptRuntime* pPrevious = g_XS_CurrentScript;

	if ( g_GuardBus ) XS_GTrackCallback(pRuntime,pRuntime,callback);
	g_XS_CurrentScript = pRuntime;
	return pPrevious;
}

static void XS_ScriptLeave(XS_ScriptRuntime* pPrevious)
{
	if ( g_GuardBus ) XS_GTrackCallback(pPrevious,g_XS_CurrentScript,"resumed");
	g_XS_CurrentScript = pPrevious;
}

static bool XS_ScriptIsRetired(const XS_ScriptRuntime* pRuntime)
{
	return pRuntime == NULL ||
	       xrtAtomic32Load(&pRuntime->tRetired, XMEMORY_ACQUIRE) != 0;
}

static bool XS_ScriptRetain(XS_ScriptRuntime* pRuntime)
{
	return pRuntime != NULL && !XS_ScriptIsRetired(pRuntime) &&
	       xrtRefRetain(&pRuntime->iReferences) > 0;
}

static void XS_TimerFlushPrepared(XS_ScriptRuntime* script, bool publish);

static void XS_ScriptCallUnit(XS_ScriptRuntime* pRuntime)
{
	if ( pRuntime != NULL &&
	     xrtAtomic32Exchange(&pRuntime->tUnitCalled, 1, XMEMORY_ACQ_REL) == 0 &&
	     pRuntime->procUnit != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pRuntime);

		pRuntime->procUnit(pRuntime->pHost);
		XS_ScriptLeave(pPrevious);
	}
}

static bool XS_HostHasScript(XS_HostInfo* pHost)
{
	return pHost->DevFile != NULL && pHost->DevFile[0] != '\0' &&
	       (pHost->DevLang == NULL || strcmp(pHost->DevLang, "c") == 0);
}

static XS_ScriptRuntime* XS_ScriptAcquireHost(XS_HostInfo* pHost)
{
	XS_ScriptRuntime* pRuntime = NULL;

	if ( pHost == NULL || pHost->RuntimeLock == NULL ) {
		return NULL;
	}
	xrtMutexLock((xmutex*)pHost->RuntimeLock);
	pRuntime = (XS_ScriptRuntime*)pHost->Runtime;
	if ( !XS_ScriptRetain(pRuntime) ) {
		pRuntime = NULL;
	}
	xrtMutexUnlock((xmutex*)pHost->RuntimeLock);
	return pRuntime;
}

static void XS_ScriptRelease(XS_ScriptRuntime* pRuntime)
{
	if ( pRuntime != NULL && xrtRefRelease(&pRuntime->iReferences) == 0 ) {
		XS_ScriptCallUnit(pRuntime);
		if ( pRuntime->pSwap != NULL ) {
			xrtValueRelease(pRuntime->pSwap);
		}
		if ( pRuntime->diagnostic ) XS_GWRITE(pRuntime->diagnostic->id,0);
		tcc_delete(pRuntime->pTcc);
		xrtFree(pRuntime);
	}
}

static void XS_ScriptBeginRetire(XS_ScriptRuntime* pRuntime)
{
	if ( pRuntime != NULL &&
	     xrtAtomic32Exchange(&pRuntime->tRetired, 1, XMEMORY_ACQ_REL) == 0 ) {
		XS_ServerGeneration* pGeneration =
			pRuntime->pHost != NULL && pRuntime->pHost->Server != NULL ?
			(XS_ServerGeneration*)pRuntime->pHost->Server->Generation : NULL;

		XS_TimerFlushPrepared(pRuntime, false);
		XS_GenerationTimerCancelOwner(pGeneration, pRuntime);
	}
}

static void XS_ScriptRetire(XS_ScriptRuntime* pRuntime)
{
	if ( pRuntime == NULL ) return;
	XS_ScriptBeginRetire(pRuntime);
	if ( xrtAtomic32Exchange(&pRuntime->tOwnerReleased, 1, XMEMORY_ACQ_REL) == 0 ) {
		XS_ScriptRelease(pRuntime);	/* 撤销 host 所有权 */
	}
}

/* devfile 相对 appPath 解析为绝对路径（UTF-8） */
static str XS_ScriptDevPath(XS_HostInfo* pHost)
{
	if ( pHost->DevFile == NULL ) {
		return NULL;
	}
	if ( xrtPathIsAbs(pHost->DevFile) ) {
		return xrtStrDup(pHost->DevFile);
	}
	return xrtPathJoin(XS_AppPath(), pHost->DevFile);
}

static xatomic64 g_XS_Generation;

/* 应用文件统一出口：磁盘缓冲归调用方，VFS 缓存只借用。 */
extern void* XS_AppReadAll(const char* sRelPath, size_t* pSize, bool* pFromVfs);
extern void XS_AppFree(void* pData, bool bFromVfs);

/* 包内源码按 TCC 的 ASCII 大小写规则建立只读索引。普通站点文件
 * 仍按原路径区分大小写。索引只存条目号，数据在首次打开时才进 VFS 缓存。 */
static int* g_XS_SiteSources;
static int g_XS_SiteSourceCount;

static int XS_SiteSourceCompare(const void* left, const void* right)
{
	int a = *(const int*)left, b = *(const int*)right;
	int order = xrtStrCaseCompare(xrtStrView(XS_VfsEntryPath(a)), xrtStrView(XS_VfsEntryPath(b)));
	/* 同名时延续旧挂载顺序，归档中靠后的条目优先。 */
	return order ? order : b - a;
}

static int XS_SiteSourceRead(const char* key, const unsigned char** data, size_t* size)
{
	static const char prefix[] = "xs/site/";
	if ( strncmp(key, prefix, sizeof(prefix) - 1) != 0 ) return 0;
	xstrview path = xrtStrView(key + sizeof(prefix) - 1);
	int low = 0, high = g_XS_SiteSourceCount;
	while ( low < high ) {
		int mid = low + (high - low) / 2;
		const char* name = XS_VfsEntryPath(g_XS_SiteSources[mid]);
		if ( xrtStrCaseCompare(xrtStrView(name), path) < 0 ) low = mid + 1;
		else high = mid;
	}
	if ( low == g_XS_SiteSourceCount ) return 0;
	int entry = g_XS_SiteSources[low];
	const char* name = XS_VfsEntryPath(entry);
	if ( !xrtStrCaseEqual(xrtStrView(name), path) ) return 0;
	if ( getenv("XS_VFS_DEBUG") ) printf("[vfs] open source: %s\n", name);
	*data = XS_VfsEntryData(entry, size);
	if ( *data ) return 1;
	errno = EIO;
	return -1;
}

static bool XS_SiteSourcesInit(void)
{
	int count = XS_VfsEntryCount();
	if ( !count ) return true;
	g_XS_SiteSources = xrtMalloc((size_t)count * sizeof(int));
	if ( !g_XS_SiteSources ) return false;
	for ( int i = 0; i < count; ++i ) {
		const char* path = XS_VfsEntryPath(i);
		const char* ext = strrchr(path, '.');
		if ( ext && (!strcmp(ext, ".h") || !strcmp(ext, ".c") || !strcmp(ext, ".inc")) )
			g_XS_SiteSources[g_XS_SiteSourceCount++] = i;
	}
	qsort(g_XS_SiteSources, g_XS_SiteSourceCount, sizeof(int), XS_SiteSourceCompare);
	tcc_vfs_set_source_reader(XS_SiteSourceRead);
	return true;
}

static void XS_SiteSourcesUnit(void)
{
	tcc_vfs_set_source_reader(NULL);
	xrtFree(g_XS_SiteSources);
	g_XS_SiteSources = NULL;
	g_XS_SiteSourceCount = 0;
}

/* 编译（不挂载不初始化）；失败返回 NULL。热重载先编译、成功才换代 = 回滚语义 */
static XS_ScriptRuntime* XS_ScriptCompile(XS_HostInfo* pHost)
{
	unsigned char digest[32] = {0};
	str sDevPath;
	bytes pData;
	bool bFromVfs = false;
	size_t iSize = 0;
	char sVirtual[128];
	TCCState* pTcc;
	XS_ScriptRuntime* pRuntime;

	sDevPath = XS_ScriptDevPath(pHost);
	if ( sDevPath == NULL ) {
		return NULL;		/* 无脚本：由调用方决定语义 */
	}
	pData = g_XS_ScriptReadHook != NULL ?
		g_XS_ScriptReadHook(sDevPath, &iSize, g_XS_ScriptReadContext) :
		XS_AppReadAllLimit(sDevPath, XS_SCRIPT_BYTES_LIMIT, &iSize, &bFromVfs);
	if ( pData == NULL ) {
		printf("[xs] script read failed: %s\n", sDevPath);
		xrtFree(sDevPath);
		return NULL;
	}
	if ( !XS_TextValid((const char*)pData, iSize, XS_SCRIPT_BYTES_LIMIT) ) {
		printf("[xs] script contains NUL or exceeds byte limit: %s\n", sDevPath);
		XS_AppFree(pData, bFromVfs);
		xrtFree(sDevPath);
		return NULL;
	}
	if ( g_GuardBus ) (void)xrtSha256(pData,iSize,digest);
	pTcc = XS_TccCreateForHost(pHost);	/* 每个候选先拥有独立编译状态 */
	if ( pTcc == NULL ) {
		printf("[xs] tcc create failed\n");
		XS_AppFree(pData, bFromVfs);
		xrtFree(sDevPath);
		return NULL;
	}
	/* TCC 路径配置属于本次编译，包内源码索引由全部脚本共享。 */
	if ( XS_VfsActive() ) {
		static const char* s_XS_SiteRoot = "/xs/site";
		char aVirtual[1024];
		char aRel[512];
		tcc_add_include_path(pTcc, s_XS_SiteRoot);
		/* dev_inc 目录的虚拟等价：DevInc 已被配置层解析为 appPath
		 * 绝对路径（分号分隔）——剥前缀取相对部分映射 /xs/site/<相对> */
		if ( pHost != NULL && pHost->DevInc != NULL ) {
			const char* sApp = xsAppPath();
			size_t nApp = sApp != NULL ? strlen(sApp) : 0;
			const char* p = pHost->DevInc;
			while ( *p != '\0' ) {
				const char* q = strchr(p, ';');
				size_t n = q != NULL ? (size_t)(q - p) : strlen(p);
				const char* pUse = p;
				size_t nUse = n;

				if ( nApp > 0 && n > nApp + 1 &&
				     strncmp(p, sApp, nApp) == 0 &&
				     (p[nApp] == '/' || p[nApp] == '\\') ) {
					pUse = p + nApp + 1;
					nUse = n - nApp - 1;
				}
				/* 长度上限以实际写入的 aRel 为准：曾误用 aVirtual 的
				 * 1024 上限，512~1007 的段会写穿 512 栈缓冲 */
				if ( nUse > 0 && nUse < sizeof(aRel) ) {
					size_t j = 0;
					for ( size_t k = 0; k < nUse; k++ )
						aRel[j++] = pUse[k] == '\\' ? '/' : pUse[k];
					aRel[j] = 0;
					snprintf(aVirtual, sizeof(aVirtual), "%s/%s",
						s_XS_SiteRoot, aRel);
					tcc_add_include_path(pTcc, aVirtual);
				}
				p = q != NULL ? q + 1 : p + n;
			}
		}
	}
	/* 脚本目录进包含路径：源码挂载在 VFS 虚路径下，引号包含无法
	 * 按原始目录解析，需显式提供（脚本分 modules/ 子目录的常规姿势） */
	{
		str sIncDir = xrtPathParent(sDevPath);

		if ( sIncDir != NULL && sIncDir[0] != '\0' ) {
			tcc_add_include_path(pTcc, sIncDir);
		}
		xrtFree(sIncDir);
	}
	/* 唯一路径避免并行候选互相覆盖源码；add_file 返回后立即卸载。 */
	snprintf(sVirtual, sizeof(sVirtual), "/xs/script/%p.c", (void*)pTcc);
	if ( !tcc_vfs_mount_memory(sVirtual, pData, iSize) ) {
		printf("[xs] script vfs mount failed\n");
		tcc_delete(pTcc);
		XS_AppFree(pData, bFromVfs);
		xrtFree(sDevPath);
		return NULL;
	}
	XS_AppFree(pData, bFromVfs);	/* mount_memory 深拷贝；保留包内借用缓存 */
	if ( tcc_add_file(pTcc, sVirtual) < 0 ) {
		(void)tcc_vfs_unmount(sVirtual);
		printf("[xs] script compile failed: %s\n", sDevPath);
		tcc_delete(pTcc);
		xrtFree(sDevPath);
		return NULL;
	}
	(void)tcc_vfs_unmount(sVirtual);
	if ( tcc_relocate(pTcc) < 0 ) {
		printf("[xs] script relocate failed: %s\n", sDevPath);
		tcc_delete(pTcc);
		xrtFree(sDevPath);
		return NULL;
	}

	pRuntime = (XS_ScriptRuntime*)xrtCalloc(1, sizeof(XS_ScriptRuntime));
	if ( pRuntime == NULL ) {
		tcc_delete(pTcc);
		xrtFree(sDevPath);
		return NULL;
	}
	pRuntime->pTcc = pTcc;
	pRuntime->procInit = (XS_ServiceInitProc)tcc_get_symbol(pTcc, XS_SYM_SERVICE_INIT);
	pRuntime->procUnit = (XS_ServiceUnitProc)tcc_get_symbol(pTcc, XS_SYM_SERVICE_UNIT);
	pRuntime->procSwap = (XS_ServiceSwapProc)tcc_get_symbol(pTcc, XS_SYM_SERVICE_SWAP);
	pRuntime->procRequest = (XS_RequestProc)tcc_get_symbol(pTcc, XS_SYM_REQUEST_PROC);
	pRuntime->procEventOpen = (XS_EventOpenProc)tcc_get_symbol(pTcc, XS_SYM_EVENT_OPEN);
	pRuntime->procEventData = (XS_EventDataProc)tcc_get_symbol(pTcc, XS_SYM_EVENT_DATA);
	pRuntime->procEventClose = (XS_EventCloseProc)tcc_get_symbol(pTcc, XS_SYM_EVENT_CLOSE);
	pRuntime->procEventDgram = (XS_EventDgramProc)tcc_get_symbol(pTcc, XS_SYM_EVENT_DGRAM);
	pRuntime->procWsOpen = (XS_WsOpenProc)tcc_get_symbol(pTcc, XS_SYM_WS_OPEN);
	pRuntime->procWsText = (XS_WsTextProc)tcc_get_symbol(pTcc, XS_SYM_WS_TEXT);
	pRuntime->procWsBinary = (XS_WsBinaryProc)tcc_get_symbol(pTcc, XS_SYM_WS_BINARY);
	pRuntime->procWsPing = (XS_WsPingProc)tcc_get_symbol(pTcc, XS_SYM_WS_PING);
	pRuntime->procWsPong = (XS_WsPongProc)tcc_get_symbol(pTcc, XS_SYM_WS_PONG);
	pRuntime->procWsClose = (XS_WsCloseProc)tcc_get_symbol(pTcc, XS_SYM_WS_CLOSE);
#ifdef XS_USE_XRUDP
	pRuntime->procRudpReady = (XS_RudpReadyProc)tcc_get_symbol(pTcc, XS_SYM_RUDP_READY);
	pRuntime->procRudpAuthorize = (XS_RudpAuthorizeProc)tcc_get_symbol(pTcc, XS_SYM_RUDP_AUTHORIZE);
	pRuntime->procRudpOpen = (XS_RudpOpenProc)tcc_get_symbol(pTcc, XS_SYM_RUDP_OPEN);
	pRuntime->procRudpChanged = (XS_RudpChangedProc)tcc_get_symbol(pTcc, XS_SYM_RUDP_CHANGED);
	pRuntime->procRudpStreamChanged = (XS_RudpStreamChangedProc)tcc_get_symbol(pTcc, XS_SYM_RUDP_STREAM_CHANGED);
	pRuntime->procRudpClose = (XS_RudpCloseProc)tcc_get_symbol(pTcc, XS_SYM_RUDP_CLOSE);
#endif
	pRuntime->pHost = pHost;
	pRuntime->tGeneration = xrtAtomic64FetchAdd(
		&g_XS_Generation, 1, XMEMORY_RELAXED) + 1u;
	pRuntime->iReferences = 1;
	xrtAtomic32Init(&pRuntime->tRetired, 0);
	xrtAtomic32Init(&pRuntime->tInitialized, 0);
	xrtAtomic32Init(&pRuntime->tUnitCalled, 0);
	xrtAtomic32Init(&pRuntime->tOwnerReleased, 0);
	if ( g_GuardBus ) XS_GRegisterScript(pRuntime,sDevPath,digest);

	printf("[xs] script loaded: %s (%.1f KB gen %llu)\n", sDevPath, (double)iSize / 1024.0,
		(unsigned long long)pRuntime->tGeneration);
	xrtFree(sDevPath);
	return pRuntime;
}

/* Init 可以登记 timer，由发布方统一投递。 */
static void XS_ScriptInitializePrepared(XS_HostInfo* pHost, XS_ScriptRuntime* pRuntime)
{
	if ( pHost == NULL || pRuntime == NULL ) return;
	if ( pRuntime->procInit != NULL ) {
		XS_ScriptRuntime* pContext = XS_ScriptEnter(pRuntime);

		pRuntime->procInit(pHost);
		XS_ScriptLeave(pContext);
	}
	xrtAtomic32Store(&pRuntime->tInitialized, 1, XMEMORY_RELEASE);
}

static XS_ScriptRuntime* XS_ScriptMountPrepared(
	XS_HostInfo* pHost,
	XS_ScriptRuntime* pRuntime)
{
	XS_ScriptRuntime* pPrevious;

	if ( pHost == NULL || pRuntime == NULL ) return NULL;
	xrtMutexLock((xmutex*)pHost->RuntimeLock);
	pPrevious = (XS_ScriptRuntime*)pHost->Runtime;
	pHost->Runtime = pRuntime;
	xrtMutexUnlock((xmutex*)pHost->RuntimeLock);
	return pPrevious;
}

static void XS_ScriptDiscardPrepared(XS_ScriptRuntime* pRuntime)
{
	if ( pRuntime == NULL ) return;
	/* 纯编译/绑定阶段尚未执行 Init 时，不得为它调用 ServiceUnit。 */
	if ( xrtAtomic32Load(&pRuntime->tInitialized, XMEMORY_ACQUIRE) == 0 ) {
		xrtAtomic32Store(&pRuntime->tUnitCalled, 1, XMEMORY_RELEASE);
	}
	XS_ScriptRetire(pRuntime);
}

/* 整个 server 预编译阶段后续脚本失败：此 runtime 从未 Init，
 * 因此析构时不得调用 ServiceUnit。 */
static void XS_ScriptDiscardCompiled(XS_ScriptRuntime* pRuntime)
{
	if ( pRuntime == NULL ) return;
	xrtAtomic32Store(&pRuntime->tUnitCalled, 1, XMEMORY_RELEASE);
	XS_ScriptRetire(pRuntime);
}

/* server/all 候选未发布：先从私有 host 槽位拆下，再退役。 */
static void XS_ScriptDiscardMountedPrepared(
	XS_HostInfo* pHost,
	XS_ScriptRuntime* pRuntime)
{
	if ( pHost == NULL || pRuntime == NULL ) return;
	xrtMutexLock((xmutex*)pHost->RuntimeLock);
	if ( pHost->Runtime == pRuntime ) pHost->Runtime = NULL;
	xrtMutexUnlock((xmutex*)pHost->RuntimeLock);
	XS_ScriptDiscardPrepared(pRuntime);
}

/* 挂载并初始化（ServiceInit 内可 xsSwapTake 取回交接数据）。 */
static void XS_ScriptAttach(XS_HostInfo* pHost, XS_ScriptRuntime* pRuntime)
{
	XS_ScriptRuntime* pPrevious = NULL;

	if ( pRuntime != NULL ) {
		XS_ScriptInitializePrepared(pHost, pRuntime);
		pPrevious = XS_ScriptMountPrepared(pHost, pRuntime);
	} else if ( pHost != NULL ) {
		xrtMutexLock((xmutex*)pHost->RuntimeLock);
		pPrevious = (XS_ScriptRuntime*)pHost->Runtime;
		pHost->Runtime = NULL;
		xrtMutexUnlock((xmutex*)pHost->RuntimeLock);
	}
	if ( pPrevious != NULL && pPrevious != pRuntime ) XS_ScriptRetire(pPrevious);
}

/* 卸载阶段一：ServiceUnit（脚本仍可使用全部宿主能力，含关闭自己的监听器） */
static void XS_ScriptUnitHost(XS_HostInfo* pHost)
{
	XS_ScriptRuntime* pRuntime;

	if ( pHost == NULL || pHost->RuntimeLock == NULL ) {
		return;
	}
	xrtMutexLock((xmutex*)pHost->RuntimeLock);
	pRuntime = (XS_ScriptRuntime*)pHost->Runtime;
	pHost->Runtime = NULL;
	xrtMutexUnlock((xmutex*)pHost->RuntimeLock);
	XS_ScriptRetire(pRuntime);
}

/* custom 停机阶段：先通知脚本关闭自持资源，但保留 TCC owner 到引擎停止后。 */
static void XS_ScriptRequestUnitHost(XS_HostInfo* pHost)
{
	XS_ScriptRuntime* pRuntime = XS_ScriptAcquireHost(pHost);

	if ( pRuntime != NULL ) {
		XS_ScriptCallUnit(pRuntime);
		XS_ScriptRelease(pRuntime);
	}
}

static void XS_ScriptQuiesceHost(XS_HostInfo* pHost)
{
	XS_ScriptRuntime* pRuntime = NULL;

	if ( pHost == NULL || pHost->RuntimeLock == NULL ) return;
	xrtMutexLock((xmutex*)pHost->RuntimeLock);
	pRuntime = (XS_ScriptRuntime*)pHost->Runtime;
	if ( pRuntime != NULL && xrtRefRetain(&pRuntime->iReferences) < 0 ) pRuntime = NULL;
	xrtMutexUnlock((xmutex*)pHost->RuntimeLock);
	if ( pRuntime != NULL ) {
		XS_ScriptBeginRetire(pRuntime);
		XS_ScriptRelease(pRuntime);
	}
}

#endif
