/* The writer deliberately resumes after the caller has left the wait. */
#include "src/core/win_dump.h"
#include <assert.h>
#include <stdio.h>

static HANDLE resume, done;
static int calls;

static BOOL WINAPI mock_dump(HANDLE process, DWORD pid, HANDLE file, int type,
	void* arg, void* user, void* cb)
{
	(void)process; (void)pid; (void)user; (void)cb;
	if ( !calls++ ) {
		assert(WaitForSingleObject(resume, 3000) == WAIT_OBJECT_0);
		XS_DUMPTCTX* dump = CONTAINING_RECORD(arg, XS_DUMPTCTX, info);
		EXCEPTION_POINTERS* copy = dump->info.ExceptionPointers;
		assert(copy->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION);
		assert(copy->ContextRecord->Rip == 1234);
		return FALSE;
	}
	assert(!arg);
	if ( type != 0 ) return FALSE;
	DWORD written = 0;
	assert(WriteFile(file, "dump", 4, &written, NULL) && written == 4);
	SetEvent(done);
	return TRUE;
}

int main(void)
{
	EXCEPTION_RECORD record = {0};
	CONTEXT context = {0};
	EXCEPTION_POINTERS input = {&record, &context};
	record.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
	context.Rip = 1234;
	resume = CreateEventW(NULL, TRUE, FALSE, NULL);
	done = CreateEventW(NULL, TRUE, FALSE, NULL);
	HANDLE file = CreateFileW(L"mock.dmp", GENERIC_WRITE, 0, NULL, CREATE_NEW,
		FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
	assert(file != INVALID_HANDLE_VALUE);
	assert(XS_DumpStart(file, mock_dump, &input, 1) == WAIT_TIMEOUT);
	record.ExceptionCode = 0;
	context.Rip = 0;
	SetEvent(resume);
	assert(WaitForSingleObject(done, 3000) == WAIT_OBJECT_0 && calls == 3);
	for ( int i=0; i<200 && GetFileAttributesW(L"mock.dmp")!=INVALID_FILE_ATTRIBUTES; ++i ) Sleep(5);
	assert(GetFileAttributesW(L"mock.dmp") == INVALID_FILE_ATTRIBUTES);
	CloseHandle(resume);
	CloseHandle(done);
	puts("PASS delayed dump writer, exception snapshot, fallback and file ownership");
	return 0;
}
