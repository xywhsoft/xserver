#ifndef XS_CORE_ENGINE_H
#define XS_CORE_ENGINE_H

/*
 * xs3 引擎生命周期与应用路径
 * 设计依据：docs/设计.md §3.2（单进程单常驻引擎）§10.4（停机）
 *
 * 软重载永不重启引擎；引擎 Stop/Destroy 仅发生在进程退出。
 * xrt 保证：仍有活动网络对象时 Stop/Destroy 拒绝执行 —— 停机路径的双保险。
 */

#include <stdio.h>
#include <string.h>

#include "../sdk/xsbase.h"

#if defined(_WIN32) || defined(_WIN64)
	#include <windows.h>
#else
	#include <unistd.h>
#endif

/* 应用路径（xs 可执行文件所在目录，末尾不带分隔符）；失败返回 "." */
static const char* XS_AppPath(void)
{
	static char sPath[4096];
	static bool bInit = false;

	if ( !bInit ) {
	#if defined(_WIN32) || defined(_WIN64)
		wchar_t arrWide[4096];
		DWORD iWideLen = GetModuleFileNameW(NULL, arrWide,
			(DWORD)(sizeof(arrWide) / sizeof(arrWide[0])));
		int iLen;
		char* sSlash;

		if ( iWideLen == 0 || iWideLen >= sizeof(arrWide) / sizeof(arrWide[0]) ) {
			snprintf(sPath, sizeof(sPath), ".");
			return sPath;
		}
		iLen = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			arrWide, (int)iWideLen, NULL, 0, NULL, NULL);
		if ( iLen <= 0 || (size_t)iLen >= sizeof(sPath) ||
		     WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			arrWide, (int)iWideLen, sPath, iLen, NULL, NULL) != iLen ) {
			snprintf(sPath, sizeof(sPath), ".");
			return sPath;
		}
		sPath[iLen] = '\0';
		sSlash = strrchr(sPath, '\\');
		if ( sSlash == NULL ) {
			sSlash = strrchr(sPath, '/');
		}
		if ( sSlash != NULL ) {
			/* 驱动器根目录必须保留反斜杠，否则 "C:" 是相对路径。 */
			if ( sSlash == sPath + 2 && sPath[1] == ':' ) {
				sSlash[1] = '\0';
			} else {
				*sSlash = '\0';
			}
		} else {
			snprintf(sPath, sizeof(sPath), ".");
		}
	#else
		ssize_t iLen = readlink("/proc/self/exe", sPath, sizeof(sPath) - 1);
		char* sSlash;
		if ( iLen <= 0 ) {
			snprintf(sPath, sizeof(sPath), ".");
			return sPath;
		}
		sPath[iLen] = '\0';
		sSlash = strrchr(sPath, '/');
		if ( sSlash != NULL ) {
			if ( sSlash == sPath ) sPath[1] = '\0';
			else *sSlash = '\0';
		} else {
			snprintf(sPath, sizeof(sPath), ".");
		}
	#endif
		bInit = true;
	}
	return sPath;
}

/* 契约 API：xsAppPath */
const char* xsAppPath(void)
{
	return XS_AppPath();
}

/* 引擎启动：创建即启动，回填到 XS_App 与全部 server */
static bool XS_EngineStartup(XS_App* pApp)
{
	xnetengineconfig tCfg;
	uint32 i;

	xnetbufpoolconfig pool;
	xrtNetEngineConfigInit(&tCfg);
	xrtNetBufPoolConfigInit(&pool);
	/* TLS 解密按密文长度借块，明文会沿用整块。留出记录开销，超出仍走动态分配。 */
	pool.BlockSize[XNET_BUFFER_CLASS_COUNT - 1] = XTLS_RECORD_PLAINTEXT_MAX + 1024u;
	tCfg.BufferPool = &pool;
	if ( pApp->EngineWorkers > 0 ) {
		tCfg.Workers = pApp->EngineWorkers;
	}
	pApp->Engine = xrtNetEngineCreate(&tCfg);
	if ( pApp->Engine == NULL ) {
		printf("[xs] engine create failed\n");
		return false;
	}
	if ( !xrtNetEngineStart(pApp->Engine) ) {
		printf("[xs] engine start failed\n");
		xrtNetEngineDestroy(pApp->Engine);
		pApp->Engine = NULL;
		return false;
	}
	for ( i = 0; i < pApp->ServerCount; i++ ) {
		pApp->Servers[i]->Engine = pApp->Engine;
	}
	printf("[xs] engine started, workers=%u\n", xrtNetEngineWorkerCount(pApp->Engine));
	return true;
}

/* 引擎停机：等待全部异步对象进入终态，再 Stop/Destroy。没有超时强拆；
 * 长连接不关闭就继续等待，这是“不泄漏且不 UAF”的必要约束。 */
static void XS_EngineStop(XS_App* pApp)
{
	xnetenginestats tStats;
	uint32 iWait = 0;

	if ( pApp->Engine == NULL ) {
		return;
	}
	for ( ; ; ) {
		for ( ; ; ) {
			memset(&tStats, 0, sizeof(tStats));
			if ( !xrtNetEngineStats(pApp->Engine, &tStats) || tStats.LiveObjects == 0 ) {
				break;
			}
			if ( iWait != 0 && iWait % 50 == 0 ) {
				printf("[xs] waiting for %llu live engine objects to close\n",
					(unsigned long long)tStats.LiveObjects);
			}
			iWait++;
			xrtSleep(100);
		}
		if ( xrtNetEngineStop(pApp->Engine) ) {
			break;
		}
		printf("[xs] engine stop deferred: terminal callbacks still draining\n");
		xrtSleep(100);
	}
}

/* Stop 已终结网络回调。等脚本、驱动及旧代清理完成后才释放引擎内存。 */
static void XS_EngineDestroy(XS_App* pApp)
{
	for ( uint32 i = 0; i < pApp->ServerCount; ++i ) {
		if ( pApp->Servers[i] ) pApp->Servers[i]->Engine = NULL;
	}
	xrtNetEngineDestroy(pApp->Engine);
	pApp->Engine = NULL;
	printf("[xs] engine stopped\n");
}

#endif
