#ifndef XS_GUARD_SUPERVISOR_H
#define XS_GUARD_SUPERVISOR_H

#include "diagnostics.h"

static bool XS_GStart(XS_GSupervisor* g, XS_App* app, int argc, char** argv)
{
	XS_GChannel* c=&g->channel;
	if ( !XS_GChannelOpen(c,NULL) || !XS_GPolicyHash(app,c->data->policy) ) goto fail;
	xprocessconfig cfg;
	xrtProcessConfigInit(&cfg);
	const char* token=c->name+strlen(c->name)-32;
	xprocessenv env[]={{XS_GUARD_ENV,token},{"XS_CRASH_DUMP_DIR",g_GuardPlan.directory},
		{"NOTIFY_SOCKET",NULL},{"WATCHDOG_USEC",NULL},{"WATCHDOG_PID",NULL}};
	cfg.Program=g->executable;
	cfg.Args=(const cstr*)(argv+1);
	cfg.ArgCount=(size_t)(argc-1);
	cfg.Env=env;
	cfg.EnvCount=sizeof(env)/sizeof(env[0]);
	g->process=xrtProcessSpawn(&cfg);
	if ( !g->process ) goto fail;
#ifdef _WIN32
	if ( !AssignProcessToJobObject(c->job,(HANDLE)xrtProcessNative(g->process)) ) {
		XS_GLog(g,"cannot assign child job, win32=%lu",GetLastError());
		(void)xrtProcessKill(g->process);
		(void)xrtProcessWait(g->process);
		xrtProcessDestroy(g->process);
		g->process=NULL;
		goto fail;
	}
#endif
	g->pid=c->data->pid=xrtProcessId(g->process);
	g->launched=XS_IdleNow();
	g->running=0;
	g->samples=0;
	g->sampleAt=0;
	g->resumeAt=0;
	g->stopping=g->allCaptured=false;
	g->mainCaptureTick=0;
	memset(g->warnedPost,0,sizeof(g->warnedPost));
	memset(g->captured,0,sizeof(g->captured));
	XS_GWRITE(c->data->armed,1);
	XS_GLog(g,"started parent=%llu restart=%u",G_U(XS_GPid()),g->restarts);
	return true;
fail:
	XS_GChannelClose(c);
	XS_GLog(g,"child launch or private channel setup failed");
	return false;
}

static bool XS_GEndpointRead(XS_GShared* bus, unsigned i, XS_GEndpoint* e)
{
	uint32 seq=XS_GREAD(bus->topology);
	if ( seq&1 ) return false;
	XS_GEndpoint* src=&bus->endpoint[i];
	e->enabled=src->enabled;
	e->address=src->address;
	e->progress=XS_GREAD(src->progress);
	e->generation=XS_GREAD(src->generation);
	e->listener=XS_GREAD(src->listener);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	return seq==XS_GREAD(bus->topology);
}

/* The child can acknowledge a post and issue another while the supervisor
 * is collecting evidence. Only the original pending post can confirm it. */
static bool XS_GPostPending(const XS_GWorker* w, uint64 posted)
{
	return posted==XS_GREAD(w->posted) && posted>XS_GREAD(w->ack);
}

/* A slow scan can overlap acknowledgements from earlier workers. */
static bool XS_GAllPostsPending(const XS_GSupervisor* g, unsigned count)
{
	for ( unsigned i=0; i<count; ++i ) {
		if ( !XS_GPostPending(&g->channel.data->worker[i],g->warnedPost[i]) ) return false;
	}
	return true;
}

static bool XS_GCheckTarget(XS_GSupervisor* g, unsigned i, uint64 now, uint64 stalledTick)
{
	XS_GuardPlan* plan=&g_GuardPlan;
	XS_GuardTarget* t=&plan->target[i];
	XS_GProbe* p=&g->probes[i];
	XS_GEndpoint e;
	if ( !XS_GEndpointRead(g->channel.data,i,&e) ) return false;
	if ( p->generation!=e.generation ) {
		XS_GProbeClear(p);
		p->generation=e.generation;
		p->progress=e.progress;
		if ( t->kind==G_PROGRESS ) p->next=now+plan->probeInterval;
		XS_GLog(g,"target=%s generation=%llu enabled=%u port=%u",t->service,
			G_U(e.generation),e.enabled,e.address.Port);
	}
	if ( !e.enabled ) {
		if ( p->socket ) XS_GProbeClose(p);
		return false;
	}
	if ( p->next>now ) return false;
	int result;
	const char* detail="protocol";
	if ( t->kind==G_PROGRESS ) {
		result=p->progress!=e.progress ? 1 : -1;
		p->progress=e.progress;
		detail="no_progress";
	} else if ( !p->deadline ) {
		p->deadline=now+plan->timeout;
		if ( XS_GProbeBegin(p,t,e.address) ) return false;
		detail="connect_or_setup";
		result=-1;
	} else if ( now>=p->deadline ) {
		detail="timeout";
		result=-1;
	} else {
		result=XS_GProbeTurn(p,t);
		if ( !result ) return false;
		if ( !p->connected ) detail="connect";
	}
	bool denied=p->denied;
	if ( denied ) detail="mqtt_credentials_or_rejection";
	if ( !XS_GEndpointRead(g->channel.data,i,&e) || e.generation!=p->generation || !e.enabled ) {
		XS_GProbeClose(p);
		return false;
	}
	XS_GProbeClose(p);
	p->next=now+plan->probeInterval;
	if ( result>0 ) {
		if ( p->failures || !p->confirmed )
			XS_GLog(g,"probe ok service=%s failures=%u",t->service,p->failures);
		p->failures=0;
		p->firstFailure=0;
		p->captured=false;
		p->confirmed=true;
		p->rejected=false;
		return false;
	}
	if ( denied ) {
		if ( !p->rejected ) XS_GLog(g,"probe failed service=%s reason=%s",t->service,detail);
		p->failures=0;
		p->confirmed=false;
		p->rejected=true;
		p->captured=false;
		return false;
	}
	p->rejected=false;
	if ( !p->failures ) p->firstFailure=now;
	if ( p->failures<UINT32_MAX ) ++p->failures;
	if ( p->failures==1 || p->failures==(unsigned)plan->failures )
		XS_GLog(g,"probe failed service=%s reason=%s consecutive=%u listener=%u",
			t->service,detail,p->failures,e.listener);
	if ( p->failures<(unsigned)plan->failures || now-p->firstFailure<(uint64)plan->confirm )
		return false;
	if ( t->action>=G_CAPTURE && !p->captured ) {
		p->captured=true;
		XS_GIncident(g,"probe_failure",(int)i,-1,NULL);
		/* Confirm on a fresh connection after evidence collection. */
		p->next=XS_IdleNow()+plan->probeInterval;
		return false;
	}
	if ( t->action!=G_CONFIRM ) return t->action==G_RESTART;
	if ( !e.listener || (stalledTick && stalledTick==XS_GREAD(g->channel.data->mainTick)) ) return true;
	/* A stall in a different service or retired generation is not confirmation. */
	XS_GShared* b=g->channel.data;
	for ( unsigned j=0; j<b->workers && j<XS_GUARD_WORKERS; ++j ) {
		XS_GWorker* w=&b->worker[j];
		uint64 posted=XS_GREAD(w->posted), entered=XS_GREAD(w->entered);
		if ( now>=posted+plan->capture && now>=entered+plan->capture &&
			XS_GREAD(w->script) && XS_GREAD(w->generation)==e.generation &&
			XS_GPostPending(w,posted) ) return true;
	}
	return false;
}

/* A rejected post is pressure, not proof that an accepted task is blocked. */
static bool XS_GCheckRunning(XS_GSupervisor* g, uint64 now)
{
	XS_GShared* b=g->channel.data;
	XS_GuardPlan* p=&g_GuardPlan;
	XS_GSampleHealth(g,now);
	uint64 tick=XS_GREAD(b->mainTick);
	bool mainStuck=tick && now>tick && now-tick>=(uint64)p->capture;
	if ( mainStuck ) {
		if ( g->mainCaptureTick!=tick ) {
			g->mainCaptureTick=tick;
			if ( p->all>=G_CAPTURE ) XS_GIncident(g,"main_stall",-1,-1,NULL);
			else XS_GLog(g,"main loop stalled");
			return false;
		}
		if ( p->all>=G_CONFIRM && (!p->count || now>=tick+p->restartAfter) &&
			tick==XS_GREAD(b->mainTick) ) return true;
	} else g->mainCaptureTick=0;
	unsigned count=XS_GREAD(b->workers), blocked=0;
	if ( count>XS_GUARD_WORKERS ) return true;
	int first=-1, capture=-1, restart=-1;
	for ( unsigned i=0; i<count; i++ ) {
		XS_GWorker* w=&b->worker[i];
		uint64 posted=XS_GREAD(w->posted), ack=XS_GREAD(w->ack);
		uint64 age=posted>ack && posted<now ? now-posted : 0;
		/* A new post means the previous one finished, even if we missed
		 * the healthy interval between them. Reset group evidence too. */
		if ( g->warnedPost[i] && (g->warnedPost[i]!=posted || age<(uint64)p->warn) ) {
			XS_GLog(g,"worker recovered index=%u",i);
			g->warnedPost[i]=0;
			g->captured[i]=g->allCaptured=false;
		}
		if ( age<(uint64)p->warn ) continue;
		if ( !g->warnedPost[i] ) {
			g->warnedPost[i]=posted;
			XS_GLog(g,"worker stalled index=%u age_ms=%llu",i,G_U(age));
		}
		if ( age<(uint64)p->capture ) continue;
		blocked++;
		if ( first<0 ) first=(int)i;
		if ( !g->captured[i] ) {
			if ( capture<0 ) capture=(int)i;
			continue;
		}
		if ( age<(uint64)p->restartAfter || p->single<G_CONFIRM ) continue;
		uint64 script=XS_GREAD(w->script);
		uint64 entered=XS_GREAD(w->entered);
		uint64 progress=XS_GREAD(w->progressAt);
		/* A live callback may defer a partial restart, never indefinitely.
		 * Capture and the independent all-workers policy remain in force. */
		bool advancing=progress>=posted && now<progress+p->restartAfter &&
			now<entered+p->restartAfter+p->progressGrace;
		/* Leaving the script clears script BEFORE its worker can consume the
		 * queued heartbeat. Keep progress for this post through that gap. */
		if ( !advancing && (!script || now>=entered+p->restartAfter) ) restart=(int)i;
	}
	if ( count && blocked==count ) {
		if ( g->allCaptured ) {
			if ( p->all>=G_CONFIRM && XS_GAllPostsPending(g,count) ) return true;
		} else if ( p->all>=G_CAPTURE && XS_GAllPostsPending(g,count) ) {
			g->allCaptured=true;
			XS_GIncident(g,"all_workers_stalled",-1,first,NULL);
			return false;
		}
	} else {
		g->allCaptured=false;
		if ( capture>=0 && p->single>=G_CAPTURE &&
			XS_GPostPending(&b->worker[capture],g->warnedPost[capture]) ) {
			g->captured[capture]=true;
			XS_GIncident(g,"worker_stall",-1,capture,NULL);
			return false;
		}
		if ( restart>=0 && XS_GPostPending(&b->worker[restart],g->warnedPost[restart]) ) return true;
	}
	for ( unsigned i=0; i<p->count; ++i ) {
		/* A previous target may have spent time in setup or diagnostics.
		 * Refresh the timestamp and stop this pass if a dump
		 * started a recovery interval for the child. */
		if ( XS_GCheckTarget(g,i,XS_IdleNow(),g->mainCaptureTick) ) return true;
		if ( g->resumeAt>now ) break;
	}
	return false;
}

static void XS_GStopChild(XS_GSupervisor* g)
{
	XS_GWRITE(g->channel.data->stop,1);
	XS_GLog(g,"requesting graceful stop");
	if ( xrtProcessWaitFor(g->process,g_GuardPlan.stop)==XWAIT_OK ) return;
	XS_GIncident(g,"stop_timeout",-1,-1,NULL);
	XS_GLog(g,"stop deadline exceeded; terminating child");
	if ( !xrtProcessKillTree(g->process) ) (void)xrtProcessKill(g->process);
}

/* A WebSocket probe needs several round trips. Sleeping a full monitor
 * interval before each send or receive can exhaust the entire deadline.
 * Wait once for the whole set, then still check the child before doing I/O. */
static xwaitresult XS_GMonitorWait(XS_GSupervisor* g)
{
	const int interval=20;
	if ( !g->running || !g_GuardPlan.count || (XS_GREAD(g->channel.data->topology)&1) )
		return xrtProcessWaitFor(g->process,interval);
	uint64 now=XS_IdleNow();
	if ( now<g->resumeAt ) return xrtProcessWaitFor(g->process,interval);
#ifdef _WIN32
	WSAPOLLFD fds[XS_GUARD_TARGETS];
#else
	struct pollfd fds[XS_GUARD_TARGETS];
#endif
	unsigned n=0;
	int timeout=interval;
	for ( unsigned i=0; i<g_GuardPlan.count; ++i ) {
		XS_GProbe* p=&g->probes[i];
		if ( !p->socket ) continue;
		if ( now>=p->deadline ) return xrtProcessWaitFor(g->process,0);
		if ( p->deadline-now<(uint64)timeout ) timeout=(int)(p->deadline-now);
		bool write=!p->connected || p->sent<p->size;
		if ( p->connected && p->tls ) {
			/* During the handshake an unsent request alone does not
			 * imply writability. Buffered records may need another turn
			 * even if the socket has no more bytes available. */
			write=xrtTlsSessionSendSize(p->tls) ||
				(write && xrtTlsSessionState(p->tls)==XTLS_STATE_READY);
			if ( !write && (xrtTlsSessionPlainSize(p->tls) ||
				(xrtTlsSessionFeedSize(p->tls) && !(xrtTlsSessionWait(p->tls)&XTLS_WAIT_INPUT))) )
				return xrtProcessWaitFor(g->process,0);
		}
#ifdef _WIN32
		fds[n].fd=(SOCKET)xrtNetSocketNative(p->socket);
		fds[n].events=write ? POLLWRNORM : POLLRDNORM;
#else
		fds[n].fd=(int)xrtNetSocketNative(p->socket);
		fds[n].events=write ? POLLOUT : POLLIN;
#endif
		fds[n++].revents=0;
	}
	if ( !n ) return xrtProcessWaitFor(g->process,interval);
#ifdef _WIN32
	int ready=WSAPoll(fds,n,timeout);
#else
	int ready=poll(fds,n,timeout);
#endif
	/* A poll error must not cause a busy loop or condemn a healthy child. */
	return xrtProcessWaitFor(g->process,ready<0 ? interval : 0);
}

/* Never replace a child whose death is unconfirmed. Intentional shutdown
 * wins even when it races a hang, an exit notification or backoff. */
static bool XS_GMonitor(XS_GSupervisor* g, int* code)
{
	XS_GShared* bus=g->channel.data;
	bool restart=false;
	*code=1;
	for (;;) {
		xwaitresult wait=XS_GMonitorWait(g);
		if ( wait==XWAIT_OK ) break;
		if ( wait!=XWAIT_TIMEOUT ) {
			XS_GLog(g,"child wait failed");
			XS_GStopChild(g);
			return false;
		}
		uint64 now=XS_IdleNow();
		if ( g_XS_Stop || XS_GREAD(bus->stopping) ) {
			g->stopping=true;
			XS_GStopChild(g);
			break;
		}
		if ( !g->running ) {
			if ( XS_GREAD(bus->ready) ) {
				g->running=now;
				XS_GLog(g,"ready workers=%u",XS_GREAD(bus->workers));
			} else if ( now-g->launched>=(uint64)g_GuardPlan.startup ) {
				XS_GIncident(g,"startup_timeout",-1,-1,NULL);
				if ( !XS_GREAD(bus->ready) ) restart=true;
			}
		} else if ( now>=g->resumeAt && XS_GCheckRunning(g,now) ) restart=true;
		if ( restart ) {
			XS_GLog(g,"confirmed unhealthy; recycling business process");
			XS_GStopChild(g);
			break;
		}
	}
	xprocessstatus status={0};
	if ( xrtProcessWaitFor(g->process,5000)!=XWAIT_OK || !xrtProcessStatus(g->process,&status) ||
		status.Kind==XPROCESS_EXIT_LOST ) {
		XS_GLog(g,"exit unconfirmed; refusing replacement");
		return false;
	}
	XS_GLog(g,"exited kind=%d code=%d signal=%d",status.Kind,status.Code,status.Signal);
	if ( g_XS_Stop || g->stopping || (!restart && XS_GREAD(bus->stopping)) ) {
		*code=0;
		return false;
	}
	if ( restart ) return true;
	if ( XS_GREAD(bus->failed) ) {
		XS_GIncident(g,"startup_failed",-1,-1,&status);
		return false;
	}
	XS_GIncident(g,"unexpected_exit",-1,-1,&status);
	return g_GuardPlan.restartExit;
}

static int XS_GRun(XS_App* app,int argc,char** argv)
{
	XS_GSupervisor* g=xrtCalloc(1,sizeof(*g));
	XS_GuardPlan* p=&g_GuardPlan;
	int code=1;
	xfile lock=NULL;
	if ( !g || !(g->executable=xrtPathExecutable()) ) goto done;
	if ( !xrtDirCreateAllMode(p->directory,0700) || !XS_GDiagnosticsSafe(app) ) {
		fprintf(stderr,"[guard] invalid, unavailable or web-accessible diagnostics.directory\n");
		goto done;
	}
	snprintf(g_GuardLogPath,sizeof(g_GuardLogPath),"%.*s/guard.log",(int)sizeof(p->directory)-1,p->directory);
	str lockPath=xrtPathJoin(p->directory,"guard.lock");
	if ( lockPath ) lock=xrtOpen(lockPath,XFILE_READ|XFILE_WRITE|XFILE_CREATE|XFILE_NOFOLLOW);
	xrtFree(lockPath);
	if ( !lock || !xrtFileTryLockExclusiveUntilClose(lock) ) {
		fprintf(stderr,"[guard] diagnostics lock unavailable; use a private directory per instance\n");
		goto done;
	}
	if ( !XS_LogStart(&g_GuardFileLog,XS_GFileLine,false) ||
	     !XS_LogStart(&g_GuardConsoleLog,XS_GConsoleLine,false) ) {
		fprintf(stderr,"[guard] log initialization failed\n");
		goto done;
	}
#ifdef _WIN32
	SetConsoleCtrlHandler(XS_ConsoleProc,TRUE);
#endif
	signal(SIGINT,XS_SignalProc);
	signal(SIGTERM,XS_SignalProc);
	XS_GPrune();
	uint64 attempts[256];
	int used=0;
	while ( !g_XS_Stop ) {
		if ( !XS_GStart(g,app,argc,argv) ) break;
		bool again=XS_GMonitor(g,&code);
		for ( unsigned i=0; i<p->count; ++i ) XS_GProbeClear(&g->probes[i]);
		xrtProcessDestroy(g->process);
		g->process=NULL;
		XS_GChannelClose(&g->channel);
		if ( !again || g_XS_Stop ) break;
		uint64 now=XS_IdleNow();
		int live=0;
		for ( int i=0; i<used; ++i )
			if ( now-attempts[i]<(uint64)p->window ) attempts[live++]=attempts[i];
		used=live;
		if ( used>=p->attempts ) {
			XS_GLog(g,"restart limit reached; paused until operator stop");
			while ( !g_XS_Stop ) xrtSleep(100);
			break;
		}
		int delay=p->delay;
		for ( int i=0; i<used && delay<p->maxDelay; ++i ) {
			delay*=2;
			if ( delay>p->maxDelay ) delay=p->maxDelay;
		}
		XS_GLog(g,"backoff_ms=%d",delay);
		while ( !g_XS_Stop && XS_IdleNow()-now<(uint64)delay ) xrtSleep(20);
		attempts[used++]=XS_IdleNow();
		g->restarts++;
	}
	if ( g_XS_Stop ) code=0;
	XS_GLog(g,"supervisor stopped code=%d",code);
done:
	XS_LogStop(&g_GuardFileLog);
	XS_LogStop(&g_GuardConsoleLog);
	if ( lock ) xrtClose(lock);
	if ( g ) xrtFree(g->executable);
	xrtFree(g);
	return code;
}
#endif
