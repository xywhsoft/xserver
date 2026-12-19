#ifndef XS_PROXY_RESPONSE_HEAD_H
#define XS_PROXY_RESPONSE_HEAD_H

#define XS_PROXY_HEAD 32768u

/* Offsets into the unconsumed response. Never retain a pointer between reads. */
typedef struct {
	uint32 checked, line;
} XS_PHeadScan;

/* Try the first block directly, even if later blocks contain body data.
 * On small increments inspect only the new suffix. Leave final validation,
 * including invalid line endings and length errors, to xrt. */
static xhttp1status XS_PParseHead(const xnetbuf* input, size_t n, XS_PHeadScan* scan,
	unsigned char* scratch, xhttp1head* head)
{
	xnetspan front;
	if ( !n || n>XS_PROXY_HEAD || scan->checked>n || !xrtNetBufFront(input,&front) ) return XHTTP1_ERROR;
	if ( front.Size>n ) front.Size=n;
	xhttp1limits limits;
	xhttp1errorinfo err;
	xrtHttp1LimitsInit(&limits);
	limits.MaxHead=XS_PROXY_HEAD;
	/* When the input doubles, skip the extra scan. The old prefix is
	 * no larger than the new data passed to the parser. */
	if ( n>=2*scan->checked ) {
		xbytesview first={front.Data,front.Size};
		if ( scan->checked && n>front.Size ) {
			if ( xrtNetBufPeek(input,0,scratch,n)!=n ) return XHTTP1_ERROR;
			first=(xbytesview){scratch,n};
		}
		xhttp1status status=xrtHttp1ResponseParse(first,head,&limits,&err);
		if ( status!=XHTTP1_MORE ) return status;
		/* Remember the unfinished line, retaining a trailing CR for the
		 * next read. A complete line has already passed xrt's limits. */
		size_t end=first.Size;
		if ( end && first.Data[end-1]=='\r' ) --end;
		scan->checked=end;
		while ( end && first.Data[end-1]!='\n' ) --end;
		scan->line=end;
	}
	size_t start=scan->checked;
	if ( start==n ) return XHTTP1_MORE;
	cbytes view=front.Data;
	if ( n>front.Size ) {
		if ( xrtNetBufPeek(input,start,scratch+start,n-start)!=n-start ) return XHTTP1_ERROR;
		view=scratch;
	}
	size_t i=start, line=scan->line;
	while ( i<n ) {
		if ( view[i]=='\r' ) {
			if ( i+1==n ) break;
			if ( view[i+1]!='\n' || i==line ) goto parse;
			i+=2;
			line=i;
		} else {
			if ( view[i]=='\n' || i-line>=(line ? limits.MaxFieldLine : limits.MaxStartLine) ) goto parse;
			++i;
		}
	}
	scan->checked=i;
	scan->line=line;
	return XHTTP1_MORE;

parse:
	if ( view==scratch && xrtNetBufPeek(input,0,scratch,start)!=start ) return XHTTP1_ERROR;
	xbytesview full={view,n};
	return xrtHttp1ResponseParse(full,head,&limits,&err);
}

#endif
