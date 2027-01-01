#ifndef WS_UTILS_H
#define WS_UTILS_H

#include <stdint.h>

#define WS_GENERAL_LEN_128 128
#define WS_GENERAL_LEN_256 256
#define MAX_PAYLOAD_SIZE  10240   // lws 单次 RECEIVE 回调最大投递字节数（rx_buffer_size）
#define MAX_MESSAGE_SIZE  102400  // 单条完整消息最大长度（分片累积上限）
#define WST_MAX_CUSTOM_HEADERS 8 // 每个连接的短头域数量上限, 不含 longHeader.
#define WST_MAX_LONG_HEADER_VALUE 10240 // 额外长头域值的字节上限, 不含 NUL.
#define WST_HTTP_HEADER_BUFFER_SIZE 16384 // 单独为握手请求和响应头预留空间, 不改变正文和 WebSocket 消息上限.

typedef enum {
    URI_TYPE_IPV4,
    URI_TYPE_IPV6,
    URI_TYPE_DOMAIN,
    URI_TYPE_BUTT
} UriType;

typedef enum {
    WST_HTTP_POST = 0,
    WST_HTTP_GET
} WstHttpMethod;

typedef struct {
    char name[WS_GENERAL_LEN_128];  // 头域名，如 "Authorization"，空字符串表示结束
    char value[WS_GENERAL_LEN_256]; // 头域值，如 "Bearer xxxxx"
} WstHttpHeader;

typedef struct {
    char name[WS_GENERAL_LEN_128]; // 空名称禁用本项, 允许尾随冒号.
    const char *value; // 调用方持有, 至少在收到 CONNECT_SUCCESS 或终结事件之前保持有效且不变.
    int valueLen; // 有效字节数, 不含 NUL, 不得超过 WST_MAX_LONG_HEADER_VALUE.
} WstLongHttpHeader;

typedef struct {
    const char *name; // 小写名称, 按 nameLen 读取, 不含尾随冒号, 不保证以 NUL 结尾.
    int nameLen;
    const char *value; // 按 valueLen 读取, 缓冲区额外提供结尾 NUL.
    int valueLen; // 不含结尾 NUL, 空值为 0.
} WstHttpResponseHeader;

// 首次使用时用 WstClient client = {0} 初始化, 再填写配置. 发起连接后保持对象地址和 callbackIndex 不变.
// 连接期间不得清零, 释放或复用对象. 进入 CONNECT_ERROR 或 DISCONNECTED 回调后即可释放或复用.
typedef struct {
    unsigned short callbackIndex; // 调用方指定的索引, 用于在事件回调中找到当前对象.

    char clientIp[WS_GENERAL_LEN_128]; // 建链前填写网卡名或本端 IP, 留空由系统选择. 查询成功后回填实际 IP.
    unsigned short clientPort; // 本端端口, 不支持指定端口.
    char serverIp[WS_GENERAL_LEN_128]; // 库查询成功后写入对端 IP.
    unsigned short serverPort; // 对端端口.

    char serverUriType; // 取值必须合法, 建链时由 URI 判定实际地址类型.
    char serverUri[WS_GENERAL_LEN_256]; // 前缀必须为 wss/https/ws/http
    char certPath[WS_GENERAL_LEN_256]; // 客户端证书路径, 当前仅支持单向认证（映射 client_ssl_cert_filepath）.

    void *wsi; // 库维护的连接句柄, 调用方不可改写或释放. 异步关闭期间仍可能非空.

    int bufDataType; // WebSocket 使用 LWS_WRITE_TEXT 或 LWS_WRITE_BINARY. HTTP 发送忽略此项, 接收为 LWS_WRITE_BINARY.

    // 仅在当前 WRITEABLE 回调中借用, 不得替换, 释放或留存指针.
    int maxSendBufLen; // 发送缓冲区容量, 单位为字节. 写入前先检查长度.
    char *sendBuf; // 调用方写入本次要发送的数据.
    int *sendBufLen; // 调用方设置 *sendBufLen 为实际写入字节数, 0 表示跳过本次发送.

    // 仅在 RECEIVED 或 CONNECT_ERROR 回调中借用, 不得修改或释放. 需要留存时在回调内复制.
    char *recvBuf; // 接收数据或连接错误原因, 可能为 NULL. 回调返回后即使非空也不可解引用.
    int recvBufLen; // recvBuf 的有效字节数. 数据不保证以 NUL 结尾.

    WstHttpHeader customHeaders[WST_MAX_CUSTOM_HEADERS]; // 握手时附加的自定义 HTTP 头域，name 为空则表示结束
    // POST 在 CONNECT_SUCCESS 前自动触发一次 WRITEABLE 取正文, GET 不触发. 请求期间保持方法不变.
    WstHttpMethod httpMethod; // 仅 HTTP 和 HTTPS 使用, 清零初始化时为 POST.
    char httpContentType[WS_GENERAL_LEN_256]; // POST 可在 WRITEABLE 中填写 MIME 类型, 为空时沿用自定义头.
    unsigned int httpStatusCode; // HTTP 响应状态码, 在 CONNECT_SUCCESS 前设置, 下次发起连接时清零.
    WstLongHttpHeader longHeader; // HTTP 和 WebSocket 均可使用, 在 WstConnect 前填写, 复用时按需清空.
    uint16_t httpKeepWarmSecs; // 仅 HTTP(S) GET 使用. 0 禁用复用, 非 0 表示允许复用并设置空闲保留秒数.
    // 仅在 HTTP_RESPONSE_HEADER 回调内借用, 其他时间为 NULL. 需要留存时在回调内复制.
    const WstHttpResponseHeader *httpResponseHeader;
} WstClient;

typedef enum {
    WST_FAILED = -1,
    WST_SUCCESSFUL = 0,
    WST_INPUT_NULL,
    WST_DOUBLE_INIT,
    WST_CREATE_CONTEXT_FAILED,
    WST_CONNECT_FAILED,
    WST_CONNECT_FAILED_IP_TYPE_WRONG,
    WST_ALREADY_CONNECTED,
    WST_BUTT,
} WstErrorCode;

typedef enum {
    WST_MSGTYPE_INIT_SUCCESS,
    WST_MSGTYPE_CONNECT_SUCCESS,
    WST_MSGTYPE_CONNECT_ERROR,
    WST_MSGTYPE_RECEIVED,
    WST_MSGTYPE_WRITEABLE,
    WST_MSGTYPE_DISCONNECTED,
    WST_MSGTYPE_HTTP_RESPONSE_HEADER,
} WstClientMsgType;

typedef int (*EventCallback)(unsigned short callbackIndex, int msgType);
typedef void (*Log2File)(int level, const char *line);

int WstInit(EventCallback eventCallback, Log2File log2file); // 只允许调用一次;log2file为空则输出到标准输出

int WstConnect(WstClient *client);

int WstPoll(void); // 原样返回 lws_service 的结果, 调用方控制轮询间隔.

int WstSend(WstClient *wstClient); // 仅 WebSocket 可调度发送. 成功仅表示可写请求已被接受.

int WstDisconnect(WstClient *client);

#endif // WS_UTILS_H
