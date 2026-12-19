#ifndef XS_PROTOCOL_HTTP_HEAD_H
#define XS_PROTOCOL_HTTP_HEAD_H

/* 只在多块输入中定位空行，checked 之前的字节已经确认不含完整请求头。
 * LF 可能紧接上一批输入，比较时始终包含它前面的三个字节。 */
static size_t XS_HttpHeadEnd(const xnetbuf* buf, xnetspan first, size_t avail, size_t checked)
{
	size_t off = checked < 3 ? 3 : checked;
	while ( off < first.Size ) {
		cbytes lf = memchr(first.Data + off, '\n', first.Size - off);
		if ( !lf ) {
			off = first.Size;
			break;
		}
		off = (size_t)(lf - first.Data) + 1;
		if ( !memcmp(lf - 3, "\r\n\r\n", 4) ) return off;
	}
	while ( off < avail ) {
		size_t lf = xrtNetBufFind(buf, '\n', off);
		if ( lf == XRT_NPOS ) break;
		unsigned char end[4];
		if ( xrtNetBufPeek(buf, lf - 3, end, 4) == 4 && !memcmp(end, "\r\n\r\n", 4) )
			return lf + 1;
		off = lf + 1;
	}
	return 0;
}

/* 单块直接解析。跨块时仅合并当前请求头，由 xrt 验证所有字段和限额。
 * READY 时首块可借用到 PinHead。未收齐时不消费输入，TLS 由
 * XS_HttpWantMore 继续读取。 */
static xhttp1status XS_HttpParseHead(const xnetbuf* buf, xtlsstream* tls, size_t avail,
	size_t checked, xhttp1head* head, const xhttp1limits* limits, xhttp1errorinfo* err, xnetspan* span)
{
	if ( !xrtNetBufFront(buf, span) ) return XHTTP1_ERROR;
	if ( span->Size != avail ) {
		/* 后续正文或流水线也可能使总长度超限，交给 xrt 按头部边界裁决。 */
		if ( limits->MaxHead < 4 || avail > limits->MaxHead ) {
			xhttp1status status = tls ? xrtHttp1RequestParseTls(tls, head, limits, err) :
				xrtHttp1RequestParseBuffer((xnetbuf*)buf, head, limits, err);
			/* xrt 可能已替换首块，不能再借用解析前的地址。 */
			if ( status == XHTTP1_READY && !xrtNetBufFront(buf, span) ) *span = (xnetspan){0};
			return status;
		}
		size_t n = XS_HttpHeadEnd(buf, *span, avail, checked);
		if ( !n ) return XHTTP1_MORE;
		if ( n > span->Size ) {
			bool ok = tls ? xrtTlsStreamPullup(tls, n, span) : xrtNetBufPullup((xnetbuf*)buf, n, span);
			if ( !ok ) return XHTTP1_ERROR;
		}
	}
	return xrtHttp1RequestParse((xbytesview){span->Data, span->Size}, head, limits, err);
}

#endif
