#ifndef XS_PROXY_HTTP_BODY_H
#define XS_PROXY_HTTP_BODY_H

#include "../protocol/http_chunked.h"

typedef struct {
	xstrbuf bytes;
	size_t offset;
	XS_HttpTrailerScan trailer;
} XS_POutput;

#define XS_PADD(buf,s) xrtStrBufAppend(buf,XRT_STR_LITERAL(s))

static bool XS_PAppendUInt(xstrbuf* b, uint64 value, uint32 base)
{
	char text[21]; /* Decimal uint64 and its terminator. */
	size_t n;
	return xrtUIntWrite(value,base,text,sizeof(text),&n,0) && xrtStrBufAppend(b,xrtStrViewN(text,n));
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
	/* New trailer bytes advance the idle clock even though XRT keeps
	 * the block unconsumed. A wake with no new input must not renew it. */
	size_t seen=out->trailer.bytes;
	if ( seen && !eof && n<window && XS_HttpTrailerWaiting(&out->trailer,input,0,n,&body->Limits) ) {
		if ( n>seen ) return 1;
		return XS_PReadMore(src) ? 0 : -1;
	}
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
		if ( status==XHTTP1_BODY_MORE && consumed<n )
			XS_HttpRememberTrailer(&out->trailer,view+consumed,n-consumed);
		if ( !used || status==XHTTP1_BODY_MORE ) break;
	} while ( consumed<n && !*done );
	bool chunk=body->Mode==XHTTP1_BODY_CHUNKED || body->Mode==XHTTP1_BODY_CLOSE;
	xstrbuf* b=&out->bytes;
	if ( payload ) {
		if ( chunk && (!XS_PAppendUInt(b,payload,16) || !XS_PADD(b,"\r\n")) ) return -1;
		if ( !xrtStrBufAppend(b,xrtStrViewN((const char*)view,payload)) ||
		     (chunk && !XS_PADD(b,"\r\n")) ) return -1;
	}
	if ( *done && chunk && !XS_PADD(b,"0\r\n\r\n") ) return -1;
	if ( !XS_PConsume(src,consumed) ) return -1;
	if ( consumed || *done || (!eof && n<window && out->trailer.bytes>seen) ) return 1;
	return n==window || eof || !XS_PReadMore(src) ? -1 : 0;
}
#endif
