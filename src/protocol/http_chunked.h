#ifndef XS_PROTOCOL_HTTP_CHUNKED_H
#define XS_PROTOCOL_HTTP_CHUNKED_H

#define XS_HTTP_BODY_WINDOW 16384
#define XS_HTTP_PROBE_SMALL 256

/* XRT consumes chunk syntax and data incrementally, but must see the
 * whole trailer block together. Keep only lengths, never a buffer view. */
typedef struct {
	uint16 bytes, lineBytes;
} XS_HttpTrailerScan;

/* An unconsumed suffix on MORE is a previously checked trailer prefix.
 * A final CR needs XRT to check the very next byte, including a non-LF. */
static void XS_HttpRememberTrailer(XS_HttpTrailerScan* scan, cbytes p, size_t n)
{
	if ( !scan || !n || n > XS_HTTP_BODY_WINDOW ) return;
	scan->bytes = (uint16)n;
	size_t line = n;
	while ( line && p[line - 1] != '\n' ) --line;
	scan->lineBytes = p[n - 1] == '\r' ? UINT16_MAX : (uint16)(n - line);
}

/* Only a continuation of the same unfinished field can skip validation.
 * Pass every delimiter and limit crossing to the original reader. When
 * the prefix doubles it is cheaper to parse directly than scan twice. */
static bool XS_HttpTrailerWaiting(XS_HttpTrailerScan* scan, const xnetbuf* buf,
	size_t start, size_t n, const xhttp1bodylimits* limits)
{
	size_t seen = scan->bytes;
	if ( n == seen ) return true;
	scan->bytes = 0;
	if ( n < seen || n >= 2 * seen || n >= limits->MaxTrailer ||
	     scan->lineBytes == UINT16_MAX || scan->lineBytes + n - seen > limits->MaxTrailerLine ) return false;
	xnetspan first;
	if ( xrtNetBufFront(buf, &first) && first.Size >= start + n ) {
		cbytes suffix = first.Data + start + seen;
		if ( memchr(suffix, '\r', n - seen) || memchr(suffix, '\n', n - seen) ) return false;
	} else {
		unsigned char suffix[XS_HTTP_PROBE_SMALL];
		for ( size_t pos = seen; pos < n; ) {
			size_t count = n - pos;
			if ( count > sizeof(suffix) ) count = sizeof(suffix);
			if ( xrtNetBufPeek(buf, start + pos, suffix, count) != count ||
			     memchr(suffix, '\r', count) || memchr(suffix, '\n', count) ) return false;
			pos += count;
		}
	}
	scan->bytes = (uint16)n;
	scan->lineBytes += (uint16)(n - seen);
	return true;
}

/* 仅推进 Reader，不消费接收缓冲。返回 1=完整，0=待续，其余为 HTTP 错误。
 * 探测时产生的 trailer 视图只用于校验，交给脚本前必须重新初始化 Reader。 */
static int XS_HttpProbeView(xhttp1body* body, cbytes data, size_t size, XS_HttpTrailerScan* scan)
{
	while ( size ) {
		xbytesview payload;
		xhttp1errorinfo err;
		size_t used = 0;
		xhttp1bodystatus status = xrtHttp1BodyRead(body, (xbytesview){data, size}, false, &used, &payload, &err);
		if ( used > size ) return 400;
		if ( status == XHTTP1_BODY_DONE ) return 1;
		if ( status == XHTTP1_BODY_ERROR )
			return err.Code == XHTTP1_ERROR_BODY_TOO_LARGE ? 413 : 400;
		if ( status == XHTTP1_BODY_MORE ) {
			if ( used < size ) XS_HttpRememberTrailer(scan, data + used, size - used);
			return 0;
		}
		if ( status != XHTTP1_BODY_DATA || !used ) return 400;
		data += used;
		size -= used;
	}
	return 0;
}

/* 跨段 trailer 必须从未消费的起点连续提交。短前缀先补一个小窗口，
 * 仍不完整时才用完整窗口，避免把后续流水线请求一起复制进来。 */
static int XS_HttpProbeTail(const xnetbuf* buf, xhttp1body* body, size_t avail, bool shortWindow,
	XS_HttpTrailerScan* scan)
{
	unsigned char chunk[XS_HTTP_BODY_WINDOW];
	while ( body->WireBytes < avail ) {
		size_t start = (size_t)body->WireBytes, n = avail - start;
		if ( shortWindow && n > XS_HTTP_PROBE_SMALL ) n = XS_HTTP_PROBE_SMALL;
		if ( n > sizeof(chunk) ) n = sizeof(chunk);
		if ( xrtNetBufPeek(buf, start, chunk, n) != n ) return 500;
		int status = XS_HttpProbeView(body, chunk, n, scan);
		if ( status ) return status;
		if ( start + n == avail ) break;
		if ( body->WireBytes == start && n == sizeof(chunk) ) return 400;
		shortWindow = false;
	}
	return 0;
}

/* 短输入一次合并，避免在字段中间拆开解析。较长输入先借用固定数量的
 * 内存段，跨段的尾部字段或超出段表的剩余输入再走有界复制。 */
static int XS_HttpProbeChunked(const xnetbuf* buf, xhttp1body* body, size_t avail, size_t limit,
	XS_HttpTrailerScan* scan)
{
	if ( avail > limit ) avail = limit;
	if ( body->WireBytes > avail ) return 400;
	if ( body->WireBytes == avail ) return avail == limit ? 413 : 0;
	size_t start = (size_t)body->WireBytes;
	if ( scan && scan->bytes && XS_HttpTrailerWaiting(scan, buf, start, avail - start, &body->Limits) )
		return avail == limit ? 413 : 0;
	if ( avail - start <= XS_HTTP_PROBE_SMALL ) {
		unsigned char small[XS_HTTP_PROBE_SMALL];
		size_t n = avail - start;
		if ( xrtNetBufPeek(buf, start, small, n) != n ) return 500;
		int status = XS_HttpProbeView(body, small, n, scan);
		if ( status ) return status;
	} else {
		xnetspan spans[8];
		size_t count = xrtNetBufSpans(buf, spans, sizeof(spans) / sizeof(spans[0]));
		size_t base = 0;
		for ( size_t i = 0; i < count && base < avail; ++i ) {
			size_t n = spans[i].Size;
			if ( n > avail - base ) n = avail - base;
			size_t off = (size_t)body->WireBytes - base;
			base += n;
			if ( off >= n ) continue;
			int status = XS_HttpProbeView(body, spans[i].Data + off, n - off, scan);
			if ( status ) return status;
			if ( body->WireBytes < base ) break;
		}
		if ( base < avail ) {
			/* 碎片很短时段表也可能在正文中途用尽。 */
			bool shortWindow = base < XS_HTTP_PROBE_SMALL ||
				(body->WireBytes < base && base - body->WireBytes < XS_HTTP_PROBE_SMALL);
			int status = XS_HttpProbeTail(buf, body, avail, shortWindow, scan);
			if ( status ) return status;
		}
	}
	return avail == limit ? 413 : 0;
}

#endif
