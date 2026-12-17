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

/* Connection options name additional hop-by-hop fields. Check all copies
 * before forwarding anything. Framing and authority cannot be nominated. */
static bool XS_PFields(xstrbuf* buf, const xhttp1head* h, bool request)
{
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
			     XS_PEqual(token,"Transfer-Encoding") ) return false;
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
		if ( request && (XS_PEqual(n,"Expect") || XS_PEqual(n,"Forwarded") || XS_PEqual(n,"X-Real-IP") ||
		     XS_PEqual(n,"Proxy") || xrtStrCaseStarts(n,XRT_STR_LITERAL("X-Forwarded-"))) ) continue;
		unsigned j=0;
		while ( j<count && !xrtHttpTokenEqual(n,remove[j]) ) ++j;
		if ( j<count ) continue;
		if ( !XS_PLine(buf,n,f.Value) ) return false;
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
	if ( !xrtStrBufAppend(b,h->Method) || !XS_PADD(b," ") || !xrtStrBufAppend(b,h->Target) ||
	     !XS_PADD(b," HTTP/1.1\r\n") || !XS_PFields(b,h,true) ||
	     !XS_PFraming(b,h,r->tPlan) ) return false;
	str ip=xrtNetAddrString(&remote);
	bool ok=ip && xrtStrBufAppendFormat(b,"X-Forwarded-For: %s\r\nX-Forwarded-Proto: %s\r\n\r\n",
		ip,r->tReg.pTls?"https":"http");
	xrtFree(ip);
	return ok;
}

static bool XS_PResponseHead(xstrbuf* b, xhttp1head* h, xhttp1bodyplan plan, bool close)
{
	return xrtStrBufAppendFormat(b,"HTTP/1.1 %u ",(unsigned)h->Status) &&
		xrtStrBufAppend(b,h->Reason) && XS_PADD(b,"\r\n") && XS_PFields(b,h,false) &&
		XS_PFraming(b,h,plan) && (!close || XS_PADD(b,"Connection: close\r\n")) && XS_PADD(b,"\r\n");
}

/* Decode and reframe one fragment at a time. Never pass through a chunk
 * extension, a trailer, or the pipelined message following the body. */
static int XS_PBody(XS_PWire src, xhttp1body* body, xhttp1bodyplan plan,
	XS_POutput* out, bool eof, bool* done)
{
	unsigned char bytes[XS_PROXY_WINDOW];
	const xnetbuf* input=XS_PInput(src);
	size_t avail=xrtNetBufSize(input), n=avail;
	if ( n>sizeof(bytes) ) n=sizeof(bytes);
	if ( n && xrtNetBufPeek(input,0,bytes,n)!=n ) return -1;
	xbytesview data;
	size_t consumed=0;
	xhttp1errorinfo err;
	xhttp1bodystatus status=xrtHttp1BodyRead(body,(xbytesview){bytes,n},eof && n==avail,
		&consumed,&data,&err);
	if ( status==XHTTP1_BODY_ERROR || status==XHTTP1_BODY_FIELDS || consumed>n )
		return status==XHTTP1_BODY_ERROR && err.Code==XHTTP1_ERROR_BODY_TOO_LARGE ? -2 : -1;
	bool chunk=plan.Mode==XHTTP1_BODY_CHUNKED || plan.Mode==XHTTP1_BODY_CLOSE;
	xstrbuf* b=&out->bytes;
	if ( status==XHTTP1_BODY_DATA && data.Size ) {
		if ( chunk && !xrtStrBufAppendFormat(b,"%x\r\n",(unsigned)data.Size) ) return -1;
		if ( !xrtStrBufAppend(b,xrtStrViewN((const char*)data.Data,data.Size)) ||
		     (chunk && !XS_PADD(b,"\r\n")) ) return -1;
	}
	*done=status==XHTTP1_BODY_DONE || xrtHttp1BodyDone(body);
	if ( *done && chunk && !XS_PADD(b,"0\r\n\r\n") ) return -1;
	if ( !XS_PConsume(src,consumed) ) return -1;
	if ( consumed || *done ) return 1;
	return n==sizeof(bytes) || eof || !XS_PReadMore(src) ? -1 : 0;
}
#endif
