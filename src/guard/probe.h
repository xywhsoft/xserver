#ifndef XS_GUARD_PROBE_H
#define XS_GUARD_PROBE_H

/* All probes are fresh, nonblocking connections. One bounded turn per target
 * per supervisor iteration; the timeout includes connect and TLS handshake. */
typedef struct {
	xnetsocket socket;
	xtlssession* tls;
	xtlsverifier* verifier;
	uint64 next, deadline, generation, progress, firstFailure;
	unsigned failures;
	bool connected, phase, captured, confirmed, denied, rejected;
	size_t sent, size, received;
	unsigned char out[2048], in[16384], nonce[8];
	char key[25];
} XS_GProbe;

static void XS_GProbeClose(XS_GProbe* p)
{
	if ( p->tls ) xrtTlsSessionDestroy(p->tls);
	if ( p->socket ) xrtNetSocketClose(p->socket);
	p->socket=NULL;
	p->tls=NULL;
	p->connected=p->phase=p->denied=false;
	p->sent=p->size=p->received=0;
	p->deadline=0;
}

static void XS_GProbeClear(XS_GProbe* p)
{
	XS_GProbeClose(p);
	if ( p->verifier ) xrtTlsVerifierRelease(p->verifier);
	memset(p,0,sizeof(*p));
}

static bool XS_GProbeTls(XS_GProbe* p, const XS_GuardTarget* t)
{
	if ( !p->verifier ) {
		xx509store* store = *t->ca ? xrtX509StoreCreate() : xrtX509StoreSystem();
		if ( !store ) return false;
		xtlsverifierconfig policy;
		xrtTlsVerifierConfigInit(&policy);
		policy.Store=store;
		if ( !*t->ca || xrtX509StoreAddFile(store,t->ca,NULL) )
			p->verifier=xrtTlsVerifierCreate(&policy);
		xrtX509StoreFree(store);
		if ( !p->verifier ) return false;
	}
	xtlsclientconfig cfg;
	xrtTlsClientConfigInit(&cfg);
	cfg.Verifier=p->verifier;
	cfg.VerifyName=xrtStrView(t->host);
	xnetaddr literal;
	if ( !xrtNetAddrTryParse(&literal,cfg.VerifyName,0) ) cfg.ServerName=cfg.VerifyName;
	p->tls=xrtTlsClientCreate(&cfg,NULL);
	return p->tls!=NULL;
}

static bool XS_GMqttRequest(XS_GProbe* p, const XS_GuardTarget* t)
{
	/* MQTT 5, clean start, zero session expiry, no subscriptions or will. */
	const char* password = *t->user ? getenv(t->passwordEnv) : "";
	if ( !password || strlen(password)>1024 ) return false;
	unsigned char header[] = {0,4,'M','Q','T','T',5,2,0,15,0};
	if ( *t->user ) header[7]|=0xc0;
	char id[32];
	uint64 nonce;
	if ( !xrtSecureRandom(&nonce,sizeof(nonce)) ) return false;
	snprintf(id,sizeof(id),"xsg%016llx",(unsigned long long)nonce);
	const char* values[]={id,t->user,password};
	unsigned char* body=p->out+3;
	memcpy(body,header,sizeof(header));
	size_t len=sizeof(header);
	for ( unsigned i=0; i<(*t->user ? 3u : 1u); ++i ) {
		size_t n=strlen(values[i]);
		body[len++]=(unsigned char)(n>>8);
		body[len++]=(unsigned char)n;
		memcpy(body+len,values[i],n);
		len+=n;
	}
	p->out[0]=0x10;
	if ( len>=128 ) {
		p->out[1]=(unsigned char)(128|(len&127));
		p->out[2]=(unsigned char)(len>>7);
		p->size=len+3;
	} else {
		p->out[1]=(unsigned char)len;
		memmove(p->out+2,body,len);
		p->size=len+2;
	}
	return true;
}

static bool XS_GProbeBegin(XS_GProbe* p, const XS_GuardTarget* t, xnetaddr addr)
{
	if ( t->kind==G_MQTT ) {
		if ( !XS_GMqttRequest(p,t) ) { p->denied=true; return false; }
	} else if ( t->kind==G_TCP || t->kind==G_UDP ) {
		p->size=strlen(t->send);
		memcpy(p->out,t->send,p->size);
	} else {
		bool ws=t->kind==G_WS || t->kind==G_WSS;
		if ( ws ) {
			unsigned char nonce[16];
			if ( !xrtSecureRandom(nonce,sizeof(nonce)) ) return false;
			str key=xrtBase64EncodeNew(nonce,sizeof(nonce),NULL);
			if ( !key || strlen(key)!=24 ) { xrtFree(key); return false; }
			memcpy(p->key,key,25);
			xrtFree(key);
		}
		int n=snprintf((char*)p->out,sizeof(p->out),
			"GET %s HTTP/1.1\r\nHost: %s\r\nConnection: %s\r\n%s%s%s\r\n",
			t->path,t->host,ws?"Upgrade":"close",
			ws?"Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ":"",
			ws?p->key:"",ws?"\r\n":"");
		if ( n<=0 || (size_t)n>=sizeof(p->out) ) return false;
		p->size=(size_t)n;
		if ( (t->kind==G_HTTPS || t->kind==G_WSS) && !XS_GProbeTls(p,t) ) return false;
	}
	p->socket=xrtNetSocketOpen(addr.Family,t->kind==G_UDP ? XNET_SOCKET_DGRAM :
		XNET_SOCKET_STREAM,XNET_SOCKET_NONBLOCK);
	if ( !p->socket ) return false;
	xnetresult rc=xrtNetSocketConnect(p->socket,&addr);
	p->connected=rc==XNET_RESULT_OK;
	return p->connected || rc==XNET_RESULT_AGAIN;
}

/* Responses are bounded by the probe buffer. Reparse the contiguous body
 * without borrowing any views across turns, including split chunk boundaries. */
static int XS_GBodyMatch(XS_GProbe* p, const XS_GuardTarget* t, xhttp1head* head, bool eof)
{
	xhttp1bodyplan plan;
	xhttp1body body;
	xhttpfield trailers[8];
	if ( !xrtHttp1ResponseBodyPlan(head,XRT_STR_LITERAL("GET"),&plan) ||
		!xrtHttp1BodyInit(&body,&plan,trailers,8,NULL) ) return -1;
	size_t off=head->Bytes, matched=0, want=strlen(t->body);
	while ( !xrtHttp1BodyDone(&body) ) {
		xbytesview data, input={p->in+off,p->received-off};
		size_t used=0;
		xhttp1errorinfo error;
		xhttp1bodystatus status=xrtHttp1BodyRead(&body,input,eof,&used,&data,&error);
		if ( status==XHTTP1_BODY_ERROR || used>input.Size ) return -1;
		if ( status==XHTTP1_BODY_DONE ) break;
		if ( status==XHTTP1_BODY_DATA ) {
			if ( data.Size>want-matched || memcmp(data.Data,t->body+matched,data.Size) ) return -1;
			matched+=data.Size;
		}
		if ( !used ) return 0;
		off+=used;
	}
	return matched==want ? 1 : -1;
}

/* An initial greeting may share the handshake packet or precede the Pong. */
static int XS_GPong(XS_GProbe* p)
{
	xwsframeconfig config;
	xrtWsFrameConfigInit(&config);
	config.Mask=XWS_MASK_FORBIDDEN;
	config.MaxPayload=sizeof(p->in);
	size_t off=0;
	while ( off<p->received ) {
		xwsframe f;
		xwsframeerrorinfo err;
		xbytesview bytes={p->in+off,p->received-off};
		xwsframestatus rc=xrtWsFrameParse(bytes,&f,&config,&err);
		if ( rc==XWS_FRAME_ERROR ) return -1;
		if ( rc==XWS_FRAME_MORE || bytes.Size<f.HeadSize+f.PayloadSize ) break;
		if ( f.Opcode==XWS_OPCODE_CLOSE ) return -1;
		if ( f.Opcode==XWS_OPCODE_PONG && f.PayloadSize==8 &&
			!memcmp(bytes.Data+f.HeadSize,p->nonce,8) ) return 1;
		off+=f.HeadSize+f.PayloadSize;
	}
	if ( off ) {
		p->received-=off;
		memmove(p->in,p->in+off,p->received);
	}
	return 0;
}

static void XS_GProbeConsume(XS_GProbe* p, size_t bytes)
{
	if ( !bytes ) return;
	p->received-=bytes;
	memmove(p->in,p->in+bytes,p->received);
}

/* Positive = success, zero = wait for next turn, negative = failed. */
static int XS_GProbeResponse(XS_GProbe* p, const XS_GuardTarget* t, bool eof)
{
	size_t n=p->received;
	unsigned char* in=p->in;
	if ( t->kind==G_TCP || t->kind==G_UDP ) {
		size_t want=strlen(t->body);
		if ( n>want || memcmp(in,t->body,n) ) return -1;
		return n==want ? 1 : (t->kind==G_UDP ? -1 : 0);
	}
	if ( t->kind==G_MQTT ) {
		if ( n<2 ) return 0;
		if ( p->phase ) return in[0]==0xd0 && !in[1] ? 1 : -1;
		if ( in[0]!=0x20 ) return -1;
		size_t off=1, size=0;
		for ( unsigned shift=0;;shift+=7 ) {
			if ( shift>=28 ) return -1;
			if ( off==n ) return 0;
			unsigned b=in[off++];
			size|=(size_t)(b&127)<<shift;
			if ( !(b&128) ) break;
		}
		if ( size<3 || size>sizeof(p->in)-off ) return -1;
		if ( n<off+size ) return 0;
		if ( in[off] || in[off+1] ) { p->denied=true; return -1; }
		p->received=0;
		p->out[0]=0xc0; p->out[1]=0;
		p->size=2;
	} else {
		if ( p->phase ) return XS_GPong(p);
		xhttp1head head;
		xhttpfield fields[64];
		xhttp1errorinfo error;
		xhttp1limits limits;
		xrtHttp1LimitsInit(&limits);
		bool http=t->kind==G_HTTP || t->kind==G_HTTPS;
		size_t off=0;
		/* Skip interim responses without resetting the original deadline.
		 * A 101 switches protocols. Keep explicitly requested 1xx checks. */
		for ( ;; ) {
			xrtHttp1HeadInit(&head,fields,64);
			xhttp1status status=xrtHttp1ResponseParse((xbytesview){in+off,n-off},&head,&limits,&error);
			if ( status==XHTTP1_MORE ) {
				XS_GProbeConsume(p,off);
				return 0;
			}
			if ( status!=XHTTP1_READY || !head.Bytes || head.Bytes>n-off ) return -1;
			if ( head.Status>=200 || head.Status==101 || (http && head.Status==t->status) ) break;
			off+=head.Bytes;
		}
		head.Bytes+=off;
		if ( http ) {
			if ( head.Status!=t->status ) return -1;
			int result=t->checkBody ? XS_GBodyMatch(p,t,&head,eof) : 1;
			if ( !result ) XS_GProbeConsume(p,off);
			return result;
		}
		const xhttpfield* accept=xrtHttpFieldGet(fields,head.FieldCount,XRT_STR_LITERAL("Sec-WebSocket-Accept"));
		if ( head.Status!=101 || !accept || !xrtWsAcceptValid(xrtStrView(p->key),accept->Value) ||
			!xrtSecureRandom(p->nonce,8) || !xrtSecureRandom(p->out+2,4) ) return -1;
		p->out[0]=0x89; p->out[1]=0x88;
		for ( unsigned j=0; j<8; ++j ) p->out[6+j]=p->nonce[j]^p->out[2+(j%4)];
		p->size=14;
		XS_GProbeConsume(p,head.Bytes);
	}
	p->sent=0;
	p->phase=true;
	return 0;
}

/* Drive at most one TLS record budget per target and turn. When that
 * budget is exhausted, the next records (including close_notify) may
 * already be queued. A TCP FIN must not preempt their processing. */
static int XS_GProbeTlsTurn(XS_GProbe* p)
{
	xtlssession* tls=p->tls;
	size_t used=0;
	xtlsstate state=xrtTlsSessionState(tls);
	if ( state==XTLS_STATE_CLOSED ) return p->sent==p->size ? 1 : -1;
	if ( state!=XTLS_STATE_CLOSING &&
		(!xrtTlsSessionFeedSize(tls) || (xrtTlsSessionWait(tls)&XTLS_WAIT_INPUT)) ) {
		unsigned char buf[16384];
		xnetresult net=xrtNetSocketRecv(p->socket,buf,sizeof(buf),&used);
		if ( net==XNET_RESULT_OK ) {
			if ( xrtTlsSessionFeed(tls,buf,used)!=XTLS_OK ) return -1;
		} else if ( net!=XNET_RESULT_AGAIN ) return -1;
	}
	if ( xrtTlsClientDrive(tls)==XTLS_ERROR ) return -1;
	if ( xrtTlsSessionState(tls)==XTLS_STATE_READY && p->sent<p->size ) {
		xtlsresult rc=xrtTlsSessionWrite(tls,p->out+p->sent,p->size-p->sent,&used);
		if ( rc==XTLS_OK ) p->sent+=used;
		else if ( rc!=XTLS_AGAIN ) return -1;
	}
	if ( xrtTlsSessionSendSize(tls) ) {
		/* Finished and the request often occupy separate spans. Send both
		 * in one nonblocking call and retain any short-write suffix. */
		xnetspan spans[4];
		size_t count=xrtTlsSessionSendSpans(tls,spans,4);
		if ( !count ) return -1;
		xnetresult net=xrtNetSocketSendVec(p->socket,spans,count,&used);
		if ( net==XNET_RESULT_AGAIN ) return 0;
		if ( net!=XNET_RESULT_OK || !xrtTlsSessionSendConsume(tls,used) ) return -1;
	}
	return p->sent==p->size ? 1 : 0;
}

static int XS_GProbeTurn(XS_GProbe* p, const XS_GuardTarget* t)
{
	if ( !p->connected ) {
#ifdef _WIN32
		WSAPOLLFD fd={(SOCKET)xrtNetSocketNative(p->socket),POLLWRNORM,0};
		int n=WSAPoll(&fd,1,0);
#else
		struct pollfd fd={(int)xrtNetSocketNative(p->socket),POLLOUT,0};
		int n=poll(&fd,1,0);
#endif
		if ( !n ) return 0;
		if ( n<0 || xrtNetSocketFinishConnect(p->socket)!=XNET_RESULT_OK ) return -1;
		p->connected=true;
	}
	/* At the exact buffer limit a close-delimited reply can still be
	 * waiting for EOF. One more byte is overflow, never part of the reply. */
	unsigned char extra;
	size_t room=sizeof(p->in)-p->received, used=0;
	unsigned char* dst=room ? p->in+p->received : &extra;
	bool eof;
	if ( p->tls ) {
		int ready=XS_GProbeTlsTurn(p);
		if ( ready<=0 ) return ready;
		xtlsresult rc=xrtTlsSessionRead(p->tls,dst,room ? room : 1,&used);
		if ( rc==XTLS_AGAIN ) return 0;
		if ( rc==XTLS_ERROR ) return -1;
		/* Read returns OK for the last plaintext even when the same drive
		 * authenticated close_notify. Only mark EOF after draining it. */
		eof=rc==XTLS_CLOSED || (xrtTlsSessionState(p->tls)==XTLS_STATE_CLOSED &&
			!xrtTlsSessionPlainSize(p->tls));
	} else {
		if ( p->sent<p->size ) {
			xnetresult rc=xrtNetSocketSend(p->socket,p->out+p->sent,p->size-p->sent,&used);
			if ( rc==XNET_RESULT_AGAIN ) return 0;
			if ( rc!=XNET_RESULT_OK ) return -1;
			p->sent+=used;
			if ( p->sent<p->size ) return 0;
		}
		xnetresult rc=xrtNetSocketRecv(p->socket,dst,room ? room : 1,&used);
		if ( rc==XNET_RESULT_AGAIN ) return 0;
		eof=rc==XNET_RESULT_CLOSED;
		if ( !eof && rc!=XNET_RESULT_OK ) return -1;
	}
	if ( used>room ) return -1;
	p->received+=used;
	int result=XS_GProbeResponse(p,t,eof);
	if ( result ) return result;
	if ( eof ) return -1;
	if ( p->received<sizeof(p->in) ) return 0;
	/* A full buffer can wait only for EOF, never for more payload. */
	if ( (t->kind!=G_HTTP && t->kind!=G_HTTPS) || !t->checkBody ) return -1;
	return XS_GProbeResponse(p,t,true)==1 ? 0 : -1;
}

#endif
