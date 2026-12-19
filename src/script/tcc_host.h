#ifndef XS_SCRIPT_TCC_HOST_H
#define XS_SCRIPT_TCC_HOST_H

/*
 * xs3 TCC 宿主：环境创建与符号注册
 * 经验来源（xlang demo6）：
 *   - 内置 VFS（tcc_builtin_vfs）+ UTF-8 宽字符 IO：中文路径全链路支持
 *   - 符号表模式：{name, value} 数组 + 生成的 .inc 清单（本仓 2850 个 xrt 函数）
 *   - SDK 头内置于 VFS /xs：脚本永远编译与宿主二进制同版本的契约头
 */

#include <stdio.h>
#if !defined(_WIN32) && !defined(_WIN64)
#include <time.h>
#include <sys/time.h>
#include <stdlib.h>
#endif

#include "../../lib/libtcc.h"
#include "../sdk/xsbase.h"
#include "../../tcc/tcc_builtin_vfs.h"
#include "../core/engine.h"
#include "../core/xs_vfs.h"
#include "../core/xs_appfile.h"

typedef struct XS_TccSymbol {
	const char*		sName;
	const void*		pValue;
} XS_TccSymbol;

static void XS_TccErrorProc(void* pOpaque, const char* sMsg)
{
	(void)pOpaque;
	fprintf(stderr, "[tcc] %s\n", sMsg);
	/* Keep compile errors visible even when a failed reload leaves xs running. */
	fflush(stderr);
}

/* —— xrt 全量符号（tools/gen_xrt_symbols.py 生成）—— */
#define XS_XRT_SYMBOL(name)	{ #name, (const void*)(name) },
static const XS_TccSymbol g_XS_XrtSymbols[] = {
#include "import_xrt.inc"
};
#undef XS_XRT_SYMBOL

/* —— xs API 符号（契约层，见 xsbase.h）—— */
#define XS_API_SYMBOL(name)	{ #name, (const void*)(name) },
static const XS_TccSymbol g_XS_ApiSymbols[] = {
	XS_API_SYMBOL(xsServerFind)
	XS_API_SYMBOL(xsServerRetain)
	XS_API_SYMBOL(xsServerRelease)
	XS_API_SYMBOL(xsEnumServers)
	XS_API_SYMBOL(xsHostFind)
	XS_API_SYMBOL(xsEnumHosts)
	XS_API_SYMBOL(xsConfigRoot)
	XS_API_SYMBOL(xsReloadHost)
	XS_API_SYMBOL(xsReloadServer)
	XS_API_SYMBOL(xsReloadAll)
	XS_API_SYMBOL(xsReloadHostSubmit)
	XS_API_SYMBOL(xsReloadServerSubmit)
	XS_API_SYMBOL(xsReloadAllSubmit)
	XS_API_SYMBOL(xsReloadQuery)
	XS_API_SYMBOL(xsTimerAfter)
	XS_API_SYMBOL(xsTimerCancel)
	XS_API_SYMBOL(xsGuardProgress)
	XS_API_SYMBOL(xsAppPath)
	XS_API_SYMBOL(xsExtensionEnabled)
	XS_API_SYMBOL(xsExtensionCount)
	XS_API_SYMBOL(xsExtensionName)
	XS_API_SYMBOL(xsCreateTCC)
	XS_API_SYMBOL(xsDestroyTCC)
	XS_API_SYMBOL(xsSwapTake)
	XS_API_SYMBOL(xsTlsRefresh)
};
#undef XS_API_SYMBOL

/* —— libtcc + VFS 符号（嵌套编译：应用层插件系统的地基）—— */
static const XS_TccSymbol g_XS_TccSymbols[] = {
	{ "tcc_new",			(const void*)tcc_new },
	{ "tcc_delete",			(const void*)tcc_delete },
	{ "tcc_set_lib_path",		(const void*)tcc_set_lib_path },
	{ "tcc_set_error_func",		(const void*)tcc_set_error_func },
	{ "tcc_set_options",		(const void*)tcc_set_options },
	{ "tcc_add_include_path",	(const void*)tcc_add_include_path },
	{ "tcc_add_sysinclude_path",	(const void*)tcc_add_sysinclude_path },
	{ "tcc_define_symbol",		(const void*)tcc_define_symbol },
	{ "tcc_undefine_symbol",	(const void*)tcc_undefine_symbol },
	{ "tcc_add_library_path",	(const void*)tcc_add_library_path },
	{ "tcc_add_library",		(const void*)tcc_add_library },
	{ "tcc_add_file",		(const void*)tcc_add_file },
	{ "tcc_add_symbol",		(const void*)tcc_add_symbol },
	{ "tcc_set_output_type",	(const void*)tcc_set_output_type },
	{ "tcc_compile_string",		(const void*)tcc_compile_string },
	{ "tcc_output_file",		(const void*)tcc_output_file },
	{ "tcc_relocate",		(const void*)tcc_relocate },
	{ "tcc_get_symbol",		(const void*)tcc_get_symbol },
	{ "tcc_vfs_open",		(const void*)tcc_vfs_open },
	{ "tcc_vfs_close",		(const void*)tcc_vfs_close },
	{ "tcc_vfs_read",		(const void*)tcc_vfs_read },
	{ "tcc_vfs_lseek",		(const void*)tcc_vfs_lseek },
	{ "tcc_vfs_fopen",		(const void*)tcc_vfs_fopen },
	{ "tcc_vfs_fclose",		(const void*)tcc_vfs_fclose },
	{ "tcc_vfs_mount_memory",	(const void*)tcc_vfs_mount_memory },
	{ "tcc_vfs_unmount",		(const void*)tcc_vfs_unmount },
};

static void XS_TccAddSymbols(TCCState* pTcc, const XS_TccSymbol* pSymbols, size_t iCount)
{
	size_t i;

	for ( i = 0; i < iCount; i++ ) {
		(void)tcc_add_symbol(pTcc, pSymbols[i].sName, pSymbols[i].pValue);
	}
}

/* tools/build.py 按扩展清单生成：头声明、符号表与脚本特性宏同步选择。
 * 生成文件位于当前构建目录；增加可选库不再修改此处。 */
#include <xs_build_extensions.h>

/* 契约 API：xsExtensionEnabled
 * 按注册表名（= build 参数名，与启动横幅一致）查询本变体是否编入某扩展。
 * 大小写不敏感；requires 展开后的依赖项同样可见；未知名/空串/NULL 一律
 * 返回 false，不设置线程错误。名表来自生成的 g_XS_ExtensionNames。 */
bool xsExtensionEnabled(const char* sName)
{
	unsigned int iIndex;

	if ( sName == NULL || sName[0] == 0 ) {
		return false;
	}
	for ( iIndex = 0; iIndex < xsExtensionCount(); iIndex++ ) {
		const char* sEach = g_XS_ExtensionNames[iIndex];
		size_t i = 0;

		for ( ; ; i++ ) {
			char a = sName[i], b = sEach[i];

			if ( a >= 'A' && a <= 'Z' ) {
				a += 'a' - 'A';
			}
			if ( b >= 'A' && b <= 'Z' ) {
				b += 'a' - 'A';
			}
			if ( a != b ) {
				break;
			}
			if ( a == 0 ) {
				return true;
			}
		}
	}
	return false;
}

/* 契约 API：xsExtensionCount / xsExtensionName
 * 枚举本变体编入的扩展：注册表顺序（与启动横幅/--version 一致），
 * 名字即 build 参数名。name 返回静态常量的借用指针，进程期内有效、
 * 无需释放；越界返回 NULL，不设置错误。default 变体 count 为 0。 */
uint32 xsExtensionCount(void)
{
	return XS_EXTENSION_COUNT;
}

const char* xsExtensionName(uint32 iIndex)
{
	if ( iIndex >= xsExtensionCount() ) {
		return NULL;
	}
	return g_XS_ExtensionNames[iIndex];
}

/* 创建就绪的 TCC 环境：全部资源来自内置 VFS（/xs 与 /tcc），
 * 运行时不依赖任何磁盘上的 TCC 环境（res/tcc 已在构建期打包进二进制） */
static TCCState* XS_TccCreate(void)
{
	TCCState* pTcc = tcc_new();

	if ( pTcc == NULL ) {
		return NULL;
	}
	tcc_set_error_func(pTcc, stderr, XS_TccErrorProc);
	tcc_set_output_type(pTcc, TCC_OUTPUT_MEMORY);

	/* TCC 运行时头：尖括号包含走 sysinclude，引号包含走 include */
#if defined(_WIN32) || defined(_WIN64)
	tcc_add_include_path(pTcc, "/tcc/include_win/winapi");
	tcc_add_sysinclude_path(pTcc, "/tcc/include_win/winapi");
	tcc_add_include_path(pTcc, "/tcc/include_win");
	tcc_add_sysinclude_path(pTcc, "/tcc/include_win");
#else
	tcc_add_include_path(pTcc, "/tcc/include_linux");
	tcc_add_sysinclude_path(pTcc, "/tcc/include_linux");
#endif
	tcc_add_include_path(pTcc, "/tcc/include");
	tcc_add_sysinclude_path(pTcc, "/tcc/include");
	tcc_add_library_path(pTcc, "/tcc/lib");

	/* SDK 头（xsbase.h / xrt_decl.h / libtcc.h），与二进制同版本 */
	tcc_add_include_path(pTcc, "/xs");
	tcc_add_sysinclude_path(pTcc, "/xs");

	/* Windows 导入库（tcc\lib 下的 .def 文件）：内存模式下 msvcrt 与 kernel32
	 * 自动挂载，其余需显式声明——这是脚本使用 进程/COM(Excel)/Socket/Shell
	 * 等 系统 API 的解析通道（与保留的 def 文件一一对应） */
#if defined(_WIN32) || defined(_WIN64)
	tcc_add_library(pTcc, "user32");
	tcc_add_library(pTcc, "gdi32");
	tcc_add_library(pTcc, "shell32");
	tcc_add_library(pTcc, "ole32");
	tcc_add_library(pTcc, "oleaut32");
	tcc_add_library(pTcc, "ws2_32");
	tcc_add_library(pTcc, "imm32");
#endif

	XS_TccAddSymbols(pTcc, g_XS_XrtSymbols, sizeof(g_XS_XrtSymbols) / sizeof(g_XS_XrtSymbols[0]));
	XS_TccAddSymbols(pTcc, g_XS_ApiSymbols, sizeof(g_XS_ApiSymbols) / sizeof(g_XS_ApiSymbols[0]));
	XS_TccAddSymbols(pTcc, g_XS_TccSymbols, sizeof(g_XS_TccSymbols) / sizeof(g_XS_TccSymbols[0]));
#if !defined(_WIN32) && !defined(_WIN64)
	/* A relocated libc.a has no process startup: musl's copied __libc.auxv
	 * remains NULL and its first vDSO lookup crashes. Clock entry points
	 * must use the initialized host libc, including nested xsCreateTCC().
	 * These POSIX signatures match the target's bundled libc headers. */
	tcc_add_symbol(pTcc, "time", (const void*)time);
	tcc_add_symbol(pTcc, "clock_gettime", (const void*)clock_gettime);
	tcc_add_symbol(pTcc, "clock_getres", (const void*)clock_getres);
	tcc_add_symbol(pTcc, "gettimeofday", (const void*)gettimeofday);
	/* Environment is also process-initialized; a copied libc sees an
	 * empty environment and silently ignores deployment credentials. */
	tcc_add_symbol(pTcc, "getenv", (const void*)getenv);
	tcc_add_symbol(pTcc, "setenv", (const void*)setenv);
	tcc_add_symbol(pTcc, "unsetenv", (const void*)unsetenv);
#endif
#ifdef XRT_FEATURE_MEMORY_DEBUG
	tcc_define_symbol(pTcc, "XS_MEMORY_DEBUG", "1");
#else
	tcc_define_symbol(pTcc, "XS_MEMORY_DEBUG", "0");
#endif
	XS_TccAddExtensions(pTcc);
	return pTcc;
}

/* 主脚本和头文件共用站点相对路径。站点根目录统一在最后注册。 */
static bool XS_TccAddSiteDirectory(TCCState* pTcc, const char* sDir)
{
	if ( !XS_VfsActive() ) return true;
	str sRel = XS_AppSitePath(sDir);
	if ( !sRel ) return true;
	bool bOk = true;
	if ( strcmp(sRel, ".") ) {
		str sVirtual = xrtStrConcat(xrtStrView("/xs/site/"), xrtStrView(sRel));
		bOk = sVirtual && tcc_add_include_path(pTcc, sVirtual) >= 0;
		xrtFree(sVirtual);
	}
	xrtFree(sRel);
	return bOk;
}

/* 配置层已将 dev_inc / dev_lib 逐段解析为绝对路径。 */
static bool XS_TccAddHostPaths(TCCState* pTcc, const char* sList, bool bLib)
{
	const char* pSeg = sList;

	while ( pSeg != NULL && *pSeg != '\0' ) {
		const char* pEnd = strchr(pSeg, ';');
		size_t iLen = (pEnd != NULL) ? (size_t)(pEnd - pSeg) : strlen(pSeg);

		while ( iLen > 0 && *pSeg == ' ' ) { pSeg++; iLen--; }
		while ( iLen > 0 && pSeg[iLen - 1] == ' ' ) { iLen--; }
		if ( iLen > 0 ) {
			str sAbs = xrtStrDupN(pSeg, iLen);
			bool bOk = true;
			if ( !sAbs ) return false;
			if ( xrtDirExists(sAbs) ) {
				if ( bLib ) {
					bOk = tcc_add_library_path(pTcc, sAbs) >= 0;
				} else {
					bOk = tcc_add_include_path(pTcc, sAbs) >= 0 &&
					      tcc_add_sysinclude_path(pTcc, sAbs) >= 0;
				}
			}
			if ( bOk && !bLib ) bOk = XS_TccAddSiteDirectory(pTcc, sAbs);
			xrtFree(sAbs);
			if ( !bOk ) return false;
		}
		pSeg = (pEnd != NULL) ? pEnd + 1 : NULL;
	}
	return true;
}

/* 脚本本身挂载在唯一临时路径上。为引号包含补回原脚本目录，
 * 每个目录先查磁盘再查站点包，最后保留站点根目录的兼容查找。 */
static TCCState* XS_TccCreateForHost(XS_HostInfo* pHost, const char* sDevPath)
{
	TCCState* pTcc = XS_TccCreate();
	if ( !pTcc ) return NULL;
	str sDir = xrtPathParent(sDevPath);
	bool bOk = sDir &&
		XS_TccAddHostPaths(pTcc, pHost->DevInc, false) &&
		XS_TccAddHostPaths(pTcc, pHost->DevLib, true) &&
		tcc_add_include_path(pTcc, sDir) >= 0 &&
		XS_TccAddSiteDirectory(pTcc, sDir) &&
		(!XS_VfsActive() || tcc_add_include_path(pTcc, "/xs/site") >= 0);
	xrtFree(sDir);
	if ( bOk ) return pTcc;
	tcc_delete(pTcc);
	return NULL;
}

#endif
