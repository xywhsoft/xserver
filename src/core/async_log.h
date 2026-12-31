#ifndef XS_ASYNC_LOG_H
#define XS_ASYNC_LOG_H

/* Process lifetime only. Producers copy complete records, never pointers into
 * scripts/generations. The consumer never holds the queue lock during I/O. */
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <errno.h>
#endif

#define XS_LOG_SLOTS 256u
#define XS_LOG_BYTES 1024u

typedef struct {
	xthread* thread;
	xmutex* lock;
	xcond* ready;
	void (*output)(const char*,size_t);
	uint64 dropped;
	unsigned head, count;
	bool stop, batch;
	uint16 sizes[XS_LOG_SLOTS];
	char lines[XS_LOG_SLOTS][XS_LOG_BYTES];
} XS_LogQueue;

/* Bypass stdio so that a full pipe cannot hold a CRT lock during exit. */
static void XS_LogWrite(bool err, const char* data, size_t len)
{
	while ( len ) {
#ifdef _WIN32
		DWORD n=0;
		HANDLE file=GetStdHandle(err ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
		if ( !WriteFile(file,data,(DWORD)len,&n,NULL) || !n ) return;
#else
		ssize_t n=write(err ? STDERR_FILENO : STDOUT_FILENO,data,len);
		if ( n<0 && errno==EINTR ) continue;
		if ( n<=0 ) return;
#endif
		data+=n;
		len-=(size_t)n;
	}
}

static int32 XS_LogWriter(ptr data)
{
	XS_LogQueue* q=data;
	char buffer[4*XS_LOG_BYTES];
	for (;;) {
		xrtMutexLock(q->lock);
		while ( !q->count && !q->stop ) {
			if ( xrtCondWait(q->ready,q->lock)==XWAIT_ERROR ) q->stop=true;
		}
		if ( !q->count ) { xrtMutexUnlock(q->lock); break; }
		uint64 dropped=q->dropped;
		q->dropped=0;
		/* Copy only complete records already queued. Never wait to fill a batch. */
		size_t n=0;
		do {
			size_t size=q->sizes[q->head];
			if ( size>sizeof(buffer)-n ) break;
			memcpy(buffer+n,q->lines[q->head],size);
			n+=size;
			q->head=(q->head+1)%XS_LOG_SLOTS;
			--q->count;
		} while ( q->batch && q->count );
		xrtMutexUnlock(q->lock);
		if ( dropped ) {
			char warning[96];
			int k=snprintf(warning,sizeof(warning),"[xs] log backlog dropped=%llu\n",
				(unsigned long long)dropped);
			if ( k>0 && (size_t)k<sizeof(warning) ) q->output(warning,(size_t)k);
		}
		q->output(buffer,n);
	}
	return 0;
}

static void XS_LogStop(XS_LogQueue* q)
{
	if ( q->thread ) {
		xrtMutexLock(q->lock);
		q->stop=true;
		(void)xrtCondSignal(q->ready);
		xrtMutexUnlock(q->lock);
		/* Called once at process exit. A blocked OS write may still own q.
		 * In that case leave its static queue and synchronization intact. */
		if ( xrtThreadWaitFor(q->thread,500)!=XWAIT_OK ) return;
		xrtThreadDestroy(q->thread);
	}
	if ( q->ready ) xrtCondDestroy(q->ready);
	if ( q->lock ) xrtMutexDestroy(q->lock);
	q->thread=NULL;
	q->ready=NULL;
	q->lock=NULL;
}

/* Single writer during assembly/reload, before publishing any producers. */
static bool XS_LogStart(XS_LogQueue* q, void (*output)(const char*,size_t), bool batch)
{
	if ( q->thread ) return true;
	q->output=output;
	q->batch=batch;
	q->lock=xrtMutexCreate();
	q->ready=xrtCondCreate();
	if ( q->lock && q->ready ) q->thread=xrtThreadCreate(XS_LogWriter,q,0);
	if ( !q->thread ) { XS_LogStop(q); return false; }
	return true;
}

static void XS_LogPush(XS_LogQueue* q, const char* line, size_t n)
{
	xrtMutexLock(q->lock);
	if ( q->count>=XS_LOG_SLOTS || n>=XS_LOG_BYTES ) ++q->dropped;
	else {
		unsigned slot=(q->head+q->count)%XS_LOG_SLOTS;
		memcpy(q->lines[slot],line,n);
		q->sizes[slot]=(uint16)n;
		if ( !q->count++ ) (void)xrtCondSignal(q->ready);
	}
	xrtMutexUnlock(q->lock);
}

#endif
