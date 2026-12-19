#ifndef XS_PROXY_CONFIG_H
#define XS_PROXY_CONFIG_H

/* All borrowed strings belong to this generation's immutable configuration.
 * Same-name generations share admission counters and wake notifications. */
#define XS_PROXY_WINDOW 16384u
#define XS_PROXY_BUFFER 131072u
#define XS_PROXY_HEAD 32768u
#define XS_PROXY_TICK_MS 25u
#define XS_PROXY_LOCAL_BURST 8u

typedef struct XS_PQuota {
	struct XS_PQuota* next;
	str server, group;
	uint32 refs;
	xatomic32 open, waiting, trimRequested, readyCount, handingOff;
	xspinlock readyLock;
	struct XS_PLane* ready;
	uint64 turnUntil; /* Under readyLock, for a single shared slot. */
} XS_PQuota;

static XS_PQuota* g_ProxyQuotas;

static XS_PQuota* XS_PShare(const char* server, const char* group)
{
	xrtMutexLock(g_XS_RegistryLock);
	XS_PQuota* q=g_ProxyQuotas;
	while ( q && (strcmp(q->server,server) || strcmp(q->group,group)) ) q=q->next;
	if ( q ) ++q->refs;
	else {
		q=xrtCalloc(1,sizeof(*q));
		if ( q ) {
			q->server=xrtStrDup(server);
			q->group=xrtStrDup(group);
			if ( !q->server || !q->group || !xrtSpinInit(&q->readyLock) ) {
				xrtFree(q->server);
				xrtFree(q->group);
				xrtFree(q);
				q=NULL;
			} else {
				xrtAtomic32Init(&q->open,0);
				xrtAtomic32Init(&q->waiting,0);
				xrtAtomic32Init(&q->trimRequested,0);
				xrtAtomic32Init(&q->readyCount,0);
				xrtAtomic32Init(&q->handingOff,0);
				q->refs=1;
				q->next=g_ProxyQuotas;
				g_ProxyQuotas=q;
			}
		}
	}
	xrtMutexUnlock(g_XS_RegistryLock);
	return q;
}

static void XS_PUnshare(XS_PQuota* q)
{
	if ( !q ) return;
	xrtMutexLock(g_XS_RegistryLock);
	if ( !--q->refs ) {
		XS_PQuota** p=&g_ProxyQuotas;
		while ( *p!=q ) p=&(*p)->next;
		*p=q->next;
		xrtSpinUnit(&q->readyLock);
		xrtFree(q->server);
		xrtFree(q->group);
		xrtFree(q);
	}
	xrtMutexUnlock(g_XS_RegistryLock);
}

typedef struct XS_PLane XS_PLane;
typedef struct XS_PBackend {
	xnetaddr addr;
	xstrview url, host;
	bool tls;
	xatomic64 failedUntil;
	str dns;
	uint16 port;
	xnetresolveop* operation;
	xmutex* lock;
	uint64 refresh, expire;
} XS_PBackend;

typedef struct XS_PGroup {
	char name[96];
	XS_ServerGeneration* gen;
	XS_PQuota* quota;
	struct XS_PConfig* config;
	XS_PBackend endpoint; /* fixed L4 target */
	XS_PBackend* peers;
	uint32 count, cooldown, dnsMs, staleMs;
	xnetresolver* resolver;
	xatomic32 cursor;
	bool retry, log;
	xtlsverifier* verifier;
	xstrview verifyName;
	uint32 maxOpen, maxIdle, maxWait, waitMs, connectMs, headerMs, readMs, writeMs, idleMs;
	XS_PLane* lanes;
} XS_PGroup;

typedef struct XS_PRoute {
	xstrview path;
	bool websocket, exact, stream, strip, location, cookiePath;
	xstrview cookieDomain;
	uint32 bodyLimit;
	XS_PGroup* group;
} XS_PRoute;

typedef struct XS_PSite {
	XS_PRoute* routes;
	uint32 count;
	bool exclusive;
} XS_PSite;

/* Process limits span groups. Keep one hint and one coalesced request
 * per worker, rather than walking every remote group's pool. */
typedef struct XS_PPool {
	xatomic32 idleGroups;
	xnetpost reclaim;
} XS_PPool;

typedef struct XS_PConfig {
	XS_PGroup* groups;
	XS_PPool* pools;
	xnetresolver* resolver;
	XS_PSite* sites;
	uint32 count, siteCount;
} XS_PConfig;

static xvalue* XS_PGet(xvalue* o, const char* k)
{
	return o ? xrtValueObjectGet(o,xrtStrView(k)) : NULL;
}

static bool XS_PKeys(xvalue* o, const char* allowed)
{
	if ( !o || xrtValueType(o)!=XVALUE_OBJECT ) return false;
	for ( size_t i=0; i<xrtValueCount(o); ++i ) {
		xstrview key;
		if ( !xrtValueObjectAt(o,i,&key) || !key.Size ) return false;
		const char* p=allowed;
		for (;;) {
			size_t n=strcspn(p," ");
			if ( n==key.Size && !memcmp(p,key.Data,n) ) break;
			if ( !p[n] ) return false;
			p+=n+1;
		}
	}
	return true;
}

static bool XS_PText(xvalue* v, xstrview* text, size_t limit)
{
	return v && xrtValueGetString(v,text) && text->Size && XS_TextValid(text->Data,text->Size,limit);
}

static bool XS_PBool(xvalue* o, const char* key, bool* dest)
{
	xvalue* v=XS_PGet(o,key);
	return !v || xrtValueGetBool(v,dest);
}

static bool XS_PNumber(xvalue* o, const char* key, uint32* dest, int def, int min, int max)
{
	xvalue* v=XS_PGet(o,key);
	int64 n=def;
	if ( (v && !xrtValueGetInt(v,&n)) || n<min || n>max ) return false;
	*dest=(uint32)n;
	return true;
}

static bool XS_POptions(XS_PGroup* g, xvalue* o)
{
	return XS_PNumber(o,"max_connections",&g->maxOpen,256,1,1000000) &&
		XS_PNumber(o,"max_idle_per_worker",&g->maxIdle,8,0,65536) &&
		XS_PNumber(o,"max_waiting",&g->maxWait,64,0,65536) &&
		XS_PNumber(o,"queue_timeout",&g->waitMs,200,1,60000) &&
		XS_PNumber(o,"connect_timeout",&g->connectMs,3000,1,600000) &&
		XS_PNumber(o,"response_header_timeout",&g->headerMs,15000,1,86400000) &&
		XS_PNumber(o,"read_idle_timeout",&g->readMs,60000,1,86400000) &&
		XS_PNumber(o,"write_idle_timeout",&g->writeMs,15000,1,86400000) &&
		XS_PNumber(o,"keepalive_timeout",&g->idleMs,30000,1,3600000);
}

static bool XS_PSelf(XS_ServerInfo* s, const xnetaddr* addr)
{
	for ( int tls=0; tls<=!!s->TLS; ++tls ) {
		if ( addr->Port!=(tls?s->PortTLS:s->Port) ) continue;
		const char* ip=tls && s->IPTLS ? s->IPTLS : s->IP;
		xnetaddr own;
		if ( !ip || !xrtNetAddrParse(&own,ip,addr->Port) ||
		     xrtNetAddrIsUnspecified(&own) || xrtNetAddrEqual(&own,addr) ) return true;
	}
	return false;
}

/* L4 listeners have exactly one destination. No client-supplied address
 * or implicit DNS lookup is accepted in the packet path. */
static bool XS_PTarget(XS_PGroup* g,XS_ServerInfo* s,xvalue* opts,bool udp)
{
	XS_PBackend* e=&g->endpoint;
	xhttpauthority a;
	g->gen=s->Generation;
	if ( s->TLS || s->HostCount || !XS_PText(XS_PGet(opts,"endpoint"),&e->url,512) ||
	     e->url.Size<=6 || memcmp(e->url.Data,udp?"udp://":"tcp://",6) ||
	     !xrtHttpHostParse(xrtStrViewN(e->url.Data+6,e->url.Size-6),&a) ||
	     !(a.Flags&XHTTP_AUTHORITY_HAS_PORT) || !a.Port || !xrtNetAddrTryParse(&e->addr,a.Host,a.Port) ||
	     xrtNetAddrIsMapped(&e->addr) || xrtNetAddrIsUnspecified(&e->addr) ||
	     xrtNetAddrIsMulticast(&e->addr) || XS_PSelf(s,&e->addr) ||
	     !XS_POptions(g,opts) ) return false;
	g->quota=XS_PShare(s->Name,udp?"@udp":"@tcp");
	return g->quota!=NULL;
}

static bool XS_PEndpoint(XS_PBackend* e, xvalue* v, XS_ServerInfo* s)
{
	xhttpauthority a;
	if ( !XS_PText(v,&e->url,512) ) return false;
	e->tls=xrtStrStarts(e->url,XRT_STR_LITERAL("https://"));
	size_t skip=e->tls?8:7;
	if ( (!e->tls && !xrtStrStarts(e->url,XRT_STR_LITERAL("http://"))) ||
	     !xrtHttpHostParse(xrtStrViewN(e->url.Data+skip,e->url.Size-skip),&a) ) return false;
	e->host=a.Host;
	uint16 port=(a.Flags&XHTTP_AUTHORITY_HAS_PORT)?a.Port:(e->tls?443:80);
	if ( !port ) return false;
	if ( xrtNetAddrTryParse(&e->addr,a.Host,port) )
		return !xrtNetAddrIsMapped(&e->addr) && !xrtNetAddrIsUnspecified(&e->addr) &&
			!xrtNetAddrIsMulticast(&e->addr) && !XS_PSelf(s,&e->addr);
	if ( !a.Host.Size || a.Host.Size>253 ) return false;
	bool alpha=false;
	size_t label=0;
	for ( size_t i=0;i<a.Host.Size;++i ) {
		unsigned char c=a.Host.Data[i];
		if ( c=='.' ) {
			if ( !label || a.Host.Data[i-1]=='-' ) return false;
			label=0;
			continue;
		}
		if ( (c>='a' && c<='z') || (c>='A' && c<='Z') ) alpha=true;
		else if ( !(c>='0' && c<='9') && !(label && c=='-') ) return false;
		if ( ++label>63 ) return false;
	}
	if ( !alpha || !label || a.Host.Data[a.Host.Size-1]=='-' ) return false;
	e->port=port;
	e->dns=xrtStrDupN(a.Host.Data,a.Host.Size);
	e->lock=xrtMutexCreate();
	return e->dns && e->lock;
}

/* No insecure fallback. Resolve trust files once on the config thread. */
static bool XS_PTrust(XS_PGroup* g,xvalue* options)
{
	xvalue *ca=XS_PGet(options,"ca"), *verify=XS_PGet(options,"tls_name");
	if ( !g->peers[0].tls ) return !ca && !verify;
	xstrview file;
	if ( verify && !XS_PText(verify,&g->verifyName,253) ) return false;
	if ( ca && !XS_PText(ca,&file,4095) ) return false;
	xx509store* store=ca ? xrtX509StoreCreate() : xrtX509StoreSystem();
	if ( !store ) return false;
	xtlsverifierconfig policy;
	xrtTlsVerifierConfigInit(&policy);
	policy.Store=store;
	str name=ca ? xrtStrDupN(file.Data,file.Size) : NULL;
	str path=XS_TlsResolvePath(name);
	xrtFree(name);
	size_t n=0;
	bool vfs=false;
	void* data=path ? XS_AppReadAll(path,&n,&vfs) : NULL;
	if ( !ca || (data && xrtX509StoreAddData(store,(xbytesview){data,n},NULL)) )
		g->verifier=xrtTlsVerifierCreate(&policy);
	if ( data ) XS_AppFree(data,vfs);
	xrtFree(path);
	xrtX509StoreFree(store);
	return g->verifier!=NULL;
}

static int XS_PHex(unsigned char c)
{
	if ( c>='0' && c<='9' ) return c-'0';
	c|=32;
	return c>='a' && c<='f' ? c-'a'+10 : -1;
}

/* Match only one unambiguous path representation. Do not decode the query. */
static bool XS_PPath(xstrview path, bool pattern)
{
	if ( !path.Size || path.Data[0]!='/' ) return false;
	size_t start=1;
	for ( size_t i=1;i<=path.Size;i++ ) {
		if ( i==path.Size || path.Data[i]=='/' ) {
			size_t n=i-start;
			if ( (!n && i!=path.Size) || (n==1 && path.Data[start]=='.') ||
			     (n==2 && !memcmp(path.Data+start,"..",2)) ) return false;
			start=i+1;
			continue;
		}
		unsigned char c=path.Data[i];
		if ( c=='\\' || c=='?' || c=='#' || c<=32 || c==127 ) return false;
		if ( c=='%' ) {
			if ( pattern || i+2>=path.Size ) return false;
			int hi=XS_PHex(path.Data[i+1]), lo=XS_PHex(path.Data[i+2]);
			if ( hi<0 || lo<0 ) return false;
			c=(unsigned char)(hi*16+lo);
			if ( c<32 || c==127 || c=='/' || c=='\\' || c=='.' || c=='%' ||
			     (c>='0'&&c<='9') || (c>='a'&&c<='z') || (c>='A'&&c<='Z') ||
			     c=='_' || c=='-' || c=='~' ) return false;
			i+=2;
		}
	}
	return true;
}

static bool XS_PSiteBuild(XS_PConfig* cfg, XS_PSite* site, xvalue* routes)
{
	if ( !routes ) return true;
	if ( xrtValueType(routes)!=XVALUE_ARRAY || !xrtValueCount(routes) || xrtValueCount(routes)>256 )
		return false;
	site->count=(uint32)xrtValueCount(routes);
	site->routes=xrtCalloc(site->count,sizeof(*site->routes));
	if ( !site->routes ) return false;
	for ( unsigned i=0;i<site->count;i++ ) {
		XS_PRoute* r=&site->routes[i];
		xvalue* v=xrtValueArrayGet(routes,i);
		if ( !XS_PKeys(v,"upstream prefix exact websocket stream_request body_limit strip_prefix rewrite_location cookie_path cookie_domain") ||
		     !XS_PBool(v,"websocket",&r->websocket) ||
		     !XS_PBool(v,"stream_request",&r->stream) ||
		     (XS_PGet(v,"body_limit") && (!r->stream || !XS_PNumber(v,"body_limit",&r->bodyLimit,0,1,INT_MAX))) ) return false;
		xvalue *prefix=XS_PGet(v,"prefix"), *exact=XS_PGet(v,"exact");
		xstrview name;
		if ( !!prefix==!!exact || !XS_PText(prefix?prefix:exact,&r->path,2048) ||
		     !XS_PPath(r->path,true) || !XS_PText(XS_PGet(v,"upstream"),&name,95) ) return false;
		r->exact=exact!=NULL;
		if ( !XS_PBool(v,"strip_prefix",&r->strip) || !XS_PBool(v,"rewrite_location",&r->location) ||
		     !XS_PBool(v,"cookie_path",&r->cookiePath) || (r->cookiePath && !r->strip) ||
		     (r->strip && (r->exact || r->path.Data[r->path.Size-1]=='/' ||
		                   memchr(r->path.Data,';',r->path.Size))) ) return false;
		if ( XS_PGet(v,"cookie_domain") && (!XS_PText(XS_PGet(v,"cookie_domain"),&r->cookieDomain,253) ||
		     !xrtHttpTokenValid(r->cookieDomain)) ) return false;
		if ( !r->exact && r->path.Size==1 ) site->exclusive=true;
		for ( unsigned j=0;j<i;j++ )
			if ( r->exact==site->routes[j].exact && xrtStrEqual(r->path,site->routes[j].path) ) return false;
		for ( unsigned j=0;j<cfg->count;j++ )
			if ( xrtStrEqual(name,xrtStrView(cfg->groups[j].name)) ) r->group=&cfg->groups[j];
		if ( !r->group ) return false;
	}
	return true;
}

static XS_PRoute* XS_PMatch(XS_PSite* site, xstrview path)
{
	XS_PRoute* best=NULL;
	for ( unsigned i=0;i<site->count;i++ ) {
		XS_PRoute* r=&site->routes[i];
		size_t n=r->path.Size;
		if ( r->exact ) {
			if ( xrtStrEqual(path,r->path) ) return r;
		} else if ( n<=path.Size && (!best || best->path.Size<n) &&
			!memcmp(path.Data,r->path.Data,n) &&
			(n==path.Size || path.Data[n-1]=='/' || path.Data[n]=='/') ) best=r;
	}
	return best;
}

static bool XS_PConfigBuild(XS_PConfig* cfg, XS_ServerInfo* s, char* err, size_t cap)
{
	xvalue* upstreams=XS_PGet(s->Custom,"upstreams");
	bool any=false;
	for ( uint32 i=0;i<=s->HostCount;i++ ) {
		XS_HostInfo* h=i?s->Hosts[i-1]:s->DefaultHost;
		if ( XS_PGet(h->Custom,"proxy_routes") ) any=true;
	}
	if ( !upstreams && !any ) return true;
	if ( !upstreams || !any || xrtValueType(upstreams)!=XVALUE_OBJECT ||
	     !xrtValueCount(upstreams) || xrtValueCount(upstreams)>128 ) goto invalid;
	cfg->count=(uint32)xrtValueCount(upstreams);
	cfg->siteCount=s->HostCount+1;
	cfg->groups=xrtCalloc(cfg->count,sizeof(*cfg->groups));
	cfg->sites=xrtCalloc(cfg->siteCount,sizeof(*cfg->sites));
	if ( !cfg->groups || !cfg->sites ) goto invalid;
	uint32 workers=xrtNetEngineWorkerCount(s->Engine);
	if ( workers>1 && (g_XS_StreamBuffers.Limit || (g_XS_StreamBudget.Limit && g_XS_StreamBudget.Limit!=UINT64_MAX)) ) {
		cfg->pools=xrtCalloc(workers,sizeof(*cfg->pools));
		if ( !cfg->pools ) goto invalid;
		for ( uint32 i=0;i<workers;++i ) {
			xrtAtomic32Init(&cfg->pools[i].idleGroups,0);
			if ( !xrtNetPostInit(&cfg->pools[i].reclaim) ) goto invalid;
		}
	}
	for ( unsigned i=0;i<cfg->count;i++ ) {
		XS_PGroup* g=&cfg->groups[i];
		xstrview name;
		xvalue* v=xrtValueObjectAt(upstreams,i,&name);
		if ( !XS_PKeys(v,"endpoints max_connections max_idle_per_worker max_waiting queue_timeout "
		     "connect_timeout response_header_timeout read_idle_timeout write_idle_timeout "
		     "keepalive_timeout tls_name ca failure_timeout retry_connect access_log dns_refresh dns_stale") ||
		     !name.Size || name.Size>=sizeof(g->name) || !xrtHttpTokenValid(name) || !XS_POptions(g,v) ) goto invalid;
		memcpy(g->name,name.Data,name.Size);
		g->config=cfg;
		g->gen=s->Generation;
		xvalue* list=XS_PGet(v,"endpoints");
		if ( !list || xrtValueType(list)!=XVALUE_ARRAY || !xrtValueCount(list) || xrtValueCount(list)>64 ||
		     !XS_PNumber(v,"failure_timeout",&g->cooldown,5000,50,3600000) ||
		     !XS_PNumber(v,"dns_refresh",&g->dnsMs,60000,1000,86400000) ||
		     !XS_PNumber(v,"dns_stale",&g->staleMs,30000,0,86400000) ||
		     !XS_PBool(v,"access_log",&g->log) || !XS_PBool(v,"retry_connect",&g->retry) ||
		     !(g->quota=XS_PShare(s->Name,g->name)) ) goto invalid;
		g->count=(uint32)xrtValueCount(list);
		g->peers=xrtCalloc(g->count,sizeof(*g->peers));
		if ( !g->peers ) goto invalid;
		xrtAtomic32Init(&g->cursor,0);
		for ( unsigned j=0;j<g->count;++j ) {
			XS_PBackend* e=&g->peers[j];
			if ( !XS_PEndpoint(e,xrtValueArrayGet(list,j),s) || e->tls!=g->peers[0].tls ) goto invalid;
			for ( unsigned k=0;k<j;++k )
				if ( xrtStrCaseEqual(e->url,g->peers[k].url) ) goto invalid;
			if ( e->dns ) {
				if ( !cfg->resolver ) {
					xnetresolverconfig options;
					xrtNetResolverConfigInit(&options);
					options.SuccessTTL=options.FailureTTL=0;
					options.Workers=2;
					cfg->resolver=xrtNetResolverCreate(&options);
					if ( !cfg->resolver ) goto invalid;
				}
				g->resolver=cfg->resolver;
				e->operation=xrtNetResolverResolve(g->resolver,e->dns,XNET_FAMILY_UNSPEC,NULL,NULL);
			}
			xrtAtomic64Init(&e->failedUntil,0);
		}
		if ( !XS_PTrust(g,v) ) {
			snprintf(err,cap,"upstream '%s': invalid TLS options or CA trust store",g->name);
			return false;
		}
	}
	for ( unsigned i=0;i<cfg->siteCount;i++ ) {
		XS_HostInfo* h=i?s->Hosts[i-1]:s->DefaultHost;
		if ( !XS_PSiteBuild(cfg,&cfg->sites[i],XS_PGet(h->Custom,"proxy_routes")) ) goto invalid;
		/* An implicit default host or a partial proxy must never expose
		 * the executable directory when no static root was declared. */
		if ( !h->Path && !XS_HostHasScript(h) ) cfg->sites[i].exclusive=true;
	}
	return true;
invalid:
	snprintf(err,cap,"http server '%s' invalid upstreams or proxy_routes",s->Name);
	return false;
}

static void XS_PConfigFree(XS_PConfig* cfg)
{
	if ( cfg->sites ) for ( unsigned i=0;i<cfg->siteCount;i++ ) xrtFree(cfg->sites[i].routes);
	if ( cfg->groups ) for ( unsigned i=0;i<cfg->count;i++ ) {
		if ( cfg->groups[i].verifier ) xrtTlsVerifierRelease(cfg->groups[i].verifier);
		if ( cfg->groups[i].peers ) for ( unsigned j=0;j<cfg->groups[i].count;++j ) {
			XS_PBackend* e=&cfg->groups[i].peers[j];
			if ( e->operation ) xrtNetResolveOpDestroy(e->operation);
			if ( e->lock ) xrtMutexDestroy(e->lock);
			xrtFree(e->dns);
		}
		xrtFree(cfg->groups[i].peers);
		XS_PUnshare(cfg->groups[i].quota);
		xrtFree(cfg->groups[i].lanes);
	}
	if ( cfg->resolver ) xrtNetResolverDestroy(cfg->resolver);
	xrtFree(cfg->pools);
	xrtFree(cfg->groups);
	xrtFree(cfg->sites);
}
#endif
