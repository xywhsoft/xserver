/* Build/run through test_native_boundaries.py; no running XS instance is used. */
#define XRT_MODULE_ALL
#define XRT_IMPLEMENTATION
#include "lib/xrt.h"
#define XS_USE_XACME
#define XACME_MODULE_ALL
#include "src/core/config.h"
#include "src/core/appnode.h"
#include "src/proxy/backend.h"
#include "src/proxy/returns.h"
/* Capture generation records before the CRT can split them across writes. */
static size_t generation_write(const void*, size_t, size_t, FILE*);
#define fwrite generation_write
#include "src/runtime/generation.h"
#undef fwrite

/* Count sweep attempts and optionally let the next HTTP request win the race. */
static unsigned registryCas;
static bool takeNextRequest;
static bool registry_compare(xatomic32* state, uint32* expected, uint32 value,
	xmemoryorder success, xmemoryorder failure)
{
	++registryCas;
	if ( takeNextRequest ) xrtAtomic32Store(state, 0, XMEMORY_RELEASE);
	return xrtAtomic32CompareExchange(state, expected, value, success, failure);
}

/* Opaque transport tokens are never dereferenced. Count failed retain attempts. */
static unsigned sweepTcpRefs, sweepTlsRefs;
static bool sweepDraining;
#define xrtNetStreamRef(s) (++sweepTcpRefs, (xnetstream*)NULL)
#define xrtTlsStreamRef(s) (++sweepTlsRefs, (xtlsstream*)NULL)
#define xrtNetStreamState(s) (sweepDraining ? XNET_STREAM_CLOSING : XNET_STREAM_OPEN)
#define xrtTlsStreamState(s) (sweepDraining ? XTLS_STREAM_CLOSING : XTLS_STREAM_OPEN)
static uint64 registryNow;
#define XS_IdleNow() registryNow
#define xrtAtomic32CompareExchange registry_compare
#include "src/runtime/registry.h"
#undef xrtAtomic32CompareExchange
#undef XS_IdleNow
#undef xrtNetStreamRef
#undef xrtTlsStreamRef
#undef xrtNetStreamState
#undef xrtTlsStreamState
#define XS_VFS_IMPLEMENTATION
#include "src/core/xs_vfs.h"
#define XS_PACK_IMPLEMENTATION
#include "src/core/xs_pack.h"
#include <assert.h>

/* An opposite-direction wake must not copy blocked data again. Use real
 * segmented input, count peeks, and model short writes at the TLS boundary. */
static xnetbuf pipeInput;
static size_t pipePending, pipePeeked, pipeSent;
static unsigned pipePauses, pipeResumes;
#define xrtNetStreamBuffer(s) (&pipeInput)
#define xrtNetStreamPending(s) pipePending
#define xrtTlsStreamPending(s) pipePending
#define xrtNetStreamPause(s) ((void)++pipePauses)
#define xrtNetStreamResume(s) (++pipeResumes, true)
#define xrtNetStreamConsume(s,n) xrtNetBufConsume(&pipeInput,n)
#define xrtNetBufPeek(b,i,p,n) (pipePeeked+=(n),xrtNetBufPeek(b,i,p,n))
#define xrtNetStreamSend(s,p,n) (pipeSent+=(n), XNET_RESULT_OK)
#define xrtTlsStreamSend(s,p,n,used) (*(used)=(n)/2, pipeSent+=*(used), XTLS_AGAIN)
#include "src/proxy/wire.h"
#undef xrtTlsStreamSend
#undef xrtNetStreamSend
#undef xrtNetBufPeek
#undef xrtNetStreamConsume
#undef xrtNetStreamResume
#undef xrtNetStreamPause
#undef xrtTlsStreamPending
#undef xrtNetStreamPending
#undef xrtNetStreamBuffer

static void check_proxy_pipe(void)
{
	static unsigned char payload[XS_PROXY_WINDOW+1];
	XS_PWire tcp = {.tcp=(xnetstream*)&pipeInput};
	XS_PWire tls = {.tls=(xtlsstream*)&pipeInput};
	bool paused = false;
	assert(xrtNetBufInit(&pipeInput, NULL));
	assert(xrtNetBufAppendBorrow(&pipeInput, payload, 1));
	assert(xrtNetBufAppendBorrow(&pipeInput, payload+1, XS_PROXY_WINDOW));
	pipePending = XS_PROXY_BUFFER/2;
	assert(XS_PPipe(tcp, tcp, &paused) == 0 && paused);
	assert(XS_PPipe(tcp, tls, &paused) == 0 && paused);
	assert(pipePauses == 1 && pipePeeked == 0 && pipeSent == 0);
	assert(xrtNetBufSize(&pipeInput) == sizeof(payload));

	--pipePending;
	assert(XS_PPipe(tcp, tls, &paused) == XS_PROXY_WINDOW/2);
	assert(pipePeeked == XS_PROXY_WINDOW && pipeSent == XS_PROXY_WINDOW/2);
	assert(xrtNetBufSize(&pipeInput) == sizeof(payload)-pipeSent);
	assert(XS_PPipe(tcp, tcp, &paused) == XS_PROXY_WINDOW/2+1);
	assert(pipeSent == sizeof(payload) && !xrtNetBufSize(&pipeInput));
	assert(XS_PPipe(tcp, tcp, &paused) == 0 && !paused && pipeResumes == 1);
	xrtNetBufClear(&pipeInput);
	puts("PASS blocked proxy pipe skips peeks, then resumes after partial TLS and TCP writes");
}

static unsigned generationWrites;
static char generationLine[2048];

static size_t generation_write(const void* data, size_t size, size_t n, FILE* file)
{
	assert(file == stdout && size == 1 && n && n < sizeof(generationLine));
	assert(((const char*)data)[n - 1] == '\n');
	memcpy(generationLine, data, n);
	generationLine[n] = 0;
	++generationWrites;
	return n;
}

static void check_generation_log(void)
{
	XS_ServerInfo server = {0};
	XS_ServerGeneration gen = {0};
	gen.pServer = &server;
	gen.iCookie = 12345678901ULL;
	server.Name = "edge";
	XS_GenerationLog(&gen, false);
	assert(generationWrites == 1 && !strcmp(generationLine,
		"[xs] generation quiesced: server 'edge' cookie=12345678901 activities=0\n"));

	char name[1025];
	memset(name, 's', sizeof(name) - 1);
	name[sizeof(name) - 1] = 0;
	server.Name = name;
	xrtAtomic32Store(&gen.tConnections, 17, XMEMORY_RELAXED);
	XS_GenerationLog(&gen, true);
	assert(generationWrites == 2 && strstr(generationLine, name));
	assert(strstr(generationLine, "' (connections=17) cookie=12345678901\n"));

	assert(xrtMemDebugFailAfter(0));
	XS_GenerationLog(&gen, true);
	assert(xrtMemDebugFailTriggered());
	xrtMemDebugFailClear();
	xrtClearError();
	assert(generationWrites == 3 && !strcmp(generationLine,
		"[xs] generation finalized: server '?' (connections=17) cookie=12345678901\n"));
	puts("PASS one write per generation record, long names and allocation failure");
}

static size_t headPullup, headFindFrom;
#define xrtNetBufPullup(buf, n, span) (headPullup += (n), xrtNetBufPullup(buf, n, span))
#define xrtNetBufFind(buf, byte, off) (headFindFrom = (off), xrtNetBufFind(buf, byte, off))
#include "src/protocol/http_head.h"
#undef xrtNetBufFind
#undef xrtNetBufPullup

#include "src/protocol/http_static.h"

/* Both a retired host and a rejected candidate must release the entire config. */
static void check_static_options(void)
{
	char pages[4096] = "{\"error_pages\":{";
	size_t used = strlen(pages);
	for ( int code = 400; code < 599; ++code )
		used += snprintf(pages + used, sizeof(pages) - used, "\"%d\":\"a\",", code);
	char invalid[sizeof(pages)];
	memcpy(invalid, pages, used);
	strcpy(pages + used, "\"599\":\"b\"}}");
	strcpy(invalid + used, "\"600\":\"b\"}}");
	const struct { const char* json; const char* error; unsigned fields; } cases[] = {
		{"{\"headers\":{\"X-One\":\"a\",\"X-Two\":\"\"},\"error_pages\":{\"404\":\"a.html\"}}", NULL, 2},
		{"{\"headers\":{},\"error_pages\":{}}", NULL, 0},
		{"{\"error_pages\":{\"404\":\"a\",\"600\":\"b\"}}", "static.error_pages", 0},
		{"{\"error_pages\":{\"404\":\"a\"},\"headers\":{\"X-One\":\"a\",\"Connection\":\"b\"}}", "static.headers", 0},
		{"{\"headers\":{\"X-One\":42}}", "static.headers", 0},
		{pages, NULL, 0},
		{invalid, "static.error_pages", 0},
	};
	for ( size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i ) {
		xmemdebugsnapshot before, after;
		char err[256] = {0};
		xrtClearError();
		xrtMemDebugSnapshot(&before);
		xvalue* config = xrtJsonParse(xrtStrView(cases[i].json));
		XS_HttpHostHdrs* site = xrtCalloc(1, sizeof(*site));
		assert(config && site);
		site->sPackRoot = xrtStrDup("wwwroot/docs");
		assert(site->sPackRoot);
		bool ok = XS_HttpStaticOptions(site, "test", config, err, sizeof(err));
		assert(ok == (cases[i].error == NULL));
		assert(site->iCount == cases[i].fields);
		if ( !ok ) assert(strstr(err, cases[i].error));
		if ( site->iCount ) {
			assert(xrtStrEqual(site->arrFields[0].Name, XRT_STR_LITERAL("X-One")));
			assert(xrtStrEqual(site->arrFields[0].Value, XRT_STR_LITERAL("a")));
			assert(xrtStrEqual(site->arrFields[1].Name, XRT_STR_LITERAL("X-Two")));
			assert(!site->arrFields[1].Value.Size);
		}
		XS_HttpHdrCacheDiscard(site);
		xrtValueRelease(config);
		xrtClearError();
		xrtMemDebugSnapshot(&after);
		assert(after.LiveCount == before.LiveCount && after.LiveBytes == before.LiveBytes);
		assert(!after.InvalidFreeCount && !after.DoubleFreeCount);
	}
	puts("PASS static header and error page lifetime on success and rollback");
}

/* Force separate blocks independent of TCP coalescing. Every split must
 * produce the same borrowed head, leaving the following request intact. */
static void check_head_probe(void)
{
	static const char wire[] = "GET /text HTTP/1.1\r\nHost: localhost\r\nX-Pad: abcdefghijklmnop\r\n\r\n";
	static const char next[] = "GET /next HTTP/1.1\r\nHost: localhost\r\n\r\n";
	size_t n = sizeof(wire) - 1;
	xhttp1limits limits;
	xhttp1head head;
	xhttpfield fields[4];
	xhttp1errorinfo err;
	xnetbuf buf;
	xnetspan span;
	xrtHttp1LimitsInit(&limits);
	for ( size_t split = 0; split <= n; ++split ) {
		assert(xrtNetBufInit(&buf, NULL));
		if ( split ) assert(xrtNetBufAppendBorrow(&buf, wire, split));
		if ( split < n ) assert(xrtNetBufAppendBorrow(&buf, wire + split, n - split));
		assert(xrtNetBufAppendBorrow(&buf, next, sizeof(next) - 1));
		xrtHttp1HeadInit(&head, fields, 4);
		headPullup = 0;
		assert(XS_HttpParseHead(&buf, NULL, xrtNetBufSize(&buf), 0, &head, &limits, &err, &span) == XHTTP1_READY);
		assert(headPullup == (split && split < n ? n : 0));
		assert(span.Size >= n && !memcmp(span.Data, wire, n));
		assert(head.Bytes == n && head.FieldCount == 2 && head.Target.Size == 5);
		assert(!memcmp(head.Target.Data, "/text", 5));
		assert(xrtNetBufConsume(&buf, n) == n && xrtNetBufSize(&buf) == sizeof(next) - 1);
		xrtHttp1HeadInit(&head, fields, 4);
		assert(XS_HttpParseHead(&buf, NULL, xrtNetBufSize(&buf), 0, &head, &limits, &err, &span) == XHTTP1_READY);
		assert(head.Target.Size == 5 && !memcmp(head.Target.Data, "/next", 5));
		assert(span.Size >= head.Bytes && !memcmp(span.Data, next, head.Bytes));
		xrtNetBufClear(&buf);
	}

	/* With a following request the total can exceed MaxHead. The xrt
	 * fallback pulls up this split head, replacing the old front block. */
	limits.MaxHead = n;
	assert(xrtNetBufInit(&buf, NULL));
	assert(xrtNetBufAppend(&buf, wire, 1));
	assert(xrtNetBufAppendBorrow(&buf, wire + 1, n - 1));
	assert(xrtNetBufAppendBorrow(&buf, next, sizeof(next) - 1));
	xrtHttp1HeadInit(&head, fields, 4);
	assert(XS_HttpParseHead(&buf, NULL, xrtNetBufSize(&buf), 0, &head, &limits, &err, &span) == XHTTP1_READY);
	assert(span.Size >= n && !memcmp(span.Data, wire, n));
	assert(head.Method.Data == (const char*)span.Data);
	xrtNetBufClear(&buf);

	/* Only newly arrived line endings can complete a retained multi-block head. */
	assert(xrtNetBufInit(&buf, NULL));
	headPullup = 0;
	for ( size_t i = 0; i < n; ++i ) {
		assert(xrtNetBufAppendBorrow(&buf, wire + i, 1));
		xrtHttp1HeadInit(&head, fields, 4);
		headFindFrom = 0;
		xhttp1status status = XS_HttpParseHead(&buf, NULL, i + 1, i, &head, &limits, &err, &span);
		assert(status == (i + 1 == n ? XHTTP1_READY : XHTTP1_MORE));
		if ( i >= 3 ) assert(headFindFrom == i);
		assert(headPullup == (i + 1 == n ? n : 0));
	}
	assert(head.Bytes == n && head.FieldCount == 2);
	xrtNetBufClear(&buf);
	puts("PASS contiguous and fragmented request heads, incremental resume and pipeline isolation");
}

/* Test real network blocks. Count bytes passed to the copying and parsing
 * APIs, including repeat wakes with no new input. */
static size_t responseCopied, responseParsed;
#define xrtNetBufPeek(b,i,p,n) (responseCopied+=(n),xrtNetBufPeek(b,i,p,n))
#define xrtHttp1ResponseParse(v,h,l,e) (responseParsed+=(v).Size,xrtHttp1ResponseParse(v,h,l,e))
#include "src/proxy/response_head.h"
#undef xrtHttp1ResponseParse
#undef xrtNetBufPeek

static void check_response_head(void)
{
	static const char response[] = "HTTP/1.1 200 OK\r\nX-Test: example\r\nContent-Length: 4\r\n\r\n";
	static const char body[] = "body";
	unsigned char scratch[XS_PROXY_HEAD];
	xhttp1head head;
	xhttpfield fields[4];
	xnetbuf buf;
	size_t n = sizeof(response)-1;
	for ( size_t split=1;split<=n;++split ) {
		XS_PHeadScan scan = {0};
		assert(xrtNetBufInit(&buf,NULL));
		assert(xrtNetBufAppendBorrow(&buf,response,split));
		if ( split<n ) assert(xrtNetBufAppendBorrow(&buf,response+split,n-split));
		assert(xrtNetBufAppendBorrow(&buf,body,4));
		xrtHttp1HeadInit(&head,fields,4);
		responseCopied=0;
		assert(XS_PParseHead(&buf,n+4,&scan,scratch,&head)==XHTTP1_READY);
		assert(head.Status==200 && head.Bytes==n && head.FieldCount==2);
		assert(head.Fields[0].Value.Size==7 && !memcmp(head.Fields[0].Value.Data,"example",7));
		if ( split==n ) assert(!responseCopied);
		assert(xrtNetBufConsume(&buf,n)==n && xrtNetBufSize(&buf)==4);
		xrtNetBufClear(&buf);
	}

	/* A bad line can be rejected before the final empty line. The
	 * incremental path must surface it on the same byte as xrt. */
	static const char partial[] = "HTTP/1.1 200 OK\r\nX-Partial: abcdefghijklmnopqrstuvwxyz";
	for ( int i=0;i<2;++i ) {
		XS_PHeadScan cursor = {0};
		assert(xrtNetBufInit(&buf,NULL));
		assert(xrtNetBufAppendBorrow(&buf,partial,sizeof(partial)-1));
		xrtHttp1HeadInit(&head,fields,4);
		assert(XS_PParseHead(&buf,xrtNetBufSize(&buf),&cursor,scratch,&head)==XHTTP1_MORE);
		assert(xrtNetBufAppendBorrow(&buf,i ? "\rX" : "\n",i ? 2 : 1));
		assert(XS_PParseHead(&buf,xrtNetBufSize(&buf),&cursor,scratch,&head)==XHTTP1_ERROR);
		xrtNetBufClear(&buf);
	}

	/* Long fields arriving in many small segments must not be reprocessed
	 * in full for every segment or opposite-direction wake. */
	static const char prefix[] = "HTTP/1.1 204 No Content\r\nX-Pad: ";
	unsigned char wire[8192];
	memcpy(wire,prefix,sizeof(prefix)-1);
	memset(wire+sizeof(prefix)-1,'a',sizeof(wire)-sizeof(prefix)-3);
	memcpy(wire+sizeof(wire)-4,"\r\n\r\n",4);
	assert(xrtNetBufInit(&buf,NULL));
	XS_PHeadScan scan = {0};
	responseCopied=responseParsed=0;
	for ( size_t off=0;off<sizeof(wire);off+=64 ) {
		assert(xrtNetBufAppendBorrow(&buf,wire+off,64));
		size_t size=off+64;
		xrtHttp1HeadInit(&head,fields,4);
		xhttp1status status=XS_PParseHead(&buf,size,&scan,scratch,&head);
		if ( size==sizeof(wire) ) {
			assert(status==XHTTP1_READY && head.Status==204 && head.Bytes==size);
		} else {
			assert(status==XHTTP1_MORE);
			assert(XS_PParseHead(&buf,size,&scan,scratch,&head)==XHTTP1_MORE);
		}
	}
	assert(responseCopied<=2*sizeof(wire) && responseParsed<=2*sizeof(wire));
	xrtNetBufClear(&buf);
	puts("PASS proxy response heads borrow contiguous input and skip repeated partial prefixes");
}

static size_t chunkCopied, chunkParsed;

static xhttp1bodystatus chunk_read(xhttp1body* body, xbytesview input, bool eof,
	size_t* used, xbytesview* data, xhttp1errorinfo* error)
{
	chunkParsed += input.Size;
	return xrtHttp1BodyRead(body, input, eof, used, data, error);
}

static size_t chunk_peek(const xnetbuf* buf, size_t start, void* out, size_t n)
{
	chunkCopied += n;
	return xrtNetBufPeek(buf, start, out, n);
}

#define xrtNetBufPeek chunk_peek
#define xrtHttp1BodyRead chunk_read
#define XS_HTTP_MAX_TRAILERS 8
#include "src/proxy/http_body.h"
#undef XS_HTTP_MAX_TRAILERS
#undef xrtHttp1BodyRead
#undef xrtNetBufPeek

/* Split the same request at every byte. The next request may already fill
 * the receive buffer, but probing must neither consume it nor copy it all. */
static void check_chunked_probe(void)
{
	static const char wire[] = "1;part=1\r\na\r\n2\r\nbc\r\n0\r\nX-T: end\r\n\r\n";
	static const char next[16384] = "GET /next HTTP/1.1\r\nHost: localhost\r\nX-Pad: ";
	size_t n = sizeof(wire) - 1;
	xhttp1bodyplan plan = {0};
	plan.Mode = XHTTP1_BODY_CHUNKED;
	xhttpfield fields[8];
	xhttp1body body;
	xnetbuf buf;
	for ( size_t split = 0; split <= n; ++split ) {
		assert(xrtNetBufInit(&buf, NULL));
		if ( split ) assert(xrtNetBufAppendBorrow(&buf, wire, split));
		if ( split < n ) assert(xrtNetBufAppendBorrow(&buf, wire + split, n - split));
		assert(xrtNetBufAppendBorrow(&buf, next, sizeof(next)));
		size_t total = xrtNetBufSize(&buf);
		assert(xrtHttp1BodyInit(&body, &plan, fields, 8, NULL));
		chunkCopied = 0;
		assert(XS_HttpProbeChunked(&buf, &body, total, total, NULL) == 1);
		assert(chunkCopied <= 256);
		assert(body.WireBytes == n && body.Received == 3 && body.TrailerCount == 1);
		assert(xrtNetBufSize(&buf) == n + sizeof(next));

		/* Resume a partial reader and enforce the wire limit at the last LF. */
		assert(xrtHttp1BodyInit(&body, &plan, fields, 8, NULL));
		if ( split < n ) assert(XS_HttpProbeChunked(&buf, &body, split, n, NULL) == 0);
		assert(XS_HttpProbeChunked(&buf, &body, total, n, NULL) == 1 && body.WireBytes == n);
		assert(xrtHttp1BodyInit(&body, &plan, fields, 8, NULL));
		assert(XS_HttpProbeChunked(&buf, &body, total, n - 1, NULL) == 413);
		xrtNetBufClear(&buf);
	}

	/* A body split into more spans than the table can hold. */
	assert(xrtNetBufInit(&buf, NULL));
	for ( size_t i = 0; i < n; ++i ) assert(xrtNetBufAppendBorrow(&buf, wire + i, 1));
	assert(xrtNetBufAppendBorrow(&buf, next, sizeof(next)));
	assert(xrtHttp1BodyInit(&body, &plan, fields, 8, NULL));
	chunkCopied = 0;
	assert(XS_HttpProbeChunked(&buf, &body, n + sizeof(next), SIZE_MAX, NULL) == 1);
	assert(chunkCopied <= 256);
	assert(body.WireBytes == n && body.Received == 3 && body.TrailerCount == 1);
	xrtNetBufClear(&buf);

	/* Many spans and a trailer larger than the short retry window. */
	char large[1024];
	memset(large, 'm', sizeof(large));
	memcpy(large, "0\r\nX-Big: ", 10);
	memcpy(large + sizeof(large) - 4, "\r\n\r\n", 4);
	assert(xrtNetBufInit(&buf, NULL));
	for ( size_t i = 0; i < sizeof(large); i += 32 )
		assert(xrtNetBufAppendBorrow(&buf, large + i, 32));
	assert(xrtHttp1BodyInit(&body, &plan, fields, 8, NULL));
	assert(XS_HttpProbeChunked(&buf, &body, sizeof(large), sizeof(large), NULL) == 1);
	assert(body.WireBytes == sizeof(large) && body.TrailerCount == 1);
	xrtNetBufClear(&buf);
	puts("PASS chunked probe copy bounds, split trailers, resume and exact wire limits");
}

/* The same split field is read by the buffered request probe, the
 * streaming upload and the response reader (with lazy trailer storage). */
static void check_trailer_progress(void)
{
	static const char prefix[] = "2\r\nok\r\n0\r\n";
	unsigned char tail[8192];
	memset(tail, 'a', sizeof(tail));
	memcpy(tail, "X-End: ", 7);
	memcpy(tail + sizeof(tail) - 4, "\r\n\r\n", 4);
	xhttp1bodyplan plan = {.Mode=XHTTP1_BODY_CHUNKED};
	xhttpfield fields[8];
	xhttp1body body;
	XS_PWire wire = {.tcp=(xnetstream*)&pipeInput};
	for ( int mode = 0; mode < 3; ++mode ) {
		XS_HttpTrailerScan scan = {0};
		XS_POutput out = {0};
		bool done = false;
		xrtStrBufInit(&out.bytes);
		assert(xrtHttp1BodyInit(&body, &plan, mode == 2 ? NULL : fields, mode == 2 ? 0 : 8, NULL));
		assert(xrtNetBufInit(&pipeInput, NULL));
		assert(xrtNetBufAppendBorrow(&pipeInput, prefix, sizeof(prefix)-1));
		chunkCopied = chunkParsed = 0;
		for ( size_t pos = 0; pos < sizeof(tail); pos += 32 ) {
			bool last = pos + 32 == sizeof(tail);
			assert(xrtNetBufAppendBorrow(&pipeInput, tail+pos, 32));
			if ( last ) assert(xrtNetBufAppendBorrow(&pipeInput, "NEXT", 4));
			size_t n = xrtNetBufSize(&pipeInput);
			if ( !mode ) {
				assert(XS_HttpProbeChunked(&pipeInput, &body, n, SIZE_MAX, &scan) == (int)last);
			} else {
				assert(XS_PBody(wire, &body, XS_PROXY_WINDOW, &out, false, &done) == 1);
				assert(done == last);
			}
			if ( !last ) {
				/* A writable event can wake the reader before the next byte. */
				size_t copied = chunkCopied, parsed = chunkParsed;
				if ( !mode ) assert(!XS_HttpProbeChunked(&pipeInput, &body, n, SIZE_MAX, &scan));
				else assert(XS_PBody(wire, &body, XS_PROXY_WINDOW, &out, false, &done) == 0);
				assert(chunkCopied == copied && chunkParsed == parsed);
			}
		}
		assert(body.Received == 2 && body.TrailerCount == 1);
		assert(body.WireBytes == sizeof(prefix)-1 + sizeof(tail));
		assert(chunkCopied <= 8*sizeof(tail) && chunkParsed <= 8*sizeof(tail));
		if ( mode ) {
			xstrview reply = xrtStrBufView(&out.bytes);
			assert(reply.Size == 12 && !memcmp(reply.Data, "2\r\nok\r\n0\r\n\r\n", 12));
			assert(xrtNetBufSize(&pipeInput) == 4);
		}
		if ( mode == 2 ) xrtFree(body.Trailers);
		xrtStrBufFree(&out.bytes);
		xrtNetBufClear(&pipeInput);
	}

	/* A cached prefix cannot defer a syntax error, line overflow, end of
	 * input or a full receive window, even with no new bytes on EOF. */
	for ( unsigned i = 0; i < 5; ++i ) {
		XS_POutput out = {0};
		bool done = false;
		xrtStrBufInit(&out.bytes);
		assert(xrtHttp1BodyInit(&body, &plan, fields, 8, NULL));
		assert(xrtNetBufInit(&pipeInput, NULL));
		assert(xrtNetBufAppendBorrow(&pipeInput, "0\r\nX: x", 7));
		assert(XS_PBody(wire, &body, 32, &out, false, &done) == 1);
		if ( i == 0 ) {
			assert(xrtNetBufAppendBorrow(&pipeInput, "\r", 1));
			assert(XS_PBody(wire, &body, 32, &out, false, &done) == 1);
		}
		if ( i == 2 ) body.Limits.MaxTrailerLine = 4;
		if ( i != 3 ) assert(xrtNetBufAppendBorrow(&pipeInput, i == 1 ? "\n" : "x", 1));
		assert(XS_PBody(wire, &body, i == 4 ? 5 : 32, &out, i == 3, &done) == -1);
		xrtStrBufFree(&out.bytes);
		xrtNetBufClear(&pipeInput);
	}
	puts("PASS incremental request/response trailers, idle wakes, validation and pipeline bounds");
}

const char* xsAppPath(void) {
#ifdef _WIN32
	return "D:/xs-test";
#else
	return "/xs-test";
#endif
}
bool g_XS_VfsDisabled = false;

#include "src/core/async_log.h"

static unsigned logLines, logWrites;

static void check_log_output(const char* data, size_t n)
{
	static const char warning[] = "[xs] log backlog dropped=2\n";
	if ( !logWrites++ ) {
		assert(n == sizeof(warning)-1 && !memcmp(data, warning, n));
		return;
	}
	assert(n && n <= 4*XS_LOG_BYTES);
	while ( n ) {
		size_t size = logLines % 2 ? XS_LOG_BYTES-1 : 23;
		assert(n >= size && data[size-1] == '\n');
		for ( size_t i=0; i<size-1; ++i ) assert(data[i] == 'a' + logLines%26);
		data += size;
		n -= size;
		++logLines;
	}
}

/* Preload a wrapped ring to exercise both output modes without timing assumptions. */
static void check_log_queue(bool batch)
{
	static XS_LogQueue q;
	char line[XS_LOG_BYTES];
	logLines = logWrites = 0;
	q.head = XS_LOG_SLOTS-1;
	q.lock = xrtMutexCreate();
	q.ready = xrtCondCreate();
	assert(q.lock && q.ready);
	q.output = check_log_output;
	q.batch = batch;
	q.stop = true;
	for ( unsigned i=0; i<XS_LOG_SLOTS; ++i ) {
		size_t n = i % 2 ? XS_LOG_BYTES-1 : 23;
		memset(line, 'a' + i%26, n-1);
		line[n-1] = '\n';
		XS_LogPush(&q, line, n);
	}
	XS_LogPush(&q, line, 23);
	XS_LogPush(&q, line, 23);
	XS_LogWriter(&q);
	assert(!q.count && !q.dropped && logLines == XS_LOG_SLOTS);
	assert(batch ? logWrites < logLines : logWrites == logLines + 1);
	XS_LogStop(&q);
}

/* Exercise the production guard with a synthetic mailbox and explicit times.
 * Capture incident reasons without writing dumps, starting a child or sleeping. */
#define XS_AppPath xsAppPath
#include "src/guard/config.h"
#undef XS_AppPath
#include "src/guard/channel.h"
#include "src/guard/probe.h"
#include <signal.h>
#ifdef _WIN32
#include "src/core/win_dump.h"
#define XS_ConsoleProc NULL
#endif
#define XS_BUILD_COMMIT "native-test"
#define XS_SignalProc SIG_DFL
volatile sig_atomic_t g_XS_Stop;
#include "src/guard/diagnostics.h"
static unsigned guardCaptures;
static const char* guardReason;
#define XS_GIncident(g,reason,...) ((void)(++guardCaptures, guardReason = (reason)))
#define XS_GLog(...) ((void)0)
#include "src/guard/supervisor.h"
#undef XS_GIncident
#undef XS_GLog
#undef XS_SignalProc
#undef XS_BUILD_COMMIT
#ifdef _WIN32
#undef XS_ConsoleProc
#endif

static XS_GSupervisor guard;
static XS_GShared mailbox;

static void reset_guard(void)
{
	memset(&guard, 0, sizeof(guard));
	memset(&mailbox, 0, sizeof(mailbox));
	memset(&g_GuardPlan, 0, sizeof(g_GuardPlan));
	guard.channel.data = &mailbox;
	mailbox.workers = 2;
	g_GuardPlan.warn = 100;
	g_GuardPlan.capture = 200;
	g_GuardPlan.restartAfter = g_GuardPlan.progressGrace = 400;
	g_GuardPlan.single = g_GuardPlan.all = G_RESTART;
	guardCaptures = 0;
	guardReason = NULL;
}

static void check_guard_heartbeats(void)
{
	XS_GWorker* w = &mailbox.worker[0];
	/* The supervisor misses the healthy interval between two stalls. One
	 * replacement invalidates group evidence even if the other post is old. */
	enum { MAIN_TICK, SINGLE, ALL_WORKERS, WARN_AGAIN };
	const char* reasons[] = {"main_stall", "worker_stall", "all_workers_stalled", "worker_stall"};
	for ( int mode = MAIN_TICK; mode <= WARN_AGAIN; ++mode ) {
		reset_guard();
		if ( mode == MAIN_TICK ) mailbox.mainTick = 100;
		else w->posted = 100;
		if ( mode == ALL_WORKERS ) mailbox.worker[1].posted = 100;
		assert(!XS_GCheckRunning(&guard, 310));
		assert(guardCaptures == 1 && !strcmp(guardReason, reasons[mode]));
		if ( mode == MAIN_TICK ) mailbox.mainTick = 350;
		else {
			w->ack = 100;
			w->posted = 350;
		}
		if ( mode == WARN_AGAIN ) {
			assert(!XS_GCheckRunning(&guard, 460));
			assert(guardCaptures == 1);
		}
		assert(!XS_GCheckRunning(&guard, 760));
		assert(guardCaptures == 2 && !strcmp(guardReason, reasons[mode]));
		assert(XS_GCheckRunning(&guard, 790));
		assert(guardCaptures == 2);
	}

	/* A callback can exit just before the worker consumes the post. Its
	 * progress still counts, but only up to the absolute grace deadline. */
	reset_guard();
	w->entered = 90;
	w->posted = 100;
	w->script = 1;
	assert(!XS_GCheckRunning(&guard, 310) && guardCaptures == 1);
	w->progressAt = 495;
	w->script = 0;
	assert(!XS_GCheckRunning(&guard, 510));
	assert(!XS_GCheckRunning(&guard, 889));
	assert(XS_GCheckRunning(&guard, 890));
	w->ack = 100;
	assert(!XS_GCheckRunning(&guard, 891));

	/* A listener probe must not use a stale main tick for confirmation. */
	reset_guard();
	g_GuardPlan.count = g_GuardPlan.failures = 1;
	g_GuardPlan.probeInterval = 100;
	g_GuardPlan.target[0].kind = G_PROGRESS;
	g_GuardPlan.target[0].action = G_CONFIRM;
	mailbox.endpoint[0].enabled = mailbox.endpoint[0].listener = 1;
	mailbox.endpoint[0].generation = guard.probes[0].generation = 1;
	guard.probes[0].captured = true;
	mailbox.mainTick = 350;
	assert(!XS_GCheckTarget(&guard, 0, 760, 100));
	assert(XS_GCheckTarget(&guard, 0, 860, 350));
	puts("PASS guard stall confirmation tracks the same heartbeat and bounds progress grace");
}

static const char* valid_config =
	"{\"services\":[{\"class\":\"http\",\"name\":\"test\",\"port\":8080,"
	"\"host_default\":{\"devfile\":\"main.c\",\"path\":\"www\","
	"\"dev_inc\":\"  ; inc ;\\theaders dir  ;;\",\"dev_lib\":\"inc;headers dir\"}}]}";

static xatomic32 quiesced, finalized, ready, run_workers, admissions;
static XS_ByteBudget shared_budget;

static void test_quiesce(XS_ServerGeneration* generation)
{
	assert(xrtThreadCurrent() == (generation->bRollback ?
		g_XS_RollbackReaper.pThread : g_XS_GenerationReaper.pThread));
	assert(xrtAtomic32Load(&generation->tActivities, XMEMORY_ACQUIRE) == 0);
	xrtAtomic32FetchAdd(&quiesced, 1, XMEMORY_ACQ_REL);
}

static void test_finalize(XS_ServerGeneration* generation)
{
	assert(xrtThreadCurrent() == (generation->bRollback ?
		g_XS_RollbackReaper.pThread : g_XS_GenerationReaper.pThread));
	assert(XS_GenerationConnectionCount(generation) == 0);
	assert(xrtAtomic32Load(&generation->tActivities, XMEMORY_ACQUIRE) == 0);
	xrtMutexDestroy(generation->pTimerLock);
	xrtFree(generation);
	xrtAtomic32FetchAdd(&finalized, 1, XMEMORY_ACQ_REL);
}

static int32 race_acquire(ptr data)
{
	XS_ServerGeneration* generation = data;
	xrtAtomic32FetchAdd(&ready, 1, XMEMORY_ACQ_REL);
	while ( !xrtAtomic32Load(&run_workers, XMEMORY_ACQUIRE) ) xrtSleep(0);
	for ( unsigned i = 0; i < 2000; i++ ) {
		if ( XS_GenerationConnectionAcquire(generation) ) {
			xrtAtomic32FetchAdd(&admissions, 1, XMEMORY_ACQ_REL);
			xrtSleep(0);
			XS_GenerationConnectionRelease(generation);
		}
		uint64 held = i % 2 ? XS_ByteBudgetReserveRange(&shared_budget, 2, 6) :
			(XS_ByteBudgetReserve(&shared_budget, 3) ? 3 : 0);
		if ( held ) {
			assert(held >= 2 && held <= 6);
			assert(xrtAtomic64Load(&shared_budget.Used, XMEMORY_ACQUIRE) <= shared_budget.Limit);
			assert(XS_ByteBudgetRelease(&shared_budget, held));
		}
	}
	return 0;
}

static int32 release_last_connection(ptr data)
{
	xrtAtomic32Store(&ready, 1, XMEMORY_RELEASE);
	while ( !xrtAtomic32Load(&run_workers, XMEMORY_ACQUIRE) ) xrtSleep(0);
	XS_GenerationConnectionRelease(data);
	return 0;
}

static void check_rollback_reaper(void)
{
	/* No extra thread for ordinary retirements. A failed lazy start must
	 * preserve the original reaper and its accounting. */
	assert(!g_XS_RollbackReaper.pThread);
	xthread* worker = NULL;
	for ( unsigned i = 0; i < 5; ++i ) {
		XS_ServerInfo server = {0};
		uint32 before = xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE);
		XS_ServerGeneration* gen = XS_GenerationCreate(&server, XS_GenerationNextCookie());
		assert(gen && XS_GenerationRetain(gen));
		XS_GenerationDiscard(gen);
		if ( i < 3 ) assert(xrtMemDebugFailAfter(i));
		XS_GenerationRouteRollback(gen);
		if ( i < 3 ) {
			assert(xrtMemDebugFailTriggered());
			xrtMemDebugFailClear();
			xrtClearError();
			assert(!gen->bRollback && !g_XS_RollbackReaper.pThread);
			assert(!g_XS_RollbackReaper.pCond && !g_XS_RollbackReaper.pLock);
		} else {
			assert(gen->bRollback && g_XS_RollbackReaper.pThread);
			if ( !worker ) worker = g_XS_RollbackReaper.pThread;
			assert(worker == g_XS_RollbackReaper.pThread && worker != g_XS_GenerationReaper.pThread);
		}
		XS_GenerationRetire(gen, NULL, false, test_quiesce, test_finalize);
		XS_GenerationReaperDrain();
		/* The listener's final reference may outlive quiescence. */
		assert(xrtAtomic32Load(&quiesced, XMEMORY_ACQUIRE) == before + 1);
		assert(xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE) == before);
		assert(xrtAtomic32Load(&g_XS_RetiredGenerations, XMEMORY_ACQUIRE) == 1);
		XS_GenerationRelease(gen);
		XS_GenerationReaperDrain();
		assert(xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE) == before + 1);
		assert(xrtAtomic32Load(&g_XS_RetiredGenerations, XMEMORY_ACQUIRE) == 0);
	}
	puts("PASS rollback reaper lazy start, allocation fallback, reuse and last-reference accounting");
}

static void check_last_activity(void)
{
	/* A public lease can only be released by ServiceUnit. Quiesce has to
	 * run before the lease is dropped, including when retirement races
	 * the very last connection. Try both serial orders and the race. */
	for ( unsigned i = 0; i < 100; ++i ) {
		XS_ServerInfo server = {0};
		uint64 cookie = XS_GenerationNextCookie();
		XS_ServerGeneration* gen = XS_GenerationCreate(&server, cookie);
		assert(cookie != 0 && gen && gen->iCookie == cookie);
		uint32 before = xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE);
		assert(gen && XS_GenerationPublish(gen) && XS_GenerationRetain(gen));
		assert(XS_GenerationConnectionAcquire(gen));
		xthread* thread = NULL;
		if ( i == 0 ) XS_GenerationConnectionRelease(gen);
		if ( i > 1 ) {
			xrtAtomic32Store(&ready, 0, XMEMORY_RELEASE);
			xrtAtomic32Store(&run_workers, 0, XMEMORY_RELEASE);
			thread = xrtThreadCreate(release_last_connection, gen, 0);
			assert(thread);
			while ( !xrtAtomic32Load(&ready, XMEMORY_ACQUIRE) ) xrtSleep(0);
			xrtAtomic32Store(&run_workers, 1, XMEMORY_RELEASE);
		}
		XS_GenerationRetire(gen, NULL, false, test_quiesce, test_finalize);
		if ( i == 1 ) XS_GenerationConnectionRelease(gen);
		if ( thread ) {
			assert(xrtThreadWait(thread) == XWAIT_OK);
			xrtThreadDestroy(thread);
		}
		XS_GenerationReaperDrain();
		assert(xrtAtomic32Load(&quiesced, XMEMORY_ACQUIRE) == before + 1);
		assert(xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE) == before);
		XS_GenerationRelease(gen);
		XS_GenerationReaperDrain();
		assert(xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE) == before + 1);
	}
	puts("PASS 100 last-activity and retirement interleavings with an external lease");
}

static void check_lifetimes(void)
{
	assert(XS_GenerationReaperInit());
	XS_ByteBudgetInit(&shared_budget, 7);
	assert(!XS_ByteBudgetReserve(&shared_budget, UINT64_MAX));
	assert(!XS_ByteBudgetRelease(&shared_budget, 1));
	assert(XS_ByteBudgetReserveRange(&shared_budget, 4, 3) == 0);
	assert(XS_ByteBudgetReserveRange(&shared_budget, 2, 4) == 4);
	assert(!XS_ByteBudgetReserve(&shared_budget, 4));
	assert(XS_ByteBudgetReserveRange(&shared_budget, 4, 8) == 0);
	assert(XS_ByteBudgetReserveRange(&shared_budget, 3, UINT64_MAX) == 3);
	assert(XS_ByteBudgetRelease(&shared_budget, 7));
	for ( unsigned round = 0; round < 40; round++ ) {
		XS_ServerInfo server = {0};
		XS_ServerGeneration* generation = XS_GenerationCreate(&server, XS_GenerationNextCookie());
		xthread* threads[4];
		assert(generation != NULL);
		generation->iConnectionLimit = 2;
		assert(!XS_GenerationConnectionAcquire(generation));
		assert(XS_GenerationPublish(generation));
		assert(XS_GenerationConnectionAcquire(generation));
		assert(XS_GenerationConnectionAcquire(generation));
		assert(!XS_GenerationConnectionAcquire(generation));
		XS_GenerationConnectionRelease(generation);
		/* Keep the test's own lease until all racing callers have left. */
		assert(XS_GenerationRetain(generation));
		xrtAtomic32Store(&ready, 0, XMEMORY_RELEASE);
		xrtAtomic32Store(&run_workers, 0, XMEMORY_RELEASE);
		xrtAtomic32Store(&admissions, 0, XMEMORY_RELEASE);
		for ( unsigned i = 0; i < 4; i++ ) {
			threads[i] = xrtThreadCreate(race_acquire, generation, 0);
			assert(threads[i] != NULL);
		}
		while ( xrtAtomic32Load(&ready, XMEMORY_ACQUIRE) != 4 ) xrtSleep(1);
		xrtAtomic32Store(&run_workers, 1, XMEMORY_RELEASE);
		while ( xrtAtomic32Load(&admissions, XMEMORY_ACQUIRE) == 0 ) xrtSleep(0);
		XS_GenerationRetire(generation, NULL, false, test_quiesce, test_finalize);
		assert(!XS_GenerationConnectionAcquire(generation));
		assert(xrtAtomic32Load(&quiesced, XMEMORY_ACQUIRE) == round);
		XS_GenerationConnectionRelease(generation);
		for ( unsigned i = 0; i < 4; i++ ) {
			assert(xrtThreadWait(threads[i]) == XWAIT_OK);
			xrtThreadDestroy(threads[i]);
		}
		XS_GenerationRelease(generation);
		XS_GenerationReaperDrain();
		assert(xrtAtomic32Load(&quiesced, XMEMORY_ACQUIRE) == round + 1);
		assert(xrtAtomic32Load(&finalized, XMEMORY_ACQUIRE) == round + 1);
		assert(xrtAtomic32Load(&g_XS_RetiredGenerations, XMEMORY_ACQUIRE) == 0);
		assert(xrtAtomic64Load(&shared_budget.Used, XMEMORY_ACQUIRE) == 0);
	}
	check_last_activity();
	check_rollback_reaper();
	xrtAtomic32Store(&g_XS_RetiredGenerations, XS_RETIRED_GENERATIONS_LIMIT, XMEMORY_RELEASE);
	assert(!XS_GenerationRetirementFits(1));
	assert(XS_GenerationRetirementFits(0));
	xrtAtomic32Store(&g_XS_RetiredGenerations, 0, XMEMORY_RELEASE);
	XS_GenerationReaperUnit();
	assert(!g_XS_RollbackReaper.pThread && !g_XS_GenerationReaper.pThread);
	puts("PASS 40 publication/retirement races, connection limits, exactly-once finalizers and byte budgets");
}

static void check_config(const char* text, bool expected, const char* message)
{
	XS_App app;
	bool ok = XS_ConfigLoadMemory("site/xs.json", text, strlen(text), &app);
	assert(ok == expected);
	if ( !ok ) assert(strstr(app.ParseError, message) != NULL);
	if ( ok && app.ServerCount && app.Servers[0]->DefaultHost->DevInc != NULL ) {
		const char* paths = app.Servers[0]->DefaultHost->DevInc;
		const char* second = strchr(paths, ';');
		assert(xrtPathIsAbs(paths) && second != NULL && xrtPathIsAbs(second + 1));
		assert(strstr(paths, ";;") == NULL);
		/* Empty and padded entries must resolve like the unpadded list. */
		assert(app.Servers[0]->DefaultHost->DevLib != NULL);
		assert(strcmp(paths, app.Servers[0]->DefaultHost->DevLib) == 0);
		assert(strchr(second + 1, ';') == NULL && strstr(second, "headers dir"));
	}
	XS_ConfigFree(&app);
}

/* Offline ACME fixtures. Hold an in-flight obtain until shutdown is requested. */
static xatomic32 obtaining, grant_released;
void xrtAcmeDnsAliConfigInit(xacmednaliconfig* c) { memset(c, 0, sizeof(*c)); }
void xrtAcmeObtainConfigInit(xacmeobtainconfig* c) { memset(c, 0, sizeof(*c)); }
bool xrtAcmeDnsAli(const xacmednaliconfig* c, xnetengine* e, xacmednsprovider* p)
{
	(void)c; (void)e; (void)p;
	return true;
}
void xrtAcmeDnsAliProviderUnit(xacmednsprovider* p) { (void)p; }
bool xrtAcmeObtain(const xacmeobtainconfig* c, const xstrview* domains, size_t count,
	const xacmednsprovider* provider, xacmeissuegrant* grant, bool* renewed)
{
	(void)c; (void)domains; (void)provider; (void)grant;
	assert(count == 2);
	xrtAtomic32Store(&obtaining, 1, XMEMORY_RELEASE);
	while ( !XS_AcmeStopping(&g_XS_Acme) ) xrtSleep(1);
	xrtSleep(20);
	*renewed = true;
	return true;
}
void xrtAcmeGrantUnit(xacmeissuegrant* grant)
{
	(void)grant;
	xrtAtomic32Store(&grant_released, 1, XMEMORY_RELEASE);
}
bool xsTlsRefresh(const char* name, char* error, size_t cap)
{
	(void)name; (void)error; (void)cap;
	assert(!"must not refresh after stop");
	return false;
}

static int32 run_obtain(ptr data)
{
	XS_AcmeRunGroup(&g_XS_Acme, data);
	return 0;
}

static void check_acme(void)
{
	const char* configs[] = {
		"{\"services\":[],\"acme\":{\"enabled\":true,\"dns_key_file\":\"dns\","
		"\"directory\":\"https://example.invalid\",\"ca_file\":\"test.pem\","
		"\"certs\":[{\"name\":\"cert\",\"out_dir\":\".\",\"domains\":[\"a\",\"b\"]}]}}",
		"{\"services\":[],\"acme\":{\"enabled\":true,\"dns_key_file\":\"dns\","
		"\"email\":\"a\",\"account_key_file\":\"k\",\"directories\":[{\"url\":\"u\","
		"\"name\":\"n\",\"ca_file\":\"f\",\"eab_kid_file\":\"a\",\"eab_hmac_file\":\"b\"}],"
		"\"certs\":[{\"name\":\"cert\",\"out_dir\":\".\",\"domains\":[\"a\",\"b\"]}]}}"
	};
	xmemdebugsnapshot before, after;
	xrtClearError();
	xrtMemDebugSnapshot(&before);
	check_config("{\"services\":[],\"acme\":{\"enabled\":\"bad\"}}", false, "enabled");
	check_config("{\"services\":[],\"acme\":{\"directories\":[{\"url\":\"\"}]}}", false, "url");
	for ( size_t k = 0; k < 2; ++k ) {
		bool complete = false;
		for ( unsigned i = 0; i < 512 && !complete; ++i ) {
			XS_App app = {0};
			XS_AcmeConfig clone = {0};
			xrtClearError();
			assert(xrtMemDebugFailAfter(i));
			bool ok = XS_ConfigLoadMemory("xs.json", configs[k], strlen(configs[k]), &app)
				&& XS_AcmeConfigClone(app.Acme, &clone);
			complete = !xrtMemDebugFailTriggered();
			xrtMemDebugFailClear();
			assert(ok == complete);
			XS_AcmeConfigFree(&clone);
			XS_ConfigFree(&app);
			xrtClearError();
			xrtMemDebugSnapshot(&after);
			assert(after.LiveCount == before.LiveCount && after.LiveBytes == before.LiveBytes);
			assert(!after.InvalidFreeCount && !after.DoubleFreeCount);
		}
		assert(complete);
	}

	XS_App app = {0};
	XS_AcmeDaemon* daemon = &g_XS_Acme;
	assert(XS_ConfigLoadMemory("xs.json", configs[0], strlen(configs[0]), &app));
	/* No CA or key files exist in this private fixture. Exercise partial runtime
	 * setup through allocation of the CA array, then require complete rollback. */
	for ( unsigned i = 0; i < 256; ++i ) {
		char error[256] = {0};
		xrtClearError();
		xrtMemDebugSnapshot(&before);
		assert(xrtMemDebugFailAfter(i));
		assert(!XS_AcmeDaemonStart(&app, app.Acme, error, sizeof(error)));
		bool failed = xrtMemDebugFailTriggered();
		xrtMemDebugFailClear();
		assert(error[0] && !daemon->pCas && !daemon->pThread && !daemon->bStarted);
		xrtClearError();
		xrtMemDebugSnapshot(&after);
		assert(after.LiveCount == before.LiveCount && after.LiveBytes == before.LiveBytes);
		if ( !failed ) break;
		assert(i < 255);
	}
	assert(XS_AcmeConfigClone(app.Acme, &daemon->tConfig));
	XS_ConfigFree(&app);
	XS_AcmeGroup* group = daemon->tConfig.pGroups;
	group->sServers = xrtCalloc(1, sizeof(char*));
	group->sServers[0] = xrtStrDup("demo");
	group->iServerCount = 1;
	daemon->pCas = xrtCalloc(1, sizeof(*daemon->pCas));
	daemon->iCaCount = 1;
	daemon->pLock = xrtMutexCreate();
	daemon->pWake = xrtCondCreate();
	xrtAtomic32Init(&obtaining, 0);
	xrtAtomic32Init(&grant_released, 0);
	daemon->pThread = xrtThreadCreate(run_obtain, group, 0);
	assert(daemon->pThread);
	daemon->bStarted = true;
	while ( !xrtAtomic32Load(&obtaining, XMEMORY_ACQUIRE) ) xrtSleep(1);
	XS_AcmeDaemonStop();
	assert(!daemon->pThread && !daemon->bStarted && !daemon->pCas);
	assert(xrtAtomic32Load(&grant_released, XMEMORY_ACQUIRE));
	XS_AcmeDaemonStop();
	puts("PASS ACME parse/clone allocation failures and shutdown during obtain");
}

/* A retained service must outlive all unrelated custom data in its parse. */
static void check_config_ownership(void)
{
	const char* text =
		"{\"services\":[{\"name\":\"keep\",\"enabled\":false,\"class\":\"http\","
		"\"port\":8080,\"id\":11,\"host_default\":{\"id\":12},"
		"\"hosts\":[{\"name\":\"h\",\"host\":\"h.local\",\"id\":13}]},"
		"{\"name\":\"drop\",\"class\":\"http\",\"port\":8081}]}";
	XS_App app;
	int64 id;
	assert(XS_ConfigLoadMemory("xs.json", text, strlen(text), &app));
	assert(!xrtValueObjectGet(app.Root, XRT_STR_LITERAL("services")));
	XS_ServerInfo* keep = app.Servers[0];
	app.Servers[0] = NULL;
	XS_ConfigFree(&app);
	assert(!xrtValueObjectGet(keep->Custom, XRT_STR_LITERAL("hosts")));
	assert(!xrtValueObjectGet(keep->Custom, XRT_STR_LITERAL("host_default")));
	assert(xrtValueGetInt(xrtValueObjectGet(keep->Custom, XRT_STR_LITERAL("id")), &id) && id == 11);
	assert(xrtValueGetInt(xrtValueObjectGet(keep->DefaultHost->Custom, XRT_STR_LITERAL("id")), &id) && id == 12);
	assert(xrtValueGetInt(xrtValueObjectGet(keep->Hosts[0]->Custom, XRT_STR_LITERAL("id")), &id) && id == 13);
	XS_ConfigServerFree(keep);
	puts("PASS detached server and host configuration lifetime");
}

static void check_window_url(void)
{
	XS_ServerInfo s = {0};
	char url[1024];
	s.Custom = xrtJsonParse(xrtStrView("{\"window\":{\"url\":\"index.html\"}}"));
	s.IP = "::1";
	s.PortBound = 12345;
	XS_AppUrlBuild(&s, url, sizeof(url));
	assert(!strcmp(url, "http://[::1]:12345/index.html"));
	s.IP = "127.0.0.1";
	XS_AppUrlBuild(&s, url, sizeof(url));
	assert(!strcmp(url, "http://127.0.0.1:12345/index.html"));
	xrtValueRelease(s.Custom);
	s.Custom = xrtJsonParse(xrtStrView("{\"window\":{\"url\":\"https://example.invalid/\"}}"));
	XS_AppUrlBuild(&s, url, sizeof(url));
	assert(!strcmp(url, "https://example.invalid/"));
	xrtValueRelease(s.Custom);
	puts("PASS app URL assembly");
}

static int32 race_cache(ptr arg)
{
	unsigned start = *(unsigned*)arg;
	for ( unsigned i = 0; i < 500; i++ ) {
		size_t size = 0;
		unsigned id = (start + i) % 8;
		const unsigned char* data = XS_VfsEntryData((int)id, &size);
		assert(data != NULL && size == 1 && data[0] == 'A' + id);
	}
	return 0;
}

static void check_cache(void)
{
	str path = NULL;
	size_t written = 0;
	xthread* threads[8];
	unsigned ids[8];
	g_XS_Vfs.hSelf = xrtFileTemp(NULL, "xs-cache-", ".bin", &path);
	assert(g_XS_Vfs.hSelf != NULL);
	assert(xrtWriteFull(g_XS_Vfs.hSelf, "ABCDEFGH", 8, &written));
	g_XS_Vfs.pCacheLock = xrtMutexCreate();
	assert((g_XS_Vfs.pCacheReady = xrtCondCreate()) != NULL);
	g_XS_Vfs.pEntries = xrtCalloc(8, sizeof(XS_VfsEntry));
	assert(g_XS_Vfs.pCacheLock != NULL && g_XS_Vfs.pEntries != NULL);
	g_XS_Vfs.Header.EntryCount = 8;
	for ( unsigned i = 0; i < 8; ++i ) {
		XS_VfsEntry* entry = &g_XS_Vfs.pEntries[i];
		xrtAtomicPtrInit(&entry->pCached, NULL);
		entry->DataOffset = i;
		entry->OrigSize = entry->CompSize = 1;
		entry->OrigCrc32 = XS_VfsCrc32(0, &"ABCDEFGH"[i], 1);
		ids[i] = i / 2;
	}
	g_XS_Vfs.bActive = true;
	assert(xrtMemDebugFailAfter(0));
	size_t size = 0;
	assert(XS_VfsEntryData(0, &size) == NULL);
	xrtMemDebugFailClear();
	assert(g_XS_Vfs.iCachedBytes == 0 && xrtAtomicPtrLoad(&g_XS_Vfs.pEntries[0].pCached, XMEMORY_ACQUIRE) == NULL);
	for ( unsigned i = 0; i < 8; i++ ) {
		threads[i] = xrtThreadCreate(race_cache, &ids[i], 0);
		assert(threads[i] != NULL);
	}
	for ( unsigned i = 0; i < 8; i++ ) {
		assert(xrtThreadWait(threads[i]) == XWAIT_OK);
		xrtThreadDestroy(threads[i]);
	}
	assert(g_XS_Vfs.iCachedBytes == 8 && !g_XS_Vfs.iLoading);
	for ( unsigned i = 0; i < 8; ++i ) {
		xrtFree(xrtAtomicPtrLoad(&g_XS_Vfs.pEntries[i].pCached, XMEMORY_ACQUIRE));
		xrtAtomicPtrStore(&g_XS_Vfs.pEntries[i].pCached, NULL, XMEMORY_RELEASE);
	}
	g_XS_Vfs.iCachedBytes = XS_VFS_CACHE_BYTES_LIMIT;
	bool full = false;
	assert(XS_VfsEntryRead(0, &size, &full) == NULL && full);
	assert(xrtClose(g_XS_Vfs.hSelf));
	assert(xrtFileDelete(path));
	xrtFree(path);
	xrtCondDestroy(g_XS_Vfs.pCacheReady);
	xrtMutexDestroy(g_XS_Vfs.pCacheLock);
	xrtFree(g_XS_Vfs.pEntries);
	memset(&g_XS_Vfs, 0, sizeof(g_XS_Vfs));
	puts("PASS VFS cold-cache concurrency, allocation failure and cache byte limit");
}

static void check_config_mutations(void)
{
	char mutated[512];
	uint32 random = 0x9173u;
	xmemdebugsnapshot before, after;
	xrtClearError();
	xrtMemDebugSnapshot(&before);
	for ( unsigned i = 0; i < 512; i++ ) {
		XS_App app;
		size_t size = strlen(valid_config);
		memcpy(mutated, valid_config, size);
		random ^= random << 13; random ^= random >> 17; random ^= random << 5;
		mutated[random % size] = (char)(random >> 24);
		if ( i % 3 == 0 ) size = random % size;
		(void)XS_ConfigLoadMemory("site/xs.json", mutated, size, &app);
		XS_ConfigFree(&app);
		xrtClearError();
		xrtMemDebugSnapshot(&after);
		assert(after.LiveBytes == before.LiveBytes && after.LiveCount == before.LiveCount);
	}
	puts("PASS 512 deterministic config mutations/truncations without leaked state");
}

static uint8_t* decode_vfs_bytes(const uint8_t* data, size_t size, uint64_t original)
{
	return XS_VfsDecodeLzma(data, size, original);
}

static void check_lzma_consumption(void)
{
	/* XS pack's LZMA1 stream for 1024 'A' bytes, without an end marker. */
	static const uint8_t compressed[] = {
		0x5d, 0x00, 0x10, 0x00, 0x00, 0x00, 0x20, 0xef, 0xfb,
		0xbf, 0xfe, 0xa3, 0xb0, 0xde, 0xe0, 0x72, 0x00
	};
	uint8_t trailing[sizeof(compressed) + 1u];
	xmemdebugsnapshot before, after;
	xrtClearError();
	xrtMemDebugSnapshot(&before);
	uint8_t* tool = XS_PackUnlzma(compressed, sizeof(compressed), 1024);
	uint8_t* runtime = decode_vfs_bytes(compressed, sizeof(compressed), 1024);
	assert(tool != NULL && runtime != NULL);
	for ( size_t i = 0; i < 1024; i++ ) assert(tool[i] == 'A' && runtime[i] == 'A');
	free(tool);
	xrtFree(runtime);
	memcpy(trailing, compressed, sizeof(compressed));
	for ( unsigned i = 0; i < 3; i++ ) {
		trailing[sizeof(compressed)] = i == 2 ? 0xff : (uint8_t)i;
		assert(XS_PackUnlzma(trailing, sizeof(trailing), 1024) == NULL);
		assert(decode_vfs_bytes(trailing, sizeof(trailing), 1024) == NULL);
	}
	for ( size_t size = 0; size < sizeof(compressed); size++ ) {
		assert(XS_PackUnlzma(compressed, size, 1024) == NULL);
		assert(decode_vfs_bytes(compressed, size, 1024) == NULL);
	}
	assert(XS_PackUnlzma(compressed, sizeof(compressed), 1025) == NULL);
	assert(decode_vfs_bytes(compressed, sizeof(compressed), 1025) == NULL);
	xrtClearError();
	xrtMemDebugSnapshot(&after);
	assert(after.LiveBytes == before.LiveBytes && after.LiveCount == before.LiveCount);
	puts("PASS LZMA exact input/output consumption, trailing bytes and all truncated prefixes without leaks");
}

static void check_lzma_entry_read(void)
{
	const size_t original_size = 256u << 10;
	uint8_t* original = malloc(original_size);
	uint32 random = 0x8273ab12u;
	str path = NULL;
	xmemdebugsnapshot before, after;
	xrtClearError();
	xrtMemDebugSnapshot(&before);
	assert(original != NULL);
	for ( size_t i = 0; i < original_size / 2u; i++ ) {
		random ^= random << 13; random ^= random >> 17; random ^= random << 5;
		original[i] = (uint8_t)(random >> 24);
	}
	memcpy(original + original_size / 2u, original, original_size / 2u);
	g_XS_Vfs.hSelf = xrtFileTemp(NULL, "xs-lzma-entry-", ".bin", &path);
	assert(g_XS_Vfs.hSelf != NULL);
	for ( int marked = 0; marked < 2; marked++ ) {
		size_t capacity = original_size + original_size / 3u + 65536u;
		uint8_t* compressed = malloc(capacity);
		CLzmaEncProps properties;
		SizeT props_size = LZMA_PROPS_SIZE, packed_size = capacity - LZMA_PROPS_SIZE;
		assert(compressed != NULL);
		LzmaEncProps_Init(&properties);
		properties.level = 1;
		properties.numThreads = 1;
		properties.reduceSize = original_size;
		assert(LzmaEncode(compressed + LZMA_PROPS_SIZE, &packed_size, original, original_size,
			&properties, compressed, &props_size, marked, NULL,
			&s_XS_PackLzmaAlloc, &s_XS_PackLzmaAlloc) == SZ_OK);
		size_t compressed_size = packed_size + LZMA_PROPS_SIZE;
		assert(props_size == LZMA_PROPS_SIZE && compressed_size > (64u << 10) && compressed_size < original_size);
		uint8_t* tool = XS_PackUnlzma(compressed, compressed_size, original_size);
		uint8_t* runtime = decode_vfs_bytes(compressed, compressed_size, original_size);
		assert(tool != NULL && runtime != NULL);
		assert(memcmp(tool, original, original_size) == 0 && memcmp(runtime, original, original_size) == 0);
		free(tool); xrtFree(runtime);
		XS_VfsEntry entry = {0};
		xrtAtomicPtrInit(&entry.pCached, NULL);
		entry.Method = 1;
		entry.CompSize = (uint32_t)compressed_size;
		entry.OrigSize = original_size;
		entry.OrigCrc32 = XS_VfsCrc32(0, original, original_size);
		g_XS_Vfs.pEntries = &entry;
		g_XS_Vfs.bActive = true;
		g_XS_Vfs.Header.EntryCount = 1;
		assert((g_XS_Vfs.pCacheLock = xrtMutexCreate()) != NULL);
		assert((g_XS_Vfs.pCacheReady = xrtCondCreate()) != NULL);
		size_t size = 0;
		assert(xrtFileResize(g_XS_Vfs.hSelf, compressed_size));
		assert(xrtWriteAtFull(g_XS_Vfs.hSelf, 0, compressed, compressed_size, &size));
		runtime = (uint8_t*)XS_VfsEntryData(0, &size);
		assert(runtime != NULL && size == original_size && g_XS_Vfs.iCachedBytes == original_size);
		assert(XS_VfsEntryData(0, &size) == runtime);
		xrtFree(xrtAtomicPtrLoad(&entry.pCached, XMEMORY_ACQUIRE)); xrtAtomicPtrStore(&entry.pCached, NULL, XMEMORY_RELEASE); g_XS_Vfs.iCachedBytes = 0;
		entry.OrigCrc32 ^= 1;
		assert(XS_VfsEntryData(0, &size) == NULL);
		assert(xrtAtomicPtrLoad(&entry.pCached, XMEMORY_ACQUIRE) == NULL && g_XS_Vfs.iCachedBytes == 0);
		xmemdebugsnapshot baseline;
		xrtClearError(); xrtMemDebugSnapshot(&baseline);
		for ( unsigned failure = 0; failure < 3; failure++ ) {
			assert(xrtMemDebugFailAfter(failure));
			assert(XS_VfsEntryData(0, &size) == NULL);
			assert(xrtMemDebugFailTriggered());
			xrtMemDebugFailClear(); xrtClearError(); xrtMemDebugSnapshot(&after);
			assert(after.LiveBytes == baseline.LiveBytes && after.LiveCount == baseline.LiveCount);
			assert(xrtAtomicPtrLoad(&entry.pCached, XMEMORY_ACQUIRE) == NULL && g_XS_Vfs.iCachedBytes == 0);
		}
		/* A short entry read must release the temporary input buffer. */
		assert(xrtFileResize(g_XS_Vfs.hSelf, compressed_size - 1u));
		assert(XS_VfsEntryData(0, &size) == NULL);
		assert(xrtAtomicPtrLoad(&entry.pCached, XMEMORY_ACQUIRE) == NULL && g_XS_Vfs.iCachedBytes == 0);
		xrtClearError(); xrtMemDebugSnapshot(&after);
		assert(after.LiveBytes == baseline.LiveBytes && after.LiveCount == baseline.LiveCount);
		assert(decode_vfs_bytes(compressed, compressed_size - 1u, original_size) == NULL);
		compressed[compressed_size] = 0;
		assert(decode_vfs_bytes(compressed, compressed_size + 1u, original_size) == NULL);
		free(compressed);
		assert(!entry.bLoading && !g_XS_Vfs.iLoading);
		xrtCondDestroy(g_XS_Vfs.pCacheReady);
		xrtMutexDestroy(g_XS_Vfs.pCacheLock);
		g_XS_Vfs.pEntries = NULL;
	}
	assert(xrtClose(g_XS_Vfs.hSelf));
	assert(xrtFileDelete(path)); xrtFree(path); free(original);
	memset(&g_XS_Vfs, 0, sizeof(g_XS_Vfs));
	xrtClearError(); xrtMemDebugSnapshot(&after);
	assert(after.LiveBytes == before.LiveBytes && after.LiveCount == before.LiveCount);
	puts("PASS whole-entry marked/unmarked LZMA, cache CRC, three allocation failures and short reads without leaks");
}

/* The ticket can wrap at any point in a full scan of a non-power-of-two group. */
static void check_proxy_rotation(void)
{
	XS_PBackend peers[64] = {0};
	for ( unsigned i=0;i<64;++i ) xrtAtomic64Init(&peers[i].failedUntil,101);
	for ( unsigned n=2;n<=64;++n ) {
		unsigned next=UINT32_MAX;
		assert(!XS_PNextPeer(peers,n,&next,100));
		for ( unsigned start=0;start<n;++start ) {
			/* Only the last candidate is eligible, precisely at expiry. */
			next=UINT32_MAX-start;
			unsigned first=next%n, last=(first+n-1)%n;
			xrtAtomic64Store(&peers[last].failedUntil,100,XMEMORY_RELAXED);
			assert(XS_PNextPeer(peers,n,&next,100)==&peers[last]);
			assert(next==first);
			xrtAtomic64Store(&peers[last].failedUntil,101,XMEMORY_RELAXED);
		}
	}
	puts("PASS proxy peer rotation covers all 2..64 peers across ticket wrap and cooldown expiry");
}

/* Three busy links return in different sweeps. A single hot link, two
 * pending long responses or stale stamps must not supply a third slot. */
static void check_proxy_returns(void)
{
	XS_PReturns h = {0};
	uint64 stamps[3] = {0};
	XS_PClearReturns(&h);
	for ( unsigned i=0; i<120; ++i ) {
		unsigned link=i%3;
		XS_PRecordReturn(&h,&stamps[link]);
		XS_PRecordReturn(&h,&stamps[link]);
		assert(XS_PSampleReturns(&h)==(i<2 ? i+1 : 3));
	}
	/* A link moves to its latest sweep, even before its old stamp expires. */
	XS_PRecordReturn(&h,&stamps[2]);
	assert(XS_PSampleReturns(&h)==2);
	XS_PRecordReturn(&h,&stamps[2]);
	assert(XS_PSampleReturns(&h)==1);
	assert(XS_PSampleReturns(&h)==1);
	assert(XS_PSampleReturns(&h)==1);
	assert(XS_PSampleReturns(&h)==0);

	for ( unsigned i=0; i<3; ++i ) XS_PRecordReturn(&h,&stamps[i]);
	XS_PClearReturns(&h);
	for ( unsigned i=0; i<32; ++i ) {
		XS_PRecordReturn(&h,&stamps[i%2]);
		assert(XS_PSampleReturns(&h)==(i ? 2u : 1u));
	}
	puts("PASS proxy distinct returns across staggered sweeps, expiry and queue reset");
}

/* A retired connection without a completed proxy response stays read-only. */
static void check_proxy_sweep(void)
{
	XS_ServerGeneration gen = {0};
	XS_ConnRegistry reg = {0};
	XS_ConnRecord conn = {0};
	conn.pGeneration = &gen;
	gen.iRetiredAt = 100;
	xrtAtomic32Init(&gen.tRetired, 0);
	xrtAtomic32Init(&conn.tApplicationIdle, 0);
	xrtAtomic32Init(&conn.tProxyIdle, 1);
	assert(XS_RegistryDue(&reg, &conn, 100) == XS_SWEEP_IDLE);
	assert(xrtAtomic32Load(&conn.tProxyIdle, XMEMORY_ACQUIRE) == 1);

	xrtAtomic32Store(&gen.tRetired, 2, XMEMORY_RELEASE);
	xrtAtomic32Store(&conn.tProxyIdle, 0, XMEMORY_RELEASE);
	registryCas = 0;
	assert(XS_RegistryDue(&reg, &conn, 101) == XS_SWEEP_IDLE);
	assert(registryCas == 0);

	xrtAtomic32Store(&conn.tProxyIdle, 1, XMEMORY_RELEASE);
	assert(XS_RegistryDue(&reg, &conn, 101) == XS_SWEEP_CLOSE);
	assert(xrtAtomic32Load(&conn.tProxyIdle, XMEMORY_ACQUIRE) == 2);
	assert(XS_RegistryDue(&reg, &conn, 100 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);
	assert(registryCas == 1);

	xrtAtomic32Store(&conn.tProxyIdle, 1, XMEMORY_RELEASE);
	takeNextRequest = true;
	assert(XS_RegistryDue(&reg, &conn, 102) == XS_SWEEP_IDLE);
	takeNextRequest = false;
	assert(xrtAtomic32Load(&conn.tProxyIdle, XMEMORY_ACQUIRE) == 0);
	assert(registryCas == 2);
	puts("PASS retired proxy sweep claims idle connections once and skips busy connections");
}

static bool active_writer(XS_ConnRecord* record, uint64 now, uint64* last)
{
	assert(*last == xrtAtomic64Load(&record->tLastActive, XMEMORY_RELAXED));
	*last = now;
	return false;
}

static uint64 blockedSince;
static bool drained_writer(XS_ConnRecord* record, uint64 now, uint64* last)
{
	XS_RegistryWriteDrained(record, now, last, &blockedSince);
	return false;
}

static void check_write_drain(void)
{
	XS_ConnRegistry reg = {0};
	XS_ConnRecord conn = {0};
	xrtAtomic32Init(&conn.tApplicationIdle, 0);
	xrtAtomic64Init(&conn.tLastActive, 100);
	reg.iIdleMs = 400;
	reg.procExpired = drained_writer;
	/* The write completed between sweeps, before the next block was queued. */
	blockedSince = 985;
	assert(XS_RegistryDue(&reg, &conn, 1137) == XS_SWEEP_IDLE);
	assert(!blockedSince);
	assert(XS_RegistryDue(&reg, &conn, 1537) == XS_SWEEP_IDLE);
	assert(XS_RegistryDue(&reg, &conn, 1538) == XS_SWEEP_CLOSE);
	assert(XS_RegistryDue(&reg, &conn, 1537 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);

	/* The worker touched the connection after the sweep took its snapshot. */
	uint64 last = 1137;
	blockedSince = 1600;
	xrtAtomic64Store(&conn.tLastActive, 2000, XMEMORY_RELAXED);
	XS_RegistryWriteDrained(&conn, 1900, &last, &blockedSince);
	assert(!blockedSince && last == 2000);
	assert(xrtAtomic64Load(&conn.tLastActive, XMEMORY_RELAXED) == 2000);

	reg.iIdleMs = 0;
	blockedSince = 2100;
	assert(XS_RegistryDue(&reg, &conn, 2200) == XS_SWEEP_IDLE);
	assert(!blockedSince && xrtAtomic64Load(&conn.tLastActive, XMEMORY_RELAXED) == 2000);
	puts("PASS write drain renews idle once and preserves a newer worker timestamp");
}

/* Model one worker publication between the activity snapshot and the decision. */
static bool probeTakeover, probeExpired;
static bool progress_during_probe(XS_ConnRecord* record, uint64 now, uint64* last)
{
	assert(*last < now);
	registryNow = now;
	if ( probeTakeover ) xrtAtomic32Store(&record->tApplicationIdle, 1, XMEMORY_RELEASE);
	else XS_RegistryTouch(record);
	return probeExpired;
}

static void check_sweep_progress(void)
{
	XS_ConnRegistry reg = { .iIdleMs = 40, .procExpired = progress_during_probe };
	XS_ConnRecord conn = { .pRegistry = &reg };
	xrtAtomic32Init(&conn.tApplicationIdle, 0);
	xrtAtomic64Init(&conn.tLastActive, 100);
	probeTakeover = probeExpired = false;
	assert(XS_RegistryDue(&reg, &conn, 141) == XS_SWEEP_IDLE);
	assert(XS_RegistryDue(&reg, &conn, 181 + XS_STREAM_DRAIN_MS) == XS_SWEEP_IDLE);
	probeExpired = true; /* New input cannot extend a fixed protocol deadline. */
	assert(XS_RegistryDue(&reg, &conn, 182 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);
	probeTakeover = true;
	probeExpired = false;
	assert(XS_RegistryDue(&reg, &conn, 223 + XS_STREAM_DRAIN_MS) == XS_SWEEP_IDLE);
	xrtAtomic32Store(&conn.tApplicationIdle, 0, XMEMORY_RELEASE);
	probeExpired = true;
	reg.iIdleMs = 0;
	assert(XS_RegistryDue(&reg, &conn, 224 + XS_STREAM_DRAIN_MS) == XS_SWEEP_IDLE);
	puts("PASS worker progress and application takeover during timeout checks");
}

static void check_drain_deadlines(void)
{
	XS_ServerGeneration gen = {0};
	XS_ConnRegistry reg = {0};
	XS_ConnRecord conn = {0};
	conn.pGeneration = &gen;
	gen.iRetiredAt = 200;
	xrtAtomic32Init(&gen.tRetired, 2);
	xrtAtomic32Init(&conn.tApplicationIdle, 0);
	xrtAtomic32Init(&conn.tProxyIdle, 0);
	xrtAtomic64Init(&conn.tLastActive, 100);
	reg.iIdleMs = 40;
	reg.iRetireMs = 1000;
	/* A later retirement must not restart an existing idle grace period. */
	assert(XS_RegistryDue(&reg, &conn, 139 + XS_STREAM_DRAIN_MS) == XS_SWEEP_CLOSE);
	assert(XS_RegistryDue(&reg, &conn, 140 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);
	/* Write progress suppresses idle only for this scan. It cannot undo
	 * retirement or overwrite a concurrent worker timestamp. */
	reg.procExpired = active_writer;
	assert(XS_RegistryDue(&reg, &conn, 1199) == XS_SWEEP_IDLE);
	assert(XS_RegistryDue(&reg, &conn, 1200) == XS_SWEEP_CLOSE);
	assert(XS_RegistryDue(&reg, &conn, 1200 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);
	assert(xrtAtomic64Load(&conn.tLastActive, XMEMORY_RELAXED) == 100);
	reg.procExpired = NULL;
	assert(XS_RegistryDue(&reg, &conn, 1199) == XS_SWEEP_CLOSE);
	/* Application-owned streams ignore idle, but not retirement. */
	xrtAtomic32Store(&conn.tApplicationIdle, 1, XMEMORY_RELEASE);
	assert(XS_RegistryDue(&reg, &conn, 1199) == XS_SWEEP_IDLE);
	assert(XS_RegistryDue(&reg, &conn, 1200) == XS_SWEEP_CLOSE);
	assert(XS_RegistryDue(&reg, &conn, 1200 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);
	/* Proxy drain starts at retirement, before retire_timeout expires. */
	xrtAtomic32Store(&conn.tApplicationIdle, 0, XMEMORY_RELEASE);
	xrtAtomic32Store(&conn.tProxyIdle, 2, XMEMORY_RELEASE);
	reg.iIdleMs = 0;
	assert(XS_RegistryDue(&reg, &conn, 200 + XS_STREAM_DRAIN_MS) == XS_SWEEP_ABORT);
	puts("PASS retirement preserves earlier idle and proxy drain deadlines");
}

static unsigned sweepVisits, sweepCloses;

static bool count_expiry(XS_ConnRecord* record, uint64 now, uint64* last)
{
	assert(*last == xrtAtomic64Load(&record->tLastActive, XMEMORY_RELAXED));
	assert(now == registryNow);
	++sweepVisits;
	return false;
}

static xwsstream* count_close(XS_ConnRecord* record)
{
	(void)record;
	++sweepCloses;
	return NULL;
}

static void check_retire_schedule(uint64 idle)
{
	XS_ServerGeneration gen = {0};
	XS_ConnRegistry reg;
	XS_ConnRecord records[257] = {0};
	xrtAtomic32Init(&gen.tRetired, 0);
	g_XS_RegistryLock = xrtMutexCreate();
	assert(g_XS_RegistryLock && XS_RegistryInit(&reg));
	reg.iIdleMs = idle;
	reg.iRetireMs = 40;
	reg.procExpired = count_expiry;
	XS_RegistryWatch(&reg, count_close);
	registryNow = 1000;
	for ( unsigned i = 0; i < 257; ++i ) {
		records[i].pGeneration = &gen;
		assert(XS_RegistryAdd(&reg, &records[i]));
	}

	/* Keep the wake-up bound, without scanning active connections every 10 ms. */
	sweepVisits = sweepCloses = 0;
	for ( ; registryNow < 1200; registryNow += 10 )
		assert(XS_RegistryPoll(XS_SWEEP_IDLE) == 10);
	assert(sweepVisits == (idle ? 257u : 0u) && sweepCloses == 0);

	/* A previously scheduled long idle sweep must not delay retirement. */
	XS_RegistryStopAccepting(&reg);
	gen.iRetiredAt = registryNow;
	xrtAtomic32Store(&gen.tRetired, 2, XMEMORY_RELEASE);
	sweepVisits = 0;
	for ( ; registryNow < 1240; registryNow += 10 )
		assert(XS_RegistryPoll(XS_SWEEP_IDLE) == 10);
	assert(sweepVisits == 4 * 257 && sweepCloses == 0);
	assert(XS_RegistryPoll(XS_SWEEP_IDLE) == 10);
	assert(sweepCloses == 257);
	for ( unsigned i = 0; i < 257; ++i ) XS_RegistryRemove(&reg, &records[i]);
	XS_RegistryUnit(&reg);
	assert(!g_XS_Registries && !g_XS_Scan);
	xrtMutexDestroy(g_XS_RegistryLock);
	g_XS_RegistryLock = NULL;
}

/* A failed retain does not suppress retries. Once the worker is draining,
 * skip duplicate Close attempts, but still acquire references for Abort. */
static void check_closing_sweep(void)
{
	XS_ServerGeneration gen = {0};
	XS_ConnRegistry reg;
	XS_ConnRecord tcp = {0}, tls = {0};
	g_XS_RegistryLock = xrtMutexCreate();
	assert(g_XS_RegistryLock && XS_RegistryInit(&reg));
	reg.iRetireMs = 40;
	XS_RegistryWatch(&reg, NULL);
	registryNow = 1000;
	xrtAtomic32Init(&gen.tRetired, 0);
	tcp.pGeneration = tls.pGeneration = &gen;
	tcp.pTcp = (void*)&tcp;
	tls.pTls = (void*)&tls;
	assert(XS_RegistryAdd(&reg, &tcp) && XS_RegistryAdd(&reg, &tls));
	XS_RegistryStopAccepting(&reg);
	gen.iRetiredAt = registryNow;
	xrtAtomic32Store(&gen.tRetired, 2, XMEMORY_RELEASE);

	registryNow += 40;
	sweepDraining = false;
	sweepTcpRefs = sweepTlsRefs = 0;
	for ( unsigned i = 0; i < 2; ++i, registryNow += 10 )
		assert(XS_RegistryPoll(XS_SWEEP_IDLE) == 10);
	assert(sweepTcpRefs == 2 && sweepTlsRefs == 2);
	sweepDraining = true;
	for ( ; registryNow < 1040 + XS_STREAM_DRAIN_MS; registryNow += 10 )
		assert(XS_RegistryPoll(XS_SWEEP_IDLE) == 10);
	assert(sweepTcpRefs == 2 && sweepTlsRefs == 2);
	assert(XS_RegistryPoll(XS_SWEEP_IDLE) == 10);
	assert(sweepTcpRefs == 3 && sweepTlsRefs == 3);

	XS_RegistryRemove(&reg, &tcp);
	XS_RegistryRemove(&reg, &tls);
	XS_RegistryUnit(&reg);
	xrtMutexDestroy(g_XS_RegistryLock);
	g_XS_RegistryLock = NULL;
	puts("PASS draining TCP and TLS streams skip repeated Close but still escalate to Abort");
}

static void check_labels(void)
{
	const char text[] = "a\xc2\xa2\xe7\xab\x99\xf0\x9f\x8c\x8d";
	const size_t lengths[] = {0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10};
	for ( size_t i = 0; i < sizeof(text); ++i ) {
		char result[sizeof(text) + 1];
		memset(result, '#', sizeof(result));
		XS_CopyLabel(result, i+1, text);
		assert(result[i+1] == '#' && strlen(result) == lengths[i]);
		assert(!memcmp(result, text, lengths[i]));
		memcpy(result, text, i);
		result[i] = '\0';
		XS_CopyLabel(result, sizeof(result), result);
		assert(strlen(result) == lengths[i] && !memcmp(result, text, lengths[i]));
	}
}

int main(void)
{
	size_t size = 17;
	xmemdebugsnapshot before, after;
	assert(XS_SizeAdd(SIZE_MAX - 1u, 1u, &size) && size == SIZE_MAX);
	assert(!XS_SizeAdd(SIZE_MAX, 1u, &size) && size == SIZE_MAX);
	assert(!XS_U64Range(UINT64_MAX - 2u, 8u, UINT64_MAX));
	assert(XS_U64Range(10, 0, 10));
	assert(!XS_TextValid("a\0b", 3, 3));
	assert(xrtMemDebugEnable(true));
	check_generation_log();
	check_log_queue(false);
	check_log_queue(true);
	puts("PASS log ring wrap, complete records, backlog counts and per-line guard output");
	check_head_probe();
	check_static_options();
	check_response_head();
	check_chunked_probe();
	check_trailer_progress();
	check_proxy_rotation();
	check_proxy_pipe();
	check_proxy_returns();
	check_proxy_sweep();
	check_write_drain();
	check_sweep_progress();
	check_drain_deadlines();
	check_closing_sweep();
	check_retire_schedule(0);
	check_retire_schedule(120000);
	puts("PASS retirement sweep activates after stop and closes all batches at the deadline");
	check_labels();
	check_window_url();
	check_config_ownership();
	check_acme();
	check_config(valid_config, true, "");
	check_config("{\"services\":[{\"class\":\"http\\u0000tcp\",\"name\":\"x\",\"port\":80}]}",
		false, "contains NUL");
	check_config("{\"services\":[{\"class\":\"app\",\"name\":\"x\",\"port\":0}]}", true, "");
	xrtClearError();
	xrtMemDebugSnapshot(&before);
	unsigned triggered = 0;
	for ( unsigned i = 0; i < 180; i++ ) {
		XS_App app;
		assert(xrtMemDebugFailAfter(i));
		bool ok = XS_ConfigLoadMemory("site/xs.json", valid_config, strlen(valid_config), &app);
		bool failed = xrtMemDebugFailTriggered();
		xrtMemDebugFailClear();
		if ( failed ) {
			triggered++;
			if ( ok ) { fprintf(stderr, "allocation failure %u silently accepted\n", i); return 1; }
			assert(app.ParseError[0] != '\0');
		}
		XS_ConfigFree(&app);
		xrtClearError();
		xrtMemDebugSnapshot(&after);
		if ( after.LiveCount != before.LiveCount || after.LiveBytes != before.LiveBytes ) {
			fprintf(stderr, "allocation failure %u leaked: %zu/%zu -> %zu/%zu\n", i,
				before.LiveCount, before.LiveBytes, after.LiveCount, after.LiveBytes);
			return 1;
		}
		assert(after.DoubleFreeCount == 0 && after.InvalidFreeCount == 0);
	}
	assert(triggered > 20);
	printf("PASS checked arithmetic/text, config NUL rejection and %u allocation failures without leaks\n", triggered);
	check_guard_heartbeats();
	check_lifetimes();
	check_cache();
	check_config_mutations();
	check_lzma_consumption();
	check_lzma_entry_read();
	return 0;
}
