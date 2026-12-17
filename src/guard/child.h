#ifndef XS_GUARD_CHILD_H
#define XS_GUARD_CHILD_H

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
