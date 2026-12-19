#ifndef XS_PROXY_HTTP_FIELDS_H
#define XS_PROXY_HTTP_FIELDS_H

typedef struct {
	xstrbuf bytes;
	size_t offset;
} XS_POutput;

#define XS_PADD(buf,s) xrtStrBufAppend(buf,XRT_STR_LITERAL(s))

static bool XS_PEqual(xstrview a, const char* b)
{
	return xrtHttpTokenEqual(a,xrtStrView(b));
}

static const xhttpfield* XS_PField(const xhttp1head* h, const char* name)
{
	return xrtHttpFieldGet(h->Fields,h->FieldCount,xrtStrView(name));
}

static bool XS_PLine(xstrbuf* buf, xstrview name, xstrview value)
{
	return xrtStrBufAppend(buf,name) && XS_PADD(buf,": ") && xrtStrBufAppend(buf,value) &&
		XS_PADD(buf,"\r\n");
}

/* Rewrite only a root-relative path or the selected backend's own origin.
 * Never turn //other.site or a prefix of a different authority into a redirect. */
static bool XS_PLocation(xstrbuf* b,xstrview value,XS_PRoute* r,XS_PBackend* e)
{
	xstrview original=value;
	if ( xrtStrCaseStarts(value,e->url) ) {
		xstrview tail=xrtStrViewN(value.Data+e->url.Size,value.Size-e->url.Size);
		if ( tail.Size && tail.Data[0]!='/' && tail.Data[0]!='?' && tail.Data[0]!='#' )
			return xrtStrBufAppend(b,value);
		value=tail;
	} else if ( !value.Size || value.Data[0]!='/' ) return xrtStrBufAppend(b,value);
	if ( value.Size>1 && value.Data[0]=='/' && (value.Data[1]=='/' || value.Data[1]=='\\') )
		return xrtStrBufAppend(b,original);
	return (!r->strip || xrtStrBufAppend(b,r->path)) &&
		((value.Size && value.Data[0]=='/') || XS_PADD(b,"/")) && xrtStrBufAppend(b,value);
}

/* Scope backend cookies to this mount and optionally drop a matching
 * Domain attribute to turn it into a host-only cookie. */
static bool XS_PCookie(xstrbuf* b,xstrview value,XS_PRoute* r)
{
	xstrsplit parts;
	xstrview part;
	if ( !xrtStrSplitInit(&parts,value,XRT_STR_LITERAL(";")) ||
	     !xrtStrSplitNext(&parts,&part) || !xrtStrBufAppend(b,part) ) return false;
	while ( xrtStrSplitNext(&parts,&part) ) {
		xstrview attr=xrtStrTrim(part);
		if ( r->cookieDomain.Size && xrtStrCaseStarts(attr,XRT_STR_LITERAL("Domain=")) &&
		     xrtHttpTokenEqual(xrtStrViewN(attr.Data+7,attr.Size-7),r->cookieDomain) ) continue;
		if ( !XS_PADD(b,";") ) return false;
		if ( r->cookiePath && xrtStrCaseStarts(attr,XRT_STR_LITERAL("Path=/")) ) {
			if ( !XS_PADD(b," Path=") || !xrtStrBufAppend(b,r->path) ||
			     !xrtStrBufAppend(b,xrtStrViewN(attr.Data+5,attr.Size-5)) ) return false;
		} else if ( !xrtStrBufAppend(b,part) ) return false;
	}
	return true;
}

/* Connection options name additional hop-by-hop fields. Check all copies
 * before forwarding anything. Framing and authority cannot be nominated. */
static bool XS_PFields(xstrbuf* buf, const xhttp1head* h, XS_PRoute* route, XS_PBackend* peer)
{
	bool request=!peer;
	xstrview remove[64];
	unsigned count=0;
	for ( size_t i=0;i<h->FieldCount;++i ) {
		xhttpfield f=h->Fields[i];
		if ( !XS_PEqual(f.Name,"Connection") ) continue;
		size_t off=0;
		xstrview token;
		xhttpnext rc;
		while ( (rc=xrtHttpTokenNext(f.Value,&off,&token))==XHTTP_NEXT_ITEM ) {
			if ( count==64 || XS_PEqual(token,"Content-Length") || XS_PEqual(token,"Host") ||
			     xrtStrCaseStarts(token,XRT_STR_LITERAL("Sec-WebSocket-")) || XS_PEqual(token,"Transfer-Encoding") ) return false;
			remove[count++]=token;
		}
		if ( rc==XHTTP_NEXT_ERROR ) return false;
	}
	for ( size_t i=0;i<h->FieldCount;++i ) {
		xhttpfield f=h->Fields[i];
		xstrview n=f.Name;
		if ( XS_PEqual(n,"Connection") || XS_PEqual(n,"Keep-Alive") || XS_PEqual(n,"TE") ||
		     XS_PEqual(n,"Trailer") || XS_PEqual(n,"Upgrade") || XS_PEqual(n,"Proxy-Connection") ||
		     XS_PEqual(n,"Proxy-Authorization") || XS_PEqual(n,"Proxy-Authenticate") ||
		     XS_PEqual(n,"Content-Length") || XS_PEqual(n,"Transfer-Encoding") ) continue;
		if ( request && (XS_PEqual(n,"Sec-WebSocket-Extensions") || XS_PEqual(n,"Expect") || XS_PEqual(n,"Forwarded") || XS_PEqual(n,"X-Real-IP") ||
		     XS_PEqual(n,"Proxy") || xrtStrCaseStarts(n,XRT_STR_LITERAL("X-Forwarded-"))) ) continue;
		unsigned j=0;
		while ( j<count && !xrtHttpTokenEqual(n,remove[j]) ) ++j;
		if ( j<count ) continue;
		if ( !request && route->location && XS_PEqual(n,"Location") ) {
			if ( !XS_PADD(buf,"Location: ") || !XS_PLocation(buf,f.Value,route,peer) ||
			     !XS_PADD(buf,"\r\n") ) return false;
		} else if ( !request && (route->cookiePath || route->cookieDomain.Size) && XS_PEqual(n,"Set-Cookie") ) {
			if ( !XS_PADD(buf,"Set-Cookie: ") || !XS_PCookie(buf,f.Value,route) ||
			     !XS_PADD(buf,"\r\n") ) return false;
		} else if ( !XS_PLine(buf,n,f.Value) ) return false;
	}
	return true;
}

static bool XS_PFraming(xstrbuf* b, const xhttp1head* h, xhttp1bodyplan plan)
{
	if ( plan.Mode==XHTTP1_BODY_CHUNKED || plan.Mode==XHTTP1_BODY_CLOSE )
		return XS_PADD(b,"Transfer-Encoding: chunked\r\n");
	if ( (h->Flags&XHTTP1_CONTENT_LENGTH) && h->Status!=204 && (!h->Status || h->Status>=200) )
		return xrtStrBufAppendFormat(b,"Content-Length: %llu\r\n",(unsigned long long)h->ContentLength);
	return true;
}

static bool XS_PRequestHead(XS_HttpRecord* r, xstrbuf* b)
{
	xhttp1head* h=&r->tHead;
	xnetaddr remote;
	if ( !xrtNetStreamRemote(XS_HttpTransport(&r->tReg),&remote) ) return false;
	size_t skip=r->route->strip?r->route->path.Size:0;
	xstrview target=xrtStrViewN(h->Target.Data+skip,h->Target.Size-skip);
	/* Allow for the forwarding fields without preallocating a large
	 * incoming header that might be mostly stripped. */
	if ( !xrtStrBufReserve(b,(h->Bytes>1024 ? 1024 : h->Bytes)+64) ||
	     !xrtStrBufAppend(b,h->Method) || !XS_PADD(b," ") ||
	     ((!target.Size || target.Data[0]!='/') && !XS_PADD(b,"/")) || !xrtStrBufAppend(b,target) ||
	     !XS_PADD(b," HTTP/1.1\r\n") || !XS_PFields(b,h,r->route,NULL) ||
	     !XS_PFraming(b,h,r->tPlan) ) return false;
	if ( XS_PField(h,"Upgrade") && !XS_PADD(b,"Connection: Upgrade\r\nUpgrade: websocket\r\n") )
		return false;
	char ip[64];
	size_t n=xrtNetAddrText(&remote,ip,sizeof(ip));
	return n<sizeof(ip) && XS_PADD(b,"X-Forwarded-For: ") && xrtStrBufAppend(b,xrtStrViewN(ip,n)) &&
		XS_PADD(b,"\r\nX-Forwarded-Proto: ") &&
		(r->tReg.pTls ? XS_PADD(b,"https\r\n\r\n") : XS_PADD(b,"http\r\n\r\n"));
}

static bool XS_PResponseHead(xstrbuf* b, xhttp1head* h, xhttp1bodyplan plan, bool close,
	XS_PRoute* route,XS_PBackend* peer)
{
	return xrtStrBufReserve(b,h->Bytes>1024 ? 1024 : h->Bytes) &&
		xrtStrBufAppendFormat(b,"HTTP/1.1 %u ",(unsigned)h->Status) &&
		xrtStrBufAppend(b,h->Reason) && XS_PADD(b,"\r\n") && XS_PFields(b,h,route,peer) &&
		(h->Status!=101 || XS_PADD(b,"Connection: Upgrade\r\nUpgrade: websocket\r\n")) &&
		XS_PFraming(b,h,plan) && (!close || XS_PADD(b,"Connection: close\r\n")) && XS_PADD(b,"\r\n");
}

/* Bind the 101 to the actual client key and offered protocols. We do not
 * advertise extensions upstream, including permessage-deflate. */
static bool XS_PUpgrade(xhttp1head* request,xhttp1head* response)
{
	const xhttpfield* key=XS_PField(request,"Sec-WebSocket-Key");
	xwsupgradeclientconfig config;
	xrtWsUpgradeClientConfigInit(&config);
	xstrbuf protocols;
	xrtStrBufInit(&protocols);
	bool valid=key!=NULL;
	for ( size_t i=0;valid && i<request->FieldCount;++i ) {
		xhttpfield f=request->Fields[i];
		if ( XS_PEqual(f.Name,"Sec-WebSocket-Protocol") )
			valid=(!xrtStrBufView(&protocols).Size || XS_PADD(&protocols,", ")) &&
				xrtStrBufAppend(&protocols,f.Value);
	}
	config.Protocols=xrtStrBufView(&protocols);
	xwsupgrade result;
	valid=valid && xrtWsUpgradeResponseCheck(response,key->Value,&config,&result);
	xrtStrBufFree(&protocols);
	return valid;
}

/* A contiguous read-only view is valid until consume/read-more. Rebuild
 * the outgoing bytes in owned storage before calling either transport. */
static cbytes XS_PSnapshot(const xnetbuf* input, unsigned char* scratch, size_t n, bool writable)
{
	xnetspan span;
	if ( !n ) return scratch;
	if ( !writable && xrtNetBufFront(input,&span) && span.Size>=n ) return span.Data;
	return xrtNetBufPeek(input,0,scratch,n)==n ? scratch : NULL;
}

/* Decode only the current bounded snapshot. Compact consecutive payloads
 * in place before reframing, without waiting for another read or consuming
 * any part of a pipelined message. Extensions and trailers stay local. */
static int XS_PBody(XS_PWire src, xhttp1body* body, size_t window,
	XS_POutput* out, bool eof, bool* done)
{
	unsigned char bytes[XS_PROXY_WINDOW];
	const xnetbuf* input=XS_PInput(src);
	size_t avail=xrtNetBufSize(input), n=avail;
	/* A partial trailer is retained as a whole. A full receive window
	 * cannot grow, even when TLS has space for an extra record. */
	if ( window>sizeof(bytes) ) window=sizeof(bytes);
	if ( n>window ) n=window;
	if ( body->Mode==XHTTP1_BODY_FIXED && n>body->Remaining ) n=(size_t)body->Remaining;
	cbytes view=XS_PSnapshot(input,bytes,n,body->Mode==XHTTP1_BODY_CHUNKED);
	if ( !view ) return -1;
	size_t consumed=0, payload=0;
	do {
		xbytesview data;
		size_t used=0;
		xhttp1errorinfo err;
		xhttp1bodystatus status=xrtHttp1BodyRead(body,(xbytesview){view+consumed,n-consumed},
			eof && n==avail,&used,&data,&err);
		if ( status==XHTTP1_BODY_ERROR || used>n-consumed )
			return status==XHTTP1_BODY_ERROR && err.Code==XHTTP1_ERROR_BODY_TOO_LARGE ? -2 : -1;
		consumed+=used;
		if ( status==XHTTP1_BODY_FIELDS ) {
			/* Chunked requests already have pinned storage. Only an upstream
			 * response with actual trailers needs a table owned by PFinish.
			 * XRT leaves the full trailer block unconsumed for the retry. */
			if ( body->TrailerCapacity || !body->TrailerCount ||
			     body->TrailerCount>XS_HTTP_MAX_TRAILERS ) return -1;
			xhttpfield* fields=xrtMalloc(body->TrailerCount*sizeof(*fields));
			if ( !fields || !xrtHttp1BodyTrailers(body,fields,body->TrailerCount) ) {
				xrtFree(fields);
				return -1;
			}
			continue;
		}
		if ( status==XHTTP1_BODY_DATA && data.Size ) {
			if ( data.Size>consumed-payload ) return -1;
			if ( data.Data!=view+payload ) {
				if ( view!=bytes ) return -1;
				memmove(bytes+payload,data.Data,data.Size);
			}
			payload+=data.Size;
		}
		*done=status==XHTTP1_BODY_DONE || xrtHttp1BodyDone(body);
		if ( !used || status==XHTTP1_BODY_MORE ) break;
	} while ( consumed<n && !*done );
	bool chunk=body->Mode==XHTTP1_BODY_CHUNKED || body->Mode==XHTTP1_BODY_CLOSE;
	xstrbuf* b=&out->bytes;
	if ( payload ) {
		if ( chunk && !xrtStrBufAppendFormat(b,"%x\r\n",(unsigned)payload) ) return -1;
		if ( !xrtStrBufAppend(b,xrtStrViewN((const char*)view,payload)) ||
		     (chunk && !XS_PADD(b,"\r\n")) ) return -1;
	}
	if ( *done && chunk && !XS_PADD(b,"0\r\n\r\n") ) return -1;
	if ( !XS_PConsume(src,consumed) ) return -1;
	if ( consumed || *done ) return 1;
	return n==window || eof || !XS_PReadMore(src) ? -1 : 0;
}
#endif
