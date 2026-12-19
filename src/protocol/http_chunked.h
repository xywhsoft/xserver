#ifndef XS_PROTOCOL_HTTP_CHUNKED_H
#define XS_PROTOCOL_HTTP_CHUNKED_H

#define XS_HTTP_BODY_WINDOW 16384
#define XS_HTTP_PROBE_SMALL 256

/* 仅推进 Reader，不消费接收缓冲。返回 1=完整，0=待续，其余为 HTTP 错误。
 * 探测时产生的 trailer 视图只用于校验，交给脚本前必须重新初始化 Reader。 */
static int XS_HttpProbeView(xhttp1body* body, cbytes data, size_t size)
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
		if ( status == XHTTP1_BODY_MORE ) return 0;
		if ( status != XHTTP1_BODY_DATA || !used ) return 400;
		data += used;
		size -= used;
	}
	return 0;
}

/* 跨段 trailer 必须从未消费的起点连续提交。短前缀先补一个小窗口，
 * 仍不完整时才用完整窗口，避免把后续流水线请求一起复制进来。 */
static int XS_HttpProbeTail(const xnetbuf* buf, xhttp1body* body, size_t avail, bool shortWindow)
{
	unsigned char chunk[XS_HTTP_BODY_WINDOW];
	while ( body->WireBytes < avail ) {
		size_t start = (size_t)body->WireBytes, n = avail - start;
		if ( shortWindow && n > XS_HTTP_PROBE_SMALL ) n = XS_HTTP_PROBE_SMALL;
		if ( n > sizeof(chunk) ) n = sizeof(chunk);
		if ( xrtNetBufPeek(buf, start, chunk, n) != n ) return 500;
		int status = XS_HttpProbeView(body, chunk, n);
		if ( status ) return status;
		if ( start + n == avail ) break;
		if ( body->WireBytes == start && n == sizeof(chunk) ) return 400;
		shortWindow = false;
	}
	return 0;
}

/* 短输入一次合并，避免在字段中间拆开解析。较长输入先借用固定数量的
 * 内存段，跨段的尾部字段或超出段表的剩余输入再走有界复制。 */
static int XS_HttpProbeChunked(const xnetbuf* buf, xhttp1body* body, size_t avail, size_t limit)
{
	if ( avail > limit ) avail = limit;
	if ( body->WireBytes > avail ) return 400;
	if ( body->WireBytes == avail ) return avail == limit ? 413 : 0;
	size_t start = (size_t)body->WireBytes;
	if ( avail - start <= XS_HTTP_PROBE_SMALL ) {
		unsigned char small[XS_HTTP_PROBE_SMALL];
		size_t n = avail - start;
		if ( xrtNetBufPeek(buf, start, small, n) != n ) return 500;
		int status = XS_HttpProbeView(body, small, n);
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
			int status = XS_HttpProbeView(body, spans[i].Data + off, n - off);
			if ( status ) return status;
			if ( body->WireBytes < base ) break;
		}
		if ( base < avail ) {
			/* 碎片很短时段表也可能在正文中途用尽。 */
			bool shortWindow = base < XS_HTTP_PROBE_SMALL ||
				(body->WireBytes < base && base - body->WireBytes < XS_HTTP_PROBE_SMALL);
			int status = XS_HttpProbeTail(buf, body, avail, shortWindow);
			if ( status ) return status;
		}
	}
	return avail == limit ? 413 : 0;
}

#endif
