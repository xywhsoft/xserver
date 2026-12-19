#ifndef XS_PROXY_TCP_H
#define XS_PROXY_TCP_H

/* Both sockets live on the accepting worker. Keep their original credits
 * until both Close events and any synchronous callback stack have unwound. */
typedef struct XS_PRelay {
	XS_ConnRecord* record;
	XS_PGroup* group;
	XS_PWire wire[2];
	unsigned refs;
	bool paused[2], eof[2], shut[2], closed[2];
	bool connected, driving, again, stopping;
} XS_PRelay;

static void XS_PRelayDrop(XS_PRelay* p)
{
	if ( --p->refs ) return;
	if ( p->wire[1].tcp ) XS_PDrop(p->wire[1]);
	XS_PDrop(p->wire[0]);
	XS_PRelease(p->group,false);
	XS_TcpRecordRelease(p->record);
	xrtFree(p);
}

static void XS_PRelayStop(XS_PRelay* p,bool drain)
{
	if ( p->stopping ) return;
	p->stopping=true;
	for ( int i=0;i<2;++i ) {
		if ( !p->closed[i] && p->wire[i].tcp ) {
			if ( drain ) XS_PClose(p->wire[i]);
			else XS_PAbort(p->wire[i]);
		}
	}
}

static void XS_PRelayPump(XS_PRelay* p)
{
	if ( p->driving ) { p->again=true; return; }
	if ( !p->connected || p->stopping ) return;
	++p->refs;
	p->driving=true;
	do {
		p->again=false;
		for ( int i=0;i<2 && !p->stopping;++i ) {
			if ( p->shut[i] ) continue;
			int n=XS_PPipe(p->wire[i],p->wire[1-i],&p->paused[i]);
			if ( p->stopping ) break;
			if ( n<0 ) { XS_PRelayStop(p,false); break; }
			if ( n ) {
				XS_RegistryTouch(p->record);
				p->again=true;
			} else if ( p->eof[i] && !xrtNetBufSize(XS_PInput(p->wire[i])) ) {
				p->shut[i]=true;
				if ( !xrtNetStreamShutdownWrite(p->wire[1-i].tcp) )
					XS_PRelayStop(p,false);
			}
		}
		/* FIN only schedules ShutdownWrite after the buffered bytes. Keep
		 * the client registered for idle/retirement sweeps until both drain. */
		if ( p->shut[0] && p->shut[1] && !XS_PPending(p->wire[0]) && !XS_PPending(p->wire[1]) )
			XS_PRelayStop(p,true);
	} while ( p->again && !p->stopping );
	p->driving=false;
	XS_PRelayDrop(p);
}

static void XS_PRelayOpen(xnetstream* s,ptr data)
{
	XS_PRelay* p=data;
	if ( s==p->wire[1].tcp ) p->connected=true;
	XS_PRelayPump(p);
}

static void XS_PRelayRead(xnetstream* s,xnetbuf* b,ptr data)
{
	(void)s; (void)b;
	XS_PRelayPump(data);
}

static void XS_PRelayEnd(xnetstream* s,ptr data)
{
	XS_PRelay* p=data;
	p->eof[s==p->wire[1].tcp]=true;
	XS_PRelayPump(p);
}

static void XS_PRelayLow(xnetstream* s,size_t n,ptr data)
{
	(void)s; (void)n;
	XS_PRelayPump(data);
}

static void XS_PRelayDrain(xnetstream* s,ptr data)
{
	(void)s;
	XS_PRelayPump(data);
}

static void XS_PRelayClosed(xnetstream* s,xnetresult rc,const xerror* err,ptr data)
{
	(void)err;
	XS_PRelay* p=data;
	int i=s==p->wire[1].tcp;
	p->closed[i]=true;
	if ( !i ) XS_RegistryRemove(p->record->pRegistry,p->record);
	/* If a sweep closed one end first, no deadline would remain on
	 * the other end. Never start an unbounded graceful close there. */
	if ( !p->stopping )
		XS_PRelayStop(p,rc==XNET_RESULT_OK && p->eof[i] && p->shut[1-i] && !XS_PPending(p->wire[1-i]));
	XS_PRelayDrop(p);
}

static const xnetstreamevents g_PRelayEvents={
	XS_PRelayOpen,XS_PRelayRead,XS_PRelayEnd,NULL,XS_PRelayLow,XS_PRelayDrain,XS_PRelayClosed
};

static bool XS_PRelayAccept(XS_TcpRuntime* rt,XS_ConnRecord* r)
{
	XS_PGroup* g=&rt->proxy;
	if ( !r->pTcp || XS_PReserve(g)!=XS_P_GRANTED ) return false;
	XS_PRelay* p=xrtCalloc(1,sizeof(*p));
	if ( !p || !XS_RegistryAdd(&rt->tRegistry,r) ) goto fail;
	p->record=r;
	p->group=g;
	p->wire[0].tcp=r->pTcp;
	p->refs=1;
	if ( !xrtNetStreamSetEvents(r->pTcp,&g_PRelayEvents,p) ) {
		XS_RegistryRemove(&rt->tRegistry,r);
		goto fail;
	}
	xnetstreamconfig tcp;
	XS_PTransportConfig(&tcp,g);
	xrtNetStreamPause(r->pTcp);
	p->paused[0]=true;
	p->wire[1].tcp=xrtNetStreamConnect(g->gen->pServer->Engine,&g->endpoint.addr,
		xrtNetWorkerIndex(xrtNetStreamWorker(r->pTcp)),&tcp,&g_PRelayEvents,p);
	if ( p->wire[1].tcp ) ++p->refs;
	else XS_PAbort(p->wire[0]);
	return true;
fail:
	XS_PRelease(g,false);
	xrtFree(p);
	return false;
}
#endif
