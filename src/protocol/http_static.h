#ifndef XS_PROTOCOL_HTTP_STATIC_H
#define XS_PROTOCOL_HTTP_STATIC_H

#include <stdio.h>
#include "../sdk/xsbase.h"

#define XS_HTTP_MAX_EXTRA_FIELDS 8

/* 每个 host 持有一个根目录句柄，索引、错误页和响应头均借用本代只读配置。 */
typedef struct XS_HttpHostHdrs {
	bool			bDenyDot;
	bool			bScript;
	uint32			iPackLen;
	str			sPackRoot;	/* 装配时生成的包内目录，随本代释放 */
	xroot			pRoot;		/* 锚定 host 根，所有静态文件操作都在根内解析 */
	const xvalue*		pIndex;		/* 借用本代已校验的 static.index，空数组保留原义 */
	const xvalue*		pErrorPages;	/* 借用本代已校验的 static.error_pages */
	xhttpfield		arrFields[XS_HTTP_MAX_EXTRA_FIELDS];
	uint32			iCount;
} XS_HttpHostHdrs;

static void XS_HttpHdrCacheDiscard(XS_HttpHostHdrs* pHdrs)
{
	if ( pHdrs == NULL ) return;
	if ( pHdrs->pRoot != NULL ) xrtRootClose(pHdrs->pRoot);
	xrtFree(pHdrs->sPackRoot);
	xrtFree(pHdrs);
}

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

static bool XS_HttpErrorPagesValid(const xvalue* pages)
{
	size_t count = xrtValueCount(pages), i;
	/* 小表直接借用；大表用一次顺序遍历，避免按序号反复扫描链表。 */
	bool snapshot = count > 16;
	xvalueiter iter;

	if ( count > 200 ) return false;  /* 400..599 */
	if ( snapshot && !xrtValueIterBegin(pages, &iter) ) return false;
	for ( i = 0; i < count; ++i ) {
		xvaluekey key;
		xstrview path;
		const xvalue* value = snapshot ? xrtValueIterNext(&iter, &key) :
			xrtValueObjectAt(pages, i, &key.String);

		if ( !value || !XS_HttpErrorPageKeyValid(key.String) ||
		     !xrtValueGetString(value, &path) || !XS_HttpSafeRelative(path) ) break;
	}
	if ( snapshot ) xrtValueIterEnd(&iter);
	return i == count;
}

/* 静态层选项只在装配时解析。 */
static bool XS_HttpStaticOptions(XS_HttpHostHdrs* pHdrs, const char* name,
	const xvalue* pStatic, char* sErr, size_t iErrCap)
{
	const xvalue* pOption;
	size_t iCount;

	if ( pStatic == NULL ) return true;
	if ( xrtValueType(pStatic) != XVALUE_OBJECT ) {
		snprintf(sErr, iErrCap, "http host '%s' custom field 'static' expect object", name);
		return false;
	}
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("deny_dotfiles"));
	if ( pOption && !xrtValueGetBool(pOption, &pHdrs->bDenyDot) ) {
		snprintf(sErr, iErrCap, "http host '%s' static.deny_dotfiles expect bool", name);
		return false;
	}
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("index"));
	if ( pOption != NULL ) {
		size_t i;

		if ( xrtValueType(pOption) != XVALUE_ARRAY ) {
			snprintf(sErr, iErrCap, "http host '%s' static.index expect array",
				name);
			return false;
		}
		for ( i = 0; i < xrtValueCount(pOption); i++ ) {
			xvalue* pItem = xrtValueArrayGet(pOption, i);
			xstrview tName;

			if ( pItem == NULL || !xrtValueGetString(pItem, &tName) ||
			     !XS_HttpSafeRelative(tName) || tName.Data[0] == '.' ) {
				snprintf(sErr, iErrCap,
					"http host '%s' static.index[%llu] expect safe relative string",
					name,
					(unsigned long long)i);
				return false;
			}
		}
	}
	pHdrs->pIndex = pOption;
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("error_pages"));
	if ( pOption != NULL ) {
		if ( xrtValueType(pOption) != XVALUE_OBJECT ) {
			snprintf(sErr, iErrCap, "http host '%s' static.error_pages expect object",
				name);
			return false;
		}
		if ( !XS_HttpErrorPagesValid(pOption) ) {
			snprintf(sErr, iErrCap,
				"http host '%s' static.error_pages expects 400..599 keys and safe relative values",
				name);
			return false;
		}
	}
	pHdrs->pErrorPages = pOption;
	pOption = xrtValueObjectGet(pStatic, XRT_STR_LITERAL("headers"));
	if ( !pOption ) return true;
	if ( xrtValueType(pOption) != XVALUE_OBJECT ) {
		snprintf(sErr, iErrCap, "http host '%s' static.headers expect object", name);
		return false;
	}
	iCount = xrtValueCount(pOption);
	if ( iCount > XS_HTTP_MAX_EXTRA_FIELDS ) {
		snprintf(sErr, iErrCap, "http host '%s' static.headers exceeds %u fields",
			name, XS_HTTP_MAX_EXTRA_FIELDS);
		return false;
	}
	/* 最多 8 项，可按插入顺序直接借用键值，无需快照或复制。 */
	for ( size_t i = 0; i < iCount; ++i ) {
		xhttpfield* field = &pHdrs->arrFields[i];
		const xvalue* value = xrtValueObjectAt(pOption, i, &field->Name);

		if ( !value || !xrtValueGetString(value, &field->Value) ||
		     !xrtHttpTokenValid(field->Name) || !xrtHttpFieldValueValid(field->Value) ||
		     XS_HttpStaticHeaderReserved(field->Name) ) {
			snprintf(sErr, iErrCap,
				"http host '%s' static.headers contains invalid HTTP field or reserved response field",
				name);
			return false;
		}
	}
	pHdrs->iCount = (uint32)iCount;
	return true;
}

#endif
