#ifndef XS_WIN_DUMP_H
#define XS_WIN_DUMP_H

#include <windows.h>

/* dump 落盘线程体：全量 dump 在崩溃线程栈上会 ERROR_NOACCESS，
 * 由干净栈的辅助线程执行最稳；逐级降级保底 */
typedef BOOL (WINAPI *XS_MiniDumpProc)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
typedef struct tagXS_DUMPTCTX {
	HANDLE hFile;
	XS_MiniDumpProc pfn;
	EXCEPTION_RECORD record;
	CONTEXT context;
	EXCEPTION_POINTERS exception;
	/* MINIDUMP_EXCEPTION_INFORMATION，避免依赖 dbghelp.h。 */
	struct { DWORD ThreadId; EXCEPTION_POINTERS* ExceptionPointers; BOOL ClientPointers; } info;
} XS_DUMPTCTX;

static DWORD WINAPI XS_DumpThreadProc(void* pParam)
{
	XS_DUMPTCTX* pCtx = (XS_DUMPTCTX*)pParam;
	/* 部分系统 dbghelp 拒绝 VEH 场景的异常信息参数（ERROR_NOACCESS），
	 * 降级为不带异常信息的 dump（线程上下文仍完整，异常元数据走 sidecar） */
	struct { int iType; void* pExc; } aTry[3] = {
		{ 2, &pCtx->info },                     /* 全量内存 + 异常信息 */
		{ 2, NULL },                                      /* 全量内存 */
		{ 0, NULL },                                      /* 最小 dump 保底 */
	};
	int i;
	for ( i = 0; i < 3; i++ ) {
		SetFilePointer(pCtx->hFile, 0, NULL, FILE_BEGIN);
		SetEndOfFile(pCtx->hFile);
		SetLastError(0);
		if ( pCtx->pfn(GetCurrentProcess(), GetCurrentProcessId(), pCtx->hFile, aTry[i].iType,
			aTry[i].pExc, NULL, NULL) ) {
			CloseHandle(pCtx->hFile);
			return 1;
		}
	}
	CloseHandle(pCtx->hFile);
	return 0;
}

/* VEH 的一次性闸门保证全进程仅使用一次。即使等待超时或失败，
 * worker 仍独占文件和异常副本，不借用异常线程的栈或句柄生命周期。 */
static DWORD XS_DumpStart(HANDLE file, XS_MiniDumpProc proc, EXCEPTION_POINTERS* src, DWORD timeout)
{
	static XS_DUMPTCTX dump;
	dump.hFile = file;
	dump.pfn = proc;
	dump.record = *src->ExceptionRecord;
	dump.record.ExceptionRecord = NULL;
	dump.context = *src->ContextRecord;
	dump.exception.ExceptionRecord = &dump.record;
	dump.exception.ContextRecord = &dump.context;
	dump.info.ThreadId = GetCurrentThreadId();
	dump.info.ExceptionPointers = &dump.exception;
	dump.info.ClientPointers = FALSE;
	HANDLE thread = CreateThread(NULL, 0, XS_DumpThreadProc, &dump, 0, NULL);
	if ( !thread ) {
		CloseHandle(file);
		return WAIT_FAILED;
	}
	DWORD status = WaitForSingleObject(thread, timeout);
	if ( status == WAIT_OBJECT_0 ) {
		DWORD ok = 0;
		if ( !GetExitCodeThread(thread, &ok) || !ok ) status = WAIT_FAILED;
	}
	CloseHandle(thread);
	return status;
}

#endif
