/*
 * ws-utils-main.c
 *
 * 全量测试 ws-utils.c：
 *   - 接口参数校验  (NULL/越界/重复初始化)
 *   - 连接生命周期  (建链/异常/服务端关闭/调用方主动断开)
 *   - 收发功能      (文本/二进制/最大载荷/空写/连续多包)
 *   - 自定义头域    (握手附加 HTTP 头)
 *   - 多连接并发    (同进程多客户端)
 *   - TLS (wss)     (自签名证书 + LCCSCF_ALLOW_*)
 *   - 性能          (echo round-trip 计时)
 *
 * 测试通过内置 echo 服务端进行客户端/服务端通信，无需外部依赖。
 *
 * 写在 main 进程的单线程内：
 *   - 服务端 lws_context 一份
 *   - 客户端 ws-utils 全局 context 一份
 *   - 主循环交替 srv_poll() + WstPoll()，配合短 sleep 防 CPU 100%
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <libwebsockets.h>

#include "ws-utils.h"

#define TEST_PORT_WS    17681
#define TEST_PORT_WSS   17682
#define MAX_TEST_CLIENTS 16

/* ===================== 通用工具 ===================== */

typedef long long msec_t;

static volatile int g_exit = 0;

static void on_sigint(int sig) { (void) sig; g_exit = 1; }

static msec_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (msec_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void log2file(int level, const char *line)
{
    /* 日志重定向回调，只输出 USER/ERR/WARN，避免 NOTICE 刷屏 */
    if (level & (LLL_ERR | LLL_WARN | LLL_USER)) {
        fputs(line, stdout);
    }
}

/* ===================== 内置 echo 服务端 ===================== */

#define SRV_RECV_MAX (MAX_PAYLOAD_SIZE * 2)

struct srv_session {
    unsigned char buf[LWS_PRE + SRV_RECV_MAX];
    int len;
    int is_binary;
    int has_pending;
    int close_after_send;
    int saw_x_test_header;
    int oversize_remaining;
    int oversize_started;
    int issue_header;
};

static int g_tcp_accepts;
static int g_http_requests;
static int g_http_method;
static int g_http_header_seen;
static char g_http_length[32];
static char g_http_content_type[WS_GENERAL_LEN_256];
static char g_reply_value[WST_MAX_LONG_HEADER_VALUE + 1];
static char g_copied_value[WST_MAX_LONG_HEADER_VALUE + 1];
static int g_long_header_seen;
static int g_srv_total_connect = 0;
static int g_srv_x_test_seen = 0;
static int g_srv_x_skip_seen = 0;
static char g_srv_host[WS_GENERAL_LEN_256];
static char g_srv_origin[WS_GENERAL_LEN_256];
static char g_srv_query[WS_GENERAL_LEN_256];
static int g_srv_total_recv_bytes = 0;

static int http_reply(struct lws *wsi, struct srv_session *pss)
{
    unsigned char headers[LWS_PRE + 512], *start = &headers[LWS_PRE], *p = start, *end = headers + sizeof(headers);
    if (lws_add_http_common_headers(wsi, HTTP_STATUS_OK, "application/octet-stream", (lws_filepos_t) pss->len, &p,
        end)) {
        return -1;
    }
    if (lws_finalize_write_http_header(wsi, start, &p, end)) {
        return -1;
    }
    if (!pss->len) {
        return lws_http_transaction_completed(wsi);
    }
    lws_callback_on_writable(wsi);
    return 0;
}

static int reply_without_body(struct lws *wsi, struct srv_session *pss, unsigned int status)
{
    // 请求体已处理完毕, 复用会话缓冲区发送长响应头, 避免在栈上分配大数组.
    unsigned char *start = &pss->buf[LWS_PRE], *p = start, *end = pss->buf + sizeof(pss->buf);
    if (lws_add_http_common_headers(wsi, status, "application/json", 0, &p, end)) {
        return -1;
    }
    if (status == 201 && (lws_add_http_header_by_name(wsi, (const unsigned char *) "X-Reply-Id:",
        (const unsigned char *) g_reply_value, WST_MAX_LONG_HEADER_VALUE, &p, end) ||
        lws_add_http_header_by_name(wsi, (const unsigned char *) "x-reply-id:",
            (const unsigned char *) "duplicate", sizeof("duplicate") - 1, &p, end) ||
        lws_add_http_header_by_name(wsi, (const unsigned char *) "X-Empty:", (const unsigned char *) "", 0, &p, end))) {
        return -1;
    }
    if (lws_finalize_write_http_header(wsi, start, &p, end)) {
        return -1;
    }
    return lws_http_transaction_completed(wsi);
}

static int received_long_header(struct lws *wsi)
{
    static const char name[] = "x-request-id:";
    static char received[WST_MAX_LONG_HEADER_VALUE + 1];
    int length = lws_hdr_custom_copy(wsi, received, sizeof(received), name, sizeof(name) - 1);
    return length == WST_MAX_LONG_HEADER_VALUE && !memcmp(received, g_reply_value, sizeof(received));
}

static int srv_callback(struct lws *wsi, enum lws_callback_reasons reason,
                        void *user, void *in, size_t len)
{
    struct srv_session *pss = (struct srv_session *) user;
    char hdr[256];
    int n;

    switch (reason) {
        case LWS_CALLBACK_FILTER_NETWORK_CONNECTION:
            g_tcp_accepts++; // 每次 TCP accept 计一次, 与同一连接上处理的 HTTP 请求数分开统计.
            break;
        case LWS_CALLBACK_HTTP: {
            char *uri;
            int uri_len;
            g_http_method = lws_http_get_uri_and_method(wsi, &uri, &uri_len);
            g_http_requests++;
            if (uri_len == 5 && !memcmp(uri, "/beat", 5)) {
                g_srv_host[0] = '\0';
                lws_hdr_copy(wsi, g_srv_host, sizeof(g_srv_host), WSI_TOKEN_HOST);
                return reply_without_body(wsi, pss, HTTP_STATUS_OK);
            }
            if (uri_len == 5 && !memcmp(uri, "/drop", 5)) {
                return -1; // 模拟响应头到达前断开.
            }
            if (uri_len == 5 && !memcmp(uri, "/deny", 5)) {
                if (received_long_header(wsi)) {
                    g_long_header_seen++;
                }
                return reply_without_body(wsi, pss, HTTP_STATUS_FORBIDDEN);
            }
            pss->issue_header = uri_len == 6 && !memcmp(uri, "/issue", 6);
            g_http_header_seen = lws_hdr_custom_copy(wsi, hdr, sizeof(hdr), "x-test-header:", 14) > 0 &&
                !strcmp(hdr, "http-test");
            g_http_length[0] = '\0';
            lws_hdr_copy(wsi, g_http_length, sizeof(g_http_length), WSI_TOKEN_HTTP_CONTENT_LENGTH);
            g_http_content_type[0] = '\0';
            lws_hdr_copy(wsi, g_http_content_type, sizeof(g_http_content_type), WSI_TOKEN_HTTP_CONTENT_TYPE);
            pss->len = 0;
            if (g_http_method == LWSHUMETH_GET) {
                pss->len = MAX_PAYLOAD_SIZE + 1; // 超过客户端单次读取容量, 验证分块交付.
                memset(&pss->buf[LWS_PRE], 'G', (size_t) pss->len);
            } else if (strcmp(g_http_length, "0")) {
                return 0; // POST 在正文收齐后原样回显.
            }
            return http_reply(wsi, pss);
        }
        case LWS_CALLBACK_HTTP_BODY:
            if (len > SRV_RECV_MAX - (size_t) pss->len) {
                return -1;
            }
            memcpy(&pss->buf[LWS_PRE] + pss->len, in, len);
            pss->len += (int) len;
            break;
        case LWS_CALLBACK_HTTP_BODY_COMPLETION:
            if (pss->issue_header) {
                if (pss->len != 2 || memcmp(&pss->buf[LWS_PRE], "{}", 2)) {
                    return -1;
                }
                return reply_without_body(wsi, pss, 201);
            }
            if (pss->len) {
                return http_reply(wsi, pss);
            }
            break;
        case LWS_CALLBACK_HTTP_WRITEABLE:
            if (lws_write(wsi, &pss->buf[LWS_PRE], (size_t) pss->len, LWS_WRITE_HTTP_FINAL) < pss->len) {
                return -1;
            }
            return lws_http_transaction_completed(wsi);
        case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
            if (received_long_header(wsi)) {
                g_long_header_seen++;
            }
            // 读取服务端实际收到的握手字段, 覆盖 lws 自动补全协议前缀的行为.
            g_srv_host[0] = g_srv_origin[0] = g_srv_query[0] = '\0';
            lws_hdr_copy(wsi, g_srv_host, sizeof(g_srv_host), WSI_TOKEN_HOST);
            lws_hdr_copy(wsi, g_srv_origin, sizeof(g_srv_origin), WSI_TOKEN_ORIGIN);
            lws_hdr_copy(wsi, g_srv_query, sizeof(g_srv_query), WSI_TOKEN_HTTP_URI_ARGS);
            if (lws_hdr_custom_length(wsi, "x-skip:", sizeof("x-skip:") - 1) >= 0) {
                g_srv_x_skip_seen++;
            }
            int hlen = lws_hdr_custom_length(wsi, "x-test-header:", 14);
            if (hlen > 0 && hlen < (int) sizeof(hdr)) {
                if (lws_hdr_custom_copy(wsi, hdr, sizeof(hdr), "x-test-header:", 14) > 0) {
                    g_srv_x_test_seen++;
                    lwsl_wsi_user(wsi, "server saw x-test-header: %s", hdr);
                }
            }
            break;
        }
        case LWS_CALLBACK_ESTABLISHED:
            g_srv_total_connect++;
            memset(pss, 0, sizeof(*pss));
            lwsl_wsi_user(wsi, "server: established (#%d)", g_srv_total_connect);
            break;
        case LWS_CALLBACK_RECEIVE:
            if (!len) {
                break;
            }
            if (pss->len + (int) len > SRV_RECV_MAX) {
                lwsl_wsi_err(wsi, "server: oversize total %d+%zu", pss->len, len);
                return -1;
            }
            /* 支持分片：累积到一个完整消息后再 echo */
            memcpy(&pss->buf[LWS_PRE] + pss->len, in, len);
            pss->len += (int) len;
            pss->is_binary = lws_frame_is_binary(wsi);
            g_srv_total_recv_bytes += (int) len;
            if (lws_is_final_fragment(wsi) &&
                lws_remaining_packet_payload(wsi) == 0) {
                if (!pss->is_binary && pss->len == 13 &&
                    !memcmp(&pss->buf[LWS_PRE], "SEND_OVERSIZE", 13)) {
                    pss->len = 0;
                    pss->oversize_remaining = MAX_MESSAGE_SIZE + 8192;
                    pss->oversize_started = 0;
                    lws_callback_on_writable(wsi);
                    break;
                }
                pss->has_pending = 1;
                /* 文本控制消息：CLOSE_ME 表示 echo 后断链 */
                if (!pss->is_binary && pss->len == 8 &&
                    !memcmp(&pss->buf[LWS_PRE], "CLOSE_ME", 8)) {
                    pss->close_after_send = 1;
                }
                lws_callback_on_writable(wsi);
            }
            break;
        case LWS_CALLBACK_SERVER_WRITEABLE:
            if (pss->oversize_remaining > 0) {
                int chunk = pss->oversize_remaining > 10000 ? 10000 : pss->oversize_remaining;
                enum lws_write_protocol wp;
                if (!pss->oversize_started) {
                    wp = (enum lws_write_protocol)(LWS_WRITE_TEXT | LWS_WRITE_NO_FIN);
                    pss->oversize_started = 1;
                } else if (pss->oversize_remaining > chunk) {
                    wp = (enum lws_write_protocol)(LWS_WRITE_CONTINUATION | LWS_WRITE_NO_FIN);
                } else {
                    wp = LWS_WRITE_CONTINUATION;
                }
                memset(&pss->buf[LWS_PRE], 'X', (size_t) chunk);
                n = lws_write(wsi, &pss->buf[LWS_PRE], (size_t) chunk, wp);
                if (n < 0 || n < chunk) {
                    lwsl_wsi_err(wsi, "server: short oversize write %d/%d", n, chunk);
                    return -1;
                }
                pss->oversize_remaining -= chunk;
                if (pss->oversize_remaining > 0) {
                    lws_callback_on_writable(wsi);
                } else {
                    const char *marker = "AFTER_OVERSIZE";
                    pss->len = (int) strlen(marker);
                    memcpy(&pss->buf[LWS_PRE], marker, (size_t) pss->len);
                    pss->is_binary = 0;
                    pss->has_pending = 1;
                    lws_callback_on_writable(wsi);
                }
                break;
            }
            if (!pss->has_pending) {
                break;
            }
            n = lws_write(wsi, &pss->buf[LWS_PRE], (size_t) pss->len,
                          pss->is_binary ? LWS_WRITE_BINARY : LWS_WRITE_TEXT);
            if (n != pss->len) {
                lwsl_wsi_err(wsi, "server: short write %d/%d", n, pss->len);
                return -1;
            }
            pss->has_pending = 0;
            pss->len = 0;
            if (pss->close_after_send) {
                return -1;
            }
            break;
        case LWS_CALLBACK_CLOSED:
            lwsl_wsi_user(wsi, "server: closed");
            break;
        default:
            break;
    }
    return 0;
}

static struct lws_protocols srv_protocols[] = {
    { "ws",  srv_callback, sizeof(struct srv_session), MAX_PAYLOAD_SIZE, 0, NULL, 0 },
    { "wss", srv_callback, sizeof(struct srv_session), MAX_PAYLOAD_SIZE, 0, NULL, 0 },
    LWS_PROTOCOL_LIST_TERM
};

static struct lws_context *g_srv_ctx = NULL;
static int g_srv_has_wss = 0;

static int file_exists(const char *p)
{
    if (!p) {
        return 0;
    }
    FILE *f = fopen(p, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

static const char *find_cert(const char **candidates)
{
    for (int i = 0; candidates[i]; i++) {
        if (file_exists(candidates[i])) {
            return candidates[i];
        }
    }
    return NULL;
}

static int start_server(void)
{
    struct lws_context_creation_info info = {0};
    info.protocols = srv_protocols;
    info.options = LWS_SERVER_OPTION_EXPLICIT_VHOSTS;
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.pt_serv_buf_size = WST_HTTP_HEADER_BUFFER_SIZE;
    info.max_http_header_data = WST_HTTP_HEADER_BUFFER_SIZE;

    g_srv_ctx = lws_create_context(&info);
    if (!g_srv_ctx) {
        lwsl_err("server: create context failed\n");
        return -1;
    }

    /* ws vhost */
    struct lws_context_creation_info vhi = {0};
    vhi.protocols = srv_protocols;
    vhi.vhost_name = "ws-vhost";
    vhi.port = TEST_PORT_WS;
    vhi.pt_serv_buf_size = MAX_PAYLOAD_SIZE;
    if (!lws_create_vhost(g_srv_ctx, &vhi)) {
        lwsl_err("server: ws vhost failed\n");
        return -1;
    }

    /* wss vhost (可选) */
    const char *cert_candidates[] = {
        "../share/libwebsockets-test-server/libwebsockets-test-server.pem",
        "../libwebsockets-test-server.pem",
        "./libwebsockets-test-server.pem",
        "/u01/libwebsockets/build/libwebsockets-test-server.pem",
        NULL
    };
    const char *key_candidates[] = {
        "../share/libwebsockets-test-server/libwebsockets-test-server.key.pem",
        "../libwebsockets-test-server.key.pem",
        "./libwebsockets-test-server.key.pem",
        "/u01/libwebsockets/build/libwebsockets-test-server.key.pem",
        NULL
    };
    const char *cert = find_cert(cert_candidates);
    const char *key = find_cert(key_candidates);
    if (cert && key) {
        struct lws_context_creation_info wssi = {0};
        wssi.protocols = srv_protocols;
        wssi.vhost_name = "wss-vhost";
        wssi.port = TEST_PORT_WSS;
        wssi.pt_serv_buf_size = MAX_PAYLOAD_SIZE;
        wssi.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
        wssi.ssl_cert_filepath = cert;
        wssi.ssl_private_key_filepath = key;
        if (lws_create_vhost(g_srv_ctx, &wssi)) {
            g_srv_has_wss = 1;
            lwsl_user("server: wss enabled (cert=%s)", cert);
        } else {
            lwsl_warn("server: wss vhost failed, skipping wss tests\n");
        }
    } else {
        lwsl_warn("server: cert not found, skipping wss tests\n");
    }
    return 0;
}

static void srv_poll(void)
{
    /* -1 立即返回，由外部 usleep 控制节奏，避免 lws_service 按事件超时阻塞 */
    if (g_srv_ctx) {
        lws_service(g_srv_ctx, -1);
    }
}

static void stop_server(void)
{
    if (g_srv_ctx) {
        lws_context_destroy(g_srv_ctx);
        g_srv_ctx = NULL;
    }
}

/* ===================== 客户端测试上下文 ===================== */

typedef struct ClientCtx {
    int conn_success;
    int conn_error;
    int conn_error_state_bad;   /* CONNECT_ERROR 回调时运行时状态未清空 */
    int recv_count;
    int recv_bytes;
    unsigned int http_status;
    int response_header_count;
    int response_headers_at_connect;
    int response_header_invalid;
    int response_reply_count;
    int response_empty_count;
    char response_content_type[32];
    int writeable_count;
    int disconnect_count;
    int disconnect_state_bad;   /* DISCONNECTED 回调时运行时状态未清空 */

    /* 各事件业务回调返回值, 默认 0 表示继续; 负数表示请求断开 */
    int event_ret[WST_MSGTYPE_HTTP_RESPONSE_HEADER + 1];

    /* 待发送 */
    int pending_send;       /* 1 表示 WRITEABLE 时取 send_buf */
    unsigned char send_buf[MAX_PAYLOAD_SIZE];
    int send_len;
    int send_type;          /* LWS_WRITE_TEXT / LWS_WRITE_BINARY */
    const char *http_content_type;

    /* 最近一次接收 */
    unsigned char last_recv[MAX_PAYLOAD_SIZE];
    int last_recv_len;
    int last_recv_type;     /* 0 文本 / 1 二进制 */
} ClientCtx;

static ClientCtx g_clientCtx[MAX_TEST_CLIENTS];
static WstClient g_clients[MAX_TEST_CLIENTS];

static int evt_callback(unsigned short idx, int msgType)
{
    if (idx >= MAX_TEST_CLIENTS) {
        printf("[ERR ] evt_callback: idx %u out of range\n", idx);
        return -1;
    }
    ClientCtx *c = &g_clientCtx[idx];
    WstClient *w = &g_clients[idx];
    if (msgType != WST_MSGTYPE_HTTP_RESPONSE_HEADER && w->httpResponseHeader) {
        c->response_header_invalid++;
    }

    switch (msgType) {
        case WST_MSGTYPE_CONNECT_SUCCESS:
            c->conn_success++;
            c->http_status = w->httpStatusCode;
            c->response_headers_at_connect = c->response_header_count;
            break;
        case WST_MSGTYPE_HTTP_RESPONSE_HEADER: {
            const WstHttpResponseHeader *header = w->httpResponseHeader;
            c->response_header_count++;
            if (!w->httpStatusCode || !header || !header->name || header->nameLen <= 0 || !header->value ||
                header->valueLen < 0 || header->value[header->valueLen] != '\0') {
                c->response_header_invalid++;
                break;
            }
            if (header->nameLen == sizeof("content-type") - 1 &&
                !memcmp(header->name, "content-type", sizeof("content-type") - 1) &&
                header->valueLen < (int) sizeof(c->response_content_type)) {
                memcpy(c->response_content_type, header->value, (size_t) header->valueLen + 1);
            } else if (header->nameLen == sizeof("x-reply-id") - 1 &&
                !memcmp(header->name, "x-reply-id", sizeof("x-reply-id") - 1)) {
                c->response_reply_count++;
                if (w->httpStatusCode == 201 && header->valueLen == WST_MAX_LONG_HEADER_VALUE) {
                    memcpy(g_copied_value, header->value, sizeof(g_copied_value));
                }
            } else if (header->nameLen == sizeof("x-empty") - 1 &&
                !memcmp(header->name, "x-empty", sizeof("x-empty") - 1) && !header->valueLen) {
                c->response_empty_count++;
            }
            break;
        }
        case WST_MSGTYPE_CONNECT_ERROR:
            c->conn_error++;
            if (w->wsi != NULL || w->sendBuf != NULL ||
                w->sendBufLen != NULL || w->maxSendBufLen != 0) {
                c->conn_error_state_bad++;
            }
            break;
        case WST_MSGTYPE_RECEIVED:
            if (w->recvBuf && w->recvBufLen > 0 &&
                w->recvBufLen <= (int) sizeof(c->last_recv)) {
                memcpy(c->last_recv, w->recvBuf, (size_t) w->recvBufLen);
                c->last_recv_len = w->recvBufLen;
                c->last_recv_type = w->bufDataType;
                c->recv_bytes += w->recvBufLen;
            }
            c->recv_count++;
            break;
        case WST_MSGTYPE_WRITEABLE:
            c->writeable_count++;
            if (c->http_content_type) {
                snprintf(w->httpContentType, sizeof(w->httpContentType), "%s", c->http_content_type);
            }
            if (c->pending_send) {
                int copy_len = c->send_len;
                if (copy_len < 0) {
                    copy_len = 0;
                }
                if (copy_len > (int) sizeof(c->send_buf)) {
                    copy_len = (int) sizeof(c->send_buf);
                }
                if (copy_len > 0) {
                    memcpy(w->sendBuf, c->send_buf, (size_t) copy_len);
                }
                *w->sendBufLen = c->send_len;
                w->bufDataType = c->send_type;
                c->pending_send = 0;
            } else {
                /* 调用方未填数据：保持 0，触发空写测试场景 */
                *w->sendBufLen = 0;
            }
            break;
        case WST_MSGTYPE_DISCONNECTED:
            c->disconnect_count++;
            if (w->wsi != NULL || w->recvBuf != NULL || w->recvBufLen != 0 ||
                w->sendBuf != NULL || w->sendBufLen != NULL ||
                w->maxSendBufLen != 0) {
                c->disconnect_state_bad++;
            }
            break;
        default:
            break;
    }
    if (msgType >= WST_MSGTYPE_INIT_SUCCESS &&
        msgType <= WST_MSGTYPE_HTTP_RESPONSE_HEADER) {
        return c->event_ret[msgType];
    }
    return 0;
}

static void poll_for(int ms)
{
    msec_t deadline = now_ms() + ms;
    while (!g_exit && now_ms() < deadline) {
        srv_poll();
        WstPoll();
        usleep(1000);
    }
}

static int wait_until(int *counter, int target, int timeout_ms)
{
    msec_t deadline = now_ms() + timeout_ms;
    while (!g_exit && now_ms() < deadline) {
        if (*counter >= target) {
            return 1;
        }
        srv_poll();
        WstPoll();
        usleep(1000);
    }
    return *counter >= target;
}

static void reset_client(int idx, const char *uri, char uri_type)
{
    memset(&g_clientCtx[idx], 0, sizeof(g_clientCtx[idx]));
    memset(&g_clients[idx], 0, sizeof(g_clients[idx]));
    g_clients[idx].callbackIndex = (unsigned short) idx;
    g_clients[idx].serverUriType = uri_type;
    snprintf(g_clients[idx].serverUri, WS_GENERAL_LEN_256, "%s", uri);
}

static void queue_send(int idx, const void *data, int len, int type)
{
    ClientCtx *c = &g_clientCtx[idx];
    int copy_len = len;
    if (copy_len < 0) {
        copy_len = 0;
    }
    if (copy_len > (int) sizeof(c->send_buf)) {
        copy_len = (int) sizeof(c->send_buf);
    }
    if (data && copy_len > 0) {
        memcpy(c->send_buf, data, (size_t) copy_len);
    }
    c->send_len = len;
    c->send_type = type;
    c->pending_send = 1;
}

/* ===================== 测试断言 ===================== */

static int g_passed = 0;
static int g_failed = 0;

#define EXPECT(name, cond) do {                                 \
    if (cond) { printf("[PASS] %s\n", name); g_passed++; }      \
    else { printf("[FAIL] %s @ %s:%d\n", name, __FILE__, __LINE__); g_failed++; } \
} while (0)

/* ===================== 测试用例 ===================== */

static void test_init_param_null(void)
{
    /* WstInit 第一次调用前测试 NULL 入参 */
    int rc = WstInit(NULL, NULL);
    EXPECT("init: NULL eventCallback => WST_INPUT_NULL", rc == WST_INPUT_NULL);
}

static void test_init_normal(void)
{
    int rc = WstInit(evt_callback, log2file);
    EXPECT("init: 正常初始化 => WST_SUCCESSFUL", rc == WST_SUCCESSFUL);
    if (rc == WST_SUCCESSFUL) {
        EXPECT("poll: 初始化后非阻塞轮询返回 0", WstPoll() == 0);
    }
}

static void test_init_double(void)
{
    int rc = WstInit(evt_callback, log2file);
    EXPECT("init: 重复初始化 => WST_DOUBLE_INIT", rc == WST_DOUBLE_INIT);
}

static void test_param_validation(void)
{
    int rc;
    rc = WstConnect(NULL);
    EXPECT("connect: NULL 入参 => WST_INPUT_NULL", rc == WST_INPUT_NULL);

    /* serverUriType 越界 */
    WstClient bad = {0};
    bad.callbackIndex = 0;
    bad.serverUriType = URI_TYPE_BUTT;
    snprintf(bad.serverUri, WS_GENERAL_LEN_256, "ws://127.0.0.1:%d/", TEST_PORT_WS);
    rc = WstConnect(&bad);
    EXPECT("connect: serverUriType 越界 => WST_CONNECT_FAILED_IP_TYPE_WRONG",
           rc == WST_CONNECT_FAILED_IP_TYPE_WRONG);

    bad.serverUriType = (char) -1;
    EXPECT("connect: 拒绝负地址类型", WstConnect(&bad) == WST_CONNECT_FAILED_IP_TYPE_WRONG);

    rc = WstSend(NULL);
    EXPECT("send: NULL 入参 => WST_INPUT_NULL", rc == WST_INPUT_NULL);

    rc = WstDisconnect(NULL);
    EXPECT("disconnect: NULL 入参 => WST_INPUT_NULL", rc == WST_INPUT_NULL);

    /* wsi 为 NULL（未连接状态） */
    WstClient noconn = {0};
    rc = WstSend(&noconn);
    EXPECT("send: wsi 为 NULL => WST_INPUT_NULL", rc == WST_INPUT_NULL);
    rc = WstDisconnect(&noconn);
    EXPECT("disconnect: wsi 为 NULL => WST_INPUT_NULL", rc == WST_INPUT_NULL);
}

static void test_connect_error_unreachable(const char *scheme)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "%s://127.0.0.1:1/", scheme); // 1 端口大概率拒接.
    reset_client(idx, uri, URI_TYPE_IPV4);
    int rc = WstConnect(&g_clients[idx]);
    EXPECT("connect: 调用 WstConnect 返回成功（异步建链）", rc == WST_SUCCESSFUL);

    /* lws connect_timeout = 3s，留足 5s */
    int ok = wait_until(&g_clientCtx[idx].conn_error, 1, 6000);
    EXPECT("connect_error: 不可达端口触发 CONNECT_ERROR", ok);
    EXPECT("connect_error: 未触发 CONNECT_SUCCESS",
           g_clientCtx[idx].conn_success == 0);
    EXPECT("connect_error: 回调前运行时状态已清空",
           g_clientCtx[idx].conn_error_state_bad == 0);
    EXPECT("connect_error: 事件后 wsi 为 NULL", g_clients[idx].wsi == NULL);
    rc = WstSend(&g_clients[idx]);
    EXPECT("connect_error: 事件后 WstSend 拒绝 => WST_INPUT_NULL",
           rc == WST_INPUT_NULL);
    rc = WstDisconnect(&g_clients[idx]);
    EXPECT("connect_error: 事件后 WstDisconnect 拒绝 => WST_INPUT_NULL",
           rc == WST_INPUT_NULL);
}

static void test_invalid_uri(void)
{
    int idx = 0;
    static const char *const invalid[] = {
        "WS://localhost", "ws://localhost/%", "ws://localhost/?q=%AG", "localhost", "wssx://localhost", "ws://",
        "ws://:80", "ws://user:pass@localhost",
        "ws://localhost:", "ws://localhost:0", "ws://localhost:-1", "ws://localhost:+1",
        "ws://localhost:65536", "ws://localhost:999999999999999999999", "ws://localhost:80x",
        "ws://localhost:80:90", "ws://::1", "ws://[::1", "ws://[::1]junk", "ws://[::1]:",
        "ws://[]", "ws://[hostname]", "ws://[127.0.0.1]", "ws://[:::1]", "ws://127.0.0.256",
        "ws://bad host", "ws://host..name", "ws://localhost/#frag", "ws://localhost/a b",
    };
    for (size_t i = 0; i < LWS_ARRAY_SIZE(invalid); i++) {
        reset_client(idx, invalid[i], URI_TYPE_IPV4);
        EXPECT(invalid[i], WstConnect(&g_clients[idx]) == WST_CONNECT_FAILED && !g_clients[idx].wsi);
    }

    WstClient *client = &g_clients[idx];
    char uri[WS_GENERAL_LEN_256];
    int prefix = snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    memset(uri + prefix, 'x', sizeof(uri) - (size_t) prefix - 1);
    uri[sizeof(uri) - 1] = '\0';
    reset_client(idx, uri, URI_TYPE_IPV4);
    int connected = WstConnect(client) == WST_SUCCESSFUL && wait_until(&g_clientCtx[idx].conn_success, 1, 3000);
    EXPECT("connect: 255 字节 URI 建链", connected);
    if (!connected) {
        return;
    }
    WstDisconnect(client);
    int closed = wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
    EXPECT("connect: 长 URI 正常断开", closed);
    if (!closed) {
        return;
    }
    reset_client(idx, "ws://localhost/", URI_TYPE_DOMAIN);
    memset(client->serverUri, 'a', sizeof(client->serverUri));
    memcpy(client->serverUri, "ws://", 5);
    client->serverUri[5 + 63] = '.';
    client->serverUri[5 + 127] = '.';
    client->serverUri[5 + 128] = '\0'; // 域名长 63 + 1 + 63 + 1 = 128 字节, 超出 address 容量.
    EXPECT("connect: host 过长", WstConnect(client) == WST_CONNECT_FAILED);
}

static int do_connect_and_wait(int idx, const char *uri, char uri_type, int timeout_ms)
{
    reset_client(idx, uri, uri_type);
    if (WstConnect(&g_clients[idx]) != WST_SUCCESSFUL) {
        return 0;
    }
    return wait_until(&g_clientCtx[idx].conn_success, 1, timeout_ms);
}

static int do_send_and_wait_echo(int idx, const void *data, int len, int type, int timeout_ms)
{
    int target = g_clientCtx[idx].recv_count + 1;
    queue_send(idx, data, len, type);
    if (WstSend(&g_clients[idx]) != WST_SUCCESSFUL) {
        return 0;
    }
    return wait_until(&g_clientCtx[idx].recv_count, target, timeout_ms);
}

static void test_echo_text(void)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/echo", TEST_PORT_WS);

    int ok = do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000);
    EXPECT("echo-text: 建链成功", ok);
    if (!ok) {
        return;
    }
    EXPECT("echo-text: serverIp 已填充",
           g_clients[idx].serverIp[0] != '\0');
    EXPECT("echo-text: clientIp 已填充",
           g_clients[idx].clientIp[0] != '\0');

    const char *msg = "Hello, ws-utils!";
    ok = do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000);
    EXPECT("echo-text: 收到回显", ok);
    if (ok) {
        ClientCtx *c = &g_clientCtx[idx];
        EXPECT("echo-text: 数据长度匹配", c->last_recv_len == (int) strlen(msg));
        EXPECT("echo-text: 数据内容匹配",
               c->last_recv_len == (int) strlen(msg) &&
               !memcmp(c->last_recv, msg, (size_t) c->last_recv_len));
        EXPECT("echo-text: 数据类型为文本", c->last_recv_type == 0);
    }

    WstDisconnect(&g_clients[idx]);
    EXPECT("echo-text: 主动断开 => DISCONNECTED",
           wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000));
}

static void test_echo_binary(void)
{
    int idx = 1;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("echo-binary: 建链", 0);
        return;
    }

    unsigned char payload[256];
    for (int i = 0; i < (int) sizeof(payload); i++) payload[i] = (unsigned char) (i ^ 0xA5);

    int ok = do_send_and_wait_echo(idx, payload, sizeof(payload), LWS_WRITE_BINARY, 3000);
    EXPECT("echo-binary: 收到回显", ok);
    if (ok) {
        ClientCtx *c = &g_clientCtx[idx];
        EXPECT("echo-binary: 数据长度匹配", c->last_recv_len == (int) sizeof(payload));
        EXPECT("echo-binary: 数据内容匹配",
               !memcmp(c->last_recv, payload, sizeof(payload)));
        EXPECT("echo-binary: 数据类型为二进制", c->last_recv_type == 1);
    }
    WstDisconnect(&g_clients[idx]);
    wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
}

static void test_echo_large(void)
{
    int idx = 2;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("echo-large: 建链", 0);
        return;
    }

    /* 取接近 MAX_PAYLOAD_SIZE 的载荷（留余量给协议头） */
    int len = MAX_PAYLOAD_SIZE - 256;
    unsigned char *buf = malloc((size_t) len);
    if (!buf) { EXPECT("echo-large: malloc", 0); return; }
    for (int i = 0; i < len; i++) buf[i] = (unsigned char) (i & 0xFF);

    ClientCtx *c = &g_clientCtx[idx];
    int ok = do_send_and_wait_echo(idx, buf, len, LWS_WRITE_BINARY, 5000);
    EXPECT("echo-large: 收到完整 echo", ok);
    if (ok) {
        EXPECT("echo-large: 长度匹配", c->last_recv_len == len);
        EXPECT("echo-large: 内容匹配",
               c->last_recv_len == len && !memcmp(c->last_recv, buf, (size_t) len));
    }

    free(buf);
    WstDisconnect(&g_clients[idx]);
    wait_until(&c->disconnect_count, 1, 3000);
}

static void test_empty_writeable(void)
{
    int idx = 3;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("empty-writeable: 建链", 0);
        return;
    }

    /* 不调用 queue_send：WRITEABLE 回调里 *sendBufLen 会被设 0，
     * 此场景下 ws-utils.c 应跳过 lws_write 不报错也不断链。 */
    int target_w = g_clientCtx[idx].writeable_count + 1;
    int rc = WstSend(&g_clients[idx]);
    EXPECT("empty-writeable: WstSend 返回 SUCCESS", rc == WST_SUCCESSFUL);
    // 两次请求之间没有轮询, 允许 lws 合并请求, 只等待一次可写通知.
    EXPECT("empty-writeable: 重复调度仍被接受", WstSend(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("empty-writeable: WRITEABLE 回调被触发",
           wait_until(&g_clientCtx[idx].writeable_count, target_w, 2000));

    /* 再发一条正常消息，确认连接仍存活 */
    const char *msg = "still alive";
    int ok = do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000);
    EXPECT("empty-writeable: 后续消息仍可正常 echo", ok);

    WstDisconnect(&g_clients[idx]);
    wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
}

static void test_server_initiated_close(void)
{
    int idx = 4;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("server-close: 建链", 0);
        return;
    }
    int ok = do_send_and_wait_echo(idx, "CLOSE_ME", 8, LWS_WRITE_TEXT, 3000);
    EXPECT("server-close: 收到最后一次 echo", ok);
    /* 服务端 echo 后 return -1 触发关闭，客户端应收到 DISCONNECTED */
    EXPECT("server-close: 收到 DISCONNECTED 通知",
           wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000));
    EXPECT("server-close: DISCONNECTED 回调前状态已清空",
           g_clientCtx[idx].disconnect_state_bad == 0);
    EXPECT("server-close: 断开后 wsi 为 NULL", g_clients[idx].wsi == NULL);
    int rc = WstSend(&g_clients[idx]);
    EXPECT("server-close: 断开后 WstSend 拒绝 => WST_INPUT_NULL",
           rc == WST_INPUT_NULL);
    rc = WstDisconnect(&g_clients[idx]);
    EXPECT("server-close: 断开后 WstDisconnect 拒绝 => WST_INPUT_NULL",
           rc == WST_INPUT_NULL);
}

static void test_authority(const char *host, const char *scheme)
{
    char authority[64], uri[96], origin[96];
    const int idx = 5;
    int tls = !strcmp(scheme, "wss") || !strcmp(scheme, "https");
    snprintf(authority, sizeof(authority), "%s:%d", host, tls ? TEST_PORT_WSS : TEST_PORT_WS);
    snprintf(uri, sizeof(uri), "%s://%s?x=1", scheme, authority);
    snprintf(origin, sizeof(origin), "%s://%s", tls ? "https" : "http", authority);

    int ok = do_connect_and_wait(idx, uri, URI_TYPE_DOMAIN, 5000); // 给 IPv6 URI 传域名类型, 验证以解析为准.
    EXPECT(uri, ok);
    if (!ok) {
        return;
    }
    if (!tls) {
        struct lws *wsi = g_clients[idx].wsi;
        struct lws_context *context = lws_get_context(wsi);
        struct lws_vhost *default_vhost = lws_get_vhost_by_name(context, "default");
        EXPECT("authority: 明文连接使用默认 vhost", default_vhost && lws_get_vhost(wsi) == default_vhost);
        EXPECT("authority: 明文 URI 未创建 vhost", lws_get_vhost_by_name(context, uri) == NULL);
    }
    EXPECT("authority: Host", !strcmp(g_srv_host, authority));
    EXPECT("authority: Origin", !strcmp(g_srv_origin, origin));
    EXPECT("authority: 无路径时保留查询串", !strcmp(g_srv_query, "x=1"));
    WstDisconnect(&g_clients[idx]);
    EXPECT("authority: 断开", wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000));
}

static void test_http_method(const char *scheme, int port, int idx, WstHttpMethod method)
{
    static const unsigned char body[] = {'P', 0, 'S', 'T'};
    char uri[64];
    snprintf(uri, sizeof(uri), "%s://127.0.0.1:%d/method", scheme, port);
    reset_client(idx, uri, URI_TYPE_IPV4);
    WstClient *client = &g_clients[idx];
    client->httpMethod = (WstHttpMethod) 99;
    EXPECT("HTTP: 拒绝非法 method", WstConnect(client) == WST_CONNECT_FAILED && !client->wsi);
    reset_client(idx, uri, URI_TYPE_IPV4);
    ClientCtx *ctx = &g_clientCtx[idx];
    if (method == WST_HTTP_GET) {
        client->httpMethod = WST_HTTP_GET;
    }
    else queue_send(idx, body, sizeof(body), LWS_WRITE_BINARY);
    client->customHeaders[0] = (WstHttpHeader) {"Content-Length:", "999"};
    client->customHeaders[1] = (WstHttpHeader) {"TRANSFER-ENCODING", "chunked"};
    client->customHeaders[2] = (WstHttpHeader) {"x-skip", "bad\rvalue"};
    client->customHeaders[3] = (WstHttpHeader) {"x-test-header", "http-test"};
    if (method == WST_HTTP_POST) {
        client->customHeaders[4] = (WstHttpHeader) {"Content-Type", "application/octet-stream"};
    }
    ctx->event_ret[WST_MSGTYPE_WRITEABLE] = 1;
    ctx->event_ret[WST_MSGTYPE_RECEIVED] = 1;
    int target = g_http_requests + 1;
    int received = WstConnect(client) == WST_SUCCESSFUL && wait_until(&g_http_requests, target, 3000);
    EXPECT(uri, received && g_http_method == (method == WST_HTTP_GET ? LWSHUMETH_GET : LWSHUMETH_POST));
    EXPECT("HTTP 收到自定义头", received && g_http_header_seen);
    EXPECT("HTTP 响应结束", wait_until(&ctx->disconnect_count, 1, 3000));
    poll_for(20); // 继续处理底层关闭, 检查终结通知未重复.
    EXPECT("HTTP 只通知一次成功和断开", ctx->conn_success == 1 && !ctx->conn_error &&
        ctx->disconnect_count == 1 && !ctx->disconnect_state_bad && !client->wsi);
    EXPECT("HTTP 按字节交付响应", ctx->last_recv_type == LWS_WRITE_BINARY);
    EXPECT("HTTP 响应头在连接成功和正文之前上报", ctx->http_status == 200 && !ctx->response_header_invalid &&
        ctx->response_header_count == ctx->response_headers_at_connect &&
        !strcmp(ctx->response_content_type, "application/octet-stream"));
    if (method == WST_HTTP_GET) {
        EXPECT("GET 不请求正文", !ctx->writeable_count && !g_http_length[0]);
        EXPECT("GET 多次读取", ctx->recv_count >= 2 && ctx->recv_bytes == MAX_PAYLOAD_SIZE + 1);
    } else {
        EXPECT("POST 只取一次正文", ctx->writeable_count == 1 && !strcmp(g_http_length, "4"));
        EXPECT("POST 兼容自定义正文类型", !strcmp(g_http_content_type, "application/octet-stream"));
        EXPECT("POST 回显含 NUL 的正文", ctx->last_recv_len == (int) sizeof(body) &&
            !memcmp(ctx->last_recv, body, sizeof(body)));
    }
}

static void test_http_keep_warm(int tls)
{
    const int idx = 5;
    ClientCtx *ctx = &g_clientCtx[idx];
    WstClient *client = &g_clients[idx];
    char uri[64], authority[32];
    snprintf(authority, sizeof(authority), "127.0.0.1:%d", tls ? TEST_PORT_WSS : TEST_PORT_WS);
    snprintf(uri, sizeof(uri), "%s://%s/beat", tls ? "https" : "http", authority);
    reset_client(idx, uri, URI_TYPE_IPV4);
    client->httpMethod = WST_HTTP_GET;
    int accepts = g_tcp_accepts, requests = g_http_requests;
    // 前两次按默认设置独立建连, 随后三次在空闲期限内发送, 最后一次在超时后发送.
    for (int i = 1; i <= 6; i++) {
        if (i == 3) {
            client->httpKeepWarmSecs = 1;
            ctx->event_ret[WST_MSGTYPE_DISCONNECTED] = -1; // 终结通知的返回值不能关闭可复用连接.
        }
        if (i > 1) {
            poll_for(i == 6 ? 1300 : 20);
        }
        int done = WstConnect(client) == WST_SUCCESSFUL && wait_until(&ctx->disconnect_count, i, 3000);
        const char *expectedHost = authority;
#if LWS_LIBRARY_VERSION_NUMBER == 4003003 && !defined(LWS_WITH_SOCKS5)
        if (client->httpKeepWarmSecs) {
            expectedHost = "127.0.0.1";
        }
#endif
        EXPECT(uri, done && ctx->http_status == HTTP_STATUS_OK && ctx->conn_success == i && !ctx->conn_error &&
            ctx->disconnect_count == i && !ctx->disconnect_state_bad && !client->wsi && !ctx->writeable_count &&
            g_http_requests == requests + i && g_http_method == LWSHUMETH_GET && !strcmp(g_srv_host, expectedHost));
        if (!done || client->wsi) {
            return;
        }
        if (i == 2) {
            EXPECT("GET 默认每次新建 TCP 连接", g_tcp_accepts == accepts + 2);
        }
        if (i == 5) {
            EXPECT("三次 GET 心跳复用一条 TCP 连接", g_tcp_accepts == accepts + 3);
        }
        if (i == 6) {
            EXPECT("GET 空闲超时后重新建连", g_tcp_accepts == accepts + 4);
        }
    }
}

static void test_header_handoff(int tls)
{
    const int idx = 5;
    ClientCtx *ctx = &g_clientCtx[idx];
    WstClient *client = &g_clients[idx];
    char uri[64];
    int port = tls ? TEST_PORT_WSS : TEST_PORT_WS;
    snprintf(uri, sizeof(uri), "%s://127.0.0.1:%d/issue", tls ? "https" : "http", port);
    reset_client(idx, uri, URI_TYPE_IPV4);
    memset(g_copied_value, 0, sizeof(g_copied_value));
    ctx->http_content_type = "application/json";
    queue_send(idx, "{}", 2, LWS_WRITE_TEXT);
    int done = WstConnect(client) == WST_SUCCESSFUL && wait_until(&ctx->disconnect_count, 1, 3000);
    EXPECT("POST 空响应正文仍可取得 201", done && ctx->http_status == 201 && client->httpStatusCode == 201 &&
        !ctx->recv_count && !ctx->conn_error);
    int copied = !memcmp(g_copied_value, g_reply_value, sizeof(g_reply_value));
    EXPECT("业务层完整保存长响应头, 同名头只上报首值", ctx->response_reply_count == 1 && copied);
    EXPECT("空正文响应上报标准头和空值私有头", ctx->response_empty_count == 1 &&
        !strcmp(ctx->response_content_type, "application/json"));
    EXPECT("响应头在连接成功前上报, 回调外指针为空", !ctx->response_header_invalid &&
        ctx->response_header_count == ctx->response_headers_at_connect && !client->httpResponseHeader);
    if (!done || client->wsi || !copied) {
        return;
    }

    // 同一客户端复用上层保存的值, 使用不同的字段名发起 WebSocket 握手.
    snprintf(client->serverUri, sizeof(client->serverUri), "%s://127.0.0.1:%d/", tls ? "wss" : "ws", port);
    client->longHeader = (WstLongHttpHeader) {"X-Request-Id", g_copied_value, WST_MAX_LONG_HEADER_VALUE};
    int before = g_long_header_seen;
    int responseHeaders = ctx->response_header_count;
    int connected = WstConnect(client) == WST_SUCCESSFUL && wait_until(&ctx->conn_success, 2, 3000);
    EXPECT("WebSocket 握手完整携带长头域", connected && g_long_header_seen == before + 1 && !client->httpStatusCode);
    if (connected) {
        EXPECT("WebSocket 握手不产生 HTTP 响应头事件", ctx->response_header_count == responseHeaders &&
            !ctx->response_header_invalid && !client->httpResponseHeader);
        WstDisconnect(client);
        EXPECT("长头域连接正常关闭", wait_until(&ctx->disconnect_count, 2, 3000));
    }
}

static void test_http_denied(void)
{
    const int idx = 5;
    ClientCtx *ctx = &g_clientCtx[idx];
    WstClient *client = &g_clients[idx];
    char uri[64];
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/deny", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    client->httpMethod = WST_HTTP_GET;
    client->longHeader = (WstLongHttpHeader) {"X-Request-Id", g_reply_value, WST_MAX_LONG_HEADER_VALUE};
    int before = g_long_header_seen;
    int done = WstConnect(client) == WST_SUCCESSFUL && wait_until(&ctx->disconnect_count, 1, 3000);
    EXPECT("HTTP GET 完整携带长头域", done && g_long_header_seen == before + 1);
    EXPECT("HTTP 403 保留状态码", done && ctx->http_status == HTTP_STATUS_FORBIDDEN && !ctx->conn_error &&
        client->httpStatusCode == HTTP_STATUS_FORBIDDEN);
    EXPECT("HTTP 403 仍上报响应头", ctx->response_header_count == ctx->response_headers_at_connect &&
        !ctx->response_header_invalid && !strcmp(ctx->response_content_type, "application/json"));

    reset_client(idx, uri, URI_TYPE_IPV4);
    client->httpMethod = WST_HTTP_GET;
    ctx->event_ret[WST_MSGTYPE_HTTP_RESPONSE_HEADER] = -1;
    done = WstConnect(client) == WST_SUCCESSFUL && wait_until(&ctx->conn_error, 1, 3000);
    poll_for(20);
    EXPECT("响应头回调返回负数时结束请求", done && ctx->response_header_count == 1 && !ctx->conn_success &&
        !ctx->recv_count && !ctx->disconnect_count && !ctx->response_header_invalid && !client->httpResponseHeader &&
        !client->wsi);
}

static void test_http_json(void)
{
    static const char body[] = "{\"a\":1}";
    const int idx = 5;
    ClientCtx *ctx = &g_clientCtx[idx];
    WstClient *client = &g_clients[idx];
    char uri[64];
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/json", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    ctx->http_content_type = "application/json";
    client->customHeaders[0] = (WstHttpHeader) {"Content-TYPE:", "text/plain"};
    client->customHeaders[1] = (WstHttpHeader) {"x-test-header", "http-test"};
    queue_send(idx, body, sizeof(body) - 1, LWS_WRITE_TEXT);
    int started = WstConnect(client) == WST_SUCCESSFUL;
    EXPECT("JSON POST 正常完成", started && wait_until(&ctx->disconnect_count, 1, 3000) && !ctx->conn_error);
    EXPECT("WRITEABLE 提供的类型优先", ctx->writeable_count == 1 && !strcmp(g_http_content_type, "application/json"));
    EXPECT("JSON 正文和后续头域送达", g_http_header_seen && !strcmp(g_http_length, "7") &&
        ctx->last_recv_len == 7 && !memcmp(ctx->last_recv, body, sizeof(body) - 1));
}

static void test_http_post_edges(void)
{
    const int idx = 5;
    ClientCtx *ctx = &g_clientCtx[idx];
    WstClient *client = &g_clients[idx];
    char uri[64];
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/empty", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    ctx->http_content_type = "invalid\nvalue";
    int started = WstConnect(client) == WST_SUCCESSFUL;
    EXPECT("空 POST 正常结束", started && wait_until(&ctx->disconnect_count, 1, 3000) && ctx->writeable_count == 1 &&
        ctx->conn_success == 1 && !ctx->recv_count && !strcmp(g_http_length, "0"));
    EXPECT("跳过非法正文类型", !g_http_content_type[0] && !ctx->conn_error);
    if (client->wsi) {
        return;
    }

    reset_client(idx, uri, URI_TYPE_IPV4);
    queue_send(idx, NULL, MAX_PAYLOAD_SIZE + 1, LWS_WRITE_BINARY);
    int before = g_http_requests;
    started = WstConnect(client) == WST_SUCCESSFUL;
    EXPECT("POST 长度超限拒绝请求", started && wait_until(&ctx->conn_error, 1, 3000));
    poll_for(20);
    EXPECT("POST 失败仅上报一次错误", ctx->conn_error == 1 && !ctx->conn_error_state_bad &&
        !ctx->disconnect_count && !client->wsi && g_http_requests == before);
}

static void test_http_early_close(void)
{
    const int idx = 5;
    ClientCtx *ctx = &g_clientCtx[idx];
    WstClient *client = &g_clients[idx];
    char uri[64];
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/drop", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    client->httpMethod = WST_HTTP_GET;
    int started = WstConnect(client) == WST_SUCCESSFUL;
    EXPECT("HTTP 响应头前断开", started && wait_until(&ctx->conn_error, 1, 3000) && !ctx->conn_error_state_bad &&
        !ctx->conn_success && !ctx->disconnect_count && !client->wsi);
    if (client->wsi) {
        return;
    }

    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/method", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    client->httpMethod = WST_HTTP_GET;
    ctx->event_ret[WST_MSGTYPE_RECEIVED] = -1;
    started = WstConnect(client) == WST_SUCCESSFUL;
    EXPECT("HTTP 拒绝额外发送", started && WstSend(client) == WST_FAILED);
    EXPECT("HTTP 接收回调中止", started && wait_until(&ctx->disconnect_count, 1, 3000) && ctx->conn_success == 1 &&
        ctx->recv_count == 1 && !ctx->conn_error && !ctx->disconnect_state_bad && !client->wsi);
}

static void test_invalid_headers(void)
{
    static const WstHttpHeader invalid_names[] = {
        {":", "v"}, {"x-skip::", "v"}, {"x-skip:y", "v"}, {"bad name", "v"}, {"bad\tname", "v"}
    };
    static const WstHttpHeader invalid_values[] = {
        {"x-skip", "bad\r"}, {"x-skip", "bad\n"}, {"x-skip", "bad\t"},
        {"x-skip", "bad\x01"}, {"x-skip", "bad\x7f"}
    };
    const int idx = 5;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);

    for (int late = 0; late <= 1; late++) {
        reset_client(idx, uri, URI_TYPE_IPV4);
        WstClient *client = &g_clients[idx];
        WstHttpHeader *headers = client->customHeaders;
        client->longHeader = (WstLongHttpHeader) {"x-skip", "a\rb", late ? WST_MAX_LONG_HEADER_VALUE + 1 : 3};
        int prev_seen = g_srv_x_test_seen;
        int prev_skip_seen = g_srv_x_skip_seen;

        if (!late) { // 第一轮在建链前放入无效名称, 第二轮在建链后才填写头域.
            memcpy(headers, invalid_names, sizeof(invalid_names));
            memset(headers[5].name, 'x', sizeof(headers[5].name));
        }
        int rc = WstConnect(client);
        EXPECT("headers: 开始异步连接", rc == WST_SUCCESSFUL);
        if (rc != WST_SUCCESSFUL) {
            return;
        }

        if (late) {
            memcpy(headers, invalid_values, sizeof(invalid_values));
            memcpy(headers[5].name, "x-skip", sizeof("x-skip"));
            memset(headers[5].value, 'v', sizeof(headers[5].value));
        }
        headers[6] = (WstHttpHeader) {"x-test-header", "valid-after-invalid"};

        int connected = wait_until(&g_clientCtx[idx].conn_success, 1, 3000);
        EXPECT("headers: 跳过无效头域后建链成功", connected && !g_clientCtx[idx].conn_error);
        if (!connected) {
            return;
        }
        EXPECT("headers: 服务端收到后续有效头域", g_srv_x_test_seen == prev_seen + 1);
        EXPECT("headers: 服务端未收到应跳过的头域", g_srv_x_skip_seen == prev_skip_seen);
        WstDisconnect(client);
        int disconnected = wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
        EXPECT("headers: 正常断开", disconnected);
        if (!disconnected) {
            return;
        }
    }
}

static void test_custom_headers(void)
{
    int idx = 5;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);

    int prev_seen = g_srv_x_test_seen;

    reset_client(idx, uri, URI_TYPE_IPV4);
    WstHttpHeader *headers = g_clients[idx].customHeaders;
    // 用满全部槽位, 首项覆盖含冒号的 127 字节名称和 255 字节值, 最后一项由服务端确认.
    memset(headers[0].name, 'x', sizeof(headers[0].name) - 2);
    headers[0].name[sizeof(headers[0].name) - 2] = ':';
    memset(headers[0].value, 'v', sizeof(headers[0].value) - 1);
    for (int i = 1; i < WST_MAX_CUSTOM_HEADERS - 1; i++) {
        snprintf(headers[i].name, sizeof(headers[i].name), "x-empty-%d", i);
    }
    headers[WST_MAX_CUSTOM_HEADERS - 1] = (WstHttpHeader) {"x-test-header", "ws-utils-tools-1"};

    int rc = WstConnect(&g_clients[idx]);
    EXPECT("custom-headers: WstConnect 返回 SUCCESS", rc == WST_SUCCESSFUL);
    EXPECT("custom-headers: 建链成功", wait_until(&g_clientCtx[idx].conn_success, 1, 3000));
    EXPECT("custom-headers: 服务端观察到 x-test-header", g_srv_x_test_seen > prev_seen);

    WstDisconnect(&g_clients[idx]);
    wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
}

static void test_concurrent_connections(void)
{
    const int N = 5;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);

    int base = 6;  /* 使用 idx 6..10 */
    int prev_total = g_srv_total_connect;

    for (int i = 0; i < N; i++) {
        reset_client(base + i, uri, URI_TYPE_IPV4);
        int rc = WstConnect(&g_clients[base + i]);
        if (rc != WST_SUCCESSFUL) {
            EXPECT("concurrent: WstConnect", 0);
            return;
        }
    }

    int all_up = 1;
    for (int i = 0; i < N; i++) {
        if (!wait_until(&g_clientCtx[base + i].conn_success, 1, 5000)) {
            all_up = 0;
        }
    }
    EXPECT("concurrent: 所有连接建链成功", all_up);
    EXPECT("concurrent: 服务端记录到 N 个新连接",
           g_srv_total_connect - prev_total >= N);

    /* 各自发一条独立消息，验证 callbackIndex 路由正确 */
    int all_echoed = 1;
    for (int i = 0; i < N; i++) {
        char msg[32];
        snprintf(msg, sizeof(msg), "client-%d", i);
        if (!do_send_and_wait_echo(base + i, msg, (int) strlen(msg),
                                   LWS_WRITE_TEXT, 3000)) {
            all_echoed = 0;
            break;
        }
        ClientCtx *c = &g_clientCtx[base + i];
        if (c->last_recv_len != (int) strlen(msg) ||
            memcmp(c->last_recv, msg, (size_t) c->last_recv_len) != 0) {
            all_echoed = 0;
            break;
        }
    }
    EXPECT("concurrent: 各路由独立 echo 正确", all_echoed);

    for (int i = 0; i < N; i++) WstDisconnect(&g_clients[base + i]);
    int all_down = 1;
    for (int i = 0; i < N; i++) {
        if (!wait_until(&g_clientCtx[base + i].disconnect_count, 1, 3000)) {
            all_down = 0;
        }
    }
    EXPECT("concurrent: 全部正常断开", all_down);
}

static void test_throughput(void)
{
    int idx = 11;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("throughput: 建链", 0);
        return;
    }

    const int N = 100;
    const char *msg = "PERFTEST";
    int len = (int) strlen(msg);
    msec_t t0 = now_ms();
    int ok = 1;
    for (int i = 0; i < N; i++) {
        if (!do_send_and_wait_echo(idx, msg, len, LWS_WRITE_TEXT, 5000)) {
            ok = 0;
            break;
        }
    }
    msec_t elapsed = now_ms() - t0;
    EXPECT("throughput: 100 次 round-trip 完成", ok);
    if (ok) {
        printf("[INFO] throughput: %d round-trips, %lld ms (avg %.3f ms/op)\n",
               N, elapsed, (double) elapsed / N);
    }

    WstDisconnect(&g_clients[idx]);
    wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
}

static void test_tls_echo(void)
{
    if (!g_srv_has_wss) {
        printf("[SKIP] tls-echo: wss 未启用\n");
        return;
    }
    int idx = 12;
    char uri[64];
    snprintf(uri, sizeof(uri), "wss://127.0.0.1:%d/echo?x=1", TEST_PORT_WSS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 5000)) {
        EXPECT("tls-echo: 建链", 0);
        return;
    }
    struct lws *wsi = g_clients[idx].wsi;
    struct lws_context *context = lws_get_context(wsi);
    struct lws_vhost *vhost = lws_get_vhost_by_name(context, uri);
    EXPECT("tls-echo: TLS vhost 使用完整 URI 命名", vhost && lws_get_vhost(wsi) == vhost);

    const char *msg = "hello-over-tls";
    int ok = do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000);
    EXPECT("tls-echo: 收到 echo", ok);
    if (ok) {
        ClientCtx *c = &g_clientCtx[idx];
        EXPECT("tls-echo: 内容匹配",
               c->last_recv_len == (int) strlen(msg) &&
               !memcmp(c->last_recv, msg, (size_t) c->last_recv_len));
    }
    WstDisconnect(&g_clients[idx]);
    int disconnected = wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
    EXPECT("tls-echo: 断开后保留 URI 对应的 vhost", disconnected && vhost &&
        lws_get_vhost_by_name(context, uri) == vhost);
    if (!disconnected) {
        return;
    }

    int reconnected = do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 5000);
    EXPECT("tls-echo: 相同 URI 重连时复用 vhost", reconnected && vhost && lws_get_vhost(g_clients[idx].wsi) == vhost);
    if (!reconnected) {
        return;
    }
    WstDisconnect(&g_clients[idx]);
    EXPECT("tls-echo: 重连后正常断开", wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000));
}

static void test_path_with_subpath(void)
{
    int idx = 13;
    char uri[96];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/some/sub/path?x=1", TEST_PORT_WS);
    int ok = do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000);
    EXPECT("path-subpath: 子路径 + 查询串建链成功", ok);
    if (ok) {
        const char *msg = "ping-subpath";
        EXPECT("path-subpath: 子路径下 echo 正常",
               do_send_and_wait_echo(idx, msg, (int) strlen(msg),
                                     LWS_WRITE_TEXT, 3000));
        WstDisconnect(&g_clients[idx]);
        wait_until(&g_clientCtx[idx].disconnect_count, 1, 3000);
    }
}

static void test_clamp_send_len(void)
{
    int idx = 14;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("clamp-send-len: 建链", 0);
        return;
    }

    ClientCtx *c = &g_clientCtx[idx];

    // 负数长度应置 0 并跳过发送, 连接保持可用
    int target_w = c->writeable_count + 1;
    queue_send(idx, NULL, -5, LWS_WRITE_TEXT);
    EXPECT("clamp-send-len: WstSend 返回 SUCCESS",
           WstSend(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("clamp-send-len: 负数长度触发 WRITEABLE",
           wait_until(&c->writeable_count, target_w, 2000));
    EXPECT("clamp-send-len: 负数长度未产生发送数据",
           c->recv_count == 0);

    // 超长长度应截断到 MAX_PAYLOAD_SIZE 后发送, 且连接仍可用
    unsigned char *buf = malloc(MAX_PAYLOAD_SIZE);
    if (!buf) { EXPECT("clamp-send-len: malloc", 0); return; }
    memset(buf, 'A', MAX_PAYLOAD_SIZE);
    int target_recv = c->recv_count + 1;
    queue_send(idx, buf, MAX_PAYLOAD_SIZE + 100, LWS_WRITE_TEXT);
    EXPECT("clamp-send-len: 超长 WstSend 返回 SUCCESS",
           WstSend(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("clamp-send-len: 超长长度截断后收到回显",
           wait_until(&c->recv_count, target_recv, 4000));
    EXPECT("clamp-send-len: 回显长度为 MAX_PAYLOAD_SIZE",
           c->last_recv_len == MAX_PAYLOAD_SIZE);
    free(buf);

    const char *msg = "still-alive";
    EXPECT("clamp-send-len: 后续正常消息仍可 echo",
           do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000));

    WstDisconnect(&g_clients[idx]);
    wait_until(&c->disconnect_count, 1, 3000);
}

static void test_invalid_send_type(void)
{
    const int idx = 14;
    ClientCtx *c = &g_clientCtx[idx];
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("invalid-send-type: 建链", 0);
        return;
    }

    int bytes_before = g_srv_total_recv_bytes;
    int target = c->writeable_count + 1;
    // NO_FIN 是 lws 支持的分片标志, 但 WstSend 只允许发送完整消息.
    queue_send(idx, "drop", 4, LWS_WRITE_TEXT | LWS_WRITE_NO_FIN);
    int requested = WstSend(&g_clients[idx]) == WST_SUCCESSFUL;
    int handled = requested && wait_until(&c->writeable_count, target, 2000) && !c->pending_send;
    EXPECT("invalid-send-type: 业务回调已提交非法类型", handled);

    // 等待同一连接上的后续回显, 确保服务端已处理此前发送的所有数据.
    const char msg[] = "still-alive";
    const int len = (int) sizeof(msg) - 1;
    int echoed = do_send_and_wait_echo(idx, msg, len, LWS_WRITE_TEXT, 3000);
    EXPECT("invalid-send-type: 同一连接正常回显后续文本", echoed && c->last_recv_type == LWS_WRITE_TEXT &&
        c->last_recv_len == len && !memcmp(c->last_recv, msg, (size_t) len));
    EXPECT("invalid-send-type: 服务端仅收到合法消息", g_srv_total_recv_bytes - bytes_before == len);

    WstDisconnect(&g_clients[idx]);
    EXPECT("invalid-send-type: 正常断开", wait_until(&c->disconnect_count, 1, 3000));
}

static void test_text_overflow_discard(void)
{
    int idx = 15;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("text-overflow: 建链", 0);
        return;
    }

    ClientCtx *c = &g_clientCtx[idx];
    int target_recv = c->recv_count + 1;
    queue_send(idx, "SEND_OVERSIZE", 13, LWS_WRITE_TEXT);
    EXPECT("text-overflow: WstSend 返回 SUCCESS",
           WstSend(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("text-overflow: 超限消息丢弃后收到后续正常消息",
           wait_until(&c->recv_count, target_recv, 8000));
    EXPECT("text-overflow: 未回调超限消息尾部",
           c->recv_count == target_recv &&
           c->last_recv_len == 14 &&
           !memcmp(c->last_recv, "AFTER_OVERSIZE", 14));

    const char *msg = "after-drop";
    EXPECT("text-overflow: 后续正常消息仍可 echo",
           do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000));

    WstDisconnect(&g_clients[idx]);
    wait_until(&c->disconnect_count, 1, 3000);
}

static void test_callback_return_positive_normalized(void)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);

    reset_client(idx, uri, URI_TYPE_IPV4);
    ClientCtx *c = &g_clientCtx[idx];
    // 正数返回值在协议回调出口收敛为0, 不应触发断开
    c->event_ret[WST_MSGTYPE_CONNECT_SUCCESS] = 7;

    EXPECT("callback-ret: CONNECT_SUCCESS 返回正数仍可建链",
           WstConnect(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("callback-ret: 建链回调已到达",
           wait_until(&c->conn_success, 1, 3000));
    poll_for(50);
    EXPECT("callback-ret: CONNECT_SUCCESS 正数不触发断开",
           c->disconnect_count == 0 && g_clients[idx].wsi != NULL);

    // WRITEABLE 返回正数同样按0处理, 本次发送仍应正常完成
    c->event_ret[WST_MSGTYPE_WRITEABLE] = 9;
    const char *msg = "positive-ret-ok";
    EXPECT("callback-ret: WRITEABLE 正数返回仍可发送并收到 echo",
           do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000));
    EXPECT("callback-ret: WRITEABLE 正数返回后连接保持",
           c->disconnect_count == 0 && g_clients[idx].wsi != NULL);

    WstDisconnect(&g_clients[idx]);
    EXPECT("callback-ret: 正数测试后正常断开",
           wait_until(&c->disconnect_count, 1, 3000));
}

static void test_callback_return_connect_success_negative(void)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);

    reset_client(idx, uri, URI_TYPE_IPV4);
    ClientCtx *c = &g_clientCtx[idx];
    c->event_ret[WST_MSGTYPE_CONNECT_SUCCESS] = -1;

    EXPECT("callback-ret: CONNECT_SUCCESS 返回负数发起建链",
           WstConnect(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("callback-ret: CONNECT_SUCCESS 回调已到达",
           wait_until(&c->conn_success, 1, 3000));
    // lws 将 CLIENT_ESTABLISHED 非0返回转成握手失败, 后续是 CONNECT_ERROR 而非 DISCONNECTED
    EXPECT("callback-ret: CONNECT_SUCCESS 返回负数被 lws 按建链失败处理",
           wait_until(&c->conn_error, 1, 3000));
    EXPECT("callback-ret: 建链失败不重复触发 DISCONNECTED",
           c->disconnect_count == 0);
    EXPECT("callback-ret: 建链拒绝后运行时状态已清空",
           g_clients[idx].wsi == NULL);
    EXPECT("callback-ret: 建链拒绝后 WstSend 返回 WST_INPUT_NULL",
           WstSend(&g_clients[idx]) == WST_INPUT_NULL);
}

static void test_callback_return_received_negative(void)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("callback-ret: RECEIVED 建链", 0);
        return;
    }

    ClientCtx *c = &g_clientCtx[idx];
    c->event_ret[WST_MSGTYPE_RECEIVED] = -1;
    const char *msg = "close-on-recv";
    EXPECT("callback-ret: RECEIVED 返回负数前可发送数据",
           do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000));
    EXPECT("callback-ret: RECEIVED 返回负数触发断开",
           wait_until(&c->disconnect_count, 1, 3000));
    EXPECT("callback-ret: RECEIVED 断开后 wsi 为 NULL",
           g_clients[idx].wsi == NULL);
}

static void test_callback_return_writeable_negative(void)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("callback-ret: WRITEABLE 建链", 0);
        return;
    }

    ClientCtx *c = &g_clientCtx[idx];
    int srv_bytes_before = g_srv_total_recv_bytes;
    int target_w = c->writeable_count + 1;
    c->event_ret[WST_MSGTYPE_WRITEABLE] = -1;
    queue_send(idx, "MUST_NOT_SEND", 13, LWS_WRITE_TEXT);

    EXPECT("callback-ret: WRITEABLE 返回负数前可调用 WstSend",
           WstSend(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("callback-ret: WRITEABLE 回调已到达",
           wait_until(&c->writeable_count, target_w, 2000));
    EXPECT("callback-ret: WRITEABLE 返回负数触发断开",
           wait_until(&c->disconnect_count, 1, 3000));
    poll_for(50);
    EXPECT("callback-ret: WRITEABLE 返回负数未发送本次数据",
           g_srv_total_recv_bytes == srv_bytes_before);
    EXPECT("callback-ret: WRITEABLE 断开后 wsi 为 NULL",
           g_clients[idx].wsi == NULL);
}

static void test_callback_return_terminal_ignored(void)
{
    int idx = 0;
    char uri[64];

    // 连接失败已是终结路径; CONNECT_ERROR 返回负数不应产生重复终结事件
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:1/");
    reset_client(idx, uri, URI_TYPE_IPV4);
    ClientCtx *c = &g_clientCtx[idx];
    c->event_ret[WST_MSGTYPE_CONNECT_ERROR] = -1;
    c->event_ret[WST_MSGTYPE_DISCONNECTED] = -1;

    EXPECT("callback-ret: CONNECT_ERROR 场景可发起连接",
           WstConnect(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("callback-ret: CONNECT_ERROR 回调已到达",
           wait_until(&c->conn_error, 1, 6000));
    poll_for(100);
    EXPECT("callback-ret: CONNECT_ERROR 返回负数不触发重复回调",
           c->conn_error == 1 && c->disconnect_count == 0);
    EXPECT("callback-ret: CONNECT_ERROR 后 wsi 为 NULL",
           g_clients[idx].wsi == NULL);

    // DISCONNECTED 返回负数时连接已关闭, 只应回调一次且无重复事件
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    c = &g_clientCtx[idx];
    c->event_ret[WST_MSGTYPE_DISCONNECTED] = -1;
    if (!do_connect_and_wait(idx, uri, URI_TYPE_IPV4, 3000)) {
        EXPECT("callback-ret: DISCONNECTED 建链", 0);
        return;
    }
    EXPECT("callback-ret: DISCONNECTED 场景主动断开",
           WstDisconnect(&g_clients[idx]) == WST_SUCCESSFUL);
    EXPECT("callback-ret: DISCONNECTED 回调已到达",
           wait_until(&c->disconnect_count, 1, 3000));
    poll_for(100);
    EXPECT("callback-ret: DISCONNECTED 返回负数不触发重复回调",
           c->disconnect_count == 1 && c->conn_error == 0);
    EXPECT("callback-ret: DISCONNECTED 后 wsi 为 NULL",
           g_clients[idx].wsi == NULL);
}

static void test_duplicate_connect_rejected(void)
{
    int idx = 0;
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", TEST_PORT_WS);
    reset_client(idx, uri, URI_TYPE_IPV4);
    WstClient *client = &g_clients[idx];
    ClientCtx *ctx = &g_clientCtx[idx];
    int started = WstConnect(client) == WST_SUCCESSFUL;
    EXPECT("dup-connect: 发起连接", started);
    if (!started) {
        return;
    }

    struct lws *first_wsi = client->wsi;
    EXPECT("dup-connect: 建链中拒绝重复连接并保留 wsi",
        first_wsi && WstConnect(client) == WST_ALREADY_CONNECTED && client->wsi == first_wsi);
    int connected = wait_until(&ctx->conn_success, 1, 3000);
    EXPECT("dup-connect: 建链", connected);
    if (!connected) {
        return;
    }

    EXPECT("dup-connect: 重复 WstConnect 被拒绝",
           WstConnect(&g_clients[idx]) == WST_ALREADY_CONNECTED);
    const char *msg = "still-first-conn";
    EXPECT("dup-connect: 原连接仍可 echo",
           do_send_and_wait_echo(idx, msg, (int) strlen(msg), LWS_WRITE_TEXT, 3000));
    WstDisconnect(&g_clients[idx]);
    EXPECT("dup-connect: 关闭中 wsi 保持非空", g_clients[idx].wsi != NULL);
    EXPECT("dup-connect: 关闭中 WstConnect 被拒绝", WstConnect(&g_clients[idx]) == WST_ALREADY_CONNECTED);
    int disconnected = wait_until(&ctx->disconnect_count, 1, 3000);
    EXPECT("dup-connect: 断开正常", disconnected);
    EXPECT("dup-connect: 断开后 wsi 为 NULL", client->wsi == NULL);
    if (!disconnected || client->wsi) {
        return;
    }

    started = WstConnect(client) == WST_SUCCESSFUL;
    int reconnected = started && wait_until(&ctx->conn_success, 2, 3000);
    EXPECT("dup-connect: 终结后同一客户端可重连", reconnected);
    if (!reconnected) {
        return;
    }
    WstDisconnect(client);
    EXPECT("dup-connect: 重连后正常断开", wait_until(&ctx->disconnect_count, 2, 3000));
}

/* ===================== 测试编排 ===================== */

static void run_all_tests(void)
{
    /* 这些必须在 WstInit 之前 */
    test_init_param_null();
    test_init_normal();
    test_init_double();

    /* 启动服务端必须晚于 WstInit？不，服务端独立 context，与初始化顺序无关。
     * 但参数校验测试需要 g_context 已存在（WstConnect/WstSend/WstDisconnect 都会
     * 走 lwsl_cx_err 输出），先 init 再做这些测试更合理。 */
    test_param_validation();

    /* 需要服务端的用例 */
    for (int i = 0; i < WST_MAX_LONG_HEADER_VALUE; i++) g_reply_value[i] = (char) ('A' + i % 26);
    test_invalid_send_type();
    test_connect_error_unreachable("ws");
    test_connect_error_unreachable("http");
    test_invalid_uri();
    test_invalid_headers();
    test_authority("127.0.0.1", "ws");
    test_authority("localhost", "ws");
    test_http_method("http", TEST_PORT_WS, 5, WST_HTTP_GET);
    test_http_method("http", TEST_PORT_WS, 5, WST_HTTP_POST);
    test_header_handoff(0);
    test_http_denied();
    test_http_json();
    test_http_post_edges();
    test_http_early_close();
    test_http_keep_warm(0);
    if (g_srv_has_wss) {
        test_http_method("https", TEST_PORT_WSS, 5, WST_HTTP_GET);
        test_http_method("https", TEST_PORT_WSS, 5, WST_HTTP_POST);
        test_header_handoff(1);
        test_http_keep_warm(1);
    }
#if defined(LWS_WITH_IPV6)
    test_authority("[::1]", "ws");
    if (g_srv_has_wss) {
        test_authority("[::1]", "wss");
    }
#endif
    test_echo_text();
    test_echo_binary();
    test_echo_large();
    test_empty_writeable();
    test_clamp_send_len();
    test_text_overflow_discard();
    test_callback_return_positive_normalized();
    test_callback_return_connect_success_negative();
    test_callback_return_received_negative();
    test_callback_return_writeable_negative();
    test_callback_return_terminal_ignored();
    test_duplicate_connect_rejected();
    test_server_initiated_close();
    test_custom_headers();
    test_path_with_subpath();
    test_concurrent_connections();
    test_throughput();
    test_tls_echo();
}

int main(void)
{
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    /* 服务端 context 独立，先于 WstInit 也无所谓 */
    if (start_server() != 0) {
        printf("[FATAL] 启动内置服务端失败\n");
        return 2;
    }

    run_all_tests();

    printf("\n========================================\n");
    printf("Tests passed: %d\n", g_passed);
    printf("Tests failed: %d\n", g_failed);
    printf("Server total connects: %d\n", g_srv_total_connect);
    printf("Server total recv bytes: %d\n", g_srv_total_recv_bytes);
    printf("========================================\n");

    stop_server();
    return g_failed == 0 ? 0 : 1;
}
