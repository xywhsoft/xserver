#ifndef XS_PROTOCOL_HTTP_H
#define XS_PROTOCOL_HTTP_H

/*
 * xs3 HTTP/1.x 驱动（设计 §6.1）
 * - 连接驱动：accept → Read → xrtHttp1RequestParse(Buffer|Tls) → Host 路由
 *   → RequestProc（三态：XS_OK / XS_FALLBACK / XS_TAKEOVER）→ body 余量排空
 *   → keep-alive 循环
 * - 静态层（XS_FALLBACK，GET/HEAD）：路径过滤（解码/穿越/点文件/反斜杠）→
 *   MIME → 自定义头（static.headers）→ 错误页（static.error_pages / 内置）→ SendFile
 * - Custom 旋钮：body_limit / header_limit / path_limit / idle_timeout
 *   （idle_timeout 缺省 XS_IDLE_TIMEOUT_DEFAULT_MS，显式 0 关闭）
 * - 连接生命周期与 idle 保护复用注册表（与 tcp 驱动同构）
 */

#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <mstcpip.h>
#endif

#include "../sdk/xsbase.h"
#include "../core/config.h"
#include "../core/engine.h"
#include "../core/tls.h"
#include "../runtime/registry.h"
#include "../runtime/vhost.h"
#include "../script/script.h"
#include "stream.h"
#include "../proxy/io.h"

#define XS_HTTP_MAX_FIELDS	48
#define XS_HTTP_MAX_TRAILERS	8
#define XS_HTTP_MAX_EXTRA_FIELDS	8
#define XS_HTTP_SENDFILE_CHUNK		(512 * 1024)
#define XS_HTTP_TLS_FILE_CHUNK		(64 * 1024)
#define XS_HTTP_HEAD_RETAIN_LIMIT	(8 * 1024)
#define XS_HTTP_BODY_WINDOW	16384

typedef struct XS_HttpRuntime {
	XS_PConfig proxy;
	XS_ServerInfo*		pServer;
	XS_HostInfo*		pDefaultHost;
	bool			bTls;
	XS_ListenerSlot*	pListenerSlot;
	XS_TlsTable		tTls;
	XS_ConnRegistry		tRegistry;
	XS_ServerGeneration*	pGeneration;
	xhttp1limits		tLimits;
	uint64			iHeaderMs, iBodyMs, iSendMs;
	xhttp1bodylimits	tBodyLimits;
	size_t			iReceiveLimit;	/* 完整请求回调模型的线路硬边界 */
	uint64			iPathLimit;	/* 0 = 默认 2048 */
	/* static.headers 装配期预渲染缓存（每 host 一条；请求路径零字符串处理） */
	struct XS_HttpHostHdrs**	arrHdrCache;	/* 指针数组（每 host 一条） */
	uint32			iHdrCacheCount;
} XS_HttpRuntime;

/* host 的自定义响应头缓存：blob 内 "name\0value\0" 依次排布，字段为借用视图 */
typedef struct XS_HttpHostHdrs {
	bool			bDenyDot;
	bool			bScript;
	xroot			pRoot;		/* 锚定 host 根，所有静态文件操作都在根内解析 */
	char*			sBlob;		/* 持久分配，随 runtime 释放 */
	size_t			iBlobSize;
	xhttpfield		arrFields[XS_HTTP_MAX_EXTRA_FIELDS];
	uint32			iCount;
} XS_HttpHostHdrs;

typedef struct XS_HttpRecord {
	XS_ConnRecord		tReg;		/* 注册表链（首成员） */
	XS_HttpRuntime*		pRuntime;
	XS_HostInfo*		pHost;		/* 当前请求归属 */
	uint32			iSite;
	xstrview		tPath;
	xhttp1head		tHead;
	xhttp1body		tBody;		/* 探测 chunked 边界后重置，交给回调 */
	xhttp1bodyplan		tPlan;
	xhttpfield		arrTrailers[XS_HTTP_MAX_TRAILERS];
	size_t			iBodyReserved;
	unsigned char*		pHeadData;	/* pin 住 Head 借用的原始字节，覆盖 body 等待期 */
	size_t			iHeadCapacity;
	enum { XS_HTTP_HEAD, XS_HTTP_BODY, XS_HTTP_FILE, XS_HTTP_CLOSING, XS_HTTP_PROXY } iPhase;
	XS_PRoute* route;
	struct XS_PTx* proxy;
	xatomic64		tReadDeadline;	/* worker 写，扫描线程只读 */
	uint64			iSent, iBlockedSince; /* 只由扫描线程访问 */
#if defined(_WIN32) && defined(SIO_TCP_INFO)
	xatomic32		tSendProbe;
	uint64			iProbeSent;	/* 扫描线程记录所属的 XRT 完成量 */
	uint64			iWireSent;	/* Worker 独占 TCP 累计值 */
	uint32			iWireRetrans;
#endif
	bool			bQueued, bClosed, bEnd, bPaused, bDriving, bReadAgain;
	bool			bWriteFailed;	/* 响应开始后任一写失败：禁止复用连接 */
	/* 静态文件发送状态。TCP 持有文件和偏移；TLS 额外持有一个小的
	 * 可重用明文块。状态随连接记录存活，Close 终态可统一回收。 */
	xfile			hSendFile;
	const unsigned char*	pSendMem;	/* VFS 内存发送源（借用，不释放）；hSendFile 为空时生效 */
	uint64			iSendOffset;
	uint64			iSendRemaining;
	unsigned char*		pSendData;
	size_t			iSendDataSize;
	size_t			iSendDataOffset;
	bool			bSendPumping;
	bool			bSendWake;
	bool			bSendQueuedAll;
	bool			bSendClose;
} XS_HttpRecord;

static void XS_HttpFileSourceRelease(XS_HttpRecord* pRec)
{
	if ( pRec == NULL ) return;
	if ( pRec->hSendFile != NULL ) xrtClose(pRec->hSendFile);
	pRec->hSendFile = NULL;
	pRec->pSendMem = NULL;
	xrtFree(pRec->pSendData);
	pRec->pSendData = NULL;
	pRec->iSendDataSize = 0;
	pRec->iSendDataOffset = 0;
}

static void XS_HttpFileStateReset(XS_HttpRecord* pRec)
{
	if ( pRec == NULL ) return;
	XS_HttpFileSourceRelease(pRec);
	pRec->iSendOffset = 0;
	pRec->iSendRemaining = 0;
	pRec->bSendPumping = false;
	pRec->bSendWake = false;
	pRec->bSendQueuedAll = false;
	pRec->bSendClose = false;
}

static bool XS_HttpRecordRetain(XS_HttpRecord* pRec)
{
	return pRec != NULL && xrtRefRetain(&pRec->tReg.iReferences) > 0;
}

static void XS_HttpReleaseBody(XS_HttpRecord* r)
{
	if ( !r->iBodyReserved ) return;
	(void)XS_ByteBudgetRelease(&g_XS_HttpBodies, r->iBodyReserved);
	r->iBodyReserved = 0;
}

static void XS_HttpRecordRelease(XS_HttpRecord* pRec)
{
	if ( !pRec || xrtRefRelease(&pRec->tReg.iReferences) != 0 ) return;
	XS_HttpFileStateReset(pRec);
	XS_HttpReleaseBody(pRec);
	xrtFree(pRec->pHeadData);
	XS_StreamFree(&pRec->tReg);
}

/* ============================================================
 * 传输抽象（tcp / tls 双形态）
 * ============================================================ */

static xnetresult XS_HttpSend(XS_ConnRecord* pReg, const void* pData, size_t iSize)
{
	size_t iWritten = 0;

	if ( pReg->pTls != NULL ) {
		return xrtTlsStreamSend(pReg->pTls, pData, iSize, &iWritten) == XTLS_OK &&
		       iWritten == iSize ? XNET_RESULT_OK : XNET_RESULT_ERROR;
	}
	return xrtNetStreamSend(pReg->pTcp, pData, iSize);
}

static bool XS_HttpConsume(XS_HttpRecord* r, size_t size)
{
	if ( r->tReg.pTls ) return xrtTlsStreamConsume(r->tReg.pTls, size);
	/* 续处理在 Read 回调外，需同步刷新 ReadBlocked 和可用字节快照。 */
	if ( r->bPaused ) return xrtNetStreamConsume(r->tReg.pTcp, size) == size;
	return xrtNetBufConsume((xnetbuf*)xrtNetStreamBuffer(r->tReg.pTcp), size) == size;
}

static const xnetbuf* XS_HttpBuffer(XS_HttpRecord* pRec)
{
	return pRec->tReg.pTls ? xrtTlsStreamBuffer(pRec->tReg.pTls) :
		xrtNetStreamBuffer(pRec->tReg.pTcp);
}

static size_t XS_HttpAvail(XS_HttpRecord* pRec)
{
	const xnetbuf* pBuf = XS_HttpBuffer(pRec);
	return pBuf ? xrtNetBufSize(pBuf) : 0;
}

static xhttp1status XS_HttpParseHead(XS_HttpRecord* pRec, xhttp1errorinfo* pErr)
{
	if ( pRec->tReg.pTls != NULL ) {
		return xrtHttp1RequestParseTls(pRec->tReg.pTls, &pRec->tHead, &pRec->pRuntime->tLimits, pErr);
	}
	return xrtHttp1RequestParseBuffer((xnetbuf*)xrtNetStreamBuffer(pRec->tReg.pTcp),
		&pRec->tHead, &pRec->pRuntime->tLimits, pErr);
}

static uint16 XS_HttpHeadErrorStatus(xhttp1error iError)
{
	switch ( iError ) {
	case XHTTP1_ERROR_HEAD_TOO_LARGE:
	case XHTTP1_ERROR_START_LINE_TOO_LARGE:
	case XHTTP1_ERROR_FIELD_LINE_TOO_LARGE:
	case XHTTP1_ERROR_TOO_MANY_FIELDS:
		return 431;
	default:
		return 400;
	}
}

/* XRT 的请求头视图借用连续输入。消费接收缓冲前复制一次，按偏移重定位；
 * 若后端返回非连续输入或外部视图，退回在副本上解析。 */
static bool XS_HttpPinView(xstrview* v, const unsigned char* src, const char* dst, size_t n)
{
	if ( !v->Data ) return v->Size == 0;
	uintptr_t off = (uintptr_t)v->Data - (uintptr_t)src;
	if ( off > n || v->Size > n - off ) return false;
	v->Data = dst + off;
	return true;
}

static bool XS_HttpPinHead(XS_HttpRecord* pRec, xhttp1errorinfo* pErr)
{
	xhttp1head* h = &pRec->tHead;
	size_t iBytes = h->Bytes, count = h->FieldCount;
	size_t fields = count * sizeof(xhttpfield);
	const xnetbuf* pBuf = XS_HttpBuffer(pRec);
	xnetspan span;

	/* 解析时用栈上字段表。只把实际字段与头部字节一起保留，供跨回调使用。 */
	if ( !pBuf || !iBytes || count > XS_HTTP_MAX_FIELDS || iBytes > SIZE_MAX - fields ) return false;
	if ( pRec->iHeadCapacity < fields + iBytes ) {
		unsigned char* data = xrtRealloc(pRec->pHeadData, fields + iBytes);
		if ( !data ) return false;
		pRec->pHeadData = data;
		pRec->iHeadCapacity = fields + iBytes;
	}
	unsigned char* data = pRec->pHeadData + fields;
	xhttpfield* saved = (xhttpfield*)pRec->pHeadData;
	if ( xrtNetBufFront(pBuf, &span) && span.Size >= iBytes ) {
		const char* dst = (const char*)data;
		memcpy(data, span.Data, iBytes);
		memcpy(saved, h->Fields, fields);
		h->Fields = saved;
		h->FieldCapacity = count;
		bool ok = XS_HttpPinView(&h->Method, span.Data, dst, iBytes) &&
			XS_HttpPinView(&h->Target, span.Data, dst, iBytes) &&
			XS_HttpPinView(&h->Reason, span.Data, dst, iBytes);
		for ( size_t i = 0; ok && i < count; i++ ) {
			ok = XS_HttpPinView(&saved[i].Name, span.Data, dst, iBytes) &&
				XS_HttpPinView(&saved[i].Value, span.Data, dst, iBytes);
		}
		if ( ok ) return true;
	} else if ( xrtNetBufPeek(pBuf, 0, data, iBytes) != iBytes ) return false;
	xrtHttp1HeadInit(h, saved, count);
	return xrtHttp1RequestParse((xbytesview){data, iBytes}, h, &pRec->pRuntime->tLimits, pErr) ==
		XHTTP1_READY;
}

/* ============================================================
 * 响应写出（静态层与错误页专用；业务响应由脚本自建）
 * ============================================================ */

typedef struct XS_HttpResp {
	uint16		iStatus;
	const char*	sContentType;
	uint64		iContentLength;
	xhttpfield	arrExtra[8];	/* 追加响应头（借用视图，随本次调用存活） */
	size_t		iExtraCount;
	bool		bHeadOnly;
} XS_HttpResp;

static bool XS_HttpRespond(XS_HttpRecord* pRec, XS_HttpResp* pResp)
{
	unsigned char arrHead[2048];
	unsigned char* pHead = arrHead;
	xhttpfield arrFields[16];
	size_t iFieldCount = 0;
	size_t i;
	xstrview tReason;
	size_t iSize = 0;
	xhttpversion eVersion;
	char arrLen[32];
	bool bResult;

	snprintf(arrLen, sizeof(arrLen), "%llu", (unsigned long long)pResp->iContentLength);
	arrFields[iFieldCount].Name = XRT_STR_LITERAL("Content-Length");
	arrFields[iFieldCount].Value = xrtStrViewN(arrLen, strlen(arrLen));
	iFieldCount++;
	if ( pResp->sContentType != NULL ) {
		arrFields[iFieldCount].Name = XRT_STR_LITERAL("Content-Type");
		arrFields[iFieldCount].Value = xrtStrView(pResp->sContentType);
		iFieldCount++;
	}
	for ( i = 0; i < pResp->iExtraCount && iFieldCount < 16; i++ ) {
		arrFields[iFieldCount++] = pResp->arrExtra[i];
	}
	tReason = xrtHttpStatusText(pResp->iStatus);
	eVersion = pRec->tHead.Version == XHTTP_VERSION_1_0 ?
		XHTTP_VERSION_1_0 : XHTTP_VERSION_1_1;
	if ( !xrtHttp1ResponseWrite(eVersion, pResp->iStatus, tReason,
		arrFields, iFieldCount, NULL, 0, &iSize) ) {
		return false;
	}
	if ( iSize > sizeof(arrHead) ) {
		pHead = (unsigned char*)xrtMalloc(iSize);
		if ( pHead == NULL ) return false;
	}
	bResult = xrtHttp1ResponseWrite(eVersion, pResp->iStatus, tReason,
		arrFields, iFieldCount, pHead, iSize, &iSize) &&
		XS_HttpSend(&pRec->tReg, pHead, iSize) == XNET_RESULT_OK;
	if ( pHead != arrHead ) xrtFree(pHead);
	return bResult;
}

static const char* XS_HttpMime(const char* sName);

static bool XS_HttpStaticHeaderReserved(xstrview tName)
{
	static const xstrview arrReserved[] = {
		XRT_STR_LITERAL("Content-Length"),
		XRT_STR_LITERAL("Content-Type"),
		XRT_STR_LITERAL("Transfer-Encoding"),
		XRT_STR_LITERAL("Connection"),
		XRT_STR_LITERAL("Keep-Alive"),
		XRT_STR_LITERAL("Upgrade"),
		XRT_STR_LITERAL("Trailer"),
		XRT_STR_LITERAL("Proxy-Connection")
	};
	size_t i;

	for ( i = 0; i < sizeof(arrReserved) / sizeof(arrReserved[0]); i++ ) {
		if ( xrtStrCaseEqual(tName, arrReserved[i]) ) return true;
	}
	return false;
}

static bool XS_HttpErrorPageKeyValid(xstrview tKey)
{
	return tKey.Size == 3 && tKey.Data != NULL &&
	       tKey.Data[0] >= '4' && tKey.Data[0] <= '5' &&
	       tKey.Data[1] >= '0' && tKey.Data[1] <= '9' &&
	       tKey.Data[2] >= '0' && tKey.Data[2] <= '9';
}

static bool XS_HttpSafeRelative(xstrview tPath)
{
	size_t i;

	if ( tPath.Size == 0 || tPath.Data == NULL ) return false;
	for ( i = 0; i < tPath.Size; i++ ) {
		unsigned char c = (unsigned char)tPath.Data[i];

		if ( c == 0 || c < 0x20u || c == 0x7fu || c == '\\' ) return false;
	}
	return xrtPathIsLocal(tPath, XPATH_NATIVE);
}

static xfile XS_HttpRootOpenFile(xroot pRoot, const char* sRel, xfileinfo* pInfo)
{
	xfileoptions tOpt;
	xfile hFile;

	if ( pRoot == NULL || sRel == NULL || sRel[0] == '\0' || pInfo == NULL ) return NULL;
	xrtFileOptionsInit(&tOpt);
	tOpt.Flags = XFILE_READ;
	tOpt.Share = XFILE_SHARE_READ;
	hFile = xrtRootFileOpen(pRoot, sRel, &tOpt);
	if ( hFile == NULL ) return NULL;
	if ( !xrtFileStat(hFile, pInfo) || pInfo->Type != XFILE_TYPE_FILE ) {
		xrtClose(hFile);
		return NULL;
	}
	return hFile;
}

/* VFS 借用视图存活至进程结束，传输队列释放引用时无需回收字节。 */
static void XS_HttpVfsRelease(ptr pContext, cbytes pData, size_t iSize)
{
	(void)pContext; (void)pData; (void)iSize;
}

/* 返回 1=文件与传输队列均已排空，0=等待可写事件，-1=终态失败。
 * 发送 API 可在本调用内同步触发 LowWater/Drain/Writable，bSendPumping
 * 把这种重入合并为一次后续泵送，避免重复收尾。 */
static int XS_HttpPumpFileData(XS_HttpRecord* pRec)
{
	int iResult = 0;

	if ( pRec == NULL || pRec->iPhase != XS_HTTP_FILE ) return -1;
	if ( pRec->bSendPumping ) {
		pRec->bSendWake = true;
		return 0;
	}
	pRec->bSendPumping = true;
	do {
		pRec->bSendWake = false;
		iResult = 0;
		if ( !pRec->bSendQueuedAll && pRec->tReg.pTcp != NULL ) {
			while ( pRec->iSendRemaining > 0 ) {
				size_t iWritable = xrtNetStreamWritable(pRec->tReg.pTcp);
				uint64 iChunk = pRec->iSendRemaining;
				xnetresult eSend;

				if ( iWritable == 0 ) break;
				if ( iChunk > XS_HTTP_SENDFILE_CHUNK ) iChunk = XS_HTTP_SENDFILE_CHUNK;
				if ( iChunk > (uint64)iWritable ) iChunk = (uint64)iWritable;
				if ( iChunk == 0 ) break;
				if ( pRec->pSendMem != NULL ) {
					/* VFS 内存源：直接按可写空间分片发送（零拷贝） */
					eSend = xrtNetStreamSendRef(pRec->tReg.pTcp,
						pRec->pSendMem + pRec->iSendOffset, (size_t)iChunk, XS_HttpVfsRelease, NULL);
				}
				else {
					eSend = xrtNetStreamSendFile(pRec->tReg.pTcp, pRec->hSendFile,
						pRec->iSendOffset, (size_t)iChunk);
				}
				if ( eSend == XNET_RESULT_AGAIN ) break;
				if ( eSend != XNET_RESULT_OK ) {
					iResult = -1;
					break;
				}
				pRec->iSendOffset += iChunk;
				pRec->iSendRemaining -= iChunk;
				XS_RegistryTouch(&pRec->tReg);
			}
		} else if ( !pRec->bSendQueuedAll ) {
			while ( pRec->iSendRemaining > 0 ) {
				xtlsresult eSend;
				size_t iWritten = 0;

				if ( pRec->iSendDataOffset == pRec->iSendDataSize ) {
					size_t iChunk = pRec->iSendRemaining > XS_HTTP_TLS_FILE_CHUNK ?
						XS_HTTP_TLS_FILE_CHUNK : (size_t)pRec->iSendRemaining;
					size_t iRead = 0;

					if ( pRec->pSendMem ) {
						iRead = iChunk;
					} else {
						if ( !pRec->pSendData ) pRec->pSendData = xrtMalloc(XS_HTTP_TLS_FILE_CHUNK);
						if ( !pRec->pSendData ||
						     !xrtRead(pRec->hSendFile, pRec->pSendData, iChunk, &iRead) || !iRead ) {
							iResult = -1;
							break;
						}
					}
					pRec->iSendDataSize = iRead;
					pRec->iSendDataOffset = 0;
				}
				eSend = xrtTlsStreamSend(pRec->tReg.pTls,
					pRec->pSendMem ? pRec->pSendMem + pRec->iSendOffset :
					pRec->pSendData + pRec->iSendDataOffset,
					pRec->iSendDataSize - pRec->iSendDataOffset, &iWritten);
				if ( iWritten > 0 ) {
					pRec->iSendDataOffset += iWritten;
					pRec->iSendOffset += iWritten;
					pRec->iSendRemaining -= iWritten;
					XS_RegistryTouch(&pRec->tReg);
				}
				if ( eSend == XTLS_ERROR || eSend == XTLS_CLOSED ) {
					iResult = -1;
					break;
				}
				if ( pRec->iSendDataOffset < pRec->iSendDataSize ||
				     eSend == XTLS_AGAIN ) break;
			}
		}
		if ( iResult < 0 ) break;
		if ( !pRec->bSendQueuedAll && pRec->iSendRemaining == 0 ) {
			pRec->bSendQueuedAll = true;
			XS_HttpFileSourceRelease(pRec);
		}
		if ( pRec->bSendQueuedAll ) {
			size_t iPending = pRec->tReg.pTls != NULL ?
				xrtTlsStreamPending(pRec->tReg.pTls) :
				xrtNetStreamPending(pRec->tReg.pTcp);

			if ( iPending == 0 ) iResult = 1;
		}
	} while ( iResult == 0 && pRec->bSendWake );
	pRec->bSendPumping = false;
	return iResult;
}

/* IOCP 的下一次读取会预留缓冲尾块。续处理需要在可变缓冲上解析请求头，
 * 因此明文流在离开 Read 前暂停，直到缓存数据处理完才恢复读取。 */
static void XS_HttpPause(XS_HttpRecord* r)
{
	if ( r->tReg.pTcp && !r->bPaused ) {
		xrtNetStreamPause(r->tReg.pTcp);
		r->bPaused = true;
	}
}

static void XS_HttpResume(XS_HttpRecord* r)
{
	if ( r->bPaused && !r->bQueued && !r->bClosed && r->iPhase != XS_HTTP_FILE && !r->proxy ) {
		r->bPaused = false;
		(void)xrtNetStreamResume(r->tReg.pTcp);
	}
}

/* 接管磁盘句柄，内存视图仍归 VFS。两类发送源共用发送状态 和终态。 */
static bool XS_HttpSendFileData(XS_HttpRecord* pRec, xfile hFile, const unsigned char* pMem, uint64 iSize)
{
	int iPreviousPhase = pRec->iPhase;
	if ( iPreviousPhase == XS_HTTP_FILE || !iSize || (!hFile && !pMem) ) {
		if ( hFile ) xrtClose(hFile);
		return false;
	}
	pRec->hSendFile = hFile;
	pRec->pSendMem = pMem;
	pRec->iSendRemaining = iSize;
	pRec->iPhase = XS_HTTP_FILE;
	int iPump = XS_HttpPumpFileData(pRec);
	if ( iPump != 0 ) {
		XS_HttpFileStateReset(pRec);
		pRec->iPhase = iPreviousPhase;
	} else XS_HttpPause(pRec);
	return iPump >= 0;
}

static xvalue* XS_HttpStaticCfg(XS_HostInfo* pHost)
{
	if ( pHost == NULL || pHost->Custom == NULL ) {
		return NULL;
	}
	return xrtValueObjectGet(pHost->Custom, XRT_STR_LITERAL("static"));
}

/* 错误页：优先 static.error_pages.<code>（host 根相对文件），缺省内置极简页 */
static void XS_HttpErrorPage(XS_HttpRecord* pRec, uint16 iStatus)
{
	char arrBody[256];
	XS_HttpResp tResp;
	xvalue* pStatic = XS_HttpStaticCfg(pRec->pHost);
	xvalue* pPages = NULL;
	int iLen;

	if ( pStatic != NULL ) {
		char arrKey[8];
		xvalue* pPath;

		snprintf(arrKey, sizeof(arrKey), "%u", (unsigned)iStatus);
		pPages = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("error_pages"));
		if ( pPages != NULL &&
		     (pPath = xrtValueObjectGet(pPages, xrtStrViewN(arrKey, strlen(arrKey)))) != NULL ) {
			xstrview tRel;
			if ( xrtValueGetString(pPath, &tRel) && tRel.Size > 0 && tRel.Size < 512 ) {
				char arrRel[512];
				const XS_HttpHostHdrs* pSite = pRec->pRuntime->arrHdrCache[pRec->iSite];
				xfile hFile;
				xfileinfo tInfo;
				bool bHeadOnly;

				memcpy(arrRel, tRel.Data, tRel.Size);
				arrRel[tRel.Size] = '\0';
				hFile = pSite != NULL && pSite->pRoot != NULL &&
					XS_HttpSafeRelative(tRel) ?
					XS_HttpRootOpenFile(pSite->pRoot, arrRel, &tInfo) : NULL;
				if ( hFile != NULL ) {
					bHeadOnly = pRec->tHead.MethodCode == XHTTP_METHOD_HEAD;
					memset(&tResp, 0, sizeof(tResp));
					tResp.iStatus = iStatus;
					tResp.sContentType = strchr(arrRel, '.') != NULL
						? XS_HttpMime(arrRel) : "text/html; charset=utf-8";
					tResp.iContentLength = tInfo.Size;
					tResp.bHeadOnly = bHeadOnly;
					if ( pSite->iCount > 0 ) {
						memcpy(tResp.arrExtra, pSite->arrFields,
							sizeof(xhttpfield) * pSite->iCount);
						tResp.iExtraCount = pSite->iCount;
					}
					if ( !XS_HttpRespond(pRec, &tResp) ) {
						pRec->bWriteFailed = true;
					} else if ( !bHeadOnly && tInfo.Size > 0 ) {
						if ( !XS_HttpSendFileData(pRec, hFile, NULL, tInfo.Size) ) {
							pRec->bWriteFailed = true;
						}
						hFile = NULL;	/* SendFileData 无论成败都接管 */
					}
					if ( hFile != NULL ) xrtClose(hFile);
					return;
				}
			}
		}
	}
	iLen = snprintf(arrBody, sizeof(arrBody),
		"<!DOCTYPE html><html><head><title>%u</title></head><body><h1>%u</h1><hr>xs</body></html>",
		(unsigned)iStatus, (unsigned)iStatus);
	memset(&tResp, 0, sizeof(tResp));
	tResp.iStatus = iStatus;
	tResp.sContentType = "text/html; charset=utf-8";
	tResp.iContentLength = (uint64)iLen;
	tResp.bHeadOnly = pRec->tHead.MethodCode == XHTTP_METHOD_HEAD;
	if ( !XS_HttpRespond(pRec, &tResp) ||
	     (!tResp.bHeadOnly &&
	      XS_HttpSend(&pRec->tReg, arrBody, (size_t)iLen) != XNET_RESULT_OK) ) {
		pRec->bWriteFailed = true;
	}
}

/* 磁盘和包使用相同的响应头及完成语义。非空 hFile 在这里移交或关闭。 */
static void XS_HttpServeFile(XS_HttpRecord* pRec, const char* sName, uint64 iSize,
	xfile hFile, const unsigned char* pMem)
{
	const XS_HttpHostHdrs* pSite = pRec->pRuntime->arrHdrCache[pRec->iSite];
	XS_HttpResp tResp = {0};
	tResp.iStatus = 200;
	tResp.sContentType = XS_HttpMime(sName);
	tResp.iContentLength = iSize;
	tResp.bHeadOnly = pRec->tHead.MethodCode == XHTTP_METHOD_HEAD;
	memcpy(tResp.arrExtra, pSite->arrFields, sizeof(xhttpfield) * pSite->iCount);
	tResp.iExtraCount = pSite->iCount;
	if ( !XS_HttpRespond(pRec, &tResp) ) {
		pRec->bWriteFailed = true;
	} else if ( !tResp.bHeadOnly && iSize ) {
		if ( !XS_HttpSendFileData(pRec, hFile, pMem, iSize) ) pRec->bWriteFailed = true;
		return;
	}
	if ( hFile ) xrtClose(hFile);
}

/* false 仅表示未命中。已索引但不可读的文件不应伪装为 404。 */
static bool XS_HttpVfsServe(XS_HttpRecord* pRec, const char* sRel)
{
	const char* sPath = pRec->pHost->Path;
	char aPack[XS_VFS_MAX_PATH_BYTES + 1];
	if ( !XS_VfsActive() || !sPath || !*sPath || !*sRel || *sRel == '/' ) return false;
	const char* sApp = xsAppPath();
	size_t nApp = sApp ? strlen(sApp) : 0;
	if ( nApp && strncmp(sPath, sApp, nApp) == 0 &&
	     (sPath[nApp] == '/' || sPath[nApp] == '\\') ) sPath += nApp + 1;
	size_t n = strlen(sPath), m = strlen(sRel);
	if ( !n || n >= XS_VFS_MAX_PATH_BYTES || m > XS_VFS_MAX_PATH_BYTES - n - 1 ) return false;
	for ( size_t i = 0; i < n; i++ ) aPack[i] = sPath[i] == '\\' ? '/' : sPath[i];
	aPack[n] = '/';
	memcpy(aPack + n + 1, sRel, m + 1);
	int iEntry = XS_VfsLookup(aPack);
	if ( iEntry < 0 ) return false;
	size_t iSize;
	bool bFull = false;
	const unsigned char* pMem = XS_VfsEntryRead(iEntry, &iSize, &bFull);
	if ( pMem ) XS_HttpServeFile(pRec, sRel, iSize, NULL, pMem);
	else XS_HttpErrorPage(pRec, bFull ? 503 : 500);
	return true;
}

/* ============================================================
 * 静态层（XS_FALLBACK，仅 GET/HEAD）
 * ============================================================ */

static const char* XS_HttpMime(const char* sName)
{
	static const struct { const char* sExt; const char* sMime; } arrMime[] = {
		{ ".html", "text/html; charset=utf-8" }, { ".htm", "text/html; charset=utf-8" },
		{ ".css", "text/css; charset=utf-8" }, { ".js", "text/javascript; charset=utf-8" },
		{ ".json", "application/json; charset=utf-8" }, { ".txt", "text/plain; charset=utf-8" },
		{ ".xml", "application/xml; charset=utf-8" }, { ".svg", "image/svg+xml" },
		{ ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
		{ ".gif", "image/gif" }, { ".ico", "image/x-icon" }, { ".pdf", "application/pdf" },
		{ ".woff", "font/woff" }, { ".woff2", "font/woff2" }, { ".mp4", "video/mp4" },
		{ ".zip", "application/zip" },
	};
	size_t i;
	size_t j;

	for ( j = 0; sName[j] != '\0'; j++ ) {}
	for ( ; j > 0 && sName[j] != '.'; j-- ) {}
	if ( j == 0 ) {
		return "application/octet-stream";
	}
	for ( i = 0; i < sizeof(arrMime) / sizeof(arrMime[0]); i++ ) {
		const char* sLeft = sName + j;
		const char* sRight = arrMime[i].sExt;
		size_t k = 0;

		for ( ; ; k++ ) {
			unsigned char a = (unsigned char)sLeft[k];
			unsigned char b = (unsigned char)sRight[k];

			if ( a >= 'A' && a <= 'Z' ) a = (unsigned char)(a + ('a' - 'A'));
			if ( b >= 'A' && b <= 'Z' ) b = (unsigned char)(b + ('a' - 'A'));
			if ( a != b || a == 0 ) break;
		}
		if ( sLeft[k] == '\0' && sRight[k] == '\0' ) {
			return arrMime[i].sMime;
		}
	}
	return "application/octet-stream";
}

static str XS_HttpHostRoot(XS_HostInfo* pHost)
{
	if ( pHost->Path == NULL ) {
		return xrtStrDup(XS_AppPath());
	}
	if ( xrtPathIsAbs(pHost->Path) ) {
		return xrtStrDup(pHost->Path);
	}
	return xrtPathJoin(XS_AppPath(), pHost->Path);
}

static void XS_HttpStatic(XS_HttpRecord* pRec)
{
	XS_HttpRuntime* pRuntime = pRec->pRuntime;
	const XS_HttpHostHdrs* pSite;
	xstrview tTarget = pRec->tPath;
	char arrPath[512];
	char* sDecoded = NULL;
	char* sRel = NULL;
	char* sIndexPath = NULL;
	const char* sSelected = NULL;
	xfile hFile = NULL;
	xfileinfo tInfo;
	size_t iEncoded;
	size_t iDecoded = 0;
	size_t iStart;
	size_t i;
	bool bDirectory = false;
	char arrIndex[512];

	if ( (pRec->tHead.MethodCode != XHTTP_METHOD_GET) &&
	     (pRec->tHead.MethodCode != XHTTP_METHOD_HEAD) ) {
		XS_HttpErrorPage(pRec, 405);
		return;
	}
	for ( iEncoded = 0;
	      iEncoded < tTarget.Size && tTarget.Data[iEncoded] != '?';
	      iEncoded++ ) {}
	if ( iEncoded == 0 || iEncoded == SIZE_MAX ) {
		XS_HttpErrorPage(pRec, 400);
		return;
	}
	sDecoded = iEncoded < sizeof(arrPath) ? arrPath : (char*)xrtMalloc(iEncoded + 1u);
	if ( sDecoded == NULL ) {
		XS_HttpErrorPage(pRec, 500);
		goto cleanup;
	}
	if ( !xrtPercentDecode(xrtStrViewN(tTarget.Data, iEncoded),
		sDecoded, iEncoded, &iDecoded) ) {
		XS_HttpErrorPage(pRec, 400);
		goto cleanup;
	}
	sDecoded[iDecoded] = '\0';
	if ( pRuntime->iPathLimit > 0 && iDecoded > pRuntime->iPathLimit ) {
		XS_HttpErrorPage(pRec, 414);
		goto cleanup;
	}
	if ( iDecoded == 0 || sDecoded[0] != '/' ) {
		XS_HttpErrorPage(pRec, 400);
		goto cleanup;
	}
	if ( iDecoded > 1 && sDecoded[1] == '/' ) {
		XS_HttpErrorPage(pRec, 403);
		goto cleanup;
	}
	for ( i = 0; i < iDecoded; i++ ) {
		unsigned char c = (unsigned char)sDecoded[i];

		if ( c == 0 || c < 0x20u || c == 0x7fu ) {
			XS_HttpErrorPage(pRec, 400);
			goto cleanup;
		}
		if ( c == '\\' ) {
			XS_HttpErrorPage(pRec, 403);
			goto cleanup;
		}
	}
	sRel = sDecoded + 1;
	if ( sRel[0] != '\0' && !xrtPathIsLocal(
		xrtStrViewN(sRel, iDecoded - 1u), XPATH_NATIVE) ) {
		XS_HttpErrorPage(pRec, 403);
		goto cleanup;
	}

	/* 词法检查负责策略，xroot 负责最终的链接/重解析点根约束。 */
	{
		pSite = pRuntime->arrHdrCache[pRec->iSite];
		iStart = 1;
		for ( i = 1; i <= iDecoded; i++ ) {
			if ( i == iDecoded || sDecoded[i] == '/' ) {
				size_t iLen = i - iStart;

				if ( iLen == 2 && sDecoded[iStart] == '.' && sDecoded[iStart + 1] == '.' ) {
					XS_HttpErrorPage(pRec, 403);
					goto cleanup;
				}
				if ( pSite->bDenyDot && iLen > 0 && sDecoded[iStart] == '.' ) {
					XS_HttpErrorPage(pRec, 403);
					goto cleanup;
				}
				iStart = i + 1;
			}
		}
	}

	/* 根目录、磁盘目录和包目录共用一份索引遍历，每个候选仍先查磁盘。 */
	if ( !*sRel ) {
		bDirectory = true;
	} else if ( !pSite->pRoot || !xrtRootStat(pSite->pRoot, sRel, true, &tInfo) ) {
		if ( XS_HttpVfsServe(pRec, sRel) ) goto cleanup;
		if ( !XS_VfsActive() || sDecoded[iDecoded - 1] != '/' ) {
			XS_HttpErrorPage(pRec, 404);
			goto cleanup;
		}
		bDirectory = true;
	} else if ( tInfo.Type == XFILE_TYPE_DIRECTORY ) {
		bDirectory = true;
	} else if ( tInfo.Type != XFILE_TYPE_FILE ) {
		XS_HttpErrorPage(pRec, 404);
		goto cleanup;
	}

	if ( bDirectory ) {
		xvalue* pStatic = XS_HttpStaticCfg(pRec->pHost);
		xvalue* pIndex = pStatic != NULL ?
			xrtValueObjectGet(pStatic, XRT_STR_LITERAL("index")) : NULL;
		size_t iCount = pIndex != NULL && xrtValueType(pIndex) == XVALUE_ARRAY ?
			xrtValueCount(pIndex) : 1u;
		size_t iIdx;

		for ( iIdx = 0; iIdx < iCount && hFile == NULL; iIdx++ ) {
			xstrview tName;
			bool bHas;
			size_t iBase = strlen(sRel);
			size_t iNeed;

			if ( pIndex != NULL && xrtValueType(pIndex) == XVALUE_ARRAY ) {
				xvalue* pItem = xrtValueArrayGet(pIndex, iIdx);
				bHas = pItem != NULL && xrtValueGetString(pItem, &tName);
			} else {
				tName = XRT_STR_LITERAL("index.html");
				bHas = true;
			}
			if ( !bHas || !XS_HttpSafeRelative(tName) || tName.Data[0] == '.' ||
			     iBase > SIZE_MAX - tName.Size - 2u ) continue;
			iNeed = iBase + (iBase > 0 ? 1u : 0u) + tName.Size + 1u;
			sIndexPath = iNeed <= sizeof(arrIndex) ? arrIndex : (char*)xrtMalloc(iNeed);
			if ( sIndexPath == NULL ) {
				XS_HttpErrorPage(pRec, 500);
				goto cleanup;
			}
			if ( iBase > 0 ) {
				memcpy(sIndexPath, sRel, iBase);
				/* 仅在需要时补分隔：尾斜杠请求（/dir/）拼出规范
				 * dir/index.html，磁盘与包内条目路径一致 */
				if ( sIndexPath[iBase - 1] != '/' )
					sIndexPath[iBase++] = '/';
			}
			memcpy(sIndexPath + iBase, tName.Data, tName.Size);
			sIndexPath[iBase + tName.Size] = '\0';
			hFile = XS_HttpRootOpenFile(pSite->pRoot, sIndexPath, &tInfo);
			if ( hFile == NULL ) {
				if ( XS_HttpVfsServe(pRec, sIndexPath) ) goto cleanup;
				if ( sIndexPath != arrIndex ) xrtFree(sIndexPath);
				sIndexPath = NULL;
			} else {
				sSelected = sIndexPath;
			}
		}
		if ( hFile == NULL ) {
			XS_HttpErrorPage(pRec, 404);
			goto cleanup;
		}
	} else {
		sSelected = sRel;
		hFile = XS_HttpRootOpenFile(pSite->pRoot, sSelected, &tInfo);
		if ( hFile == NULL ) {
			if ( XS_HttpVfsServe(pRec, sSelected) ) goto cleanup;
			XS_HttpErrorPage(pRec, 404);
			goto cleanup;
		}
	}

	XS_HttpServeFile(pRec, sSelected, tInfo.Size, hFile, NULL);

cleanup:
	if ( sIndexPath != arrIndex ) xrtFree(sIndexPath);
	if ( sDecoded != arrPath ) xrtFree(sDecoded);
}

/* ============================================================
 * body 排空与 keep-alive 循环
 * ============================================================ */

/* 探针只推进 Reader。限制读取窗口，未完成的 trailer 从原偏移重试。
 * 返回 1=完整，0=待续，其他值为应答状态。 */
static int XS_HttpProbeChunked(XS_HttpRecord* r, size_t avail)
{
	unsigned char chunk[XS_HTTP_BODY_WINDOW];
	xhttp1body* body = &r->tBody;
	size_t limit = r->pRuntime->iReceiveLimit;
	if ( avail > limit ) avail = limit;
	if ( body->WireBytes > avail ) return 400;
	while ( body->WireBytes < avail ) {
		size_t start = (size_t)body->WireBytes, n = avail - start;
		if ( n > sizeof(chunk) ) n = sizeof(chunk);
		if ( xrtNetBufPeek(XS_HttpBuffer(r), start, chunk, n) != n ) return 500;
		size_t pos = 0;
		while ( pos < n ) {
			xbytesview input = {chunk + pos, n - pos}, data;
			xhttp1errorinfo err;
			size_t used = 0;
			xhttp1bodystatus status = xrtHttp1BodyRead(body, input, false, &used, &data, &err);
			if ( used > input.Size ) return 400;
			if ( status == XHTTP1_BODY_DONE ) return 1;
			if ( status == XHTTP1_BODY_ERROR )
				return err.Code == XHTTP1_ERROR_BODY_TOO_LARGE ? 413 : 400;
			if ( status == XHTTP1_BODY_FIELDS ) return 400;
			if ( !used ) {
				if ( status != XHTTP1_BODY_MORE || input.Size == sizeof(chunk) ) return 400;
				if ( start + n == avail ) return avail == limit ? 413 : 0;
				break;	/* 本窗口在 trailer 中间结束，下一窗口补齐 */
			}
			pos += used;
		}
	}
	return avail == limit ? 413 : 0;
}

/* 只给当前请求记账。定长在头部完成时全额预留，分块等待时含未闭合的
 * trailer，完成时严格截到首条消息末尾，不能计入同批到达的下一条请求。 */
static int XS_HttpBodyReady(XS_HttpRecord* r, size_t* wire)
{
	if ( r->tPlan.Mode == XHTTP1_BODY_NONE ) {
		*wire = 0;
		return 1;
	}
	size_t avail = XS_HttpAvail(r);
	int ready;
	if ( r->tPlan.Mode == XHTTP1_BODY_FIXED ) {
		*wire = (size_t)r->tPlan.Length;
		ready = avail >= *wire;
	} else {
		ready = XS_HttpProbeChunked(r, avail);
		if ( ready > 1 ) return ready;
		*wire = ready ? (size_t)r->tBody.WireBytes : avail;
		if ( ready && !xrtHttp1BodyInit(&r->tBody, &r->tPlan, r->arrTrailers,
			XS_HTTP_MAX_TRAILERS, &r->pRuntime->tBodyLimits) ) return 500;
	}
	if ( g_XS_HttpBodies.Limit && *wire > r->iBodyReserved ) {
		if ( !XS_ByteBudgetReserve(&g_XS_HttpBodies, *wire - r->iBodyReserved) ) return 503;
		r->iBodyReserved = *wire;
	}
	return ready;
}

/* 关闭时不再复用连接。若保留已发布明文，TLS 会暂停底层读取，
 * 后续 close_notify 或 EOF 只能等到关闭定时器才有机会收尾。 */
static void XS_HttpDiscardTlsInput(XS_HttpRecord* r)
{
	size_t n = XS_HttpAvail(r);
	if ( n && !XS_HttpConsume(r, n) ) (void)xrtTlsStreamAbort(r->tReg.pTls);
}

static void XS_HttpFinishRequestNow(XS_HttpRecord* pRec, bool bClose)
{
	xrtHttp1HeadInit(&pRec->tHead, NULL, 0);
	pRec->pHost = NULL;
	pRec->tReg.pHost = NULL;
	pRec->iPhase = bClose ? XS_HTTP_CLOSING : XS_HTTP_HEAD;
	pRec->bWriteFailed = false;
	/* 普通请求复用小 header 缓冲；偶发的大 Header 不保留到长连接终态。 */
	if ( pRec->iHeadCapacity > XS_HTTP_HEAD_RETAIN_LIMIT ) {
		xrtFree(pRec->pHeadData);
		pRec->pHeadData = NULL;
		pRec->iHeadCapacity = 0;
	}
	if ( bClose ) {
		if ( pRec->tReg.pTls != NULL ) {
			(void)xrtTlsStreamClose(pRec->tReg.pTls);
			XS_HttpDiscardTlsInput(pRec);
		} else {
			(void)xrtNetStreamClose(pRec->tReg.pTcp);
		}
	}
}

static void XS_HttpFinishRequest(XS_HttpRecord* pRec, bool bClose)
{
	/* 自定义大错误页可在任意解析错误路径上启动异步发送。此时
	 * 只记录请求终态，待声明的 Content-Length 全部排空后再真正 Close。 */
	if ( pRec->iPhase == XS_HTTP_FILE ) {
		pRec->bSendClose = pRec->bSendClose || bClose;
		return;
	}
	XS_HttpFinishRequestNow(pRec, bClose);
}

/* TAKEOVER 后仍保留框架终态事件：应用负责最终 Close，框架在 Close 中 Destroy。
 * Read 必须为 NULL，否则 xrt 会进入 push 模式并拒绝应用的 pull/Future 读取。 */

static void XS_PDrive(struct XS_PTx* t);

static void XS_HttpOnEnd(xnetstream* stream, ptr data)
{
	XS_HttpRecord* r = data;
	r->bEnd = true;
	if ( r->proxy ) { XS_PDrive(r->proxy); return; }
	if ( !r->bQueued ) (void)xrtNetStreamClose(stream);
}

static void XS_HttpTlsOnEnd(xtlsstream* stream, ptr data)
{
	XS_HttpRecord* r = data;
	r->bEnd = true;
	if ( r->proxy ) { XS_PDrive(r->proxy); return; }
	if ( !r->bQueued ) (void)xrtTlsStreamClose(stream);
}

static void XS_HttpClosed(XS_HttpRecord* r)
{
	r->bClosed = true;
	if ( r->proxy ) XS_PDrive(r->proxy);
	XS_RegistryRemove(r->tReg.pRegistry, &r->tReg);
	if ( r->tReg.pTcp ) xrtNetStreamDestroy(r->tReg.pTcp);
	else xrtTlsStreamDestroy(r->tReg.pTls);
	XS_HttpRecordRelease(r);
}

static void XS_HttpOnClose(xnetstream* stream, xnetresult result, const xerror* error, ptr data)
{
	(void)stream; (void)result; (void)error;
	XS_HttpClosed(data);
}

static void XS_HttpTlsOnClose(xtlsstream* stream, xnetresult result, const xerror* error, ptr data)
{
	(void)stream; (void)result; (void)error;
	XS_HttpClosed(data);
}

static const xnetstreamevents g_XS_HttpTakenEvents = {
	NULL, NULL, XS_HttpOnEnd, NULL, NULL, NULL, XS_HttpOnClose
};

static const xtlsstreamevents g_XS_HttpTlsTakenEvents = {
	NULL, NULL, XS_HttpTlsOnEnd, NULL, NULL, XS_HttpTlsOnClose, NULL
};

/* 回调与收尾（三态处理）。返回 true 继续下一请求，false 停止驱动 */
static bool XS_HttpDispatch(XS_HttpRecord* pRec, size_t wire)
{
	XS_HttpRuntime* pRuntime = pRec->pRuntime;
	bool bScript = pRuntime->arrHdrCache[pRec->iSite]->bScript;
	XS_ScriptRuntime* pScript = bScript ? XS_ScriptAcquireHost(pRec->pHost) : NULL;
	XS_HttpReq tReq;
	XS_RequestResult eResult = XS_FALLBACK;
	bool bClose;

	tReq.tcp = pRec->tReg.pTcp;
	tReq.tls = pRec->tReg.pTls;
	tReq.head = &pRec->tHead;
	tReq.body = &pRec->tBody;
	tReq.host = pRec->pHost;
	tReq.server = pRuntime->pServer;
	if ( bScript && !pScript ) {
		XS_HttpErrorPage(pRec, 503);
		XS_HttpFinishRequest(pRec, true);
		return false;
	}
	if ( pScript != NULL && pScript->procRequest != NULL ) {
		XS_ScriptRuntime* pPrevious = XS_ScriptEnter(pScript);

		eResult = pScript->procRequest(&tReq);
		XS_ScriptLeave(pPrevious);
	}
	/* 边界已验证，不再复制、解码脚本未读的余量。接管时把未读字节留给应用。 */
	size_t used = eResult == XS_TAKEOVER ? (size_t)pRec->tBody.WireBytes : wire;
	if ( pRec->tBody.WireBytes > wire || (used && !XS_HttpConsume(pRec, used)) ) {
		XS_ScriptRelease(pScript);
		XS_HttpFinishRequest(pRec, true);
		return false;
	}
	XS_HttpReleaseBody(pRec);
	if ( eResult == XS_TAKEOVER ) {
		bool bInstalled;

		/* 应用接管仍属于本 generation；终态 Close 才出表并释放引用。 */
		pRec->tReg.pScript = pScript;
		if ( pRec->tReg.pTls != NULL ) {
			bInstalled = xrtTlsStreamSetEvents(
				pRec->tReg.pTls, &g_XS_HttpTlsTakenEvents, pRec);
		} else {
			bInstalled = xrtNetStreamSetEvents(
				pRec->tReg.pTcp, &g_XS_HttpTakenEvents, pRec);
		}
		if ( !bInstalled ) {
			pRec->tReg.pScript = NULL;
			XS_ScriptRelease(pScript);
			XS_HttpFinishRequest(pRec, true);
			return false;
		}
		/* Application I/O runs outside the HTTP driver. Its own timeout policy
		 * applies; the retained registry entry still fences host teardown. */
		xrtAtomic32Store(&pRec->tReg.tApplicationIdle, 1, XMEMORY_RELEASE);
		return false;
	}
	XS_ScriptRelease(pScript);
	if ( eResult != XS_OK && eResult != XS_FALLBACK ) {
		/* XS_HTTP_ERROR 和未知返回值都不能复用连接。 */
		XS_HttpFinishRequest(pRec, true);
		return false;
	}
	if ( eResult == XS_FALLBACK ) {
		if ( pRuntime->proxy.sites && pRuntime->proxy.sites[pRec->iSite].count && !pRec->pHost->Path )
			XS_HttpErrorPage(pRec,404);
		else XS_HttpStatic(pRec);
	}
	bClose = pRec->bWriteFailed || (pRec->tHead.Flags & XHTTP1_CONNECTION_CLOSE) != 0;
	XS_HttpFinishRequest(pRec, bClose);
	return !bClose && pRec->iPhase != XS_HTTP_FILE;
}

/* TLS publishes retained plaintext once until consumed or explicitly grown.
 * HTTP keeps prefixes/full bodies for its complete-request callback. Waiting
 * without ReadMore would pause ciphertext transport forever after one record.
 * Only call on our worker after a published prefix; an empty buffer already
 * resumes normally. The listener context reserves a record beyond recv_limit. */
static void XS_HttpWantMore(XS_HttpRecord* pRec)
{
	if ( pRec->tReg.pTls != NULL && XS_HttpAvail(pRec) != 0u &&
	     xrtTlsStreamState(pRec->tReg.pTls) == XTLS_STREAM_OPEN &&
	     !xrtTlsStreamReadMore(pRec->tReg.pTls) ) {
		(void)xrtTlsStreamAbort(pRec->tReg.pTls);
	}
}

static xnetstream* XS_HttpTransport(XS_ConnRecord* r)
{
	return r->pTcp ? r->pTcp : xrtTlsStreamTransport(r->pTls);
}

static void XS_HttpDrive(XS_HttpRecord* pRec);

static void XS_HttpDropTurn(XS_HttpRecord* r)
{
	if ( r->tReg.pTcp ) xrtNetStreamDestroy(r->tReg.pTcp);
	else xrtTlsStreamDestroy(r->tReg.pTls);
	XS_HttpRecordRelease(r);
}

/* 队列接手连接记录和传输层引用，回调结束后统一用 DropTurn 释放。 */
static bool XS_HttpPostTurn(XS_HttpRecord* r, xnettaskproc proc)
{
	xnetworker* w = xrtNetStreamWorker(XS_HttpTransport(&r->tReg));
	if ( !w || !XS_HttpRecordRetain(r) ) return false;
	if ( r->tReg.pTcp ? !xrtNetStreamRef(r->tReg.pTcp) : !xrtTlsStreamRef(r->tReg.pTls) ) {
		XS_HttpRecordRelease(r);
		return false;
	}
	if ( xrtNetEnginePost(xrtNetWorkerEngine(w), xrtNetWorkerIndex(w), proc, r) ) return true;
	XS_HttpDropTurn(r);
	return false;
}

#if defined(_WIN32) && defined(SIO_TCP_INFO)
enum {
	XS_SEND_UNCHECKED, XS_SEND_SAMPLING, XS_SEND_BASELINE,
	XS_SEND_CHECKING, XS_SEND_PROGRESS, XS_SEND_STALLED
};

/* IOCP 大块写完成之前，XRT 的 SentBytes 可能不变。只有连续两次扫描
 * 未见完成量增加，才由 Worker 借用 socket 采样，登记锁内不做系统调用。 */
static void XS_HttpCheckSend(xnetworker* worker, ptr data)
{
	XS_HttpRecord* r = data;
	bool first = xrtAtomic32Load(&r->tSendProbe, XMEMORY_ACQUIRE) == XS_SEND_SAMPLING;
	uint32 result = first ? XS_SEND_BASELINE : XS_SEND_STALLED;
	(void)worker;
	if ( !r->bClosed ) {
		xnetsocket socket = xrtNetStreamSocket(XS_HttpTransport(&r->tReg));
		TCP_INFO_v0 info;
		DWORD version = 0, size = 0;
		if ( socket && WSAIoctl((SOCKET)xrtNetSocketNative(socket), SIO_TCP_INFO,
		     &version, sizeof(version), &info, sizeof(info), &size, NULL, NULL) == 0 &&
		     size >= sizeof(info) ) {
			/* 窗口关闭时重复发出的探测字节不能延长发送期限。 */
			uint32 retrans = (uint32)info.BytesRetrans - r->iWireRetrans;
			if ( !first && info.BytesOut > r->iWireSent &&
			     info.BytesOut - r->iWireSent > retrans ) result = XS_SEND_PROGRESS;
			r->iWireSent = info.BytesOut;
			r->iWireRetrans = (uint32)info.BytesRetrans;
		}
	}
	xrtAtomic32Store(&r->tSendProbe, result, XMEMORY_RELEASE);
	XS_HttpDropTurn(r);
}

static bool XS_HttpSendStalled(XS_HttpRecord* r, uint64 now, bool due)
{
	uint32 state = xrtAtomic32Load(&r->tSendProbe, XMEMORY_ACQUIRE);
	if ( state == XS_SEND_SAMPLING || state == XS_SEND_CHECKING ) return false;
	/* 期间一旦有写完成，旧样本作废，避免中断下一次发送。 */
	bool same = state != XS_SEND_UNCHECKED && r->iProbeSent == r->iSent;
	if ( same ) {
		if ( state == XS_SEND_STALLED ) return due;
		if ( state == XS_SEND_PROGRESS ) {
			r->iBlockedSince = now;
			xrtAtomic32Store(&r->tSendProbe, XS_SEND_BASELINE, XMEMORY_RELEASE);
			return false;
		}
		if ( !due ) return false;
	}
	r->iProbeSent = r->iSent;
	xrtAtomic32Store(&r->tSendProbe, same ? XS_SEND_CHECKING : XS_SEND_SAMPLING, XMEMORY_RELEASE);
	if ( XS_HttpPostTurn(r, XS_HttpCheckSend) ) return false;
	xrtAtomic32Store(&r->tSendProbe, XS_SEND_UNCHECKED, XMEMORY_RELEASE);
	return due;
}
#endif

/* 发送期限只看实际写出字节，收包或继续排队均不能推迟。 */
static bool XS_HttpExpired(XS_ConnRecord* reg, uint64 now)
{
	XS_HttpRecord* r = (XS_HttpRecord*)reg;
	uint64 deadline = xrtAtomic64Load(&r->tReadDeadline, XMEMORY_ACQUIRE);
	if ( deadline && now >= deadline ) return true;
	if ( !r->pRuntime->iSendMs ) return false;
	size_t pending = reg->pTcp ? xrtNetStreamPending(reg->pTcp) : xrtTlsStreamPending(reg->pTls);
	if ( !pending ) {
		r->iBlockedSince = 0;
		return false;
	}
	xnetstreamstats stats;
	if ( !xrtNetStreamStats(XS_HttpTransport(reg), &stats) ) return false;
	if ( !r->iBlockedSince || stats.SentBytes != r->iSent ) {
		r->iSent = stats.SentBytes;
		r->iBlockedSince = now;
		return false;
	}
	bool due = now - r->iBlockedSince >= r->pRuntime->iSendMs;
#if defined(_WIN32) && defined(SIO_TCP_INFO)
	return XS_HttpSendStalled(r, now, due);
#else
	return due;
#endif
}

static void XS_HttpContinue(xnetworker* worker, ptr data)
{
	XS_HttpRecord* r = data;
	(void)worker;
	r->bQueued = false;
	if ( !r->bClosed ) XS_HttpDrive(r);
	XS_HttpResume(r);
	if ( r->bEnd && !r->bClosed && !r->bQueued && !r->proxy ) {
		if ( r->tReg.pTcp ) (void)xrtNetStreamClose(r->tReg.pTcp);
		else (void)xrtTlsStreamClose(r->tReg.pTls);
	}
	XS_HttpDropTurn(r);
}

/* 长流水线与读、关闭回调共用同一 Worker，队列满时原地继续。 */
static bool XS_HttpYield(XS_HttpRecord* r)
{
	r->bQueued = XS_HttpPostTurn(r, XS_HttpContinue);
	if ( r->bQueued ) XS_HttpPause(r);
	return r->bQueued;
}

#include "../proxy/http.h"

/* 返回值与 XS_HttpBodyReady 相同。临时字段表只在解析和固定头部时使用。 */
static int XS_HttpBegin(XS_HttpRecord* r)
{
	XS_HttpRuntime* rt = r->pRuntime;
	xhttpfield fields[XS_HTTP_MAX_FIELDS];
	xhttp1errorinfo err;

	r->iSite = 0;
	r->tReg.pHost = r->pHost = rt->pDefaultHost;
	xrtHttp1HeadInit(&r->tHead, fields, XS_HTTP_MAX_FIELDS);
	xhttp1status status = XS_HttpParseHead(r, &err);
	if ( status != XHTTP1_READY || !XS_HttpPinHead(r, &err) ) {
		r->tHead.Fields = NULL;
		r->tHead.FieldCount = r->tHead.FieldCapacity = 0;
		if ( status == XHTTP1_MORE ) return XS_HttpAvail(r) >= rt->iReceiveLimit ? 431 : 0;
		if ( status == XHTTP1_ERROR ) return XS_HttpHeadErrorStatus(err.Code);
		return status == XHTTP1_FIELDS ? 431 : 500;
	}
	XS_VHostResult route = XS_VHostRouteHead(&rt->pGeneration->tVHosts, &r->tHead,
		r->tHead.Version == XHTTP_VERSION_1_1, &r->pHost, &r->iSite, &r->tPath);
	if ( route != XS_VHOST_FOUND ) {
		r->pHost = rt->pDefaultHost;
		r->iSite = 0;
		return route == XS_VHOST_BAD_REQUEST ? 400 : 404;
	}
	r->tReg.pHost = r->pHost;
	if ( !xrtHttp1RequestBodyPlan(&r->tHead, &r->tPlan) ) return 400;
	int selected=XS_PSelect(r);
	if ( selected ) return selected;
	xhttp1bodylimits limits=rt->tBodyLimits;
	if ( r->route && r->route->bodyLimit ) limits.MaxBody=r->route->bodyLimit;
	if ( r->tPlan.Mode == XHTTP1_BODY_FIXED && r->tPlan.Length > limits.MaxBody ) return 413;
	if ( !xrtHttp1BodyInit(&r->tBody, &r->tPlan, r->arrTrailers, XS_HTTP_MAX_TRAILERS,
		&limits) ) return 400;
	if ( r->route && r->tPlan.Mode!=XHTTP1_BODY_NONE ) {
		if ( r->route->stream && g_XS_HttpBodies.Limit ) {
			size_t window=r->tPlan.Mode==XHTTP1_BODY_FIXED && r->tPlan.Length<XS_PROXY_WINDOW ?
				(size_t)r->tPlan.Length : XS_PROXY_WINDOW;
			if ( window && !XS_ByteBudgetReserve(&g_XS_HttpBodies,window) ) return 503;
			r->iBodyReserved=window;
		}
		static const char interim[]="HTTP/1.1 100 Continue\r\n\r\n";
		if ( XS_PField(&r->tHead,"Expect") &&
		     XS_HttpSend(&r->tReg,interim,sizeof(interim)-1)!=XNET_RESULT_OK ) return 503;
	}
	return XS_HttpConsume(r, r->tHead.Bytes) ? 1 : 500;
}

static void XS_HttpProcess(XS_HttpRecord* pRec)
{
	XS_HttpRuntime* pRuntime = pRec->pRuntime;
	unsigned requests = 0;

	uint64 deadline = xrtAtomic64Load(&pRec->tReadDeadline, XMEMORY_RELAXED);
	if ( deadline && XS_IdleNow() >= deadline ) {
		if ( pRec->tReg.pTcp ) (void)xrtNetStreamAbort(pRec->tReg.pTcp);
		else (void)xrtTlsStreamAbort(pRec->tReg.pTls);
		return;
	}
	while ( !pRec->bClosed && pRec->iPhase <= XS_HTTP_BODY ) {
		size_t wire = 0;
		int status = 1;
		if ( pRec->iPhase == XS_HTTP_HEAD ) {
			if ( xrtAtomic32Load(&pRec->tReg.tProxyIdle,XMEMORY_ACQUIRE) && XS_HttpAvail(pRec) ) {
				uint32 phase=xrtAtomic32Exchange(&pRec->tReg.tProxyIdle,0,XMEMORY_ACQ_REL);
				if ( phase==2 || XS_GenerationIsRetired(pRuntime->pGeneration) ) {
					XS_HttpFinishRequestNow(pRec,true);
					return;
				}
			}
			if ( requests == 32 ) {
				if ( !XS_HttpAvail(pRec) || XS_HttpYield(pRec) ) return;
				requests = 0;
			}
			++requests;
			status = XS_HttpBegin(pRec);
			if ( status == 1 ) {
				pRec->iPhase = XS_HTTP_BODY;
				if ( deadline ) xrtAtomic64Store(&pRec->tReadDeadline, 0, XMEMORY_RELEASE);
				deadline = 0;
			}
		}
		if ( status == 1 && !(pRec->route && pRec->route->stream) ) status = XS_HttpBodyReady(pRec, &wire);
		if ( !status ) {
			bool body = pRec->iPhase == XS_HTTP_BODY;
			uint64 ms = body ? pRuntime->iBodyMs : pRuntime->iHeaderMs;
			if ( !deadline && ms && (body || XS_HttpAvail(pRec)) )
				xrtAtomic64Store(&pRec->tReadDeadline, XS_IdleNow() + ms, XMEMORY_RELEASE);
			XS_HttpWantMore(pRec);
			return;
		}
		if ( deadline ) xrtAtomic64Store(&pRec->tReadDeadline, 0, XMEMORY_RELEASE);
		deadline = 0;
		if ( status==1 && pRec->route ) {
			status=XS_PStart(pRec);
			if ( !status ) return;
		}
		if ( status != 1 ) {
			if ( pRec->iPhase == XS_HTTP_BODY ) {
				/* 失败后一定关闭，丢弃缓冲并立即还账，不等 TLS 双向关闭。 */
				size_t n = XS_HttpAvail(pRec);
				if ( !n || XS_HttpConsume(pRec, n) ) XS_HttpReleaseBody(pRec);
			}
			if ( status == 503 ) {
				/* 预算不足时避免加载自定义大错误页。 */
				XS_HttpResp busy = {0};
				busy.iStatus = 503;
				busy.arrExtra[0] = (xhttpfield){XRT_STR_LITERAL("Connection"), XRT_STR_LITERAL("close")};
				busy.iExtraCount = 1;
				(void)XS_HttpRespond(pRec, &busy);
			} else XS_HttpErrorPage(pRec, (uint16)status);
			XS_HttpFinishRequest(pRec, true);
			return;
		}
		if ( !XS_HttpDispatch(pRec, wire) ) return;
	}
}

/* 投递的续处理在 TLS Read 回调外运行。Consume/ReadMore 可能同步递交下一批
 * 明文，先完成当前请求，再处理新数据，不能重入同一个 Reader。 */
static void XS_HttpDrive(XS_HttpRecord* r)
{
	if ( r->bDriving ) {
		r->bReadAgain = true;
		return;
	}
	r->bDriving = true;
	do {
		r->bReadAgain = false;
		if ( !r->bQueued && !r->bClosed && !r->tReg.pScript ) {
			if ( r->proxy ) XS_PDrive(r->proxy);
			else XS_HttpProcess(r);
		}
	} while ( r->bReadAgain );
	r->bDriving = false;
}

/* 异步文件与自定义错误页的正文已处理，发送完成后再继续流水线。 */
static void XS_HttpResumeFile(XS_HttpRecord* pRec)
{
	int iPump;
	if ( pRec == NULL || pRec->iPhase != XS_HTTP_FILE ) return;
	iPump = XS_HttpPumpFileData(pRec);
	if ( iPump == 0 ) return;
	bool bClose = iPump < 0 || pRec->bSendClose;
	XS_HttpFileStateReset(pRec);
	XS_HttpFinishRequestNow(pRec, bClose);
	if ( bClose ) return;
	XS_HttpDrive(pRec);
	XS_HttpResume(pRec);
}

/* ============================================================
 * 事件 shim
 * ============================================================ */

static void XS_HttpOnRead(xnetstream* pStream, xnetbuf* pBuffer, ptr pData)
{
	XS_HttpRecord* pRec = (XS_HttpRecord*)pData;

	(void)pBuffer;
	if ( !XS_HttpRecordRetain(pRec) ) return;
	if ( xrtNetStreamRef(pStream) == NULL ) {
		XS_HttpRecordRelease(pRec);
		return;
	}
	XS_RegistryTouch(&pRec->tReg);
	XS_HttpDrive(pRec);
	xrtNetStreamDestroy(pStream);
	XS_HttpRecordRelease(pRec);
}

static void XS_HttpOnLowWater(
	xnetstream* pStream,
	size_t iQueued,
	ptr pData)
{
	XS_HttpRecord* pRec = (XS_HttpRecord*)pData;

	(void)iQueued;
	if ( !XS_HttpRecordRetain(pRec) ) return;
	if ( xrtNetStreamRef(pStream) != NULL ) {
		if ( pRec->proxy ) XS_PDrive(pRec->proxy);
		else XS_HttpResumeFile(pRec);
		xrtNetStreamDestroy(pStream);
	}
	XS_HttpRecordRelease(pRec);
}

static void XS_HttpOnDrain(xnetstream* pStream, ptr pData)
{
	XS_HttpOnLowWater(pStream, 0, pData);
}

static const xnetstreamevents g_XS_HttpStreamEvents = {
	NULL, XS_HttpOnRead, XS_HttpOnEnd, NULL,
	XS_HttpOnLowWater, XS_HttpOnDrain, XS_HttpOnClose
};

static const xtlsstreamevents g_XS_HttpTlsStreamEvents;

static bool XS_HttpAccept(XS_ListenerSlot* pSlot, xnetstream* pTcp, xtlsstream* pTls)
{
	void* runtime;
	XS_HttpRecord* r = XS_StreamNew(pSlot, pTcp, pTls, sizeof(*r), &runtime);
	if ( !r ) return false;
	XS_HttpRuntime* pRuntime = runtime;
	r->pRuntime = pRuntime;
	xrtAtomic64Init(&r->tReadDeadline, 0);
#if defined(_WIN32) && defined(SIO_TCP_INFO)
	xrtAtomic32Init(&r->tSendProbe, XS_SEND_UNCHECKED);
#endif
	r->pHost = r->tReg.pHost = pRuntime->pDefaultHost;
	if ( !XS_StreamBind(&pRuntime->tRegistry, &r->tReg, &g_XS_HttpTlsStreamEvents) ) {
		XS_HttpRecordRelease(r);
		return false;
	}
	return true;
}

static bool XS_HttpOnAccept(xnetlistener* pListener, xnetstream* pStream, ptr pData)
{
	(void)pListener;
	return XS_HttpAccept(pData, pStream, NULL);
}

static const xnetlistenerevents g_XS_HttpListenerEvents = {
	XS_HttpOnAccept, NULL, XS_TcpOnListenerClose
};

/* TLS 形态 shim */

static void XS_HttpTlsOnRead(xtlsstream* pStream, const xnetbuf* pBuffer, ptr pData)
{
	XS_HttpRecord* pRec = (XS_HttpRecord*)pData;

	(void)pBuffer;
	if ( !XS_HttpRecordRetain(pRec) ) return;
	if ( xrtTlsStreamRef(pStream) == NULL ) {
		XS_HttpRecordRelease(pRec);
		return;
	}
	XS_RegistryTouch(&pRec->tReg);
	if ( pRec->iPhase == XS_HTTP_CLOSING ) XS_HttpDiscardTlsInput(pRec);
	else XS_HttpDrive(pRec);
	xrtTlsStreamDestroy(pStream);
	XS_HttpRecordRelease(pRec);
}

static void XS_HttpTlsOnWritable(xtlsstream* pStream, ptr pData)
{
	XS_HttpRecord* pRec = (XS_HttpRecord*)pData;

	if ( !XS_HttpRecordRetain(pRec) ) return;
	if ( xrtTlsStreamRef(pStream) != NULL ) {
		if ( pRec->proxy ) XS_PDrive(pRec->proxy);
		else XS_HttpResumeFile(pRec);
		xrtTlsStreamDestroy(pStream);
	}
	XS_HttpRecordRelease(pRec);
}

static void XS_HttpTlsOnDrain(xtlsstream* pStream, ptr pData)
{
	XS_HttpTlsOnWritable(pStream, pData);
}

static const xtlsstreamevents g_XS_HttpTlsStreamEvents = {
	NULL, XS_HttpTlsOnRead, XS_HttpTlsOnEnd,
	XS_HttpTlsOnWritable, XS_HttpTlsOnDrain, XS_HttpTlsOnClose, NULL
};

static bool XS_HttpTlsOnAccept(xtlslistener* pListener, xtlsstream* pStream, ptr pData)
{
	(void)pListener;
	return XS_HttpAccept(pData, NULL, pStream);
}

static const xtlslistenerevents g_XS_HttpTlsListenerEvents = {
	XS_HttpTlsOnAccept, XS_TlsHandshakeError, NULL, XS_TlsOnListenerClose
};

/* ============================================================
 * idle 扫描 / 启动 / 停止
 * ============================================================ */

/* 装配期渲染一个 host 的 static.headers：JSON 遍历与字符串拷贝只发生在这里。
 * 报文形态 "name\0value\0" 依次排布进 blob，字段视图直接指入 —— 请求路径零处理 */
static void XS_HttpHdrCacheDiscard(XS_HttpHostHdrs* pHdrs)
{
	if ( pHdrs == NULL ) return;
	if ( pHdrs->pRoot != NULL ) xrtRootClose(pHdrs->pRoot);
	xrtFree(pHdrs->sBlob);
	xrtFree(pHdrs);
}

static XS_HttpHostHdrs* XS_HttpHdrCacheBuild(
	XS_HostInfo* pHost,
	char* sErr,
	size_t iErrCap)
{
	xvalue* pStatic = XS_HttpStaticCfg(pHost);
	xvalue* pHeaders;
	xvalue* pOption;
	XS_HttpHostHdrs* pHdrs;
	xvaluekey tKey;
	xvalueiter tIter;
	size_t iUsed = 0;
	size_t iCount = 0;
	str sBlob = NULL;
	str sRoot;

	pHdrs = (XS_HttpHostHdrs*)xrtCalloc(1, sizeof(XS_HttpHostHdrs));
	if ( pHdrs == NULL ) return NULL;
	pHdrs->bDenyDot = true;
	pHdrs->bScript = XS_HostHasScript(pHost);
	sRoot = XS_HttpHostRoot(pHost);
	if ( sRoot == NULL ) {
		snprintf(sErr, iErrCap, "http host '%s' static root path allocation failed",
			pHost->Name != NULL ? pHost->Name : "?");
		goto failed;
	}
	pHdrs->pRoot = xrtRootOpen(sRoot);
	if ( pHdrs->pRoot == NULL ) {
		/* 站点 VFS 单文件模式：磁盘根缺失不阻断装配——
		 * 请求期 XS_HttpVfsServe 以包内条目兜底（pRoot 留空） */
		if ( !XS_VfsActive() ) {
			const xerror* pError = xrtGetError();
			const char* sMessage = pError != NULL ? xrtErrorMessage(pError) : NULL;

			snprintf(sErr, iErrCap, "http host '%s' cannot open static root '%s'%s%s",
				pHost->Name != NULL ? pHost->Name : "?", sRoot,
				sMessage != NULL ? ": " : "", sMessage != NULL ? sMessage : "");
			xrtFree(sRoot);
			goto failed;
		}
		printf("[xs] http host '%s' static root '%s' on disk missing, serving from app pack\n",
			pHost->Name != NULL ? pHost->Name : "?", sRoot);
	}
	xrtFree(sRoot);
	if ( pStatic == NULL ) return pHdrs;
	if ( xrtValueType(pStatic) != XVALUE_OBJECT ) {
		snprintf(sErr, iErrCap, "http host '%s' custom field 'static' expect object",
			pHost->Name != NULL ? pHost->Name : "?");
		goto failed;
	}
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("deny_dotfiles"));
	if ( pOption != NULL ) {
		if ( !xrtValueGetBool(pOption, &pHdrs->bDenyDot) ) {
			snprintf(sErr, iErrCap,
				"http host '%s' static.deny_dotfiles expect bool",
				pHost->Name != NULL ? pHost->Name : "?");
			goto failed;
		}
	}
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("index"));
	if ( pOption != NULL ) {
		size_t i;

		if ( xrtValueType(pOption) != XVALUE_ARRAY ) {
			snprintf(sErr, iErrCap, "http host '%s' static.index expect array",
				pHost->Name != NULL ? pHost->Name : "?");
			goto failed;
		}
		for ( i = 0; i < xrtValueCount(pOption); i++ ) {
			xvalue* pItem = xrtValueArrayGet(pOption, i);
			xstrview tName;

			if ( pItem == NULL || !xrtValueGetString(pItem, &tName) ||
			     !XS_HttpSafeRelative(tName) || tName.Data[0] == '.' ) {
				snprintf(sErr, iErrCap,
					"http host '%s' static.index[%llu] expect safe relative string",
					pHost->Name != NULL ? pHost->Name : "?",
					(unsigned long long)i);
				goto failed;
			}
		}
	}
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("error_pages"));
	if ( pOption != NULL ) {
		if ( xrtValueType(pOption) != XVALUE_OBJECT ) {
			snprintf(sErr, iErrCap, "http host '%s' static.error_pages expect object",
				pHost->Name != NULL ? pHost->Name : "?");
			goto failed;
		}
		if ( xrtValueIterBegin(pOption, &tIter) ) {
			for ( ;; ) {
				xvalue* pVal = xrtValueIterNext(&tIter, &tKey);
				xstrview tPath;

				if ( pVal == NULL ) break;
				if ( tKey.Type != XVALUE_KEY_STRING ||
				     !XS_HttpErrorPageKeyValid(tKey.String) ||
				     !xrtValueGetString(pVal, &tPath) ||
				     !XS_HttpSafeRelative(tPath) ) {
					snprintf(sErr, iErrCap,
						"http host '%s' static.error_pages expects 400..599 keys and safe relative values",
						pHost->Name != NULL ? pHost->Name : "?");
					goto failed;
				}
			}
		}
	}
	pHeaders = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("headers"));
	if ( pHeaders == NULL ) {
		return pHdrs;
	}
	if ( xrtValueType(pHeaders) != XVALUE_OBJECT ) {
		snprintf(sErr, iErrCap, "http host '%s' static.headers expect object",
			pHost->Name != NULL ? pHost->Name : "?");
		goto failed;
	}
	if ( xrtValueCount(pHeaders) > XS_HTTP_MAX_EXTRA_FIELDS ) {
		snprintf(sErr, iErrCap, "http host '%s' static.headers exceeds %u fields",
			pHost->Name != NULL ? pHost->Name : "?", XS_HTTP_MAX_EXTRA_FIELDS);
		goto failed;
	}
	if ( xrtValueCount(pHeaders) == 0 ) return pHdrs;
	if ( xrtValueIterBegin(pHeaders, &tIter) ) {
		for ( ;; ) {
			xvalue* pVal = xrtValueIterNext(&tIter, &tKey);
			xstrview tValView;

			if ( pVal == NULL ) break;
			if ( tKey.Type != XVALUE_KEY_STRING ||
			     !xrtValueGetString(pVal, &tValView) ||
			     !xrtHttpTokenValid(tKey.String) ||
			     !xrtHttpFieldValueValid(tValView) ||
			     XS_HttpStaticHeaderReserved(tKey.String) ) {
				snprintf(sErr, iErrCap,
					"http host '%s' static.headers contains invalid HTTP field or reserved response field",
					pHost->Name != NULL ? pHost->Name : "?");
				goto failed;
			}
			if ( tValView.Size > SIZE_MAX - 2u ||
			     tKey.String.Size > SIZE_MAX - tValView.Size - 2u ||
			     iUsed > SIZE_MAX - (tKey.String.Size + tValView.Size + 2u) ) {
				snprintf(sErr, iErrCap, "http host '%s' static.headers is too large",
					pHost->Name != NULL ? pHost->Name : "?");
				goto failed;
			}
			iUsed += tKey.String.Size + tValView.Size + 2u;
			iCount++;
		}
	}
	sBlob = (str)xrtMalloc(iUsed);
	if ( sBlob == NULL ) {
		snprintf(sErr, iErrCap, "out of memory building static.headers");
		goto failed;
	}
	iUsed = 0;
	iCount = 0;
	if ( xrtValueIterBegin(pHeaders, &tIter) ) {
		for ( ;; ) {
			xvalue* pVal = xrtValueIterNext(&tIter, &tKey);
			xstrview tValView;

			if ( pVal == NULL ) break;
			(void)xrtValueGetString(pVal, &tValView);
			memcpy(sBlob + iUsed, tKey.String.Data, tKey.String.Size);
			sBlob[iUsed + tKey.String.Size] = 0;
			pHdrs->arrFields[iCount].Name.Data = sBlob + iUsed;
			pHdrs->arrFields[iCount].Name.Size = tKey.String.Size;
			iUsed += tKey.String.Size + 1;
			memcpy(sBlob + iUsed, tValView.Data, tValView.Size);
			sBlob[iUsed + tValView.Size] = 0;
			pHdrs->arrFields[iCount].Value.Data = sBlob + iUsed;
			pHdrs->arrFields[iCount].Value.Size = tValView.Size;
			iUsed += tValView.Size + 1;
			iCount++;
		}
	}
	if ( iCount == 0 ) {
		xrtFree(sBlob);
		return pHdrs;
	}
	pHdrs->sBlob = sBlob;
	pHdrs->iBlobSize = iUsed;
	pHdrs->iCount = (uint32)iCount;
	return pHdrs;

failed:
	XS_HttpHdrCacheDiscard(pHdrs);
	return NULL;
}

static bool XS_HttpHdrCacheBuildAll(
	XS_HttpRuntime* pRuntime,
	XS_ServerInfo* pServer,
	char* sErr,
	size_t iErrCap)
{
	uint32 iTotal = 1 + pServer->HostCount;
	uint32 i;

	pRuntime->arrHdrCache = (XS_HttpHostHdrs**)xrtCalloc(iTotal, sizeof(XS_HttpHostHdrs*));
	if ( pRuntime->arrHdrCache == NULL ) {
		return false;
	}
	pRuntime->iHdrCacheCount = iTotal;
	for ( i = 0; i < iTotal; i++ ) {
		XS_HostInfo* pHost = XS_VHostAt(&pRuntime->pGeneration->tVHosts, i);
		if ( !pHost->Enabled ) continue;
		if ( pRuntime->proxy.sites && pRuntime->proxy.sites[i].exclusive )
			pRuntime->arrHdrCache[i] = xrtCalloc(1,sizeof(XS_HttpHostHdrs));
		else pRuntime->arrHdrCache[i] = XS_HttpHdrCacheBuild(pHost, sErr, iErrCap);
		if ( pRuntime->arrHdrCache[i] == NULL ) return false;
	}
	return true;
}

static void XS_HttpHdrCacheUnit(XS_HttpRuntime* pRuntime)
{
	uint32 i;

	for ( i = 0; i < pRuntime->iHdrCacheCount; i++ ) {
		XS_HttpHdrCacheDiscard(pRuntime->arrHdrCache[i]);
	}
	xrtFree(pRuntime->arrHdrCache);
	pRuntime->arrHdrCache = NULL;
	pRuntime->iHdrCacheCount = 0;
}

/* ---- 端口 0 粘滞表（设计 §8）：按服务名记录 OS 分配端口，跨 generation
 * 存活（reload-all 换代不重建），进程生命周期内有效、不落盘。写入只发生在
 * 装配/候选构建路径（主线程或 reload 控制线程，串行），无需加锁。 ---- */
#define XS_PORT_STICKY_MAX 32
typedef struct XS_PortStickyEntry {
	char			sName[64];
	uint16			iPort;
} XS_PortStickyEntry;
static XS_PortStickyEntry g_tPortSticky[XS_PORT_STICKY_MAX];
static uint32 g_iPortStickyCount;

static uint16 XS_PortStickyGet(const char* sName)
{
	uint32 i;

	for ( i = 0; i < g_iPortStickyCount; i++ ) {
		if ( strcmp(g_tPortSticky[i].sName, sName) == 0 )
			return g_tPortSticky[i].iPort;
	}
	return 0;
}

static void XS_PortStickySet(const char* sName, uint16 iPort)
{
	uint32 i;

	for ( i = 0; i < g_iPortStickyCount; i++ ) {
		if ( strcmp(g_tPortSticky[i].sName, sName) != 0 ) continue;
		g_tPortSticky[i].iPort = iPort;
		return;
	}
	if ( i >= XS_PORT_STICKY_MAX ) return;	/* 超额：不再粘滞（无碍正确性） */
	snprintf(g_tPortSticky[i].sName, sizeof g_tPortSticky[0].sName, "%s", sName);
	g_tPortSticky[i].iPort = iPort;
	g_iPortStickyCount++;
}

static bool XS_HttpStartEx(
	XS_ServerInfo* pServer,
	bool bStartEndpoint,
	char* sErr,
	size_t iErrCap)
{
	XS_HttpRuntime* pRuntime = (XS_HttpRuntime*)xrtCalloc(1, sizeof(XS_HttpRuntime));
	xhttp1limits tDef;
	xnetlistenconfig tNetDef;
	xnetaddr tAddr;
	xnetaddr tTlsAddr;
	uint64 iVal = 0;
	uint32 i;
	bool bHasRequestProc = false;

	if ( pRuntime == NULL ) {
		snprintf(sErr, iErrCap, "out of memory");
		return false;
	}
	bool bAutoPort;

	pRuntime->pServer = pServer;
	pRuntime->pDefaultHost = pServer->DefaultHost;
	pRuntime->pGeneration = (XS_ServerGeneration*)pServer->Generation;
	pServer->Runtime = pRuntime;

	for ( i = 0; i <= pServer->HostCount; i++ ) {
		XS_HostInfo* pHost = i == 0 ? pServer->DefaultHost : pServer->Hosts[i - 1];
		XS_ScriptRuntime* pScript = pHost != NULL && pHost->Enabled ?
			(XS_ScriptRuntime*)pHost->Runtime : NULL;

		if ( pScript != NULL && pScript->procRequest != NULL ) {
			bHasRequestProc = true;
			break;
		}
	}
	if ( !XS_PConfigBuild(&pRuntime->proxy,pServer,sErr,iErrCap) ) return false;
	for ( unsigned j=0;j<pRuntime->proxy.count;++j ) {
		if ( pRuntime->proxy.groups[j].log && !XS_LogStart(&g_ProxyLog,XS_POutputLog) ) {
			snprintf(sErr,iErrCap,"proxy access log initialization failed");
			return false;
		}
		if ( !XS_PLanes(&pRuntime->proxy.groups[j]) ) return false;
	}
	if ( !bHasRequestProc && !pRuntime->proxy.count ) {
		/* 无 RequestProc：纯静态服务（设计 §5.3：static 也走 fallback） */
		printf("[xs] http server '%s' static-only mode\n", pServer->Name);
	}
	/* 端口 0 自动分配（仅 app 类经配置校验放行）：粘滞优先——
	 * reload 候选绑定本服务上一次解析出的端口，端点标识不变，
	 * 走既有稳定槽位转交而非换端点排空（已开窗口不断线）。 */
	bAutoPort = (pServer->Port == 0);
	if ( bAutoPort ) {
		uint16 iSticky = XS_PortStickyGet(pServer->Name);

		if ( iSticky != 0 ) pServer->Port = iSticky;
	}
	if ( !xrtNetAddrParse(&tAddr, pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port) ) {
		snprintf(sErr, iErrCap, "http server '%s' addr parse failed", pServer->Name);
		return false;
	}
	if ( pServer->TLS && !xrtNetAddrParse(&tTlsAddr,
		pServer->IPTLS ? pServer->IPTLS : (pServer->IP ? pServer->IP : "0.0.0.0"),
		pServer->PortTLS) ) {
		snprintf(sErr, iErrCap, "https server '%s' tls addr parse failed", pServer->Name);
		return false;
	}
	if ( !XS_RegistryInit(&pRuntime->tRegistry) ) {
		snprintf(sErr, iErrCap, "registry init failed");
		return false;
	}

	/* 限额旋钮：header_limit / path_limit / body_limit / idle_timeout */
	xrtNetListenConfigInit(&tNetDef);
	pRuntime->iReceiveLimit = pServer->RecvLimit > 0 ?
		pServer->RecvLimit : tNetDef.Stream.ReadLimit;
	xrtHttp1LimitsInit(&tDef);
	pRuntime->tLimits = tDef;
	if ( !XS_CustomReadUInt(pServer->Custom, "header_limit", &iVal,
		sErr, iErrCap) ) return false;
	if ( iVal > (uint64)SIZE_MAX ) {
		snprintf(sErr, iErrCap, "custom field 'header_limit' out of range");
		return false;
	}
	if ( iVal > 0 ) pRuntime->tLimits.MaxHead = (size_t)iVal;
	if ( pRuntime->tLimits.MaxFields > XS_HTTP_MAX_FIELDS ) {
		pRuntime->tLimits.MaxFields = XS_HTTP_MAX_FIELDS;
	}
	if ( !XS_CustomReadUInt(pServer->Custom, "path_limit", &iVal,
		sErr, iErrCap) ) return false;
	pRuntime->iPathLimit = iVal > 0 ? iVal : 2048;
	if ( !XS_CustomReadUInt(pServer->Custom, "body_limit", &iVal,
		sErr, iErrCap) ) return false;
	xhttp1bodylimits* limits = &pRuntime->tBodyLimits;
	xrtHttp1BodyLimitsInit(limits);
	limits->MaxBody = iVal ? iVal : (uint64)pRuntime->iReceiveLimit;
	limits->MaxTrailers = XS_HTTP_MAX_TRAILERS;
	if ( limits->MaxTrailer > XS_HTTP_BODY_WINDOW ) limits->MaxTrailer = XS_HTTP_BODY_WINDOW;
	if ( limits->MaxTrailerLine > limits->MaxTrailer ) limits->MaxTrailerLine = limits->MaxTrailer;
	if ( pRuntime->tLimits.MaxHead > pRuntime->iReceiveLimit ) {
		snprintf(sErr, iErrCap,
			"http server '%s' header_limit exceeds recv_limit", pServer->Name);
		return false;
	}
	if ( limits->MaxBody > (uint64)pRuntime->iReceiveLimit ) {
		snprintf(sErr, iErrCap,
			"http server '%s' body_limit exceeds recv_limit", pServer->Name);
		return false;
	}
	if ( !XS_CustomReadUIntDefault(pServer->Custom, "idle_timeout", &iVal,
		XS_IDLE_TIMEOUT_DEFAULT_MS, sErr, iErrCap) ) return false;
	if ( !XS_CustomReadUInt(pServer->Custom, "retire_timeout", &pRuntime->tRegistry.iRetireMs,
		sErr, iErrCap) ) return false;
	pRuntime->tRegistry.iIdleMs = iVal;
	if ( !XS_CustomReadUInt(pServer->Custom, "header_timeout", &pRuntime->iHeaderMs, sErr, iErrCap) ||
	     !XS_CustomReadUInt(pServer->Custom, "body_timeout", &pRuntime->iBodyMs, sErr, iErrCap) ||
	     !XS_CustomReadUInt(pServer->Custom, "send_timeout", &pRuntime->iSendMs, sErr, iErrCap) ) return false;
#if XRT_NET_STATS_LEVEL < XNET_STATS_FULL
	if ( pRuntime->iSendMs ) {
		snprintf(sErr, iErrCap, "send_timeout requires XNET_STATS_FULL");
		return false;
	}
#endif
	if ( pRuntime->proxy.count ) XS_RegistryInterval(&pRuntime->tRegistry, 1000);
	XS_RegistryInterval(&pRuntime->tRegistry, pRuntime->iHeaderMs);
	XS_RegistryInterval(&pRuntime->tRegistry, pRuntime->iBodyMs);
	XS_RegistryInterval(&pRuntime->tRegistry, pRuntime->iSendMs);
	if ( pRuntime->tRegistry.iInterval ) pRuntime->tRegistry.procExpired = XS_HttpExpired;
	if ( !XS_HttpHdrCacheBuildAll(pRuntime, pServer, sErr, iErrCap) ) {
		if ( sErr[0] == '\0' ) {
			snprintf(sErr, iErrCap, "http static site cache allocation failed");
		}
		return false;
	}

	if ( pServer->TLS ) {
		if ( XS_TlsSharedContext() == NULL ||
		     !XS_TlsTableBuild(pServer, &pRuntime->tTls, sErr, iErrCap) ||
		     pRuntime->tTls.iCount == 0 ) {
			if ( sErr[0] == '\0' ) {
				snprintf(sErr, iErrCap,
					"https server '%s' has no usable tls identity", pServer->Name);
			}
			return false;
		}
		pRuntime->bTls = true;
	}
	if ( bStartEndpoint ) {
		pRuntime->pListenerSlot = XS_ListenerSlotCreate(pRuntime, pRuntime->pGeneration,
			pRuntime->bTls ? (void*)&pRuntime->tTls : NULL, false);
		if ( pRuntime->pListenerSlot == NULL ) {
			snprintf(sErr, iErrCap, "http listener slot create failed");
			return false;
		}
	}

	if ( bStartEndpoint ) {
		xnetlistenconfig tListen;
		xnetlistener* pListener;

		xrtNetListenConfigInit(&tListen);
		tListen.Address = tAddr;
		tListen.ReuseAddress = true;
		tListen.ExclusiveAddress = false;
		if ( pServer->Backlog > 0 ) {
			tListen.Backlog = (int)pServer->Backlog;
		}
		XS_StreamApplyReceiveLimit(&tListen.Stream, pServer->RecvLimit);
		if ( !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_PLAIN) ) return false;
		pListener = xrtNetListen(pServer->Engine, &tListen,
			&g_XS_HttpListenerEvents, &g_XS_HttpStreamEvents, pRuntime->pListenerSlot);
		if ( pListener == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_PLAIN);
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			const xerror* pErr = xrtGetError();
			snprintf(sErr, iErrCap, "http server '%s' listen failed (port %u): %s",
				pServer->Name, pServer->Port, pErr ? xrtErrorMessage(pErr) : "unknown");
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_PLAIN, pListener) ) {
			XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
			pRuntime->pListenerSlot = NULL;
			snprintf(sErr, iErrCap, "http server '%s' listener closed during start",
				pServer->Name);
			return false;
		}
		/* 回读实际端口：自动分配时回写 Port 并登记粘滞（端点标识、
		 * 脚本视图、前端 URL 与日志全部自然一致）。 */
		{
			xnetaddr tLocal;

			if ( xrtNetListenerLocal(pListener, &tLocal) && tLocal.Port != 0 ) {
				pServer->PortBound = tLocal.Port;
				if ( bAutoPort ) {
					pServer->Port = tLocal.Port;
					XS_PortStickySet(pServer->Name, tLocal.Port);
				}
			}
		}
	}
	if ( bStartEndpoint && pServer->TLS ) {
		xtlslistenerconfig tTlsListen;
		xtlscontextconfig tContextConfig;
		xtlscontext* pShared = XS_TlsSharedContext();
		xtlscontext* pContext;
		xtlslistener* pTlsListener;

		/* RequestProc sees a complete body. The TLS plaintext queue must reach
		 * HTTP's receive window before that callback can consume it; the xrt
		 * default 256 KiB would otherwise stall larger admitted requests. One
		 * record of slack lets a final record reach the HTTP rejection boundary.
		 * Keep policy and other TLS limits, with a separate context per listener;
		 * neither the process default nor unrelated protocols are enlarged. */
		if ( pShared == NULL || pRuntime->iReceiveLimit >
		     SIZE_MAX - XTLS_RECORD_PLAINTEXT_MAX ) {
			snprintf(sErr, iErrCap, "https server '%s' TLS receive window is invalid", pServer->Name);
			return false;
		}
		xrtTlsContextConfigInit(&tContextConfig);
		tContextConfig.Policy = xrtTlsContextPolicy(pShared);
		tContextConfig.Limits = *xrtTlsContextLimits(pShared);
		tContextConfig.Limits.PlainLimit = pRuntime->iReceiveLimit + XTLS_RECORD_PLAINTEXT_MAX;
		pContext = xrtTlsContextCreate(&tContextConfig);
		if ( pContext == NULL ) {
			snprintf(sErr, iErrCap, "https server '%s' TLS receive context creation failed", pServer->Name);
			return false;
		}
		xrtTlsListenerConfigInit(&tTlsListen);
		tTlsListen.Listen.Address = tTlsAddr;
		tTlsListen.Listen.ReuseAddress = true;
		tTlsListen.Listen.ExclusiveAddress = false;
		if ( pServer->Backlog > 0 ) {
			tTlsListen.Listen.Backlog = (int)pServer->Backlog;
		}
		XS_StreamApplyReceiveLimit(&tTlsListen.Listen.Stream, pServer->RecvLimit);
		tTlsListen.Tls.Context = pContext;
		tTlsListen.Tls.Identity = pRuntime->tTls.pEntries[0].pIdentity;
		tTlsListen.Tls.Select = XS_TlsSlotSelect;
		tTlsListen.Tls.SelectContext = pRuntime->pListenerSlot;
		if ( !XS_ListenerSlotResourceAdd(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_TLS) ) {
			xrtTlsContextRelease(pContext);
			return false;
		}
		pTlsListener = xrtTlsListenerStart(pServer->Engine, &tTlsListen,
			&g_XS_HttpTlsListenerEvents, NULL, pRuntime->pListenerSlot);
		/* The listener retained its context; failed start retained nothing. */
		xrtTlsContextRelease(pContext);
		if ( pTlsListener == NULL ) {
			XS_ListenerSlotResourceCancel(pRuntime->pListenerSlot,
				XS_LISTENER_RESOURCE_TLS);
			snprintf(sErr, iErrCap, "https server '%s' listen failed (port %u)", pServer->Name, pServer->PortTLS);
			return false;
		}
		if ( !XS_ListenerSlotResourceAttach(pRuntime->pListenerSlot,
		     XS_LISTENER_RESOURCE_TLS, pTlsListener) ) {
			snprintf(sErr, iErrCap, "https server '%s' listener closed during start",
				pServer->Name);
			return false;
		}
	}
	XS_RegistryWatch(&pRuntime->tRegistry, NULL);
	printf("[xs] server '%s' http%s %s on %s:%u", pServer->Name,
		pRuntime->bTls ? "+https" : "",
		bStartEndpoint ? "bound" : "prepared",
		pServer->IP ? pServer->IP : "0.0.0.0", pServer->Port);
	if ( pRuntime->bTls ) {
		printf(" and %s:%u", pServer->IPTLS ? pServer->IPTLS :
			(pServer->IP ? pServer->IP : "0.0.0.0"), pServer->PortTLS);
	}
	printf("\n");
	return true;
}

static void XS_HttpStop(void* data)
{
	XS_HttpRuntime* pRuntime = data;
	if ( pRuntime ) XS_StreamStop(pRuntime, &pRuntime->pListenerSlot, &pRuntime->tRegistry);
}

static void XS_HttpUnit(void* data)
{
	XS_HttpRuntime* pRuntime = data;
	if ( pRuntime == NULL ) {
		return;
	}
	XS_RegistryUnit(&pRuntime->tRegistry);
	XS_HttpHdrCacheUnit(pRuntime);
	XS_PConfigFree(&pRuntime->proxy);
	XS_TlsTableUnit(&pRuntime->tTls);
	if ( pRuntime->pListenerSlot != NULL ) {
		XS_ListenerSlotDestroyEmpty(pRuntime->pListenerSlot);
		pRuntime->pListenerSlot = NULL;
	}
	xrtFree(pRuntime);
}

#endif
