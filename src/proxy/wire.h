#ifndef XS_PROXY_WIRE_H
#define XS_PROXY_WIRE_H

#define XS_PROXY_WINDOW 16384u
#define XS_PROXY_BUFFER 131072u

/* Never borrow mutable input across a callback. A TLS write may accept only
 * a prefix. The caller owns the unaccepted suffix until a writable event. */
typedef struct {
	xnetstream* tcp;
	xtlsstream* tls;
} XS_PWire;

static const xnetbuf* XS_PInput(XS_PWire w)
{
	return w.tls ? xrtTlsStreamBuffer(w.tls) : xrtNetStreamBuffer(w.tcp);
}

static size_t XS_PPending(XS_PWire w)
{
	return w.tls ? xrtTlsStreamPending(w.tls) : xrtNetStreamPending(w.tcp);
}

static bool XS_PConsume(XS_PWire w, size_t n)
{
	return !n || (w.tls ? xrtTlsStreamConsume(w.tls,n) : xrtNetStreamConsume(w.tcp,n)==n);
}

static void XS_PAbort(XS_PWire w)
{
	if ( w.tls ) xrtTlsStreamAbort(w.tls);
	else xrtNetStreamAbort(w.tcp);
}

static void XS_PClose(XS_PWire w)
{
	if ( w.tls ) xrtTlsStreamClose(w.tls);
	else xrtNetStreamClose(w.tcp);
}

static bool XS_PRef(XS_PWire w)
{
	return w.tls ? xrtTlsStreamRef(w.tls)!=NULL : xrtNetStreamRef(w.tcp)!=NULL;
}

static void XS_PDrop(XS_PWire w)
{
	if ( w.tls ) xrtTlsStreamDestroy(w.tls);
	else xrtNetStreamDestroy(w.tcp);
}

/* Check capacity before copying input. Either side of a tunnel can wake
 * the pump while the opposite write queue is still above high water. */
static size_t XS_PSendSize(XS_PWire w, size_t n)
{
	if ( !n || XS_PPending(w)>=XS_PROXY_BUFFER/2 ) return 0;
	return n<XS_PROXY_WINDOW ? n : XS_PROXY_WINDOW;
}

/* n is the bounded prefix returned by XS_PSendSize on this worker. */
static int XS_PSend(XS_PWire w, const void* data, size_t n)
{
	if ( w.tls ) {
		size_t sent=0;
		xtlsresult rc=xrtTlsStreamSend(w.tls,data,n,&sent);
		return rc==XTLS_OK || rc==XTLS_AGAIN ? (int)sent : -1;
	}
	xnetresult rc=xrtNetStreamSend(w.tcp,data,n);
	return rc==XNET_RESULT_OK ? (int)n : (rc==XNET_RESULT_AGAIN ? 0 : -1);
}

/* Keep a partial TLS record readable only when its current prefix cannot
 * make progress. Backpressure deliberately withholds ReadMore. */
static bool XS_PReadMore(XS_PWire w)
{
	return !w.tls || !xrtNetBufSize(XS_PInput(w)) || xrtTlsStreamState(w.tls)!=XTLS_STREAM_OPEN ||
		xrtTlsStreamReadMore(w.tls);
}

/* Copy at most one bounded fragment. An empty input resumes its reader.
 * A blocked destination suspends TCP and withholds TLS plaintext credit. */
static int XS_PPipe(XS_PWire from,XS_PWire to,bool* paused)
{
	const xnetbuf* input=XS_PInput(from);
	size_t n=xrtNetBufSize(input);
	if ( !n ) {
		if ( *paused ) {
			*paused=false;
			if ( from.tcp && !xrtNetStreamResume(from.tcp) ) return -1;
		}
		return 0;
	}
	int wrote=0;
	n=XS_PSendSize(to,n);
	if ( n ) {
		unsigned char bytes[XS_PROXY_WINDOW];
		if ( xrtNetBufPeek(input,0,bytes,n)!=n ) return -1;
		wrote=XS_PSend(to,bytes,n);
	}
	if ( !wrote && !*paused ) {
		*paused=true;
		if ( from.tcp ) xrtNetStreamPause(from.tcp);
	}
	if ( wrote>0 && !XS_PConsume(from,(size_t)wrote) ) return -1;
	return wrote;
}

#endif
