#ifndef XS_PROXY_IO_H
#define XS_PROXY_IO_H

#include "config.h"

/* The list and cursor belong exclusively to one engine worker. Removing
 * another node from a synchronous close callback also repairs the cursor. */
typedef struct XS_PWatch {
	struct XS_PWatch *next, **prev;
	XS_PLane* lane;
	void (*tick)(struct XS_PWatch*,uint64);
} XS_PWatch;

struct XS_PLane {
	XS_PGroup* group;
	XS_PWatch *head, *cursor;
	struct XS_PLink* idle;
	struct XS_PTx *waitHead, **waitTail;
	struct XS_PLane *readyNext, *readyPrev;
	xnetpost wake;
	unsigned index, active, opened;
	xatomic32 cached; /* Single writer. Other workers use the count only as a hint. */
	uint64 lastGrant;
	uint64 finished, cancelled, failures, reused, retries;
	uint64 waitHistogram[18];
	bool armed, registered, deferIdle;
};

static bool XS_PLanes(XS_PGroup* g)
{
	uint32 n=xrtNetEngineWorkerCount(g->gen->pServer->Engine);
	g->lanes=xrtCalloc(n,sizeof(*g->lanes));
	if ( !g->lanes ) return false;
	for ( unsigned i=0;i<n;++i ) {
		xrtAtomic32Init(&g->lanes[i].cached,0);
		g->lanes[i].index=i;
		g->lanes[i].group=g;
		g->lanes[i].waitTail=&g->lanes[i].waitHead;
		if ( !xrtNetPostInit(&g->lanes[i].wake) ) return false;
	}
	return true;
}

static void XS_PUnwatch(XS_PWatch* w)
{
	if ( !w->prev ) return;
	if ( w->lane->cursor==w ) w->lane->cursor=w->next;
	*w->prev=w->next;
	if ( w->next ) w->next->prev=w->prev;
	w->prev=NULL;
}

static void XS_PClock(xnetworker*,uint64,xnetresult,ptr);

static bool XS_PArm(XS_PLane* l)
{
	XS_ServerGeneration* gen=l->group->gen;
	return xrtNetEngineAfter(gen->pServer->Engine,l->index,XS_PROXY_TICK_MS,XS_PClock,l)!=0;
}

static void XS_PClock(xnetworker* worker,uint64 id,xnetresult rc,ptr data)
{
	(void)worker; (void)id;
	XS_PLane* l=data;
	uint64 now=XS_IdleNow();
	for ( XS_PWatch* w=l->head; w; w=l->cursor ) {
		l->cursor=w->next;
		w->tick(w,now);
	}
	if ( l->head && rc==XNET_RESULT_OK && XS_PArm(l) ) return;
	/* On timer resource exhaustion expire outstanding operations, never
	 * strand idle sockets that would prevent the engine from stopping. */
	l->armed=false;
	while ( l->head ) {
		XS_PWatch* w=l->head;
		XS_PUnwatch(w);
		w->tick(w,UINT64_MAX);
	}
	XS_GenerationRelease(l->group->gen);
}

static bool XS_PWatchStart(XS_PLane* l, XS_PWatch* w, void (*tick)(XS_PWatch*,uint64))
{
	if ( !l->armed ) {
		if ( !XS_GenerationRetain(l->group->gen) ) return false;
		if ( !XS_PArm(l) ) {
			XS_GenerationRelease(l->group->gen);
			return false;
		}
		l->armed=true;
	}
	w->lane=l;
	w->tick=tick;
	w->next=l->head;
	w->prev=&l->head;
	if ( l->head ) l->head->prev=&w->next;
	l->head=w;
	return true;
}

static bool XS_PAdmit(xatomic32* counter, uint32 max)
{
	uint32 n=xrtAtomic32Load(counter,XMEMORY_RELAXED);
	while ( n<max ) {
		if ( xrtAtomic32CompareExchange(counter,&n,n+1,XMEMORY_ACQ_REL,XMEMORY_RELAXED) ) return true;
	}
	return false;
}

static size_t XS_PWriteLimit(XS_PGroup* g)
{
	if ( !g->verifier ) return XS_PROXY_BUFFER;
	xtlslimits limits;
	xrtTlsLimitsInit(&limits);
	return limits.SendLimit>XS_PROXY_BUFFER ? limits.SendLimit : XS_PROXY_BUFFER;
}

static uint64 XS_PBufferCost(XS_PGroup* g)
{
	return g_XS_StreamBuffers.Limit ? XS_PROXY_BUFFER+XS_PWriteLimit(g) : 1;
}

typedef enum { XS_P_GRANTED, XS_P_GROUP_FULL, XS_P_PROCESS_FULL } XS_PAdmission;

/* Called with the group slot already charged. */
static XS_PAdmission XS_PReserveStream(XS_PGroup* g)
{
	if ( XS_StreamReserve(XS_PBufferCost(g)) ) return XS_P_GRANTED;
	xrtAtomic32FetchSub(&g->quota->open,1,XMEMORY_RELEASE);
	return XS_P_PROCESS_FULL;
}

static XS_PAdmission XS_PReserve(XS_PGroup* g)
{
	if ( !XS_PAdmit(&g->quota->open,g->maxOpen) ) return XS_P_GROUP_FULL;
	return XS_PReserveStream(g);
}

static void XS_PRelease(XS_PGroup* g, bool claimed)
{
	XS_StreamRefund(XS_PBufferCost(g),claimed);
	xrtAtomic32FetchSub(&g->quota->open,1,XMEMORY_RELEASE);
}

static void XS_PTransportConfig(xnetstreamconfig* t, XS_PGroup* g)
{
	xrtNetStreamConfigInit(t);
	t->ReadSize=XS_PROXY_WINDOW;
	t->ReadLimit=XS_PROXY_BUFFER;
	t->WriteLimit=XS_PWriteLimit(g);
	t->WriteHighWater=XS_PROXY_BUFFER/2;
	t->WriteLowWater=XS_PROXY_WINDOW;
	t->ConnectTimeout=g->connectMs;
	t->NoDelay=true;
}

/* Never borrow mutable input across a callback. A TLS write may accept only
 * a prefix. The caller owns the unaccepted suffix until a writable event. */
typedef struct {
	xnetstream* tcp;
	xtlsstream* tls;
} XS_PWire;

static const xnetbuf* XS_PInput(XS_PWire w)
{
	return w.tls ? xrtTlsStreamBuffer(w.tls) : xrtNetStreamBuffer(w.tcp);
}

static size_t XS_PPending(XS_PWire w)
{
	return w.tls ? xrtTlsStreamPending(w.tls) : xrtNetStreamPending(w.tcp);
}

static bool XS_PConsume(XS_PWire w, size_t n)
{
	return !n || (w.tls ? xrtTlsStreamConsume(w.tls,n) : xrtNetStreamConsume(w.tcp,n)==n);
}

static void XS_PAbort(XS_PWire w)
{
	if ( w.tls ) xrtTlsStreamAbort(w.tls);
	else xrtNetStreamAbort(w.tcp);
}

static void XS_PClose(XS_PWire w)
{
	if ( w.tls ) xrtTlsStreamClose(w.tls);
	else xrtNetStreamClose(w.tcp);
}

static bool XS_PRef(XS_PWire w)
{
	return w.tls ? xrtTlsStreamRef(w.tls)!=NULL : xrtNetStreamRef(w.tcp)!=NULL;
}

static void XS_PDrop(XS_PWire w)
{
	if ( w.tls ) xrtTlsStreamDestroy(w.tls);
	else xrtNetStreamDestroy(w.tcp);
}

static int XS_PSend(XS_PWire w, const void* data, size_t n)
{
	if ( XS_PPending(w)>=XS_PROXY_BUFFER/2 ) return 0;
	if ( n>XS_PROXY_WINDOW ) n=XS_PROXY_WINDOW;
	if ( w.tls ) {
		size_t sent=0;
		xtlsresult rc=xrtTlsStreamSend(w.tls,data,n,&sent);
		return rc==XTLS_OK || rc==XTLS_AGAIN ? (int)sent : -1;
	}
	xnetresult rc=xrtNetStreamSend(w.tcp,data,n);
	return rc==XNET_RESULT_OK ? (int)n : (rc==XNET_RESULT_AGAIN ? 0 : -1);
}

/* Keep a partial TLS record readable only when its current prefix cannot
 * make progress. Backpressure deliberately withholds ReadMore. */
static bool XS_PReadMore(XS_PWire w)
{
	return !w.tls || !xrtNetBufSize(XS_PInput(w)) || xrtTlsStreamState(w.tls)!=XTLS_STREAM_OPEN ||
		xrtTlsStreamReadMore(w.tls);
}
/* Copy at most one bounded fragment. An empty input resumes its reader.
 * A blocked destination suspends TCP and withholds TLS plaintext credit. */
static int XS_PPipe(XS_PWire from,XS_PWire to,bool* paused)
{
	unsigned char bytes[XS_PROXY_WINDOW];
	const xnetbuf* input=XS_PInput(from);
	size_t n=xrtNetBufSize(input);
	if ( !n ) {
		if ( *paused ) {
			*paused=false;
			if ( from.tcp && !xrtNetStreamResume(from.tcp) ) return -1;
		}
		return 0;
	}
	if ( n>sizeof(bytes) ) n=sizeof(bytes);
	if ( xrtNetBufPeek(input,0,bytes,n)!=n ) return -1;
	int wrote=XS_PSend(to,bytes,n);
	if ( !wrote && !*paused ) {
		*paused=true;
		if ( from.tcp ) xrtNetStreamPause(from.tcp);
	}
	if ( wrote>0 && !XS_PConsume(from,(size_t)wrote) ) return -1;
	return wrote;
}
#endif
