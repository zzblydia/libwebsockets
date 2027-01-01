#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libwebsockets.h>

#include "ws-utils-internal.h"

#define WST_CONNECT_TIMEOUT_SECS 3

typedef struct session_data {
    unsigned char buf[LWS_PRE + MAX_PAYLOAD_SIZE];
    int len;
    int bufDataType;

    unsigned char cache[MAX_MESSAGE_SIZE];
    int cacheLen; // >= 0: 已缓存长度; -1: 当前文本消息已超限, 丢弃后续分片
} SessionData;

typedef struct {
    unsigned char buf[LWS_PRE + MAX_PAYLOAD_SIZE]; // POST 发完后复用为响应读取缓冲区.
    int bodyLen;
    int established;
} HttpSessionData;

static EventCallback g_eventCallback = NULL; // 自定义回调函数, 初始化设置
static struct lws_context_creation_info g_contextInfo = {0}; // 全局上下文信息
static struct lws_context *g_context = NULL; // 全局上下文, 一个进程内一个.

static void append_custom_headers(struct lws *wsi, WstClient *wstClient, unsigned char **p, unsigned char *end,
    int http)
{
    int hasContentType = 0;
    if (http && wstClient->httpMethod == WST_HTTP_POST && wstClient->httpContentType[0]) {
        const char *type = wstClient->httpContentType;
        int n = header_value_length(type, sizeof(wstClient->httpContentType));
        unsigned char *next = *p;
        if (n < 0 || lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_CONTENT_TYPE, (const unsigned char *) type, n,
            &next, end)) {
            lwsl_wsi_warn(wsi, "idx %u skip POST Content-Type", wstClient->callbackIndex);
        } else {
            *p = next;
            hasContentType = 1;
        }
    }

    // -1 表示独立的长头域, 避免短头列表为空时漏发. 其余索引与 customHeaders 一致.
    for (int i = -1; i < WST_MAX_CUSTOM_HEADERS; i++) {
        const char *name, *value;
        int value_len;
        if (i < 0) {
            const WstLongHttpHeader *header = &wstClient->longHeader;
            if (!header->name[0]) {
                continue;
            }
            name = header->name;
            value = header->value;
            value_len = header->valueLen;
            if (!value || value_len < 0 || value_len > WST_MAX_LONG_HEADER_VALUE ||
                !header_value_valid(value, value_len)) {
                value_len = -1;
            }
        } else {
            const WstHttpHeader *header = &wstClient->customHeaders[i];
            if (!header->name[0]) {
                break;
            }
            name = header->name;
            value = header->value;
            value_len = header_value_length(value, sizeof(header->value));
        }
        if (value_len < 0 || header_name_length(name) < 0) {
            lwsl_wsi_warn(wsi, "idx %u skip invalid custom header %d", wstClient->callbackIndex, i);
            continue;
        }
        // HTTP 请求体由本层定长发送, 不能让自定义头改变报文边界.
        if (http && (http_header_matches(name, "content-length") || http_header_matches(name, "transfer-encoding"))) {
            lwsl_wsi_warn(wsi, "idx %u skip HTTP framing header %d", wstClient->callbackIndex, i);
            continue;
        }
        int isContentType = http && http_header_matches(name, "content-type");
        if (isContentType && hasContentType) {
            lwsl_wsi_warn(wsi, "idx %u skip duplicate Content-Type %d", wstClient->callbackIndex, i);
            continue;
        }
        // v4.3.3 空间不足时可能已写入部分名称. 仅在整项成功后推进指针, 让下一项覆盖残留字节.
        unsigned char *next = *p;
        if (lws_add_http_header_by_name(wsi, (const unsigned char *) name, (const unsigned char *) value, value_len,
            &next, end)) {
            lwsl_wsi_warn(wsi, "idx %u skip custom header %d: append failed", wstClient->callbackIndex, i);
            continue;
        }
        *p = next;
        if (isContentType) {
            hasContentType = 1;
        }
        lwsl_wsi_user(wsi, "idx %u append header: %s", wstClient->callbackIndex, name);
    }
}

int ws_client_callback_connect_error(struct lws *wsi, WstClient *wstClient, void *in, size_t len)
{
    if (wsi == NULL) {
        lwsl_cx_err(g_context, "wsi is NULL");
        return WST_INPUT_NULL;
    }

    // WstConnect 已把 WstClient 作为 opaque 传入 lws, 回调中取不到说明代码存在 bug;
    // 记录错误并关闭, 便于暴露问题.
    if (wstClient == NULL) {
        lwsl_wsi_err(wsi, "wstClient is NULL, code bug, close");
        return WST_FAILED;
    }

    int ret = ws_GetAddrInfo(g_context, lws_get_socket_fd(wsi), DIR_LOCAL, wstClient->clientIp, &wstClient->clientPort);
    if (ret != WST_SUCCESSFUL) {
        lwsl_wsi_warn(wsi, "idx %u ws_GetAddrInfo client failed", wstClient->callbackIndex); // 仅影响本端信息.
    }

    int reasonLen = len > INT_MAX ? INT_MAX : (int) len;
    lwsl_wsi_user(wsi, "idx %u connect_error with %s:%u len %zu, reason %.*s", wstClient->callbackIndex,
        wstClient->clientIp, wstClient->clientPort, len, in ? reasonLen : 0, in ? (const char *) in : "");

    // 仅当 wsi 仍属于本客户端时清理运行时状态, 避免误清同一 WstClient 上已建立的新连接.
    if (wstClient->wsi == NULL || wstClient->wsi == wsi) {
        wstClient->sendBuf = NULL;
        wstClient->sendBufLen = NULL;
        wstClient->maxSendBufLen = 0;

        wstClient->recvBuf = in; // CONNECT_ERROR 的错误原因通过 recvBuf/recvBufLen 在回调期间提供给上层.
        wstClient->recvBufLen = (int) len;
    }

    if (wstClient->wsi == wsi) {
        wstClient->wsi = NULL;
    }

    // 在用户回调前解绑 opaque, 用户可在回调中释放或复用 WstClient;
    // 之后即使 lws 投递 WSI_DESTROY, 也不会访问已释放的 WstClient.
    lws_set_opaque_user_data(wsi, NULL);

    return g_eventCallback(wstClient->callbackIndex, WST_MSGTYPE_CONNECT_ERROR);
}

int ws_client_callback_established(struct lws *wsi, WstClient *wstClient)
{
    if (wsi == NULL) {
        lwsl_cx_err(g_context, "wsi is NULL");
        return WST_INPUT_NULL;
    }

    if (wstClient == NULL) {
        lwsl_wsi_err(wsi, "wstClient is NULL");
        return WST_INPUT_NULL;
    }

    lwsl_wsi_user(wsi, "idx %u connect established", wstClient->callbackIndex);

    int ret = ws_GetAddrInfo(g_context, lws_get_socket_fd(wsi), DIR_LOCAL, wstClient->clientIp, &wstClient->clientPort);
    if (ret != 0) {
        lwsl_wsi_warn(wsi, "idx %u ws_GetAddrInfo client failed", wstClient->callbackIndex);
    }
    ret = ws_GetAddrInfo(g_context, lws_get_socket_fd(wsi), DIR_PEER, wstClient->serverIp, &wstClient->serverPort);
    if (ret != 0) {
        lwsl_wsi_warn(wsi, "idx %u ws_GetAddrInfo server failed", wstClient->callbackIndex);
    }

    lwsl_wsi_user(wsi, "idx %u client with %s:%u to server %s:%u", wstClient->callbackIndex, wstClient->clientIp,
        wstClient->clientPort, wstClient->serverIp, wstClient->serverPort);

    // 业务回调必须放在函数最后, 回调之后不再访问 wstClient 或 wsi
    return g_eventCallback(wstClient->callbackIndex, WST_MSGTYPE_CONNECT_SUCCESS);
}

int ws_client_callback_received(struct lws *wsi, WstClient *wstClient, void *in, size_t len, void *user)
{
    if (wsi == NULL) {
        lwsl_cx_err(g_context, "wsi is NULL");
        return WST_INPUT_NULL;
    }
    if (wstClient == NULL) {
        lwsl_wsi_err(wsi, "wstClient is NULL");
        return WST_INPUT_NULL;
    }
    if (user == NULL) {
        lwsl_wsi_err(wsi, "user is NULL");
        return WST_INPUT_NULL;
    }

    SessionData *data = (SessionData *) user;
    int first = lws_is_first_fragment(wsi);
    int last = lws_is_final_fragment(wsi);
    int is_binary = lws_frame_is_binary(wsi);
    size_t remain_len = lws_remaining_packet_payload(wsi);

    lwsl_wsi_user(wsi, "idx %u received len %zu, first %d, final %d, binary %d, remain %zu, cached %d",
        wstClient->callbackIndex, len, first, last, is_binary, remain_len, data->cacheLen);

    if (is_binary) {
        // 二进制不需要等分片完整，上层按块处理
        wstClient->recvBuf = (char *) in;
        wstClient->recvBufLen = (int) len;
        wstClient->bufDataType = LWS_WRITE_BINARY;
        return g_eventCallback(wstClient->callbackIndex, WST_MSGTYPE_RECEIVED);
    }

    // 文本需要等所有分片及同一帧的所有 lws 拆包全部到达才回调
    // 原因：文本数据可能是 base64 或 JSON 格式，截断会导致上层解析失败
    if (first) {
        data->cacheLen = 0; // 新消息开始才清除上一条消息的丢弃状态

        // 首片: len 最大为 MAX_PAYLOAD_SIZE, len + remain_len 即当前首帧的长度
        if (len + remain_len > sizeof(data->cache)) {
            lwsl_wsi_warn(wsi, "idx %u text msg first fragment too large: len %zu + remain %zu > %zu, dropping",
                wstClient->callbackIndex, len, remain_len, sizeof(data->cache));
            data->cacheLen = -1;
            return WST_SUCCESSFUL;
        }
    }

    // 当前文本消息已超限, 后续分片全部丢弃, 包括最后一片
    if (data->cacheLen < 0) {
        return WST_SUCCESSFUL;
    }

    if (len > sizeof(data->cache) - (size_t) data->cacheLen) {
        lwsl_wsi_warn(wsi, "idx %u text msg too large: cached %d + %zu > %zu, dropping", wstClient->callbackIndex,
            data->cacheLen, len, sizeof(data->cache));
        data->cacheLen = -1;
        return WST_SUCCESSFUL;
    }

    memcpy(data->cache + data->cacheLen, in, len);
    data->cacheLen += (int) len;

    if (!last) {
        return WST_SUCCESSFUL;
    }

    wstClient->recvBuf = (char *) data->cache;
    wstClient->recvBufLen = data->cacheLen;
    wstClient->bufDataType = LWS_WRITE_TEXT;
    return g_eventCallback(wstClient->callbackIndex, WST_MSGTYPE_RECEIVED);
}

int ws_client_callback_writeable(struct lws *wsi, WstClient *wstClient, void *user)
{
    if (wsi == NULL) {
        lwsl_cx_err(g_context, "wsi is NULL");
        return WST_INPUT_NULL;
    }
    if (wstClient == NULL || user == NULL) {
        lwsl_wsi_err(wsi, "wstClient or user is NULL");
        return WST_INPUT_NULL;
    }

    struct session_data *data = (struct session_data *) user;
    data->len = 0;

    wstClient->sendBuf = (char *) &data->buf[LWS_PRE];
    wstClient->sendBufLen = &data->len;
    wstClient->maxSendBufLen = MAX_PAYLOAD_SIZE;
    int ret = g_eventCallback(wstClient->callbackIndex, WST_MSGTYPE_WRITEABLE); // 回调获取要发送的数据
    if (ret < 0) {
        return ret;
    }

    // 回调可能写入非法长度: 负数置 0 跳过发送, 超限截断到缓冲区上限并告警
    if (data->len < 0) {
        data->len = 0;
    } else if (data->len > MAX_PAYLOAD_SIZE) {
        lwsl_wsi_warn(wsi, "idx %u send len %d exceeds max %d, clamped", wstClient->callbackIndex, data->len,
            MAX_PAYLOAD_SIZE);
        data->len = MAX_PAYLOAD_SIZE;
    }
    data->bufDataType = wstClient->bufDataType;
    // 是有可能取不到数据的
    if (data->len <= 0) {
        return WST_SUCCESSFUL;
    }

    if  (data->bufDataType == LWS_WRITE_TEXT) {
        // 坚持打印 payload: 用 %.*s 以 data->len 为界, 缓冲区无 NUL 结尾也不会越界读.
        // 风险备注: payload 可能包含敏感信息, 控制字符可能污染终端或日志.
        lwsl_wsi_user(wsi, "idx %u send text len %d, data %.*s", wstClient->callbackIndex, data->len, data->len,
            (char *) &data->buf[LWS_PRE]);
    } else if (data->bufDataType == LWS_WRITE_BINARY) {
        lwsl_wsi_user(wsi, "idx %u send binary len %d", wstClient->callbackIndex, data->len);
    } else {
        lwsl_wsi_err(wsi, "idx %u invalid send type %d, dropped", wstClient->callbackIndex, data->bufDataType);
        return WST_SUCCESSFUL;
    }

    int n = lws_write(wsi, &data->buf[LWS_PRE], (size_t) data->len, data->bufDataType);
    if (n < 0 || n < data->len) {
        lwsl_wsi_err(wsi, "idx %u lws_write failed: wrote %d of %d", wstClient->callbackIndex, n, data->len);
        return WST_FAILED;
    }

    return ret;
}

int ws_client_callback_closed(struct lws *wsi, WstClient *wstClient)
{
    if (wsi == NULL) {
        lwsl_cx_err(g_context, "wsi is NULL");
        return WST_INPUT_NULL;
    }

    // WstConnect 已把 WstClient 作为 opaque 传入 lws, 回调中取不到说明代码存在 bug;
    // 记录错误并关闭, 便于暴露问题.
    if (wstClient == NULL) {
        lwsl_wsi_err(wsi, "wstClient is NULL, code bug, close");
        return WST_FAILED;
    }

    int isCurrent = (wstClient->wsi == NULL || wstClient->wsi == wsi);

    if (wstClient->wsi == wsi) {
        wstClient->wsi = NULL;
    }
    if (isCurrent) {
        wstClient->recvBuf = NULL;
        wstClient->recvBufLen = 0;
        wstClient->sendBuf = NULL;
        wstClient->sendBufLen = NULL;
        wstClient->maxSendBufLen = 0;
    }

    // 在用户回调前解绑 opaque, 用户可在回调中释放或复用 WstClient.
    lws_set_opaque_user_data(wsi, NULL);
    return g_eventCallback(wstClient->callbackIndex, WST_MSGTYPE_DISCONNECTED);
}


static int http_prepare_request(struct lws *wsi, WstClient *client, HttpSessionData *data, void *in, size_t len)
{
    unsigned char **p = in, *end = *p + len;
    if (client->httpMethod == WST_HTTP_GET) {
        append_custom_headers(wsi, client, p, end, 1);
        return WST_SUCCESSFUL;
    }

    // 先取正文及其 MIME 类型, 再读取自定义头. 发送正文仍须等到 HTTP_WRITEABLE.
    data->bodyLen = 0;
    client->sendBuf = (char *) &data->buf[LWS_PRE];
    client->sendBufLen = &data->bodyLen;
    client->maxSendBufLen = MAX_PAYLOAD_SIZE;
    int ret = g_eventCallback(client->callbackIndex, WST_MSGTYPE_WRITEABLE);
    client->sendBuf = NULL;
    client->sendBufLen = NULL;
    client->maxSendBufLen = 0;
    // 部分 lws 版本在组装请求失败后直接销毁 wsi. 先解绑并通知, 后续错误或关闭事件不再访问 client.
    if (ret < 0) {
        const char *message = "HTTP POST cancelled";
        ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
        return WST_FAILED;
    }
    if (data->bodyLen < 0 || data->bodyLen > MAX_PAYLOAD_SIZE) {
        const char *message = "invalid HTTP POST length";
        ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
        return WST_FAILED;
    }
    // 优先写入定长请求必需的字段, 避免可选头域耗尽剩余空间.
    if (lws_add_http_header_content_length(wsi, (lws_filepos_t) data->bodyLen, p, end)) {
        const char *message = "HTTP Content-Length append failed";
        ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
        return WST_FAILED;
    }
    append_custom_headers(wsi, client, p, end, 1);

    if (data->bodyLen) {
        lws_client_http_body_pending(wsi, 1);
        if (lws_callback_on_writable(wsi) <= 0) {
            const char *message = "HTTP POST scheduling failed";
            ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
            return WST_FAILED;
        }
    }
    return WST_SUCCESSFUL;
}

static int http_report_header(WstClient *client, const char *name, int nameLen, const char *value, int valueLen)
{
    // lws 的名称含冒号, 事件只交付字段名. 回调返回后缓冲区可用于下一项.
    const WstHttpResponseHeader header = {name, nameLen - 1, value, valueLen};
    client->httpResponseHeader = &header;
    int ret = g_eventCallback(client->callbackIndex, WST_MSGTYPE_HTTP_RESPONSE_HEADER);
    client->httpResponseHeader = NULL;
    return ret < 0 ? WST_FAILED : WST_SUCCESSFUL;
}

#if defined(LWS_WITH_CUSTOM_HEADERS)
typedef struct {
    const char *name;
    int len;
} HttpHeaderName;

typedef struct {
    struct lws *wsi;
    WstClient *client;
    char *value;
    HttpHeaderName *seen;
    size_t count;
    size_t capacity;
    int result;
} HttpCustomHeaderReport;

static void http_report_custom_header(const char *name, int nameLen, void *opaque)
{
    HttpCustomHeaderReport *report = opaque;
    if (report->result < 0 || nameLen < 2 || name[nameLen - 1] != ':') {
        return;
    }

    // lws 遍历私有头时可能重复给出同一个名称, 但按名复制总是返回首值.
    for (size_t i = 0; i < report->count; i++) {
        if (report->seen[i].len == nameLen && !memcmp(report->seen[i].name, name, (size_t) nameLen)) {
            return;
        }
    }
    int len = lws_hdr_custom_copy(report->wsi, report->value, WST_HTTP_HEADER_BUFFER_SIZE + 1, name, nameLen);
    if (len < 0) {
        report->result = WST_FAILED;
        return;
    }
    if (report->count == report->capacity) {
        size_t capacity = report->capacity ? report->capacity * 2 : 8;
        HttpHeaderName *seen = realloc(report->seen, capacity * sizeof(*seen));
        if (!seen) {
            report->result = WST_FAILED;
            return;
        }
        report->seen = seen;
        report->capacity = capacity;
    }
    report->seen[report->count++] = (HttpHeaderName) {name, nameLen};
    report->result = http_report_header(report->client, name, nameLen, report->value, len);
}
#endif

static int http_report_response_headers(struct lws *wsi, WstClient *client)
{
    // 响应头可以比正文块大, 整个响应共用一块与解析缓冲区等大的临时空间.
    char *value = malloc(WST_HTTP_HEADER_BUFFER_SIZE + 1);
    if (!value) {
        return WST_FAILED;
    }
    int ret = WST_SUCCESSFUL;
    for (int i = 0; i < WSI_TOKEN_COUNT && ret == WST_SUCCESSFUL; i++) {
        enum lws_token_indexes token = (enum lws_token_indexes) i;
        const char *name = (const char *) lws_token_to_string(token);
        size_t nameLen = name ? strlen(name) : 0;
        // 请求行, 状态行和 lws 的内部 token 不使用实际头域的尾随冒号.
        if (nameLen < 2 || name[nameLen - 1] != ':') {
            continue;
        }
        int len = lws_hdr_copy_fragment(wsi, value, WST_HTTP_HEADER_BUFFER_SIZE + 1, token, 0);
        if (len >= 0) {
            ret = http_report_header(client, name, (int) nameLen, value, len);
        } else if (len == -2) {
            ret = WST_FAILED; // 响应头无法放入缓冲区时中止请求, 避免交付截断数据.
        }
    }
#if defined(LWS_WITH_CUSTOM_HEADERS)
    if (ret == WST_SUCCESSFUL) {
        HttpCustomHeaderReport report = {.wsi = wsi, .client = client, .value = value};
        if (lws_hdr_custom_name_foreach(wsi, http_report_custom_header, &report)) {
            ret = WST_FAILED;
        } else {
            ret = report.result;
        }
        free(report.seen);
    }
#endif
    free(value);
    return ret;
}

static int HttpCallback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len);
static int WstCallback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len);

struct lws_protocols g_protocols[] = {
    {WS_SCHEME_WS, WstCallback, sizeof(struct session_data), MAX_PAYLOAD_SIZE, 0, NULL, 0},
    {WS_SCHEME_WSS, WstCallback, sizeof(struct session_data), MAX_PAYLOAD_SIZE, 0, NULL, 0},
    {WS_SCHEME_HTTP, HttpCallback, sizeof(HttpSessionData), MAX_PAYLOAD_SIZE, 0, NULL, 0},
    {WS_SCHEME_HTTPS, HttpCallback, sizeof(HttpSessionData), MAX_PAYLOAD_SIZE, 0, NULL, 0},
    LWS_PROTOCOL_LIST_TERM
};

static int HttpCallback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    WstClient *client = lws_get_opaque_user_data(wsi);
    HttpSessionData *data = user;
    int ret = WST_SUCCESSFUL;

    if (!client) {
        return WST_SUCCESSFUL; // 协议级事件或已在终结回调前解绑.
    }
    switch (reason) {
        case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER:
            if (!data) {
                const char *message = "missing HTTP session";
                ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
                return WST_FAILED;
            }
            return http_prepare_request(wsi, client, data, in, len);
        case LWS_CALLBACK_CLIENT_HTTP_WRITEABLE: {
            if (!data || !data->bodyLen) {
                break; // GET, 空 POST 或额外的可写通知.
            }
            int bodyLen = data->bodyLen;
            data->bodyLen = 0;
            lws_client_http_body_pending(wsi, 0);
            if (lws_write(wsi, &data->buf[LWS_PRE], (size_t) bodyLen, LWS_WRITE_HTTP_FINAL) < bodyLen) {
                const char *message = "HTTP POST write failed";
                ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
                return WST_FAILED;
            }
            break;
        }
        case LWS_CALLBACK_ESTABLISHED_CLIENT_HTTP:
            if (!data) {
                const char *message = "missing HTTP session";
                ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
                return WST_FAILED;
            }
            client->httpStatusCode = lws_http_client_http_response(wsi);
            lwsl_wsi_user(wsi, "idx %u HTTP status %u", client->callbackIndex, client->httpStatusCode);
            if (http_report_response_headers(wsi, client) < 0) {
                const char *message = "HTTP response header reporting failed or cancelled";
                ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
                return WST_FAILED;
            }
            data->established = 1;
            ret = ws_client_callback_established(wsi, client);
            break;
        case LWS_CALLBACK_RECEIVE_CLIENT_HTTP: {
            // 此事件只提示可读. lws 去除分块编码后同步投递 READ, 期间可能已完成请求并释放 client.
            if (!data) {
                return WST_FAILED;
            }
            char *buf = (char *) &data->buf[LWS_PRE];
            int capacity = MAX_PAYLOAD_SIZE;
            return lws_http_client_read(wsi, &buf, &capacity) < 0 ? WST_FAILED : WST_SUCCESSFUL;
        }
        case LWS_CALLBACK_RECEIVE_CLIENT_HTTP_READ:
            if (len > INT_MAX || (!in && len)) {
                return WST_FAILED;
            }
            client->recvBuf = in;
            client->recvBufLen = (int) len;
            client->bufDataType = LWS_WRITE_BINARY;
            ret = g_eventCallback(client->callbackIndex, WST_MSGTYPE_RECEIVED);
            break;
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            ret = ws_client_callback_connect_error(wsi, client, in, len);
            break;
        case LWS_CALLBACK_COMPLETED_CLIENT_HTTP:
        case LWS_CALLBACK_CLOSED_CLIENT_HTTP:
            // 对端关闭可能是响应的结束标志, 也可能在响应头到达前就发生.
            if (!data || !data->established) {
                const char *message = "closed before HTTP response";
                ws_client_callback_connect_error(wsi, client, (void *) message, strlen(message));
                return WST_FAILED;
            }
            // DISCONNECTED 结束本次请求. 完成回调返回 0, 让 lws 继续管理可复用的 TCP 连接.
            ws_client_callback_closed(wsi, client);
            return WST_SUCCESSFUL;
        default:
            break;
    }
    return ret < 0 ? WST_FAILED : WST_SUCCESSFUL;
}

// 注意此函数只能返回0或-1(表示断开)
int WstCallback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    if (g_eventCallback == NULL) {
        lwsl_wsi_err(wsi, "eventCallback is NULL");
        return WST_FAILED;
    }
    // opaque 是会话归属的唯一来源; 极早期失败时各终结回调内再按 wsi 映射兜底找回
    WstClient *wstClient = (WstClient *) lws_get_opaque_user_data(wsi);

    if (wstClient != NULL) {
        lwsl_wsi_user(wsi, "idx %u reason %d", wstClient->callbackIndex, reason);
    } else {
        lwsl_wsi_user(wsi, "reason %d", reason);
    }
    int ret = WST_SUCCESSFUL;
    switch (reason) {
        case LWS_CALLBACK_PROTOCOL_INIT:
            lwsl_wsi_notice(wsi, "protocol_init");
            break;
        case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER: {
            // todo 这里如果不特殊处理会怎样
            unsigned char **p = in;
            if (wstClient) {
                append_custom_headers(wsi, wstClient, p, *p + len, 0);
            }
            break;
        }
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            // 较新版本还会补发连接错误, 已解绑的连接不能再次通知业务层.
            if (wstClient) {
                ret = ws_client_callback_connect_error(wsi, wstClient, in, len);
            }
            break;
        case LWS_CALLBACK_CLIENT_ESTABLISHED:
            ret = ws_client_callback_established(wsi, wstClient);
            break;
        case LWS_CALLBACK_CLIENT_RECEIVE:
            ret = ws_client_callback_received(wsi, wstClient, in, len, user);
            break;
        case LWS_CALLBACK_CLIENT_WRITEABLE:
            ret = ws_client_callback_writeable(wsi, wstClient, user);
            break;
        case LWS_CALLBACK_CLIENT_CLOSED:
            ret = ws_client_callback_closed(wsi, wstClient);
            break;
        case LWS_CALLBACK_WSI_DESTROY:
            if (wstClient != NULL && wstClient->wsi == wsi) {
                wstClient->wsi = NULL;
            }
            break;
        default:
            break;
    }

    // 业务回调返回负值时请求断开; 其他返回值以及正常路径统一返回0.
    if (ret < 0) {
        return WST_FAILED;
    }
    return WST_SUCCESSFUL;
}

int WstInit(EventCallback eventCallback, Log2File log2file)
{
    if (eventCallback == NULL) {
        lwsl_err("WstInit eventCallback NULL\n");
        return WST_INPUT_NULL;
    }

    if (g_context != NULL) {
        lwsl_err("WstInit double init\n");
        return WST_DOUBLE_INIT;
    }

    g_eventCallback = eventCallback;
    int logLevel = LLL_USER | LLL_ERR | LLL_WARN | LLL_NOTICE;
    if (!log2file) {
        lws_set_log_level(logLevel, NULL);
    } else {
        lws_set_log_level(logLevel, log2file);
    }

    // 设置全局context属性
    g_contextInfo.port = CONTEXT_PORT_NO_LISTEN;
    g_contextInfo.protocols = g_protocols;
    g_contextInfo.pt_serv_buf_size = WST_HTTP_HEADER_BUFFER_SIZE;
    g_contextInfo.max_http_header_data = WST_HTTP_HEADER_BUFFER_SIZE;

    // 以下超时时间基于业务层要求设置
    g_contextInfo.connect_timeout_secs = WST_CONNECT_TIMEOUT_SECS; // 连接超时时间
    g_contextInfo.timeout_secs = WST_CONNECT_TIMEOUT_SECS; // 超时时间

    g_context = lws_create_context(&g_contextInfo);
    if (g_context == NULL) {
        lwsl_err("create context failed\n");
        return WST_CREATE_CONTEXT_FAILED;
    }

    return WST_SUCCESSFUL;
}

static struct lws_vhost *create_vhost(const char *vhost_name, const char *certPath, UriType serverUriType)
{
    struct lws_vhost *vh = lws_get_vhost_by_name(g_context, vhost_name);
    if (vh != NULL) {
        return vh;
    }

    struct lws_context_creation_info create_info = g_contextInfo;
    create_info.vhost_name = vhost_name;
    create_info.options |= LWS_SERVER_OPTION_EXPLICIT_VHOSTS;
    // 域名场景禁用 IPv6, 避免触发 AAAA DNS 请求
    if (serverUriType == URI_TYPE_DOMAIN) {
        create_info.options |= LWS_SERVER_OPTION_DISABLE_IPV6;
    }

    create_info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;

    if (certPath != NULL && certPath[0] != '\0') {
        // 目前只能支持单向证书
        create_info.client_ssl_cert_filepath = certPath;
    }

    return lws_create_vhost(g_context, &create_info);
}

int WstConnect(WstClient *wstClient)
{
    if (wstClient == NULL) {
        lwsl_cx_err(g_context, "%s wstClient is NULL", __FUNCTION__);
        return WST_INPUT_NULL;
    }

    // 连接建立和异步关闭期间都保留 wsi, 防止旧连接与新连接共用 WstClient.
    if (wstClient->wsi != NULL) {
        lwsl_cx_err(g_context, "idx %u wsi already exists, reject duplicate connect to server %s", wstClient->callbackIndex,
            wstClient->serverUri);
        return WST_ALREADY_CONNECTED;
    }

    wstClient->httpStatusCode = 0;
    wstClient->httpResponseHeader = NULL;
    lwsl_cx_user(g_context, "idx %u connect to server %s with certPath %s", wstClient->callbackIndex,
        wstClient->serverUri, wstClient->certPath);

    int serverUriType = (int) wstClient->serverUriType;
    if (serverUriType < URI_TYPE_IPV4 || serverUriType >= URI_TYPE_BUTT) {
        lwsl_cx_warn(g_context, "idx %u serverUriType invalid (%d)", wstClient->callbackIndex, serverUriType);
        return WST_CONNECT_FAILED_IP_TYPE_WRONG;
    }

    const char *serverUri = wstClient->serverUri;
    char address[WS_GENERAL_LEN_128] = {0};
    int port = 0;
    char path[WS_GENERAL_LEN_256] = {0};
    char authority[WS_GENERAL_LEN_256] = {0};

    UriType addressType;
    const char *protocol;
    if (ParseServerUrl(serverUri, address, &port, path, &addressType, &protocol) != 0) {
        lwsl_cx_err(g_context, "idx %u ParseServerUrl failed for %s", wstClient->callbackIndex, serverUri);
        return WST_CONNECT_FAILED;
    }

    snprintf(authority, sizeof(authority), addressType == URI_TYPE_IPV6 ? "[%s]:%d" : "%s:%d", address, port);
    lwsl_cx_user(g_context, "idx %u create_connection server %s", wstClient->callbackIndex, authority);

    struct lws_client_connect_info conn_info = {0};
    conn_info.context = g_context;
    conn_info.address = address;
    conn_info.port = port;
    conn_info.path = path;
    conn_info.host = authority;
    conn_info.origin = authority;
    conn_info.protocol = NULL; // 不请求 WebSocket 子协议.
    conn_info.opaque_user_data = wstClient;
    conn_info.iface = wstClient->clientIp[0] ? wstClient->clientIp : NULL;
    // conn_info.local_port = wstClient->clientPort; // libwebsockets v4.4.0 起支持.

    if (!strcmp(protocol, WS_SCHEME_HTTP) || !strcmp(protocol, WS_SCHEME_HTTPS)) {
        conn_info.alpn = "http/1.1"; // v4.3.3 的 lws_hdr_custom_copy 不支持 HTTP/2 子流.
        conn_info.ssl_connection = LCCSCF_HTTP_NO_FOLLOW_REDIRECT; // 防止向重定向地址重发头域和正文.
        conn_info.method = "POST";
        if (wstClient->httpMethod == WST_HTTP_GET) {
            conn_info.method = "GET";
            // lws 的 keep_warm_secs 为 0 时默认保留 5 秒, 因此用 PIPELINE 开关区分是否允许复用.
            if (wstClient->httpKeepWarmSecs) {
                conn_info.ssl_connection |= LCCSCF_PIPELINE;
                conn_info.keep_warm_secs = wstClient->httpKeepWarmSecs;
#if LWS_LIBRARY_VERSION_NUMBER == 4003003 && !defined(LWS_WITH_SOCKS5)
                // v4.3.3 用 host 保存连接, 却用 address 查找. 域名和 IPv4 需保持二者相同, 端口单独参与匹配.
                // 此模式下 Host 不含端口. IPv6 必须保留方括号, 因此在该版本上可能无法复用.
                if (addressType != URI_TYPE_IPV6) {
                    conn_info.host = address;
                }
#endif
            }
        } else if (wstClient->httpMethod != WST_HTTP_POST) {
            lwsl_cx_err(g_context, "idx %u invalid httpMethod %d", wstClient->callbackIndex,
                (int) wstClient->httpMethod);
            return WST_CONNECT_FAILED;
        }
    }

    conn_info.local_protocol_name = protocol;
    if (!strcmp(protocol, WS_SCHEME_WSS) || !strcmp(protocol, WS_SCHEME_HTTPS)) {
        conn_info.ssl_connection |= LCCSCF_USE_SSL | LCCSCF_ALLOW_SELFSIGNED | LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK |
            LCCSCF_ALLOW_INSECURE;
        conn_info.vhost = create_vhost(serverUri, wstClient->certPath, addressType);
        if (!conn_info.vhost) {
            lwsl_cx_err(g_context, "idx %u create_vhost failed", wstClient->callbackIndex);
            return WST_CONNECT_FAILED;
        }
    }

    struct lws *wsi = lws_client_connect_via_info(&conn_info);
    if (wsi == NULL) {
        lwsl_cx_err(g_context, "lws_client_connect_via_info failed");
        return WST_CONNECT_FAILED;
    }
    wstClient->wsi = wsi;

    return WST_SUCCESSFUL;
}

int WstPoll(void)
{
    return lws_service(g_context, -1); // 非阻塞轮询, 保留 lws 的服务结果供调用方决定是否继续.
}

int WstSend(WstClient *wstClient)
{
    if (wstClient == NULL || wstClient->wsi == NULL) {
        return WST_INPUT_NULL;
    }

    // todo 如下代码针对http 待定
    const struct lws_protocols *protocol = lws_get_protocol(wstClient->wsi);
    if (protocol && protocol->callback == HttpCallback) {
        return WST_FAILED; // HTTP 在发送请求头前已确定正文.
    }

    // lws 返回 0 表示连接不可写, 负值表示调度失败. 正值仅表示请求已接受, 多次请求可能合并.
    return lws_callback_on_writable(wstClient->wsi) > 0 ? WST_SUCCESSFUL : WST_FAILED;
}

int WstDisconnect(WstClient *wstClient)
{
    if (wstClient == NULL || wstClient->wsi == NULL) {
        return WST_INPUT_NULL;
    }
    // 只通知 lws 异步关闭, wsi 保留到 CLIENT_CLOSED/WSI_DESTROY 再清空;
    // 关闭完成前 wsi 非空, 重复 WstConnect 会被拒绝, 避免旧连接事件与新连接混淆.
    lws_set_timeout(wstClient->wsi, PENDING_TIMEOUT_CLOSE_ACK, LWS_TO_KILL_ASYNC);
    return WST_SUCCESSFUL;
}
