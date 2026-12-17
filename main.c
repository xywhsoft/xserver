/*
 * xs3 —— xrt 的落地化部署工具
 * 设计依据：docs/设计.md
 *
 * 主流程：配置装载 → 常驻引擎 → 协议/TCC 装配 → reload controller
 * → generation 排空的优雅停机。
 */

#ifndef XRT_MODULE_ALL
#define XRT_MODULE_ALL
#endif

#define XRT_IMPLEMENTATION
#include "lib/xrt.h"

#include <stdio.h>
#include <string.h>
#include <signal.h>

/* 站点 VFS：实现宏须在首次包含前定义（xs_pack.h 借用其格式常量） */
#define XS_VFS_IMPLEMENTATION
#include "src/core/xs_vfs.h"

#include "src/sdk/xsbase.h"
#include "src/core/config.h"
#include "src/core/engine.h"
#include "src/guard/config.h"
#include "src/guard/channel.h"
static void XS_GuardPublish(XS_App* app);
static bool XS_GuardReloadAllowed(const XS_App* app);
#include "src/core/api.h"
#include "src/core/assemble.h"
#include "src/core/appnode.h"
#include "src/core/xs_version.h"
#include "src/guard/child.h"
#include "src/guard/probe.h"

#define XS_PACK_IMPLEMENTATION
#include "src/core/xs_pack.h"

#define XS_APPFILE_IMPLEMENTATION
#include "src/core/xs_appfile.h"

#if defined(_WIN32) || defined(_WIN64)
	#include <windows.h>
	#include <shellapi.h>
#endif

volatile sig_atomic_t g_XS_Stop = 0;

/* 进程停机唯一写入口：Ctrl-C/信号与 app 窗口关闭共用（设计 §5）。 */
void XS_RequestStop(void)
{
	g_XS_Stop = 1;
}
bool g_XS_VfsDisabled = false;          /* --no-vfs：跳过应用包装载 */


#if defined(_WIN32) || defined(_WIN64)
/* Windows 命令行参数是 ANSI（中文系统为 GBK），而 xrt 路径统一 UTF-8：
 * 入口处用宽字符命令行重建 UTF-8 argv，杜绝中文路径乱码（见设计 §16 开发规约）。 */
static char** XS_BuildUtf8Argv(int* piArgc)
{
	int iWideArgc = 0;
	LPWSTR* pWideArgv = CommandLineToArgvW(GetCommandLineW(), &iWideArgc);
	char** pArgv;
	int i;
	int iLen;

	if ( piArgc == NULL ) return NULL;
	*piArgc = 0;
	if ( pWideArgv == NULL || iWideArgc <= 0 ) {
		LocalFree(pWideArgv);
		return NULL;
	}
	pArgv = (char**)xrtCalloc((size_t)iWideArgc + 1, sizeof(char*));
	if ( pArgv == NULL ) {
		LocalFree(pWideArgv);
		return NULL;
	}
	for ( i = 0; i < iWideArgc; i++ ) {
		iLen = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			pWideArgv[i], -1, NULL, 0, NULL, NULL);
		if ( iLen <= 0 ) goto Failed;
		pArgv[i] = (char*)xrtMalloc((size_t)iLen);
		if ( pArgv[i] == NULL ||
		     WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, pWideArgv[i], -1,
			pArgv[i], iLen, NULL, NULL) != iLen ) goto Failed;
	}
	pArgv[iWideArgc] = NULL;
	*piArgc = iWideArgc;
	LocalFree(pWideArgv);
	return pArgv;

Failed:
	xrtFree(pArgv[i]);
	while ( i > 0 ) xrtFree(pArgv[--i]);
	xrtFree(pArgv);
	LocalFree(pWideArgv);
	return NULL;
}
#endif

static int XS_MainExit(int iCode, char** pOwnedArgv, int iOwnedArgc)
{
	if ( g_GuardBus ) {
		if ( iCode && !XS_GREAD(g_GuardBus->ready) ) XS_GWRITE(g_GuardBus->failed,1);
		if ( !iCode ) XS_GWRITE(g_GuardBus->stopping,1);
		XS_GChannelClose(&g_GuardChild);
		g_GuardBus=NULL;
	}
#if defined(_WIN32) || defined(_WIN64)
	if ( pOwnedArgv != NULL ) {
		for ( int i = 0; i < iOwnedArgc; i++ ) xrtFree(pOwnedArgv[i]);
		xrtFree(pOwnedArgv);
	}
#else
	(void)pOwnedArgv;
	(void)iOwnedArgc;
#endif
	return iCode;
}

#if defined(_WIN32) || defined(_WIN64)
static BOOL WINAPI XS_ConsoleProc(DWORD dwCtrlType)
{
	(void)dwCtrlType;
	XS_RequestStop();
	return TRUE;
}

/* 进程级崩溃 dump：gcc CRT 会把 SEH 翻译成 C 信号直接终止（UEF 轮不到，
 * WER 也被绕过），因此用 vectored handler 在 SEH 链之前抓致命异常落盘。
 * 目录优先级：XS_CRASH_DUMP_DIR 环境变量 > 可执行文件目录。
 * DumpType=2（全量内存）：JIT 代码在堆上，缺内存段的 dump 无诊断价值。 */
/* dump 落盘线程体：全量 dump 在崩溃线程栈上会 ERROR_NOACCESS，
 * 由干净栈的辅助线程执行最稳；逐级降级保底 */
typedef BOOL (WINAPI *XS_MiniDumpProc)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
typedef struct tagXS_DUMPTCTX {
	HANDLE hFile;
	void* pExceptionInfo;
	XS_MiniDumpProc pfn;
	unsigned long dwLastError;
	int iFailedType;
} XS_DUMPTCTX;

static DWORD WINAPI XS_DumpThreadProc(void* pParam)
{
	XS_DUMPTCTX* pCtx = (XS_DUMPTCTX*)pParam;
	/* 部分系统 dbghelp 拒绝 VEH 场景的异常信息参数（ERROR_NOACCESS），
	 * 降级为不带异常信息的 dump（线程上下文仍完整，异常元数据走 sidecar） */
	struct { int iType; void* pExc; } aTry[3] = {
		{ 2, pCtx->pExceptionInfo },                     /* 全量内存 + 异常信息 */
		{ 2, NULL },                                      /* 全量内存 */
		{ 0, NULL },                                      /* 最小 dump 保底 */
	};
	int i;
	for ( i = 0; i < 3; i++ ) {
		SetFilePointer(pCtx->hFile, 0, NULL, FILE_BEGIN);
		SetEndOfFile(pCtx->hFile);
		SetLastError(0);
		if ( pCtx->pfn(GetCurrentProcess(), GetCurrentProcessId(), pCtx->hFile, aTry[i].iType,
			aTry[i].pExc, NULL, NULL) )
			return 1;
		pCtx->dwLastError = GetLastError();
		pCtx->iFailedType = aTry[i].iType;
	}
	return 0;
}

static void XS_WriteCrashDump(EXCEPTION_POINTERS* pException)
{
	HMODULE hDbgHelp;
	XS_MiniDumpProc pfnDump;
	wchar_t sPath[XS_PATH_BYTES_LIMIT+80], sName[64];
	SYSTEMTIME stTime;
	HANDLE hFile;

	hDbgHelp = LoadLibraryExW(L"dbghelp.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
	if ( hDbgHelp == NULL ) return;
	pfnDump = (XS_MiniDumpProc)(void*)GetProcAddress(hDbgHelp, "MiniDumpWriteDump");
	if ( pfnDump == NULL ) return;

	GetSystemTime(&stTime);
	if ( g_GuardBus ) {
		FILETIME ft;
		ULARGE_INTEGER stamp;
		GetSystemTimeAsFileTime(&ft);
		stamp.HighPart=ft.dwHighDateTime;
		stamp.LowPart=ft.dwLowDateTime;
		_snwprintf(sName,63,L"xs-incident-%llu-%lu-0.dmp",
			(unsigned long long)(stamp.QuadPart/10000-11644473600000ULL),GetCurrentProcessId());
	} else {
		_snwprintf(sName, 63, L"crash_%lu_%04u%02u%02u_%02u%02u%02u.dmp",
			GetCurrentProcessId(), stTime.wYear, stTime.wMonth, stTime.wDay,
			stTime.wHour, stTime.wMinute, stTime.wSecond);
	}
	sName[63] = 0;
	DWORD nDir=GetEnvironmentVariableW(L"XS_CRASH_DUMP_DIR",sPath,XS_PATH_BYTES_LIMIT+1);
	if ( nDir>XS_PATH_BYTES_LIMIT ) return;
	if ( nDir ) sPath[nDir++]=L'\\';
	else {
		DWORD n=GetModuleFileNameW(NULL,sPath,XS_PATH_BYTES_LIMIT+1);
		if ( !n || n>XS_PATH_BYTES_LIMIT ) return;
		wchar_t* slash=wcsrchr(sPath,L'\\');
		nDir=slash ? (DWORD)(slash+1-sPath) : 0;
	}
	wcscpy(sPath+nDir,sName);

	hFile = CreateFileW(sPath, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
	if ( hFile == INVALID_HANDLE_VALUE ) return;
	{
		/* dbghelp 的 MINIDUMP_EXCEPTION_INFORMATION（本地声明避免引 dbghelp.h）；
		 * 直传 EXCEPTION_POINTERS* 会因 ThreadId 无效被静默拒绝（0 字节 dump） */
		struct { unsigned long ThreadId; void* ExceptionPointers; int ClientPointers; } tInfo;
		XS_DUMPTCTX tCtx;
		HANDLE hWorker;
		tInfo.ThreadId = GetCurrentThreadId();
		tInfo.ExceptionPointers = (void*)pException;
		tInfo.ClientPointers = FALSE;
		tCtx.hFile = hFile;
		tCtx.pExceptionInfo = &tInfo;
		tCtx.pfn = pfnDump;
		tCtx.dwLastError = 0;
		tCtx.iFailedType = -1;
		hWorker = CreateThread(NULL, 0, XS_DumpThreadProc, &tCtx, 0, NULL);
		if ( hWorker != NULL ) {
			WaitForSingleObject(hWorker, 30000);
			CloseHandle(hWorker);
		}
	}
	CloseHandle(hFile);
	/* sidecar：异常元数据（dump 不带异常信息时的崩溃现场索引） */
	{
		char sTxt[480];
		size_t n = wcslen(sPath);
		if ( n > 5 && wcscmp(sPath + n - 4, L".dmp") == 0 )
			wcscpy(sPath + n - 4, L".txt");
		{
			HANDLE hTxt = CreateFileW(sPath, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
			if ( hTxt != INVALID_HANDLE_VALUE ) {
				CONTEXT* pCtxRec = pException->ContextRecord;
				_snprintf(sTxt, sizeof(sTxt) - 1,
					"code=%08lx thread=%lu flags=%08lx addr=%p\r\n"
					"rip/pc=%p rsp/sp=%p\r\n",
					(unsigned long)pException->ExceptionRecord->ExceptionCode,
					GetCurrentThreadId(),
					(unsigned long)pException->ExceptionRecord->ExceptionFlags,
					pException->ExceptionRecord->ExceptionAddress,
					(void*)(size_t)pCtxRec->Rip, (void*)(size_t)pCtxRec->Rsp);
				sTxt[sizeof(sTxt) - 1] = '\0';
				{
					DWORD dwWritten = 0;
					WriteFile(hTxt, sTxt, (DWORD)strlen(sTxt), &dwWritten, NULL);
				}
				CloseHandle(hTxt);
			}
		}
	}
}

static LONG WINAPI XS_CrashVectored(EXCEPTION_POINTERS* pException)
{
	/* dbghelp 落盘过程会以 first-chance 异常探测内存，必须防止重入级联 */
	static volatile LONG iInDump = 0;
	switch ( pException->ExceptionRecord->ExceptionCode ) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_STACK_OVERFLOW:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
	case EXCEPTION_IN_PAGE_ERROR:
		if ( InterlockedExchange(&iInDump, 1) == 0 )
			XS_WriteCrashDump(pException);
		break;
	default:
		break; /* 断点/单步/C++ 异常等放行 */
	}
	return EXCEPTION_CONTINUE_SEARCH; /* 不改变原有终止路径 */
}
#endif

static void XS_SignalProc(int iSignal)
{
	(void)iSignal;
	XS_RequestStop();
}

#include "src/guard/supervisor.h"

static void XS_Usage(void)
{
	printf("xs - xrt deployment host\n");
	printf("usage: xs [config] [--no-vfs] [--version]\n");
	printf("  config     path to xs.json (default: <appdir>/xs.json or app pack)\n");
	printf("  --no-vfs   ignore the appended app pack, use on-disk files only\n");
	printf("  --version  print version and built-in extension list, then exit\n");
	printf("subcommand:\n");
	printf("  xs pack <site-dir> -o <out.exe>       pack site onto xs (single-file deploy)\n");
	printf("  xs pack --list/--extract/--strip <exe> inspect / unpack / restore\n");
}

/* 版本横幅：启动时与 --version 输出同一内容。
 * 扩展清单来自生成的 xs_build_extensions.h（tcc_host.h 引入），registry 顺序。 */
static void XS_PrintVersion(void)
{
	printf("[xs] XServer %s (commit %s, %s, %s)\n",
		XS_VERSION_STRING, XS_BUILD_COMMIT, XS_BUILD_DATE, XS_BUILD_PLATFORM);
	if ( XS_EXTENSION_COUNT > 0 ) {
		unsigned int iIndex;

		printf("[xs] extensions (%u):", XS_EXTENSION_COUNT);
		for ( iIndex = 0; iIndex < xsExtensionCount(); iIndex++ ) {
			printf("%s %s", iIndex > 0 ? "," : "", g_XS_ExtensionNames[iIndex]);
		}
		printf("\n");
	} else {
		printf("[xs] extensions: none\n");
	}
}

#ifdef XS_HAS_IDLE_TRIM
/* 主线程在流量退去后至多尝试一次。采样只用于调度，不给接入加锁。 */
static void XS_TrimIdleHeap(uint64 threshold)
{
	static uint64 lastBusy, next;
	uint64 now = XS_IdleNow();
	if ( xrtAtomic64Load(&g_XS_StreamBudget.Used, XMEMORY_RELAXED) ||
	     xrtAtomic32Load(&g_XS_RetiredGenerations, XMEMORY_RELAXED) ) {
		lastBusy = now;
		return;
	}
	if ( !lastBusy || now < next || now - lastBusy < 30000 ) return;
	xrtMutexLock(g_XS_Reload.pLock);
	bool busy = g_XS_Reload.pActive != NULL;
	xrtMutexUnlock(g_XS_Reload.pLock);
	lastBusy = busy ? now : 0;
	if ( busy ) return;
	next = now + 60000;
	if ( mallinfo2().fordblks >= threshold ) (void)malloc_trim(0);
}
#endif

int main(int argc, char** argv)
{
	int iExit = 1;
	XS_App tApp;
	char sConfigPath[4200];
	const char* sArgConfig = NULL;
	char** pOwnedArgv = NULL;
	int iOwnedArgc = 0;
	int i;

	setvbuf(stdout, NULL, _IONBF, 0);
	if ( !XS_GAttach() ) {
		fprintf(stderr,"[guard] private channel handshake failed\n");
		return 1;
	}
#if defined(_WIN32) || defined(_WIN64)
	if ( g_GuardBus && g_GuardBus->dumpHandle ) return XS_GDumpHelper(g_GuardBus);
	/* vectored(1=最先)：抢在 CRT 的 SEH→信号翻译之前抓致命异常写 dump（启动期即生效） */
	PVOID crashHandler=AddVectoredExceptionHandler(1, XS_CrashVectored);
#endif
#if !defined(_WIN32) && !defined(_WIN64)
	/* Linux sendfile 没有 MSG_NOSIGNAL；对端 RST 必须作为连接发送失败返回，
	 * 不能让默认 SIGPIPE 终止整个服务器进程。 */
	(void)signal(SIGPIPE, SIG_IGN);
#endif
#if defined(_WIN32) || defined(_WIN64)
	{
		int iUtf8Argc = 0;
		char** pUtf8Argv = XS_BuildUtf8Argv(&iUtf8Argc);

		if ( pUtf8Argv != NULL ) {
			argc = iUtf8Argc;
			argv = pUtf8Argv;
			pOwnedArgv = pUtf8Argv;
			iOwnedArgc = iUtf8Argc;
		}
		SetConsoleOutputCP(CP_UTF8);
	}
#endif
#if defined(_WIN32) || defined(_WIN64)
	{
		/* GUI 子系统变体（xsw.exe，-mwindows）无控制台：stdout/stderr 落到
		 * exe 同目录 xsw.log，保证 --version 与运行日志仍可取证。
		 * 判定读自身 PE 头的 Subsystem 字段——GetConsoleWindow() 在
		 * ConPTY/MSYS 终端下会误判为无控制台。 */
		IMAGE_DOS_HEADER* pDos = (IMAGE_DOS_HEADER*)GetModuleHandleW(NULL);
		IMAGE_NT_HEADERS* pNt = pDos != NULL && pDos->e_magic == IMAGE_DOS_SIGNATURE
			? (IMAGE_NT_HEADERS*)((unsigned char*)pDos + pDos->e_lfanew) : NULL;

		if ( pNt != NULL && pNt->Signature == IMAGE_NT_SIGNATURE
			&& pNt->OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_GUI ) {
			const char* sLogDir = XS_AppPath();
			char sLogPath[4200];

			i = sLogDir != NULL ? snprintf(sLogPath, sizeof(sLogPath),
				"%s/xsw.log", sLogDir) : -1;
			if ( i > 0 && (size_t)i < sizeof(sLogPath) ) {
				freopen(sLogPath, "a", stdout);
				freopen(sLogPath, "a", stderr);
				setvbuf(stdout, NULL, _IONBF, 0);
				setvbuf(stderr, NULL, _IONBF, 0);
			}
		}
	}
#endif

	for ( i = 1; i < argc; i++ ) {
		if ( strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0 ) {
			XS_Usage();
			return XS_MainExit(0, pOwnedArgv, iOwnedArgc);
		} else if ( strcmp(argv[i], "--version") == 0 ) {
			XS_PrintVersion();
			return XS_MainExit(0, pOwnedArgv, iOwnedArgc);
		} else if ( strcmp(argv[i], "--no-vfs") == 0 ) {
			g_XS_VfsDisabled = true;
		} else if ( i == 1 && strcmp(argv[i], "pack") == 0 ) {
			/* 工具模式：站点 VFS 打包子命令（保留字），先于一切初始化 */
			int iPackExit = XS_PackMain(argc - 1, argv + 1);
			return XS_MainExit(iPackExit, pOwnedArgv, iOwnedArgc);
		} else if ( sArgConfig == NULL ) {
			sArgConfig = argv[i];
		} else {
			printf("[xs] unexpected argument: %s\n", argv[i]);
			XS_Usage();
			return XS_MainExit(1, pOwnedArgv, iOwnedArgc);
		}
	}

	/* 两种启动模式共用实际配置路径，供配置相对路径解析与 reload 快照使用。 */
	if ( sArgConfig != NULL ) {
		i = snprintf(sConfigPath, sizeof(sConfigPath), "%s", sArgConfig);
	} else {
		const char* sAppPath = XS_AppPath();

		i = sAppPath != NULL ? snprintf(sConfigPath, sizeof(sConfigPath),
			"%s/xs.json", sAppPath) : -1;
	}
	if ( i < 0 || (size_t)i >= sizeof(sConfigPath) ) {
		printf("[xs] config path is too long\n");
		return XS_MainExit(1, pOwnedArgv, iOwnedArgc);
	}

	/* 站点 VFS：无显式 config 时探测自身应用包（单文件发布模式） */
	if ( sArgConfig == NULL && XS_VfsBootstrap() ) {
		size_t iVfsSize = 0;
		int iConfigEntry = XS_VfsLookup("xs.json");
		const char* sVfsJson = iConfigEntry >= 0 && XS_VfsEntrySize(iConfigEntry) <= XS_CONFIG_BYTES_LIMIT ?
			(const char*)XS_VfsEntryData(iConfigEntry, &iVfsSize) : NULL;

		if ( sVfsJson != NULL ) {
			XS_PrintVersion();
			printf("[xs] app pack: %d entries\n", XS_VfsEntryCount());
			if ( !XS_ConfigLoadMemory(sConfigPath,
			                          sVfsJson, iVfsSize, &tApp) ) {
				printf("[xs] config load failed (from app pack): %s\n",
					tApp.ParseError);
				XS_ConfigFree(&tApp);
				return XS_MainExit(1, pOwnedArgv, iOwnedArgc);
			}
			printf("[xs] config loaded: app-pack:xs.json (%u servers)\n",
				tApp.ServerCount);
		}
		else {
			XS_PrintVersion();
			printf("[xs] app pack xs.json missing, unreadable or over byte limit\n");
			return XS_MainExit(1, pOwnedArgv, iOwnedArgc);
		}
	}
	else {
	if ( sArgConfig == NULL && XS_VfsInvalid() ) {
		printf("[xs] app pack invalid; refusing directory fallback\n");
		return XS_MainExit(1, pOwnedArgv, iOwnedArgc);
	}
	/* 启动横幅：版本 + 本变体携带的扩展清单（与 --version 同一输出） */
	XS_PrintVersion();

	/* 配置装载（fail-fast，见设计 §5.4） */
	if ( !XS_ConfigLoad(sConfigPath, &tApp) ) {
		printf("[xs] config load failed: %s\n", tApp.ParseError);
		XS_ConfigFree(&tApp);
		return XS_MainExit(1, pOwnedArgv, iOwnedArgc);
	}
	printf("[xs] config loaded: %s (%u servers)\n", sConfigPath, tApp.ServerCount);
	}
	if ( tApp.ServerCount == 0 ) {
		printf("[xs] warning: no services configured\n");
	}
	if ( tApp.Guard || g_GuardBus ) {
		str abs=xrtPathAbs(sConfigPath);
		str base=abs ? xrtPathParent(abs) : NULL;
		unsigned char digest[32];
		bool valid=base && XS_GParse(&tApp,base);
		xrtFree(abs);
		xrtFree(base);
		if ( !valid || (g_GuardBus && (!g_GuardPlan.enabled || !XS_GPolicyHash(&tApp,digest) ||
			memcmp(g_GuardBus->policy,digest,sizeof(digest)) || !XS_GDiagnosticsSafe(&tApp))) ) {
			fprintf(stderr,"[guard] %s\n",tApp.ParseError[0]?tApp.ParseError:
				"policy changed or diagnostics path unsafe; restart supervisor");
			goto FreeConfig;
		}
		if ( g_GuardPlan.enabled && !g_GuardBus ) {
			iExit=XS_GRun(&tApp,argc,argv);
			goto FreeConfig;
		}
#ifdef _WIN32
		if ( g_GuardBus && !g_GuardPlan.crash && crashHandler )
			RemoveVectoredExceptionHandler(crashHandler);
#else
		if ( g_GuardBus && !g_GuardPlan.crash ) {
			struct rlimit core={0,0};
			if ( setrlimit(RLIMIT_CORE,&core)!=0 ) {
				fprintf(stderr,"[guard] failed to disable core files\n");
				goto FreeConfig;
			}
		}
#ifdef PR_SET_PTRACER
		if ( g_GuardBus && g_GuardPlan.dump &&
			prctl(PR_SET_PTRACER,(unsigned long)g_GuardBus->parent,0,0,0)!=0 )
			fprintf(stderr,"[guard] live stack capture may be unavailable\n");
#endif
#endif
	}
	XS_ConfigDump(&tApp);

	/* app 前端：loading 窗先于引擎启动（设计 §4 缝合点①）；
	 * 二次实例在此退出（唤醒信号已发给首实例）。 */
	XS_AppFrontendInit(&tApp);
	if ( g_XS_Stop ) {
		printf("[xs] bye (secondary instance)\n");
		XS_ConfigFree(&tApp);
		return XS_MainExit(0, pOwnedArgv, iOwnedArgc);
	}

	/* 引擎启动（进程级，常驻；见设计 §3.2） */
	if ( !XS_EngineStartup(&tApp) ) {
		XS_AppFrontendFail("引擎启动失败");
		goto FreeConfig;
	}
	if ( !XS_GenerationReaperInit() ) {
		printf("[xs] generation reaper init failed\n");
		XS_AppFrontendFail("generation reaper 初始化失败");
		goto StopEngine;
	}
	if ( !XS_TlsRuntimeInit() ) {
		printf("[xs] tls runtime init failed\n");
		XS_AppFrontendFail("TLS 运行时初始化失败");
		goto StopReaper;
	}
	g_XS_App = &tApp;
	if ( !XS_TopologyRuntimeInit(&tApp) ) {
		printf("[xs] topology runtime init failed\n");
		XS_AppFrontendFail("拓扑运行时初始化失败");
		goto StopTls;
	}
	if ( tApp.RetiredLimit ) g_XS_RetiredLimit = (uint32)tApp.RetiredLimit;
	XS_ByteBudgetInit(&g_XS_StreamBuffers, (uint64)tApp.StreamBufferLimit);
	/* 空闲回收和守卫快照也需要流计数，UINT64_MAX 不限制实际接入数量。 */
	XS_ByteBudgetInit(&g_XS_StreamBudget, !tApp.StreamLimit && (tApp.IdleTrimBytes || g_GuardBus) ?
		UINT64_MAX : (uint64)tApp.StreamLimit);
	XS_ByteBudgetInit(&g_XS_HttpBodies, (uint64)tApp.HttpBodyLimit);
	XS_ByteBudgetInit(&g_XS_WsBudget, (uint64)tApp.WsMemoryLimit);
	g_XS_RegistryLock = xrtMutexCreate();
	if ( g_XS_RegistryLock == NULL || !XS_ReloadRuntimeInit(&tApp, sConfigPath) ) {
		printf("[xs] registry/reload runtime init failed\n");
		XS_AppFrontendFail("registry/reload 运行时初始化失败");
		goto StopTopology;
	}

	/* 所有初始服务就绪后才开放 reload admission。 */
	if ( !XS_AssembleServers(&tApp) ) {
		printf("[xs] assemble failed, exit\n");
		XS_AppFrontendFail("服务装配失败，详见控制台日志");
		goto Drain;
	}
	if ( g_GuardBus ) {
		g_GuardBus->workers=xrtNetEngineWorkerCount(tApp.Engine);
		if ( !g_GuardBus->workers || g_GuardBus->workers>XS_GUARD_WORKERS ) goto Drain;
		XS_GuardPublish(&tApp);
	}
	XS_ReloadRuntimeStart();
	if ( !XS_AcmeDaemonStart(&tApp, tApp.Acme,
		tApp.ParseError, sizeof(tApp.ParseError)) ) {
		printf("[xs] %s\n", tApp.ParseError);
		/* 续签守护失败不阻断服务：证书维持现状，重启后重试 */
	}
	XS_AppFrontendReady(&tApp);

	/* 信号与待机 */
#if defined(_WIN32) || defined(_WIN64)
	SetConsoleCtrlHandler(XS_ConsoleProc, TRUE);
#endif
	signal(SIGINT, XS_SignalProc);
	signal(SIGTERM, XS_SignalProc);

	printf("[xs] running, press Ctrl+C to stop\n");
	if ( g_GuardBus ) {
		XS_GWRITE(g_GuardBus->mainTick,XS_IdleNow());
		XS_GWRITE(g_GuardBus->ready,1);
	}
	while ( !g_XS_Stop ) {
		if ( g_GuardBus ) XS_GChildTick(&tApp);
#ifdef XS_HAS_IDLE_TRIM
		if ( tApp.IdleTrimBytes ) XS_TrimIdleHeap((uint64)tApp.IdleTrimBytes);
#endif
		uint32 wait=XS_RegistryPoll(XS_SWEEP_IDLE);
		if ( g_GuardBus && wait>(uint32)g_GuardPlan.interval ) wait=(uint32)g_GuardPlan.interval;
		xrtSleep(wait);
	}

	/* 优雅停机：停止接入并退役 builtin → 等待网络终态并停止引擎 →
	 * 退役 custom → 排空 reaper 上的 ServiceUnit/终析构 → 配置释放。 */
	if ( g_GuardBus ) XS_GWRITE(g_GuardBus->stopping,1);
	printf("[xs] stopping\n");
	XS_AppFrontendUnit();
	XS_AcmeDaemonStop();	/* 先于服务排空：续签写盘+刷新链不再触达拓扑 */
	iExit = 0;
Drain:
	/* 装配失败时也停止跟踪脚本，保留 supervisor 的 startup_failed 分类。 */
	if ( g_GuardBus && !XS_GREAD(g_GuardBus->ready) ) XS_GWRITE(g_GuardBus->failed,1);
	XS_ServersDrain(&tApp);
	XS_ShutdownServers(&tApp);
	/* 先等已排队的 Unit。Stop 本身还会触发网络终态，须再排空一次。
	 * custom 脚本在 Stop 返回前不得卸载。 */
	XS_GenerationReaperDrain();
	XS_EngineStop(&tApp);
	XS_ShutdownAfterEngine(&tApp);
	XS_GenerationReaperDrain();
	XS_EngineDestroy(&tApp);
	XS_ReloadRuntimeUnit();
StopTopology:
	if ( g_XS_RegistryLock != NULL ) xrtMutexDestroy(g_XS_RegistryLock);
	XS_TopologyRuntimeUnit();
StopTls:
	XS_TlsRuntimeUnit();
StopReaper:
	XS_GenerationReaperUnit();
StopEngine:
	if ( tApp.Engine != NULL ) {
		XS_EngineStop(&tApp);
		XS_EngineDestroy(&tApp);
	}
FreeConfig:
	XS_ConfigFree(&tApp);
	if ( iExit == 0 ) printf("[xs] bye\n");
	return XS_MainExit(iExit, pOwnedArgv, iOwnedArgc);
}
