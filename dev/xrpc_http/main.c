#include <xsbase.h>
#include <xrpc.h>
#include <stdio.h>

enum { MAX_BODY = 8192, MAX_REPLIES = 16, MAX_OUTPUT = 16384 };

typedef struct RpcOutput {
    char Data[MAX_OUTPUT];
    size_t Size, Count;
} RpcOutput;

static xrpcmethods* g_Methods;
static char* g_Token;

static bool Echo(const xrpcmessage* request, xrpcreply* reply, ptr user)
{
    (void)user;
    (void)xrpcReplyResult(reply, request->Params.Kind == XRPC_VALUE_MISSING
        ? XRT_STR_LITERAL("null") : request->Params.Raw);
    return true;
}

void ServiceInit(XS_HostInfo* host)
{
    const xrpcmethod method = {XRT_STR_INIT("echo"), Echo, NULL};
    (void)host;
    g_Token = xrtEnvGet("XS_RPC_TOKEN");
    (void)xrpcMethodsCreate(&method, 1, NULL, &g_Methods);
}

void ServiceUnit(XS_HostInfo* host)
{
    (void)host;
    xrpcMethodsRelease(g_Methods);
    if (g_Token != NULL) {
        xrtSecureZero(g_Token, strlen(g_Token));
        xrtFree(g_Token);
    }
}

static bool Authorized(const xhttp1head* head)
{
    const xhttpfield* field = NULL;
    const xstrview scheme = XRT_STR_LITERAL("Bearer ");
    const size_t tokenSize = strlen(g_Token);
    if (xrtHttpFieldGetUnique(head->Fields, head->FieldCount,
            XRT_STR_LITERAL("Authorization"), &field) != XHTTP_NEXT_ITEM ||
        field->Value.Size < scheme.Size || field->Value.Size - scheme.Size != tokenSize ||
        memcmp(field->Value.Data, scheme.Data, scheme.Size) != 0) return false;

    unsigned char mismatch = 0;
    for (size_t i = 0; i < tokenSize; ++i)
        mismatch |= (unsigned char)field->Value.Data[scheme.Size + i] ^ (unsigned char)g_Token[i];
    return mismatch == 0;
}

static XS_RequestResult SendReply(XS_HttpReq* req, uint16 status, const char* data, size_t size)
{
    char head[512], length[32];
    xhttpfield fields[2];
    size_t count = 0, headSize;
    if (status != 204) {
        snprintf(length, sizeof(length), "%llu", (unsigned long long)size);
        fields[count++] = (xhttpfield){XRT_STR_LITERAL("Content-Length"), xrtStrView(length)};
    }
    if (status == 200) {
        fields[count++] = (xhttpfield){XRT_STR_LITERAL("Content-Type"), XRT_STR_LITERAL("application/json")};
    } else if (status == 401) {
        fields[count++] = (xhttpfield){XRT_STR_LITERAL("WWW-Authenticate"), XRT_STR_LITERAL("Bearer")};
    } else if (status == 405) {
        fields[count++] = (xhttpfield){XRT_STR_LITERAL("Allow"), XRT_STR_LITERAL("POST")};
    }

    if (xrtHttp1ResponseWrite(XHTTP_VERSION_1_1, status, xrtHttpStatusText(status),
            fields, count, head, sizeof(head), &headSize)) {
        const xnetspan spans[] = {{head, headSize}, {data, size}};
        const size_t spanCount = size ? 2 : 1;
        if (req->tls != NULL) {
            size_t written;
            if (xrtTlsStreamSendVec(req->tls, spans, spanCount, &written) == XTLS_OK &&
                written == headSize + size) return XS_OK;
        } else if (xrtNetStreamSendVec(req->tcp, spans, spanCount) == XNET_RESULT_OK) {
            return XS_OK;
        }
    }
    if (req->tls != NULL) (void)xrtTlsStreamAbort(req->tls);
    else (void)xrtNetStreamAbort(req->tcp);
    return XS_OK;
}

static uint16 ReadBody(XS_HttpReq* req, char* data, size_t capacity, size_t* size)
{
    const xnetbuf* buffer = req->tls != NULL ? xrtTlsStreamBuffer(req->tls) : xrtNetStreamBuffer(req->tcp);
    unsigned char chunk[4096];
    size_t offset = 0;
    *size = 0;

    /* XS owns the receive buffer and waits for a complete framed body before dispatch.
       Advancing the body reader tells XS exactly how many wire bytes it can consume. */
    while (!xrtHttp1BodyDone(req->body)) {
        const size_t got = xrtNetBufPeek(buffer, offset, chunk, sizeof(chunk));
        xbytesview bytes = {0};
        size_t consumed = 0;
        xhttp1errorinfo error;
        const xhttp1bodystatus status = xrtHttp1BodyRead(req->body,
            (xbytesview){chunk, got}, false, &consumed, &bytes, &error);
        if (status == XHTTP1_BODY_ERROR || status == XHTTP1_BODY_FIELDS) return 400;
        if (bytes.Size > capacity - *size) return 413;
        if (bytes.Size != 0) memcpy(data + *size, bytes.Data, bytes.Size);
        *size += bytes.Size;
        offset += consumed;
        if (status == XHTTP1_BODY_DONE) break;
        if (consumed == 0) return 400;
    }
    return 200;
}

static bool Emit(const xrpcoutgoing* response, bool batch, size_t encoded, ptr user)
{
    RpcOutput* output = user;
    if (batch) {
        if (output->Size >= sizeof(output->Data)) return false;
        output->Data[output->Size++] = output->Count ? ',' : '[';
    }
    size_t written;
    if (!xrpcEncodeWrite(output->Data + output->Size, sizeof(output->Data) - output->Size,
            response, 1, false, NULL, &written) || written != encoded) return false;
    output->Size += written;
    ++output->Count;
    return true;
}

XS_RequestResult RequestProc(XS_HttpReq* req)
{
    if (!xrtStrEqual(req->head->Target, XRT_STR_LITERAL("/rpc"))) return XS_FALLBACK;
    if (req->head->MethodCode != XHTTP_METHOD_POST) return SendReply(req, 405, NULL, 0);
    if (g_Methods == NULL || g_Token == NULL || g_Token[0] == '\0') return SendReply(req, 503, NULL, 0);
    if (!Authorized(req->head)) return SendReply(req, 401, NULL, 0);

    char input[MAX_BODY];
    size_t inputSize;
    const uint16 status = ReadBody(req, input, sizeof(input), &inputSize);
    if (status != 200) return SendReply(req, status, NULL, 0);

    xrpcmessage messages[MAX_REPLIES];
    xrpcdispatchconfig config;
    xrpcdispatchinfo info = {0};
    RpcOutput output;
    output.Size = output.Count = 0;
    info.Size = sizeof(info);
    (void)xrpcDispatchConfigInit(&config);
    config.Decode.MaxInputBytes = sizeof(input);
    config.Decode.MaxMessages = MAX_REPLIES;
    config.Decode.MaxDepth = 16;
    config.Decode.MaxIdBytes = 256;
    config.Decode.MaxMethodBytes = 256;
    config.MaxReplies = MAX_REPLIES;
    config.MaxOutputBytes = sizeof(output.Data);

    /* Echo is synchronous and has no external side effects. The response is
       only queued after the whole document has been dispatched successfully. */
    if (!xrpcDispatch((xstrview){input, inputSize}, &config, messages, MAX_REPLIES,
            xrpcMethodsCall, g_Methods, Emit, &output, &info)) {
        const xerror* error = xrtGetError();
        return SendReply(req, error != NULL && xrtErrorKind(error) == XERR_MEMORY ? 503 : 400, NULL, 0);
    }
    if (info.Replies == 0) return SendReply(req, 204, NULL, 0);
    if (info.Batch) {
        if (output.Size >= sizeof(output.Data)) return SendReply(req, 500, NULL, 0);
        output.Data[output.Size++] = ']';
    }
    if (output.Size != info.OutputBytes) return SendReply(req, 500, NULL, 0);
    return SendReply(req, 200, output.Data, output.Size);
}
