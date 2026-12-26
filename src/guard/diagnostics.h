#ifndef XS_GUARD_DIAGNOSTICS_H
#define XS_GUARD_DIAGNOSTICS_H

typedef struct {
	uint64 tick, mainAge, maxWait, pending, rejected, streams;
	unsigned slowest;
} XS_GSample;

typedef struct {
	XS_GChannel channel;
	xprocess* process;
	uint64 pid, launched, running, lastDump;
	unsigned restarts;
	str executable;
	XS_GProbe probes[XS_GUARD_TARGETS];
	XS_GSample history[60];
	unsigned samples;
	uint64 sampleAt, resumeAt;
	/* Capture is valid only for the same unanswered heartbeat. */
	uint64 mainCaptureTick, warnedPost[XS_GUARD_WORKERS];
	bool captured[XS_GUARD_WORKERS], allCaptured, stopping;
} XS_GSupervisor;

/* Keep a bounded timeline in the supervisor, independent of the target's
 * allocator, event loops and ability to handle a late diagnostic request. */
static void XS_GSampleHealth(XS_GSupervisor* g, uint64 now)
{
	if ( now<g->sampleAt ) return;
	g->sampleAt=now+1000;
	XS_GShared* bus=g->channel.data;
	uint64 main=XS_GREAD(bus->mainTick);
	XS_GSample s={0};
	s.tick=now;
	s.mainAge=now>main ? now-main : 0;
	s.streams=XS_GREAD(bus->streams);
	for ( unsigned i=0; i<bus->workers && i<XS_GUARD_WORKERS; ++i ) {
		XS_GWorker* w=&bus->worker[i];
		uint64 posted=XS_GREAD(w->posted);
		if ( posted>XS_GREAD(w->ack) && now>posted && now-posted>s.maxWait ) {
			s.maxWait=now-posted;
			s.slowest=i;
		}
		s.pending+=XS_GREAD(w->pending);
		s.rejected+=XS_GREAD(w->rejected);
	}
	g->history[g->samples++%60]=s;
}

static xfile XS_GOutput(const char* path, uint32 flags)
{
	xfileoptions options;
	xrtFileOptionsInit(&options);
	options.Flags=XFILE_WRITE|XFILE_CREATE|XFILE_NOFOLLOW|flags;
	options.Mode=0600;
	return xrtFileOpen(path,&options);
}

static bool XS_GWrite(const char* path, const char* data, size_t size, bool append)
{
	xfile f=XS_GOutput(path,append ? XFILE_APPEND : XFILE_EXCLUSIVE);
	if ( !f ) return false;
	size_t n=0;
	bool ok=xrtWriteFull(f,data,size,&n) && n==size;
	return xrtClose(f) && ok;
}

#define G_U(n) ((unsigned long long)(n))
static uint64 XS_GUnixMs(void)
{
	int64 ms=0;
	(void)xrtTimeToUnixMs(xrtNow(),&ms);
	return (uint64)ms;
}

static XS_LogQueue g_GuardFileLog, g_GuardConsoleLog;
static char g_GuardLogPath[XS_PATH_BYTES_LIMIT+64];

static void XS_GConsoleLine(const char* line, size_t len)
{
	XS_LogWrite(false,line,len);
}

static void XS_GFileLine(const char* line, size_t n)
{
	xfileinfo info;
	if ( xrtPathStat(g_GuardLogPath,false,&info) && info.Size>=1024*1024 ) {
		char backup[sizeof(g_GuardLogPath)+8];
		snprintf(backup,sizeof(backup),"%s.1",g_GuardLogPath);
		(void)xrtFileMove(g_GuardLogPath,backup,true);
	}
	if ( !XS_GWrite(g_GuardLogPath,line,n,true) )
		XS_LogWrite(true,"[guard] cannot append diagnostics log\n",sizeof("[guard] cannot append diagnostics log\n")-1);
}

static void XS_GLog(XS_GSupervisor* g, const char* format, ...)
{
	char msg[768],line[896];
	va_list args;
	va_start(args,format);
	vsnprintf(msg,sizeof(msg),format,args);
	va_end(args);
	int n=snprintf(line,sizeof(line),"[guard] %llu pid=%llu %s\n",G_U(XS_GUnixMs()),G_U(g->pid),msg);
	if ( n<=0 || (size_t)n>=sizeof(line) ) return;
	XS_LogPush(&g_GuardFileLog,line,(size_t)n);
	XS_LogPush(&g_GuardConsoleLog,line,(size_t)n);
}

/* Flat, private spool. Never recursively delete directories or touch arbitrary
 * caller files. Only incident names emitted by this component are eligible. */
typedef struct { char name[112]; uint64 size; xtime modified; } XS_GFile;

static int XS_GOlder(const void* a, const void* b)
{
	const XS_GFile *x=a,*y=b;
	return (x->modified>y->modified)-(x->modified<y->modified);
}

static void XS_GPrune(void)
{
	XS_GuardPlan* p=&g_GuardPlan;
	xdir dir=xrtDirOpen(p->directory,XDIR_STAT);
	if ( !dir ) return;
	XS_GFile* files=NULL;
	size_t count=0;
	uint64 total=0;
	xdirentry e;
	while ( xrtDirNext(dir,&e)==XDIR_NEXT_ITEM && count<16384 ) {
		if ( e.Info.Type!=XFILE_TYPE_FILE || e.Name.Size>=sizeof(files->name) ||
			e.Name.Size<15 || memcmp(e.Name.Data,"xs-incident-",12) ) continue;
		char name[112];
		memcpy(name,e.Name.Data,e.Name.Size);
		name[e.Name.Size]=0;
		unsigned long long stamp,pid,index;
		int end=0;
		if ( sscanf(name,"xs-incident-%llu-%llu-%llu%n",&stamp,&pid,&index,&end)!=3 ||
			!end || (strcmp(name+end,".json") && strcmp(name+end,".dmp") && strcmp(name+end,".txt") &&
			strcmp(name+end,".core") && strcmp(name+end,".stacks")) ) continue;
		if ( count%64==0 ) {
			XS_GFile* more=xrtRealloc(files,(count+64)*sizeof(*files));
			if ( !more ) break;
			files=more;
		}
		strcpy(files[count].name,name);
		files[count].size=e.Info.Size;
		files[count++].modified=e.Info.Modified;
		total+=e.Info.Size;
	}
	xrtDirClose(dir);
	if ( count ) qsort(files,count,sizeof(*files),XS_GOlder);
	xtime cutoff=xrtNow()-(int64)p->keepDays*86400000;
	for ( size_t i=0; i<count; i++ ) {
		if ( total<=p->maxBytes && files[i].modified>=cutoff ) break;
		str path=xrtPathJoin(p->directory,files[i].name);
		if ( path && xrtFileDelete(path) ) total-=files[i].size;
		xrtFree(path);
	}
	xrtFree(files);
}

static bool XS_GJsonAppend(xbytesview bytes,ptr buf)
{
	return xrtStrBufAppend(buf,xrtStrViewN((const char*)bytes.Data,bytes.Size));
}

static void XS_GQuote(xstrbuf* b, const char* s)
{
	if ( !xrtJsonQuoteWrite(xrtStrView(s),0,XS_GJsonAppend,b,NULL) )
		xrtStrBufAppend(b,XRT_STR_LITERAL("null"));
}

static bool XS_GSnapshot(XS_GSupervisor* g, const char* file, const char* reason,
	int target, int stalled, const xprocessstatus* exitStatus)
{
	XS_GShared* bus=g->channel.data;
	xstrbuf b;
	xrtStrBufInit(&b);
	xrtStrBufAppendFormat(&b,"{\"time_ms\":%llu,\"pid\":%llu,\"reason\":\"%s\","
		"\"build\":\"%s\",\"restarts\":%u,\"worker\":%d,\"main_tick\":%llu,"
		"\"streams\":%llu,\"http_body_bytes\":%llu,\"ws_bytes\":%llu,\"retired\":%llu,",
		G_U(XS_GUnixMs()),G_U(g->pid),reason,XS_BUILD_COMMIT,g->restarts,stalled,
		G_U(XS_GREAD(bus->mainTick)),G_U(XS_GREAD(bus->streams)),G_U(XS_GREAD(bus->bodies)),
		G_U(XS_GREAD(bus->wsBytes)),G_U(XS_GREAD(bus->retired)));
	if ( exitStatus ) xrtStrBufAppendFormat(&b,"\"exit_kind\":%d,\"code\":%d,\"signal\":%d,",
		exitStatus->Kind,exitStatus->Code,exitStatus->Signal);
	if ( target>=0 ) {
		xrtStrBufAppend(&b,XRT_STR_LITERAL("\"service\":"));
		XS_GQuote(&b,g_GuardPlan.target[target].service);
		xrtStrBufAppendFormat(&b,",\"failures\":%u,\"generation\":%llu,",
			g->probes[target].failures,G_U(g->probes[target].generation));
	}
	xrtStrBufAppend(&b,XRT_STR_LITERAL("\"history\":["));
	unsigned start=g->samples>60 ? g->samples-60 : 0;
	for ( unsigned i=start; i<g->samples; ++i ) {
		XS_GSample* s=&g->history[i%60];
		xrtStrBufAppendFormat(&b,"%s{\"tick\":%llu,\"main_age\":%llu,\"max_wait\":%llu,"
			"\"slowest\":%u,\"pending\":%llu,\"rejected\":%llu,\"streams\":%llu}",
			i==start ? "":",",G_U(s->tick),G_U(s->mainAge),G_U(s->maxWait),
			s->slowest,G_U(s->pending),G_U(s->rejected),G_U(s->streams));
	}
	xrtStrBufAppend(&b,XRT_STR_LITERAL("],\"workers\":["));
	unsigned n=XS_GREAD(bus->workers);
	for ( unsigned i=0; i<n && i<XS_GUARD_WORKERS; ++i ) {
		XS_GWorker* w=&bus->worker[i];
		uint64 script=XS_GREAD(w->script);
		char callback[sizeof(w->callback)];
		memcpy(callback,w->callback,sizeof(callback));
		callback[sizeof(callback)-1]=0;
		xrtStrBufAppendFormat(&b,"%s{\"index\":%u,\"tid\":%llu,\"posted\":%llu,\"ack\":%llu,"
			"\"rejected\":%llu,\"queued\":%llu,\"script\":%llu,\"entered\":%llu,\"progress_at\":%llu,\"callback\":",
			i?",":"",i,G_U(XS_GREAD(w->tid)),G_U(XS_GREAD(w->posted)),G_U(XS_GREAD(w->ack)),
			G_U(XS_GREAD(w->rejected)),G_U(XS_GREAD(w->pending)),G_U(script),G_U(XS_GREAD(w->entered)),
			G_U(XS_GREAD(w->progressAt)));
		XS_GQuote(&b,script && script==XS_GREAD(w->script) ? callback : "");
		xrtStrBufAppend(&b,XRT_STR_LITERAL("}"));
	}
	xrtStrBufAppend(&b,XRT_STR_LITERAL("],\"scripts\":["));
	bool comma=false;
	for ( unsigned i=0; i<XS_GUARD_SCRIPTS; ++i ) {
		XS_GScript* slot=&bus->scripts[i];
		uint64 id=XS_GREAD(slot->id);
		if ( !id ) continue;
		XS_GScript d=*slot;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if ( id!=XS_GREAD(slot->id) ) continue;
		d.service[sizeof(d.service)-1]=d.host[sizeof(d.host)-1]=d.source[sizeof(d.source)-1]=0;
		xrtStrBufAppendFormat(&b,"%s{\"id\":%llu,\"generation\":%llu,\"service\":",
			comma?",":"",G_U(id),G_U(d.cookie));
		XS_GQuote(&b,d.service);
		xrtStrBufAppend(&b,XRT_STR_LITERAL(",\"host\":"));
		XS_GQuote(&b,d.host);
		xrtStrBufAppend(&b,XRT_STR_LITERAL(",\"source\":"));
		XS_GQuote(&b,d.source);
		xrtStrBufAppendFormat(&b,",\"entry_sha256\":\"%.64s\",\"RequestProc\":\"%llx\",\"ServiceInit\":\"%llx\","
			"\"EventData\":\"%llx\",\"WsText\":\"%llx\",\"WsBinary\":\"%llx\",\"EventDgram\":\"%llx\"}",
			d.hash,G_U(d.request),G_U(d.init),G_U(d.data),G_U(d.text),G_U(d.binary),G_U(d.dgram));
		comma=true;
	}
	xrtStrBufAppend(&b,XRT_STR_LITERAL("]}\n"));
	xstrview v=xrtStrBufView(&b);
	bool ok=XS_GWrite(file,v.Data,v.Size,false);
	xrtStrBufFree(&b);
	return ok;
}

#ifdef _WIN32
/* Short-lived copy of xs. Only duplicated handles, never an arbitrary PID
 * or file name supplied on a command line. */
static int XS_GDumpHelper(XS_GShared* b)
{
	HMODULE dbg=LoadLibraryExW(L"dbghelp.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
	XS_MiniDumpProc writeDump=dbg ? (XS_MiniDumpProc)(void*)GetProcAddress(dbg,"MiniDumpWriteDump") : NULL;
	if ( !writeDump ) return 1;
	return writeDump((HANDLE)(uintptr_t)b->dumpHandle,(DWORD)b->dumpPid,
		(HANDLE)(uintptr_t)b->dumpFile,(int)b->dumpType,NULL,NULL,NULL) ? 0 : 1;
}
#endif

static const char* XS_GDump(XS_GSupervisor* g, const char* base)
{
	XS_GuardPlan* p=&g_GuardPlan;
	bool full=p->dump==G_FULL;
	char file[XS_PATH_BYTES_LIMIT+160];
	xprocessconfig cfg;
	xrtProcessConfigInit(&cfg);
	cfg.Stdin.Mode=XPROCESS_IO_NULL;
	cfg.HideWindow=true;
#ifdef _WIN32
	snprintf(file,sizeof(file),"%s.dmp",base);
	XS_GChannel helper={0};
	if ( !XS_GChannelOpen(&helper,NULL) ) return "helper unavailable";
	xfile output=XS_GOutput(file,XFILE_EXCLUSIVE);
	if ( !output ) { XS_GChannelClose(&helper); return "dump open failed"; }
	xprocessenv env={XS_GUARD_ENV,helper.name+strlen(helper.name)-32};
	cfg.Env=&env;
	cfg.EnvCount=1;
	cfg.Program=g->executable;
	xprocess* child=xrtProcessSpawn(&cfg);
	bool ok=false;
	if ( child ) {
		HANDLE self=GetCurrentProcess(), dest=(HANDLE)xrtProcessNative(child);
		HANDLE process=NULL, handle=NULL;
		if ( AssignProcessToJobObject(helper.job,dest) &&
			DuplicateHandle(self,(HANDLE)xrtProcessNative(g->process),dest,&process,
				PROCESS_QUERY_INFORMATION|PROCESS_VM_READ,FALSE,0) &&
			DuplicateHandle(self,(HANDLE)xrtFileNative(output),dest,&handle,0,FALSE,DUPLICATE_SAME_ACCESS) ) {
			helper.data->pid=xrtProcessId(child);
			helper.data->dumpHandle=(uintptr_t)process;
			helper.data->dumpFile=(uintptr_t)handle;
			helper.data->dumpPid=g->pid;
			helper.data->dumpType=full ? 2 : 0x1000;
			XS_GWRITE(helper.data->armed,1);
			ok=true;
		}
	}
#else
	snprintf(file,sizeof(file),"%s.%s",base,full?"core":"stacks");
	char pid[32];
	snprintf(pid,sizeof(pid),"%llu",G_U(g->pid));
	/* Only constant GDB commands. Set its cwd to a private directory and
	 * use a generated basename, never interpolate configured paths. */
	char cmd[192];
	snprintf(cmd,sizeof(cmd),"generate-core-file %s",strrchr(file,'/')+1);
	const char* args[]={"-nx","-batch","-iex","set auto-load off","-p",pid,"-ex",
		full ? cmd : "thread apply all bt","-ex","detach"};
	cfg.Program="/usr/bin/gdb";
	cfg.Args=args;
	cfg.ArgCount=sizeof(args)/sizeof(args[0]);
	cfg.WorkDir=p->directory;
	xfile output=full ? NULL : XS_GOutput(file,XFILE_EXCLUSIVE);
	if ( !full && !output ) return "dump open failed";
	if ( output ) {
		cfg.Stdout.Mode=XPROCESS_IO_HANDLE;
		cfg.Stdout.Handle=xrtFileNative(output);
	}
	xprocess* child=xrtProcessSpawn(&cfg);
	bool ok=child!=NULL;
#endif
	const char* result="helper unavailable";
	if ( child ) {
		xprocessstatus status;
		if ( !ok || xrtProcessWaitFor(child,p->dumpTimeout)!=XWAIT_OK ) {
			(void)xrtProcessKillTree(child);
			(void)xrtProcessWaitFor(child,500);
			result=ok ? "timeout" : "helper setup failed";
		} else {
			result=xrtProcessStatus(child,&status) && status.Kind==XPROCESS_EXIT_CODE &&
				status.Code==0 ? "saved" : "capture failed";
		}
		xrtProcessDestroy(child);
	}
#ifdef _WIN32
	XS_GChannelClose(&helper);
#endif
	if ( output ) xrtClose(output);
	xfileinfo info;
	if ( !xrtPathStat(file,false,&info) || !info.Size ) {
		if ( !strcmp(result,"saved") ) result="empty dump";
		if ( output ) xrtFileDelete(file);
	}
	return result;
}

static void XS_GIncident(XS_GSupervisor* g, const char* reason, int target, int worker,
	const xprocessstatus* status)
{
	static unsigned serial;
	uint64 started=XS_IdleNow();
	bool paused=false;
	char base[XS_PATH_BYTES_LIMIT+128], path[sizeof(base)+8];
	snprintf(base,sizeof(base),"%s/xs-incident-%llu-%llu-%u",
		g_GuardPlan.directory,G_U(XS_GUnixMs()),G_U(g->pid),++serial);
	snprintf(path,sizeof(path),"%s.json",base);
	bool ok=XS_GSnapshot(g,path,reason,target,worker,status);
	XS_GLog(g,"incident=%s worker=%d service=%s snapshot=%s",reason,worker,
		target>=0 ? g_GuardPlan.target[target].service : "-",ok ? path : "write failed");
	uint64 now=XS_IdleNow();
	if ( !status && g_GuardPlan.dump &&
		(!g->lastDump || now-g->lastDump>=(uint64)g_GuardPlan.dumpInterval) &&
		xrtProcessWaitFor(g->process,0)==XWAIT_TIMEOUT ) {
		g->lastDump=now;
		const char* result=XS_GDump(g,base);
		XS_GLog(g,"dump=%s incident=%s",result,base);
		/* An attached debugger may suspend every thread. Cancel interrupted
		 * network turns and allow the child to process queued acknowledgements. */
		g->resumeAt=XS_IdleNow()+200;
		paused=true;
	}
	XS_GPrune();
	/* Snapshot I/O can also keep the supervisor from checking a reply.
	 * Discard attempts that expired during collection and retry normally.
	 * Without a dump, timeouts predating collection still count. */
	uint64 finished=XS_IdleNow();
	for ( unsigned i=0; i<g_GuardPlan.count; ++i ) {
		XS_GProbe* probe=&g->probes[i];
		if ( probe->deadline && (paused || (started<probe->deadline && probe->deadline<=finished)) )
			XS_GProbeClose(probe);
		if ( paused && g_GuardPlan.target[i].kind==G_PROGRESS )
			probe->next=g->resumeAt+g_GuardPlan.probeInterval;
	}
}
#endif
