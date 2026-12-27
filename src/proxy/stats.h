#ifndef XS_PROXY_STATS_H
#define XS_PROXY_STATS_H

#include "../core/async_log.h"

static XS_LogQueue g_ProxyLog;

static void XS_POutputLog(const char* line, size_t len)
{
	XS_LogWrite(true,line,len);
}

/* Per-worker counters never contend across cores. Log only configuration
 * identifiers and measurements. No URI, headers, client IP or payload. */
static unsigned XS_PWaitQuantile(XS_PLane* l,unsigned percent)
{
	uint64 total=0;
	for ( unsigned i=0;i<18;++i ) {
		total+=l->waitHistogram[i];
		if ( total*100>=l->finished*percent ) return i ? 1u<<(i-1) : 0;
	}
	return 65536;
}

static void XS_PReport(XS_PTx* t)
{
	XS_PLane* l=t->watch.lane;
	XS_PGroup* g=l->group;
	--l->active;
	if ( !g->log ) return;
	uint64 now=XS_IdleNow();
	uint64 queue=(t->acquired?t->acquired:now)-t->created;
	unsigned bin=0;
	if ( queue ) {
		bin=1;
		while ( bin<17 && queue>(1u<<(bin-1)) ) ++bin;
	}
	++l->waitHistogram[bin];
	++l->finished;
	if ( t->reused ) ++l->reused;
	if ( t->attempts ) ++l->retries;
	if ( t->error ) ++l->failures;
	if ( t->client->bClosed ) ++l->cancelled;
	int code=t->error?t->error:(t->client->bClosed?499:t->status);
	const char* phase=t->client->bClosed?"cancel":!t->error?"complete":t->draining==XS_P_DRAIN_RESPONSE?"drain":
		t->waitFor==XS_P_WAIT_DNS?"dns":t->waitFor==XS_P_WAIT_SLOT?"queue":
		!t->draining && (!t->link || !t->link->connected)?"connect":
		t->tunnel?"websocket":XS_PUploading(t)?"upload":!t->received?"header":"body";
	typedef unsigned long long Count;
	char line[XS_LOG_BYTES];
	int n=snprintf(line,sizeof(line),"[xs] proxy group=%s generation=%llu worker=%u peer=%d status=%d phase=%s%s "
		"queue_ms=%llu first_byte_ms=%lld total_ms=%llu sent=%llu received=%llu "
		"open=%u waiting=%u active=%u idle=%u requests=%llu reused=%llu retries=%llu "
		"failures=%llu cancelled=%llu queue_p50_le_ms=%u queue_p99_le_ms=%u\n",
		g->name,(Count)g->gen->iCookie,l->index,t->peer?(int)(t->peer-g->peers):-1,code,phase,
		t->draining==XS_P_DRAIN_FAILURE && t->downstreamError ? " drain_aborted=1" : "",
		(Count)queue,t->first?(long long)(t->first-t->created):-1LL,(Count)(now-t->created),
		(Count)t->uploaded,(Count)t->downloaded,
		(unsigned)xrtAtomic32Load(&g->quota->open,XMEMORY_RELAXED),
		(unsigned)xrtAtomic32Load(&g->quota->waiting,XMEMORY_RELAXED),
		l->active,(unsigned)xrtAtomic32Load(&l->cached,XMEMORY_RELAXED),
		(Count)l->finished,(Count)l->reused,(Count)l->retries,
		(Count)l->failures,(Count)l->cancelled,XS_PWaitQuantile(l,50),XS_PWaitQuantile(l,99));
	if ( n>0 ) XS_LogPush(&g_ProxyLog,line,(size_t)n);
}
#endif
