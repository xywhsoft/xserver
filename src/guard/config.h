#ifndef XS_GUARD_CONFIG_H
#define XS_GUARD_CONFIG_H

/* Process-level, immutable. Never put addresses owned by a candidate generation in here. */
#define XS_GUARD_TARGETS 64
#define XS_GUARD_WORKERS 1024

typedef enum { G_LOG, G_CAPTURE, G_CONFIRM, G_RESTART } XS_GuardAction;
typedef enum { G_HTTP, G_HTTPS, G_WS, G_WSS, G_TCP, G_UDP, G_MQTT, G_PROGRESS } XS_GuardKind;
typedef enum { G_OFF, G_STACKS, G_FULL } XS_GuardDump;

typedef struct {
	char service[256], host[256], path[1024], body[1024], send[1024], ca[1024];
	char user[64], passwordEnv[128];
	XS_GuardKind kind;
	XS_GuardAction action;
	int status;
	bool checkBody;
} XS_GuardTarget;

typedef struct {
	bool enabled, restartExit, crash;
	int startup, stop, interval, warn, capture, restartAfter, progressGrace;
	XS_GuardAction single, all;
	int probeInterval, timeout, failures, confirm;
	int delay, maxDelay, attempts, window;
	int dumpTimeout, keepDays, dumpInterval;
	uint64 maxBytes;
	XS_GuardDump dump;
	char directory[XS_PATH_BYTES_LIMIT+1];
	unsigned count;
	XS_GuardTarget target[XS_GUARD_TARGETS];
} XS_GuardPlan;

static XS_GuardPlan g_GuardPlan;

static xvalue* XS_GField(xvalue* obj, const char* key)
{
	return obj ? xrtValueObjectGet(obj, xrtStrView(key)) : NULL;
}

static bool XS_GKeys(xvalue* obj, const char* keys)
{
	if ( !obj ) return true;
	if ( xrtValueType(obj) != XVALUE_OBJECT || xrtValueCount(obj) > 24 ) return false;
	for ( size_t i = 0; i < xrtValueCount(obj); ++i ) {
		xstrview key;
		if ( !xrtValueObjectAt(obj, i, &key) || !key.Size ) return false;
		const char* p = keys;
		for (;;) {
			size_t n = strcspn(p, " ");
			if ( n == key.Size && !memcmp(p, key.Data, n) ) break;
			if ( !p[n] ) return false;
			p += n + 1;
		}
	}
	return true;
}

static bool XS_GString(xvalue* obj, const char* key, const char* def, char* out, size_t cap)
{
	xvalue* v = XS_GField(obj, key);
	xstrview s = xrtStrView(def);
	if ( v && !xrtValueGetString(v, &s) ) return false;
	if ( !XS_TextValid(s.Data, s.Size, cap - 1) ) return false;
	if ( s.Size ) memcpy(out, s.Data, s.Size);
	out[s.Size] = 0;
	return true;
}

static int XS_GChoice(xvalue* obj, const char* key, const char* options, int def)
{
	char s[48];
	if ( !XS_GField(obj, key) ) return def;
	if ( !XS_GString(obj, key, "", s, sizeof(s)) ) return -1;
	for ( int i = 0; ; i++ ) {
		size_t n = strcspn(options, " ");
		if ( n == strlen(s) && !memcmp(options, s, n) ) return i;
		if ( !options[n] ) return -1;
		options += n + 1;
	}
}

static bool XS_GTargetMatches(const XS_GuardTarget* t, XS_ServerInfo* s)
{
	const char* c = s->Class;
	switch ( t->kind ) {
	case G_HTTP: case G_HTTPS: return XS_ClassIsHttp(c) && (t->kind == G_HTTP || s->TLS);
	case G_WS: case G_WSS: return !strcmp(c,"ws") && (t->kind == G_WS || s->TLS);
	case G_TCP: return !strcmp(c,"tcp");
	case G_UDP: return !strcmp(c,"udp");
	case G_MQTT: return !strcmp(c,"mqtt");
	case G_PROGRESS: return strcmp(c,"mqtt") != 0;
	}
	return false;
}

static XS_ServerInfo* XS_GFind(const XS_App* app, const char* name)
{
	for ( uint32 i = 0; i < app->ServerCount; ++i )
		if ( !strcmp(name, app->Servers[i]->Name) ) return app->Servers[i];
	return NULL;
}

/* A reload can disable a watched server but cannot silently orphan a selector. */
static bool XS_GTargetsMatch(const XS_App* app)
{
	for ( unsigned i = 0; i < g_GuardPlan.count; ++i ) {
		XS_GuardTarget* t = &g_GuardPlan.target[i];
		XS_ServerInfo* s = XS_GFind(app, t->service);
		if ( !s || !XS_GTargetMatches(t, s) ) return false;
	}
	return true;
}

static bool XS_GPath(char* path, size_t cap, const char* base)
{
	str joined = xrtPathIsAbs(path) ? xrtStrDup(path) : xrtPathJoin(base, path);
	str abs = joined ? xrtPathAbs(joined) : NULL;
	bool ok = abs && strlen(abs) < cap;
	if ( ok ) strcpy(path, abs);
	xrtFree(abs);
	xrtFree(joined);
	return ok;
}

/* Reject a diagnostic directory inside any configured web root, including
 * existing symlinks. The operator must also keep this directory private. */
static bool XS_GOutside(const char* root, const char* path)
{
	size_t n=strlen(root);
	if ( !n ) return false;
#ifdef _WIN32
	if ( !xrtStrCaseStarts(xrtStrView(path),xrtStrView(root)) ) return true;
	if ( root[n-1]=='\\' || path[n]=='\\' ) return false;
#else
	if ( strncmp(root,path,n) ) return true;
#endif
	return root[n-1]!='/' && path[n] && path[n]!='/';
}

static bool XS_GDiagnosticsSafe(const XS_App* app)
{
	const char* dir = g_GuardPlan.directory;
	str real = xrtPathReal(dir);
	bool ok = true;
	for ( uint32 i = 0; ok && i < app->ServerCount; ++i ) {
		XS_ServerInfo* s = app->Servers[i];
		if ( !XS_ClassIsHttp(s->Class) ) continue;
		for ( uint32 j = 0; ok && j <= s->HostCount; ++j ) {
			XS_HostInfo* h = j ? s->Hosts[j-1] : s->DefaultHost;
			if ( !h ) continue;
			const char* path = h->Path && *h->Path ? h->Path : XS_AppPath();
			str root = xrtPathReal(path);
			str abs = xrtPathAbs(path);
			ok = abs && XS_GOutside(abs,dir) && (!root || (real && XS_GOutside(root,real)));
			xrtFree(root);
			xrtFree(abs);
		}
	}
	xrtFree(real);
	return ok;
}

static bool XS_GParse(XS_App* app, const char* base)
{
	XS_GuardPlan* p = &g_GuardPlan;
	xvalue* g = app->Guard;
	if ( !g ) return true;
	xvalue *w = XS_GField(g,"workers"), *r = XS_GField(g,"restart");
	xvalue *q = XS_GField(g,"probes"), *d = XS_GField(g,"diagnostics");
	const char* field = "keys";
	int opt;
#define G_REQUIRE(expr,name) do { if ( !(expr) ) { field = name; goto invalid; } } while (0)
#define G_BOOL(obj,key,out,def) do { xvalue* v = XS_GField(obj,key); out = def; \
	G_REQUIRE(!v || xrtValueGetBool(v,&out),key); } while (0)
#define G_NUM(obj,key,out,def,min,max) do { int64 n = def; xvalue* v = XS_GField(obj,key); \
	G_REQUIRE((!v || xrtValueGetInt(v,&n)) && n >= (min) && n <= (max),key); out = n; } while (0)
#define G_STR(obj,key,out,def) G_REQUIRE(XS_GString(obj,key,def,out,sizeof(out)),key)
#define G_OPT(obj,key,out,opts,def) do { opt = XS_GChoice(obj,key,opts,def); \
	G_REQUIRE(opt >= 0,key); out = opt; } while (0)
	G_REQUIRE(XS_GKeys(g,"enabled startup_timeout stop_timeout workers probes restart diagnostics"),"keys");
	G_REQUIRE(XS_GKeys(w,"interval warn_after capture_after restart_after progress_grace single_stall all_stalled"),"workers");
	G_REQUIRE(XS_GKeys(q,"interval timeout failures confirm_after targets"),"probes");
	G_REQUIRE(XS_GKeys(r,"on_unexpected_exit delay max_delay max_attempts window"),"restart");
	G_REQUIRE(XS_GKeys(d,"on_hang on_crash directory timeout keep_days max_bytes dump_interval"),"diagnostics");
	G_BOOL(g,"enabled",p->enabled,false);
	G_NUM(g,"startup_timeout",p->startup,60000,100,86400000);
	G_NUM(g,"stop_timeout",p->stop,15000,100,86400000);
	G_NUM(w,"interval",p->interval,1000,50,60000);
	G_NUM(w,"warn_after",p->warn,15000,p->interval*2,86400000);
	G_NUM(w,"capture_after",p->capture,30000,p->warn,86400000);
	G_NUM(w,"restart_after",p->restartAfter,60000,p->capture,86400000);
	G_NUM(w,"progress_grace",p->progressGrace,p->restartAfter,0,86400000);
	G_OPT(w,"single_stall",p->single,"log capture restart_if_confirmed restart",G_CAPTURE);
	G_OPT(w,"all_stalled",p->all,"log capture restart_if_confirmed restart",G_RESTART);
	G_NUM(q,"interval",p->probeInterval,5000,100,86400000);
	G_NUM(q,"timeout",p->timeout,2000,50,86400000);
	G_NUM(q,"failures",p->failures,3,1,1000);
	G_NUM(q,"confirm_after",p->confirm,30000,0,86400000);
	G_BOOL(r,"on_unexpected_exit",p->restartExit,true);
	G_NUM(r,"delay",p->delay,1000,0,86400000);
	G_NUM(r,"max_delay",p->maxDelay,30000,p->delay,86400000);
	G_NUM(r,"max_attempts",p->attempts,5,1,256);
	G_NUM(r,"window",p->window,300000,1000,86400000);
	G_OPT(d,"on_hang",p->dump,"off stacks full",G_STACKS);
	G_OPT(d,"on_crash",p->crash,"off platform",1);
	G_NUM(d,"timeout",p->dumpTimeout,10000,100,300000);
	G_NUM(d,"keep_days",p->keepDays,7,1,3650);
	G_NUM(d,"dump_interval",p->dumpInterval,600000,0,86400000);
	G_NUM(d,"max_bytes",p->maxBytes,2147483648LL,1024,INT64_MAX);
	G_STR(d,"directory",p->directory,"../xs-diagnostics");
	G_REQUIRE(*p->directory && XS_GPath(p->directory,sizeof(p->directory),base),"diagnostics.directory");
	xvalue* targets = XS_GField(q,"targets");
	G_REQUIRE(!targets || (xrtValueType(targets)==XVALUE_ARRAY &&
		xrtValueCount(targets)<=XS_GUARD_TARGETS),"probes.targets");
	p->count = targets ? (unsigned)xrtValueCount(targets) : 0;
	for ( unsigned i=0; i<p->count; ++i ) {
		xvalue* a = xrtValueArrayGet(targets,i);
		XS_GuardTarget* t = &p->target[i];
		G_REQUIRE(a && XS_GKeys(a,"service type action host path status body send ca username password_env"),"target");
		G_STR(a,"service",t->service,"");
		G_OPT(a,"type",t->kind,"http https ws_ping wss_ping tcp udp mqtt progress",-1);
		G_OPT(a,"action",t->action,"log capture restart_if_confirmed restart",G_CAPTURE);
		G_STR(a,"host",t->host,"localhost");
		G_STR(a,"path",t->path,"/ready");
		G_STR(a,"body",t->body,"");
		G_STR(a,"send",t->send,"");
		G_STR(a,"ca",t->ca,"");
		G_STR(a,"username",t->user,"");
		G_STR(a,"password_env",t->passwordEnv,"");
		G_NUM(a,"status",t->status,200,100,599);
		t->checkBody = XS_GField(a,"body") != NULL;
		G_REQUIRE(*t->service && !strpbrk(t->service,"\r\n"),"service");
		G_REQUIRE(*t->host && !strpbrk(t->host," \r\n\t/") &&
			*t->path=='/' && !strpbrk(t->path," \r\n\t"),"host/path");
		if ( t->kind==G_TCP || t->kind==G_UDP )
			G_REQUIRE(*t->send && *t->body,"send/body");
		if ( *t->ca ) G_REQUIRE((t->kind==G_HTTPS || t->kind==G_WSS) &&
			XS_GPath(t->ca,sizeof(t->ca),base),"ca");
		if ( *t->passwordEnv || *t->user )
			G_REQUIRE(t->kind==G_MQTT && *t->user && *t->passwordEnv,"username/password_env");
	}
	G_REQUIRE(XS_GTargetsMatch(app),"target service/protocol mismatch");
	return true;
invalid:
	snprintf(app->ParseError,sizeof(app->ParseError),"invalid guard.%s",field);
	return false;
#undef G_REQUIRE
#undef G_BOOL
#undef G_NUM
#undef G_STR
#undef G_OPT
}

#endif
