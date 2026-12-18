/*
	应用文件统一出口（Phase 2）：磁盘优先 → 站点 VFS 兜底。

	单文件发布模式下，放一个同名文件到 exe 旁边即可热修包内任何资源
	（证书、模板、页面、配置外文件）——外部文件永远赢，包内版本自然作废。
	所有读取点（TLS 证书、脚本 devfile 等）经 XS_AppReadAll 收口。

	返回缓冲的释放规则：命中磁盘 = xrtMalloc（xrtFree 释放）；
	命中 VFS = 包内缓存的借用指针（进程期内有效，**不得 xrtFree**）。
	调用方统一经 XS_AppFree 释放即可无差别处理两种来源。
*/
#ifndef XS_APPFILE_H
#define XS_APPFILE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 站点内绝对路径转包内键。返回值由调用方用 xrtFree 释放。 */
static char* XS_AppSitePath(const char* sAbs);

/* 读应用文件：sRelPath 为相对 appPath 的路径（反斜杠自动归一）。
 * 磁盘存在 → 读磁盘；否则 VFS 激活且包内有该条目 → 惰性解压缓存视图。
 * *pFromVfs 收来源（true = 借用指针，用 XS_AppFree 释放是安全的 no-op）。
 * 失败返回 NULL。 */
void* XS_AppReadAll(const char* sRelPath, size_t* pSize, bool* pFromVfs);
/* Check disk growth and VFS original size before allocating/decompressing. */
void* XS_AppReadAllLimit(const char* sRelPath, size_t iLimit, size_t* pSize, bool* pFromVfs);

/* 与 XS_AppReadAll 配对的释放：VFS 借用指针为 no-op，磁盘缓冲 xrtFree。 */
void XS_AppFree(void* pData, bool bFromVfs);

/* --no-vfs 调试开关：置 true 后 XS_VfsBootstrap 不再装载（已装载则失效） */
extern bool g_XS_VfsDisabled;

#ifdef __cplusplus
}
#endif
#endif /* XS_APPFILE_H */

/* ================================================================== */
#if defined(XS_APPFILE_IMPLEMENTATION) && !defined(XS_APPFILE_IMPLEMENTED)
#define XS_APPFILE_IMPLEMENTED

#include "lib/xrt.h"

#include <string.h>

/* VFS 契约（xs_vfs.h 已在 main.c 以实现宏包含，这里仅声明） */
extern bool XS_VfsActive(void);
extern const unsigned char* XS_VfsReadAll(const char* sRelPath, size_t* pSize);
extern int XS_VfsLookup(const char* sRelPath);
extern uint64_t XS_VfsEntrySize(int iEntry);
extern const unsigned char* XS_VfsEntryData(int iEntry, size_t* pSize);

/* 按本机规则处理根目录、分隔符和 Windows 盘符。应用目录外的
 * 磁盘路径没有包内副本，不能剥掉开头的斜杠去读包内的同名文件。 */
static char* XS_AppSitePath(const char* sAbs)
{
	str sRel = xrtPathRelative(xrtStrView(xsAppPath()), xrtStrView(sAbs), XPATH_NATIVE);
	if ( !sRel ) return NULL;
	for ( char* p = sRel; *p; ++p ) {
		if ( *p == '\\' ) *p = '/';
	}
	if ( !strcmp(sRel, "..") || !strncmp(sRel, "../", 3) ) {
		xrtFree(sRel);
		return NULL;
	}
	return sRel;
}

void* XS_AppReadAllLimit(const char* sRelPath, size_t iLimit, size_t* pSize, bool* pFromVfs)
{
	size_t iSize = 0;
	if ( pFromVfs != NULL ) *pFromVfs = false;
	if ( pSize != NULL ) *pSize = 0;
	if ( sRelPath == NULL || sRelPath[0] == '\0' ) return NULL;

	/* 磁盘优先。覆盖文件存在但不可读或超限时，不得悄悄使用旧版本。 */
	str sAbs = xrtPathIsAbs(sRelPath) ? xrtStrDup(sRelPath)
	                               : xrtPathJoin(xsAppPath(), sRelPath);
	if ( !sAbs ) return NULL;
	void* pData = xrtFileReadAllLimit(sAbs, iLimit, &iSize);
	if ( pData ) {
		xrtFree(sAbs);
		if ( pSize != NULL ) *pSize = iSize;
		return pData;
	}
	str sKey = XS_VfsActive() && !xrtPathExists(sAbs) ? XS_AppSitePath(sAbs) : NULL;
	xrtFree(sAbs);
	if ( !sKey ) return NULL;

	int iEntry = XS_VfsLookup(sKey);
	xrtFree(sKey);
	if ( iEntry < 0 || XS_VfsEntrySize(iEntry) > iLimit ) return NULL;
	const unsigned char* pMem = XS_VfsEntryData(iEntry, &iSize);
	if ( !pMem ) return NULL;
	if ( pSize != NULL ) *pSize = iSize;
	if ( pFromVfs != NULL ) *pFromVfs = true;
	return (void*)pMem;
}

void* XS_AppReadAll(const char* sRelPath, size_t* pSize, bool* pFromVfs)
{
	return XS_AppReadAllLimit(sRelPath, SIZE_MAX, pSize, pFromVfs);
}

void XS_AppFree(void* pData, bool bFromVfs)
{
	if ( pData == NULL ) return;
	if ( !bFromVfs ) xrtFree(pData);            /* VFS 借用 = no-op */
}

#endif /* XS_APPFILE_IMPLEMENTATION */
