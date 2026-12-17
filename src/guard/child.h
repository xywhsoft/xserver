#ifndef XS_GUARD_CHILD_H
#define XS_GUARD_CHILD_H

static void XS_GLabel(char* dest, size_t capacity, const char* text)
{
	size_t n=strlen(text);
	if ( n>=capacity ) {
		n=capacity-1;
		while ( n && ((unsigned char)text[n]&0xc0)==0x80 ) --n;
	}
	memcpy(dest,text,n);
	dest[n]=0;
}

/* A script slot survives reload until the LAST user of that specific script
 * releases it. Assembly and the single reload controller are serial writers. */
static void XS_GRegisterScript(XS_ScriptRuntime* r, const char* path, unsigned char* digest)
{
	for ( unsigned i=0; i<XS_GUARD_SCRIPTS; ++i ) {
		XS_GScript* d = &g_GuardBus->scripts[i];
		if ( XS_GREAD(d->id) ) continue;
		XS_ServerGeneration* gen = r->pHost->Server->Generation;
		d->cookie = gen ? gen->iCookie : 0;
		d->request = (uintptr_t)r->procRequest;
		d->data = (uintptr_t)r->procEventData;
		d->init = (uintptr_t)r->procInit;
		d->text = (uintptr_t)r->procWsText;
		d->binary = (uintptr_t)r->procWsBinary;
		d->dgram = (uintptr_t)r->procEventDgram;
		XS_GLabel(d->service,sizeof(d->service),r->pHost->Server->Name);
		XS_GLabel(d->host,sizeof(d->host),r->pHost->Name ? r->pHost->Name : "");
		XS_GLabel(d->source,sizeof(d->source),path);
		for ( unsigned j=0; j<32; ++j ) snprintf(d->hash+2*j,3,"%02x",digest[j]);
		r->diagnostic = d;
		XS_GWRITE(d->id,r->tGeneration);
		return;
	}
}

static void XS_GTrackCallback(XS_ScriptRuntime* script, XS_ScriptRuntime* context, const char* callback)
{
	if ( !context || !context->pHost || XS_GREAD(g_GuardBus->stopping) ||
	     XS_GREAD(g_GuardBus->failed) ) return;
	xnetworker* worker = xrtNetEngineCurrent(context->pHost->Server->Engine);
	if ( !worker || xrtNetWorkerIndex(worker)>=XS_GUARD_WORKERS ) return;
	XS_GWorker* w = &g_GuardBus->worker[xrtNetWorkerIndex(worker)];
	if ( script ) {
		if ( !XS_GREAD(w->tid) ) XS_GWRITE(w->tid,XS_GThread());
		XS_ServerGeneration* gen=script->pHost->Server->Generation;
		snprintf(w->callback,sizeof(w->callback),"%s",callback);
		XS_GWRITE(w->generation,gen ? gen->iCookie : 0);
		XS_GWRITE(w->progressAt,0);
		XS_GWRITE(w->entered,XS_IdleNow());
	}
	XS_GWRITE(w->script,script ? script->tGeneration : 0);
}

static bool XS_GuardReloadAllowed(const XS_App* app)
{
	return !g_GuardBus || (XS_GTargetsMatch(app) && XS_GDiagnosticsSafe(app));
}

/* Single writer after a successful topology transaction. Reader never spins
 * on an incomplete publication. An unrelated reload preserves probe history. */
static void XS_GuardPublish(XS_App* app)
{
	XS_GShared* bus = g_GuardBus;
	if ( !bus ) return;
	__atomic_add_fetch(&bus->topology,1,__ATOMIC_ACQ_REL);
	for ( unsigned i=0; i<g_GuardPlan.count; ++i ) {
		XS_GEndpoint* e = &bus->endpoint[i];
		XS_GuardTarget* t = &g_GuardPlan.target[i];
		XS_ServerInfo* s = XS_GFind(app,t->service);
		if ( !s ) { e->enabled=0; continue; }
		XS_ServerGeneration* gen = s->Generation;
		bool tls = t->kind==G_HTTPS || t->kind==G_WSS;
		const char* ip = tls && s->IPTLS ? s->IPTLS : s->IP;
		uint16 port = tls ? s->PortTLS : s->Port;
		e->enabled=s->Enabled && gen;
		if ( t->kind!=G_PROGRESS && e->enabled ) {
			e->enabled=xrtNetAddrParse(&e->address,ip ? ip : "0.0.0.0",port);
			if ( e->enabled && xrtNetAddrIsUnspecified(&e->address) )
				e->enabled=xrtNetAddrLoopback(&e->address,e->address.Family,port);
		}
		XS_GWRITE(e->listener,1);
		XS_GWRITE(e->generation,gen ? gen->iCookie : 0);
	}
	__atomic_add_fetch(&bus->topology,1,__ATOMIC_RELEASE);
}

bool xsGuardProgress(const XS_HostInfo* host)
{
	if ( !g_GuardBus || !host || !host->Server || !host->Server->Generation ) return false;
	XS_ServerGeneration* gen = host->Server->Generation;
	bool matched=false;
	for ( unsigned i=0; i<g_GuardPlan.count; ++i ) {
		XS_GEndpoint* e = &g_GuardBus->endpoint[i];
		if ( g_GuardPlan.target[i].kind==G_PROGRESS && XS_GREAD(e->generation)==gen->iCookie ) {
			__atomic_add_fetch(&e->progress,1,__ATOMIC_RELEASE);
			matched=true;
		}
	}
	/* 后台线程、其他服务和旧代上报的进度不能推迟当前回调的复核。 */
	if ( matched && g_XS_CurrentScript && g_XS_CurrentScript->pHost==host &&
	     !XS_GREAD(g_GuardBus->stopping) && !XS_GREAD(g_GuardBus->failed) ) {
		xnetworker* worker=xrtNetEngineCurrent(host->Server->Engine);
		if ( worker && xrtNetWorkerIndex(worker)<XS_GUARD_WORKERS ) {
			XS_GWorker* w=&g_GuardBus->worker[xrtNetWorkerIndex(worker)];
			if ( XS_GREAD(w->script)==g_XS_CurrentScript->tGeneration &&
			     XS_GREAD(w->generation)==gen->iCookie ) XS_GWRITE(w->progressAt,XS_IdleNow());
		}
	}
	return matched;
}

static void XS_GAck(xnetworker* worker, ptr data)
{
	XS_GWorker* w = data;
	(void)worker;
	XS_GWRITE(w->tid,XS_GThread());
	XS_GWRITE(w->ack,XS_GREAD(w->posted));
}

/* The main loop owns submission. Mailboxes stay mapped until engine shutdown.
 * Never advance a pending task's age just because another interval elapsed. */
static void XS_GChildTick(XS_App* app)
{
	static uint64 next;
	XS_GShared* bus = g_GuardBus;
	uint64 now = XS_IdleNow();
	XS_GWRITE(bus->mainTick,now);
	if ( XS_GREAD(bus->stop) ) { XS_RequestStop(); return; }
	if ( now<next ) return;
	next=now+g_GuardPlan.interval;
	XS_GWRITE(bus->streams,xrtAtomic64Load(&g_XS_StreamBudget.Used,XMEMORY_RELAXED));
	XS_GWRITE(bus->bodies,xrtAtomic64Load(&g_XS_HttpBodies.Used,XMEMORY_RELAXED));
	XS_GWRITE(bus->wsBytes,xrtAtomic64Load(&g_XS_WsBudget.Used,XMEMORY_RELAXED));
	XS_GWRITE(bus->retired,xrtAtomic32Load(&g_XS_RetiredGenerations,XMEMORY_RELAXED));
	for ( unsigned i=0; i<bus->workers; ++i ) {
		XS_GWorker* w = &bus->worker[i];
		xnetworkerstats stats;
		if ( xrtNetWorkerStats(xrtNetEngineWorker(app->Engine,i),&stats) )
			XS_GWRITE(w->pending,stats.PendingCommands);
		uint64 old = XS_GREAD(w->ack);
		if ( old!=XS_GREAD(w->posted) ) continue;
		XS_GWRITE(w->posted,now);
		if ( !xrtNetEnginePost(app->Engine,i,XS_GAck,w) ) {
			XS_GWRITE(w->posted,old);
			__atomic_add_fetch(&w->rejected,1,__ATOMIC_RELAXED);
		}
	}
	if ( !g_GuardPlan.count || !XS_TopologyReadLock() ) return;
	for ( unsigned i=0; i<g_GuardPlan.count; ++i ) {
		XS_GuardTarget* t = &g_GuardPlan.target[i];
		if ( t->kind==G_PROGRESS ) continue;
		XS_ServerInfo* s = XS_GFind(app,t->service);
		if ( !s || !s->Enabled ) continue;
		XS_GEndpoint* e = &bus->endpoint[i];
		XS_ServerGeneration* gen = s->Generation;
		if ( XS_GREAD(e->generation)==gen->iCookie )
			XS_GWRITE(e->listener,XS_ListenerSlotCanHandoff(XS_ServerDriverListenerSlot(s),s->Runtime));
	}
	XS_TopologyReadUnlock();
}
#endif
