# ws-client-tools

基于 libwebsockets v4.3.3 适配的 WebSocket 和 HTTP 客户端工具库(当前随主仓库 5.x 构建), 提供回调驱动接口.

用于业务层通过本接口完成 TTS/ASR/推送媒体流/接收媒体流等业务.

## 文件列表

| 文件 | 说明 |
|------|------|
| `ws-utils.h` | 公共头文件, 定义结构体, 错误码, 消息类型, 函数接口 |
| `ws-utils.c` | 客户端接口, lws 回调和连接状态管理 |
| `ws-utils-internal.c`, `ws-utils-internal.h` | URI 解析, HTTP 头域校验和匹配, 套接字地址读取 |
| `ws-utils-main.c` | 人工维护的调用示例, 由默认目标 `ws-client-tools` 构建 |
| `ws-utils-dt.c` | `ws-utils.c` 的回归自测, 按需构建 `ws-client-tools-dt` |
| `tmp/issue_list.md` | 待决策, 待实测及保持现状的评审问题 |

## 构建

```bash
cmake .. --fresh -DCMAKE_BUILD_TYPE=Debug -DLWS_WITH_MINIMAL_EXAMPLES=ON -DLWS_WITH_HTTP3=OFF \
  -DLWS_WITH_NETLINK=OFF -DLWS_IPV6=ON -DLWS_WITH_SYS_ASYNC_DNS=ON
cmake --build . --target ws-client-tools
```

本示例要求 `LWS_ROLE_WS`, `LWS_WITH_SERVER`(内置测试服务端) 和 `LWS_WITH_CUSTOM_HEADERS`(私有头域).
本次在 `WstClient` 末尾增加了字段, 调用方和工具库需要使用新版头文件一起重新编译.

## API 说明

### 初始化

```c
int WstInit(EventCallback eventCallback, Log2File log2file);
```

- `eventCallback`: 消息回调函数, 不可为 NULL.
- `log2file`: 日志重定向函数; 为 NULL 时使用 lws 默认日志输出.
- 只允许调用一次, 重复调用返回 `WST_DOUBLE_INIT`.
- 会调用 `lws_set_log_level()` 设置全局日志级别(USER/ERR/WARN/NOTICE), 影响进程内 lws 全局日志.
- 当前未提供 `WstDeinit`; context/vhost 与进程同生命周期, 见 issue_list P1-11.

### 建立连接

```c
int WstConnect(WstClient *client);
```

- 调用方应确保 `serverUri` 和 `certPath` 都在各自的 256 字节数组内以 NUL 结尾. 使用 `snprintf` 时检查返回值.
- 使用小写 `ws://`, `wss://`, `http://`, `https://` 和合法的十进制端口. 明文默认端口为 80, TLS 默认端口为 443. 端口范围为 1..65535. 省略路径时使用 /, 例如 `ws://localhost?x=1` 的请求目标为 `/?x=1`. IPv6 字面量必须加方括号. 主机最多 127 字节. 路径和查询串中的非 ASCII 字符应使用百分号编码.
- `serverUriType` 按 URI 填写 `URI_TYPE_IPV4`, `URI_TYPE_IPV6` 或 `URI_TYPE_DOMAIN`. 接口检查该字段的范围, 实际地址类型由 URI 确定.
- `ws` 和 `wss` 发起 WebSocket 握手. `http` 和 `https` 每次发起一个 HTTP 请求. `WstClient.httpMethod` 清零初始化默认为 `WST_HTTP_POST`, GET 设置为 `WST_HTTP_GET`. 请求期间保持方法不变.
- 连接为异步: 成功上报 `WST_MSGTYPE_CONNECT_SUCCESS`, 失败上报 `WST_MSGTYPE_CONNECT_ERROR`(之后不会再收到 `WST_MSGTYPE_DISCONNECTED`).
- 同一个 `WstClient` 只能发起一路连接. 建链中, 已连接或异步关闭中再次调用返回 `WST_ALREADY_CONNECTED`. 终结事件后可重连.
- 明文使用默认 vhost. TLS 按完整 `serverUri` 查找或创建 vhost. TLS 域名连接使用禁用 IPv6 的 vhost. TLS 默认关闭服务器证书与主机名校验, 见 issue_list P1-02/P1-04.
- 当前仅支持单向证书: `certPath` 只映射 `client_ssl_cert_filepath`, 未配置客户端私钥与 CA, 无法完成双向认证(mTLS), 见 issue_list P1-03.
- WebSocket 仅在收到 `CONNECT_SUCCESS` 后发送. 主动断开后到终结回调前不要调用 `WstSend()` 或 `WstDisconnect()`. 此时 `wsi` 仍可能非空.

### HTTP 和 HTTPS 请求

1. 在调用 `WstConnect()` 前准备好 POST 正文. 生成请求头时会自动触发一次 `WST_MSGTYPE_WRITEABLE`. 将正文写入 `sendBuf`, 设置 `*sendBufLen` 为 0 到 `maxSendBufLen` 之间的字节数. 0 表示空 POST, 长度非法或回调返回负数时中止请求并上报 `CONNECT_ERROR`. GET 跳过这个事件.
2. POST 可在 `WRITEABLE` 回调中同时填写 `httpContentType` 和正文. `httpContentType` 只填 MIME 类型值, 最多 255 字节, 以 NUL 结尾. 该字段在复用客户端时保留, 不再使用时将首字节置 0. 库先按实际正文长度写入 `Content-Length`, 再写入 `Content-Type` 和其他自定义头. `httpContentType` 为空或写入失败时, 可沿用 `customHeaders` 中的 `Content-Type`. 只发送第一个成功写入的类型. HTTP 发送忽略 `bufDataType`, 跳过自定义的 `Content-Length` 和 `Transfer-Encoding`, 不自动跟随重定向.
3. 收到响应头时, 工具先保存 `client->httpStatusCode`, 再逐项上报 `WST_MSGTYPE_HTTP_RESPONSE_HEADER`, 最后触发 `CONNECT_SUCCESS`. 403 等 HTTP 响应也走此流程, 业务层自行判断状态码. 状态码保留到下次发起连接时清零.
4. 响应正文通过零次或多次 `RECEIVED` 逐块交付, `bufDataType` 为 `LWS_WRITE_BINARY`. 每次只读取 `recvBufLen` 字节, 文本或 JSON 需要自行拼接.
5. 响应完成或 HTTP 连接成功后关闭时上报一次 `DISCONNECTED`. 该事件本身无法保证正文完整. 建立失败时上报 `CONNECT_ERROR`. 两种终结事件均可释放或复用客户端.

#### HTTP 响应头事件

- HTTP(S) 的 `WST_MSGTYPE_HTTP_RESPONSE_HEADER` 通过现有 `EventCallback` 投递. 按 `callbackIndex` 找到 `WstClient`, 从 `client->httpResponseHeader` 取得当前字段. 即使响应正文为空也会逐项上报已解析的响应头.
- 支持内置头和私有头, 同名字段只上报首值. 使用 `nameLen` 读取小写名称, 长度不含尾随冒号. `valueLen` 是值的字节数, 不含结尾 NUL, 空值为 0. v4.3.3 的私有头接口不支持 HTTP/2 子流, 因此 HTTP 客户端指定 HTTP/1.1.
- 事件数据只在当前回调内有效, 业务层在回调内复制所需字段, 可在随后的 `CONNECT_SUCCESS` 中使用副本.

#### 业务示例: POST 获取 token 后发起 WebSocket 握手

- 请求可通过 `customHeaders` 添加服务端要求的头域. 例如在 `WRITEABLE` 回调中将 `httpContentType` 设为 `application/json`, 写入已序列化的 JSON 正文并设置字节数, 不计结尾的 NUL.
- 以下示例由业务层指定预期状态码和两个头域名. 每次发起 HTTP 请求前将业务会话持有的 `tokenLen` 清零, 为 `token` 准备至少 10241 字节. 在响应头事件中调用 `save_ws_token()`, 在 HTTP 的 `CONNECT_SUCCESS` 中调用 `prepare_ws_header()`. `ws` 是另一个尚未连接的客户端, 在准备成功后调用 `WstConnect(ws)`.

```c
static void save_ws_token(const WstClient *http, char *token, int capacity, int *tokenLen)
{
    static const char field[] = "x-subject-token";
    const WstHttpResponseHeader *header = http->httpResponseHeader;
    if (http->httpStatusCode == 201 && header->nameLen == sizeof(field) - 1 &&
        !memcmp(header->name, field, sizeof(field) - 1) && header->valueLen > 0 &&
        header->valueLen <= WST_MAX_LONG_HEADER_VALUE && header->valueLen < capacity) {
        memcpy(token, header->value, (size_t) header->valueLen + 1);
        *tokenLen = header->valueLen;
    }
}

static int prepare_ws_header(const WstClient *http, WstClient *ws, const char *token, int tokenLen)
{
    ws->longHeader = (WstLongHttpHeader) {0}; // 获取失败时不能沿用旧的鉴权头.
    if (http->httpStatusCode != 201 || !tokenLen) {
        return WST_FAILED;
    }
    ws->longHeader = (WstLongHttpHeader) {"X-Auth-Token", token, tokenLen};
    return WST_SUCCESSFUL;
}
```

复用同一个客户端时, 先复制响应头, 等到 HTTP 的 `DISCONNECTED` 再修改目标 URI 和握手头并发起连接.
不要记录 token. 当前 TLS 策略跳过服务端证书与主机名校验, 发送真实凭据前应先启用并验证这两项校验.

#### HTTP GET 心跳和 TCP 连接复用

为心跳单独准备一个 `WstClient`, 填写 HTTP 或 HTTPS 的 `serverUri` 和回调索引. 例如业务层每 30 秒发送一次 GET, 可以让 lws 在请求完成后保留空闲连接 60 秒.

```c
heartbeat.httpMethod = WST_HTTP_GET;
heartbeat.httpKeepWarmSecs = 60;
```

- 定时器每次在事件循环线程调用 `WstConnect(&heartbeat)`. 上次请求尚未终结时跳过本次调度. 心跳周期和状态码判断由业务层负责. GET 使用独立的 HTTP 连接, 与已升级的 WebSocket 连接分开.
- `httpKeepWarmSecs` 默认为 0, 每次独立建连. 非 0 时仅 GET 启用 `LCCSCF_PIPELINE`, 并设置空闲保留秒数. POST 和 WebSocket 忽略该配置. 服务器提前关闭或空闲超时后, 下一次请求可能重新建连. HTTPS 按完整 URI 选择 vhost, 建议保持心跳 URI 不变.
- 每次 HTTP 请求收到 `DISCONNECTED` 后即可复用客户端对象. 此时 lws 可以继续保留底层连接, 空闲连接关闭时不会重复通知业务层.
- v4.3.3 默认构建用 `host` 保存连接, 用 `address` 查找. 启用复用时, 域名和 IPv4 的 `Host` 只含主机名或 IP, TCP 仍连接 URI 指定的端口. 如果服务端依赖 `Host` 中的端口路由, 请保持 `httpKeepWarmSecs = 0`. IPv6 保留方括号和端口, 在该版本上可能无法复用.

### 自定义握手头

- `LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER` 处理时读取 `customHeaders` 的当前值. `WstConnect()` 时可留空, 在握手处理读取前填入. 填写和读取须在同一事件循环线程串行进行.
- `customHeaders` 按数组顺序添加短头域, 遇到空名称停止, 可用满 8 项.
- 名称必须是 HTTP token, 允许一个尾随冒号, 如 `X-Test` 或 `X-Test:`. 包括可选冒号在内最多 127 字节. 值可为空, 最多 255 字节, 禁止 C0 控制字符(含 CR, LF, TAB)和 DEL. 名称和值都必须在各自数组内以 NUL 结尾.
- HTTP 和 WebSocket 另有一个 `longHeader`, 在短头域之前添加, 名称规则相同, 空名称禁用. `value` 指向调用方的缓冲区, `valueLen` 为 0 到 10240 字节, 不计结尾的 NUL. 值按长度读取, 无需以 NUL 结尾, 同样禁止 C0 和 DEL.
- 在 `WstConnect()` 前设置 `longHeader`, 保持字段和缓冲区有效且不变, 直到收到 `CONNECT_SUCCESS` 或终结事件. 复用时若不再发送该头域, 在下次连接前设置 `client->longHeader = (WstLongHttpHeader) {0};`.
- HTTP 和 WebSocket 逐项校验并写入自定义头. 校验或写入失败时记录告警, 跳过当前项并继续处理后续头域, 不主动上报 `CONNECT_ERROR`. 即使鉴权头被跳过, 请求仍会发送. POST 自动生成的 `Content-Length` 是必需字段, 写入失败时中止请求.

### 事件驱动

```c
int WstPoll(void);
```

- 在 `WstInit()` 成功后调用. 返回值原样来自 `lws_service()`, 按当前事件循环的约定处理, 不映射为 `WstErrorCode`. 默认轮询模式下遇到负值应停止轮询.
- 非阻塞: 内部为 `lws_service(context, -1)`, 无事件立即返回; 调用者需自行控制休眠节奏, 避免紧凑循环占满 CPU.
- 所有 API 与 `WstPoll()` 必须在同一线程调用.

### WebSocket 发送数据

```c
int WstSend(WstClient *wstClient);
```

- 请求可写通知. 在 `WST_MSGTYPE_WRITEABLE` 事件中, 向 `wstClient->sendBuf` 写入数据并设置 `*wstClient->sendBufLen`, 同时设置 `wstClient->bufDataType` 为 `LWS_WRITE_TEXT` 或 `LWS_WRITE_BINARY`.
- `sendBuf`/`sendBufLen`/`maxSendBufLen` 仅在该次 `WRITEABLE` 回调期间有效.
- 长度约束: 负数长度按 0 处理(不发送); 超过 `MAX_PAYLOAD_SIZE` 截断并告警.
- 发送长度为正时, 仅允许 `LWS_WRITE_TEXT` 和 `LWS_WRITE_BINARY`, 不能附加分片标志. 其他值会在可写回调中记录错误并丢弃本次数据, 连接保持可用. `WstSend()` 的同步返回值无法反映此错误.
- 客户端指针或 `wsi` 为空时返回 `WST_INPUT_NULL`. HTTP 请求或 `lws_callback_on_writable()` 返回 0 或负值时返回 `WST_FAILED`.
- `WST_SUCCESSFUL` 仅表示 lws 接受了调度请求, 不保证数据已写入或送达. 多次请求可能合并为一次 `WRITEABLE`, 业务层自行管理待发送队列.

### 断开连接

```c
int WstDisconnect(WstClient *client);
```

- 异步请求 lws 关闭. WebSocket 使用默认 1000 的 Close 帧, HTTP 请求不发送 WebSocket 帧.
- `wstClient->wsi` 保留到终结回调前或 `WSI_DESTROY` 处理时清空.
- 必须等到终结回调才能重连, 复用或释放 `WstClient`. 关闭期间不要调用 `WstSend()` 或 `WstDisconnect()`.
- 不支持自定义关闭状态码/原因, 也不提供对端关闭状态码/原因, 见 issue_list P1-01.
- `wsi` 为 NULL(未连接或已断开)时返回 `WST_INPUT_NULL`.

### 双向认证(mTLS)参考实现

当前库仅支持单向证书: `certPath` 只映射 `client_ssl_cert_filepath`, 没有设置客户端私钥和 CA, 无法完成 mTLS. 如需扩展, 可参考下面的字段映射和调用修改(当前仓库尚未实现).

1. `WstClient` 增加证书配置字段(示例):

```c
typedef struct {
    ...
    char caPath[WS_GENERAL_LEN_256];            // 校验服务端证书的 CA 文件路径
    char clientCertPath[WS_GENERAL_LEN_256];    // 客户端证书链文件路径
    char clientKeyPath[WS_GENERAL_LEN_256];     // 客户端私钥文件路径
    char clientKeyPassword[WS_GENERAL_LEN_256]; // 私钥口令, 无口令填空串
} WstClient;
```

2. 在 `create_vhost()` 中映射 lws 客户端 TLS 字段.

```c
if (caPath[0] != '\0') {
    create_info.client_ssl_ca_filepath = caPath;
}
if (clientCertPath[0] != '\0') {
    create_info.client_ssl_cert_filepath = clientCertPath;
}
if (clientKeyPath[0] != '\0') {
    create_info.client_ssl_private_key_filepath = clientKeyPath;
}
if (clientKeyPassword[0] != '\0') {
    create_info.client_ssl_private_key_password = clientKeyPassword;
}
```

3. 在 `WstConnect()` 设置 TLS 连接标志时开启证书校验.

```c
// 使用 CA 校验服务端证书链和主机名; 仅测试自签服务端时才考虑额外加 LCCSCF_ALLOW_SELFSIGNED
conn_info.ssl_connection = LCCSCF_USE_SSL;
```

注意事项:

- 若客户端证书与私钥合并在同一个 PEM 文件中, `clientCertPath` 与 `clientKeyPath` 可以指向同一路径; 更推荐分开存放.
- 当前 `WstConnect()` 按完整 `serverUri` 复用 TLS vhost. 同一 URI 切换 CA/证书/私钥配置会被复用逻辑忽略, 见 issue_list P1-04.
- 私钥文件建议权限 `0600`, 不要将私钥内容或口令写入日志.
- 参考代码只说明 lws 字段映射, 未在当前库中实现.

## 回调消息类型

| 消息类型 | 说明 |
|----------|------|
| `WST_MSGTYPE_INIT_SUCCESS` | 保留, 当前不触发 |
| `WST_MSGTYPE_CONNECT_SUCCESS` | 连接成功; `clientIp/Port`, `serverIp/Port` 已填写 |
| `WST_MSGTYPE_CONNECT_ERROR` | 连接失败; 错误原因在 `recvBuf`, 长度为 `recvBufLen`, 仅回调期间有效 |
| `WST_MSGTYPE_RECEIVED` | 收到数据; 文本会重组为完整消息后回调, 二进制按 lws 每次 RECEIVE 逐块回调且不提供消息边界, 见 issue_list P1-09 |
| `WST_MSGTYPE_WRITEABLE` | 可以发送; 向 `sendBuf` 填写数据并设置 `*sendBufLen`, 不发送则置 0 |
| `WST_MSGTYPE_DISCONNECTED` | WebSocket 已断开, 或本次 HTTP 请求已终结 |
| `WST_MSGTYPE_HTTP_RESPONSE_HEADER` | 收到一项 HTTP(S) 响应头, 当前字段在 `httpResponseHeader` |

### 回调返回值约定

- `EventCallback` 返回 `0`: 正常继续.
- `EventCallback` 返回负数(如 `-1`): 协议回调统一转换为 `-1`, 请求 lws 关闭连接.
- `EventCallback` 返回正数: 协议回调统一转换为 `0`, 不视为关闭请求.
- `WST_MSGTYPE_CONNECT_SUCCESS`: 返回负数会被 lws 视为拒绝建链, 后续上报 `WST_MSGTYPE_CONNECT_ERROR`, 不会上报 `WST_MSGTYPE_DISCONNECTED`.
- `WST_MSGTYPE_HTTP_RESPONSE_HEADER` 返回负数时停止上报并结束请求, 随后上报 `WST_MSGTYPE_CONNECT_ERROR`.
- `WST_MSGTYPE_RECEIVED`: 返回负数会在本次回调后关闭连接, 后续上报 `WST_MSGTYPE_DISCONNECTED`.
- `WST_MSGTYPE_WRITEABLE`: 返回负数会跳过本次发送并关闭连接; 返回正数按 `0` 处理, 本次发送照常进行.
- `WST_MSGTYPE_CONNECT_ERROR` 和 `WST_MSGTYPE_DISCONNECTED`: 属于终结事件, 连接已失败或已进入关闭流程; 返回值不会阻止关闭, 也不会再次触发关闭或重复终结事件.

### WstClient 字段所有权与生命周期约定

- 首次使用时先用 `WstClient client = {0};` 初始化整个对象, 再填写 `callbackIndex`, `serverUri`, `serverUriType` 和按需使用的 `certPath`, `customHeaders`, `httpMethod`. 发起连接后保持对象地址和 `callbackIndex` 不变.
- 库维护连接句柄 `wsi` 和本端及对端的地址与端口. 调用方不得改写或释放 `wsi`.
- 仅在 `WRITEABLE` 回调中使用发送字段. 写入前确认长度不超过 `maxSendBufLen`, 将数据写入 `sendBuf`, 设置 `*sendBufLen`. WebSocket 另需设置 `bufDataType`. 无数据时将 `*sendBufLen` 置 0. 不要替换, 释放或留存这两个指针.
- 仅在 `RECEIVED` 和 `CONNECT_ERROR` 回调中读取 `recvBuf`. 先检查指针和 `recvBufLen`, 按字节数读取, 不依赖 NUL 结尾. 需要保留数据或错误原因时, 在回调返回前复制. 返回后即使指针非空也不可继续读取. 只有 `RECEIVED` 提供接收数据类型, `CONNECT_ERROR` 不设置 `bufDataType`.
- 终结回调前清空当前连接的 `wsi` 和发送指针. `DISCONNECTED` 同时清空接收指针. `CONNECT_ERROR` 的接收指针仅在回调内有效. 终结回调内可以释放或复用该 `WstClient`.
- 非终结事件 `CONNECT_SUCCESS`, `RECEIVED`, `WRITEABLE`, `HTTP_RESPONSE_HEADER` 回调期间, `WstClient` 必须保持有效, 不可释放或复用, 直到收到终结事件.
- 主动调用 `WstDisconnect()` 后, `wsi` 在终结事件前保持非空. 期间 `WstClient` 也必须保持有效, 不可提前释放或复用.
- 终结事件回调期间调用 `WstSend()` / `WstDisconnect()` 会因 `wsi` 为空返回 `WST_INPUT_NULL`.
- 会话归属唯一来源是 `WstConnect` 作为 opaque 传入 lws 的 `WstClient`. 回调中通过 `lws_get_opaque_user_data()` 取回, 终结事件前解除绑定, 忽略已解绑连接的重复通知.

### WebSocket 事件顺序

- `WstConnect()` 返回成功后, 要么 `CONNECT_SUCCESS`, 要么 `CONNECT_ERROR`; 两者与 `DISCONNECTED` 在连接失败路径上互斥.
- 建链成功后: `WRITEABLE`/`RECEIVED` 按需触发; 连接断开后最多上报一次 `DISCONNECTED`.
- `CONNECT_SUCCESS` 回调返回负数时, lws 按拒绝建链处理, 后续上报 `CONNECT_ERROR`.
- 断开或失败后收到终结事件时 `wstClient->wsi` 被清空, 之后 `WstSend()`/`WstDisconnect()` 返回 `WST_INPUT_NULL`; 主动 `WstDisconnect()` 后到 `DISCONNECTED` 前 `wsi` 仍非空.
- 调用方根据连接事件和主动关闭请求判断能否发送. 仅检查 `wsi` 无法区分建链中, 已连接和异步关闭中.

### 错误码

| 错误码 | 值 | 含义 |
|--------|----|------|
| `WST_FAILED` | -1 | 通用失败; 协议回调内部亦用 -1 表示断开 |
| `WST_SUCCESSFUL` | 0 | 成功 |
| `WST_INPUT_NULL` | 1 | 入参为 NULL 或连接不存在 |
| `WST_DOUBLE_INIT` | 2 | 重复初始化 |
| `WST_CREATE_CONTEXT_FAILED` | 3 | 创建 context 失败 |
| `WST_CONNECT_FAILED` | 4 | 输入校验失败或建链发起失败 |
| `WST_CONNECT_FAILED_IP_TYPE_WRONG` | 5 | `serverUriType` 超出 [URI_TYPE_IPV4, URI_TYPE_BUTT) |
| `WST_ALREADY_CONNECTED` | 6 | 重复建链被拒绝 |

### 内存与限制

- `pt_serv_buf_size` 和 `max_http_header_data` 分别设置为 16384 字节, 需容纳长头域及其余头域和协议开销. 长头域不占用正文或 WebSocket 消息的长度配额.

- `MAX_PAYLOAD_SIZE` = 10240: 即 lws `rx_buffer_size`, 单次 RECEIVE 回调最大投递字节数.
- `MAX_MESSAGE_SIZE` = 102400: 文本消息重组上限; 超限整条消息被丢弃(仅日志, 无错误事件).
- WebSocket 每连接 `SessionData` 固定约 110KB(发送缓冲约 10KB + 文本缓存约 100KB), 见 issue_list P1-13. HTTP 每请求 `HttpSessionData` 约 10KB, 发送后复用缓冲区读取响应.
- 连接超时默认 3 秒, 见 issue_list P1-13.

### 日志说明

- 发送文本 payload 与完整 `serverUri` 会原样写入日志, 可能包含敏感信息; 该行为按要求保留, 代码内已加风险备注.
- 库日志尽量携带 `idx N` 前缀, `N` 为 `WstClient.callbackIndex`, 用于标识上层业务会话.
- `WstInit()` 设置的日志级别作用于进程内 lws 全局.

## 使用示例

```c
static WstClient g_client[1] = {0}; // 在异步连接期间保持对象有效.

int MyCallback(unsigned short callbackIndex, int msgType)
{
    WstClient *client = &g_client[callbackIndex];
    switch (msgType) {
        case WST_MSGTYPE_CONNECT_SUCCESS:
            if (WstSend(client) != WST_SUCCESSFUL) {
                return -1; // 示例在首次调度失败时终止建链.
            }
            break;
        case WST_MSGTYPE_WRITEABLE:
            // 填写要发送的数据
            memcpy(client->sendBuf, "hello", 5);
            *client->sendBufLen = 5;
            client->bufDataType = LWS_WRITE_TEXT;
            break;
        case WST_MSGTYPE_RECEIVED:
            // client->recvBuf / client->recvBufLen 含接收到的数据
            break;
        case WST_MSGTYPE_DISCONNECTED:
            // 连接已断开, 返回值不会改变关闭流程
            break;
    }
    return 0;
}

// 初始化与连接
WstInit(MyCallback, NULL);
g_client[0].callbackIndex = 0;
snprintf(g_client[0].serverUri, WS_GENERAL_LEN_256, "wss://192.168.1.1:8001/ws");
WstConnect(&g_client[0]);

while (WstPoll() >= 0) {
    usleep(1000); // Linux 示例使用 <unistd.h>, 每轮休眠 1 ms 以避免忙等.
}
```

## 自测程序

`ws-utils-dt.c` 在同进程内拉起一个 ws/wss echo 服务端. 后续针对 `ws-utils.c` 的回归用例统一放在 `ws-utils-dt.c`. 在构建目录显式构建并运行自测, 检查 `Tests failed: 0` 并确认 TLS 用例已执行.

```sh
cmake --build . --target ws-client-tools-dt
./bin/ws-client-tools-dt
```

现有用例覆盖以下场景.

- 参数校验: `WstInit/WstConnect/WstSend/WstDisconnect` 的 NULL/越界场景
- 事件循环覆盖初始化后的轮询返回值和同一轮内重复提交可写请求.
- HTTP 和 HTTPS 覆盖 GET 多次读取, POST 二进制回显, 自定义头和终结事件去重. HTTP 还覆盖 JSON 正文, 类型优先级, 非法类型, 空 POST, 长度超限, 不可达端口, 响应头前断开和接收回调中止.
- HTTP 和 HTTPS 心跳由服务端分别统计 TCP 建连数和请求数, 检查默认独立建连, 连续三次 GET 复用一条 TCP 连接, 超时后新建连接, 以及实际收到的 `Host`.
- HTTP 和 HTTPS 的 POST 返回 201 和空正文, 在响应头事件中复制 10240 字节私有头, 改名后分别发起 WS 和 WSS 握手, 服务端按字节核对. 另检查标准头, 空值, 同名首值, 回调顺序, 403 响应和业务中止响应头上报.
- 生命周期: 建链, 不可达端口的 CONNECT_ERROR, 非法 URI, 主动断开, 服务端发起断开
- 数据收发: 文本, 二进制, 最大载荷, 空写(不填数据不报错), 子路径 + 查询串
- 发送长度收敛: 负数置 0, 超限截断到 `MAX_PAYLOAD_SIZE`
- 发送类型校验覆盖附加 `LWS_WRITE_NO_FIN` 的非法类型, 验证服务端仅收到同一连接上的后续合法消息.
- 文本超限丢弃: 超限分片消息被整体丢弃, 后续正常消息不受影响
- 回调返回值: 各事件回调返回正数/负数时的归一化与关闭行为
- URI 和握手覆盖非法端口, 主机和方括号, 255 字节 URI, 省略路径的查询串及实际收到的 `Host` 和 `Origin`. 开启 IPv6 时用 `::1` 验证, TLS 可用时同时验证 wss.
- 自定义头域覆盖名称和值的边界, 8 项满容量, 跳过非法项后继续握手, 以及异步连接发起后填写头域.
- 多并发: 5 路连接独立 echo
- vhost 选择覆盖明文域名和 IP 共用 `default`, TLS 完整 URI 命名和同 URI 重连复用.
- TLS: wss + 自签证书
- 性能: 100 次 round-trip 计时

尚未覆盖: 正常文本分片重组, 大二进制消息多次 RECEIVE, TLS 错误证书, Close 状态码/原因等, 见 issue_list P2-03.

服务端使用端口 17681 (ws) 与 17682 (wss), 证书自动从常见路径查找, 找不到则打印 `[SKIP]` 并跳过 wss 用例, 见 issue_list P2-02.

## TODO

1. 在 `SessionData` 中保存 `WstClient *client`, 回调通过 `user` 访问, 终结事件前清空, 以解除 `WstClient` 与 `opaque_user_data` 的生命周期耦合. 需要搞清楚lws_set_opaque_user_data的生命周期。
2. WstInit返回 lws_context*指针, 以实现多线程, 每个线程都调用WstInit和WstPoll.
3. g_eventCallback由全局改为WstClient的结构体成员, 因为回调函数可能不一样.
4. g_contextInfo由全局改为参数传递, 全局的意义可能不大.
5. 确认connect error和connect close 不可能先后出现

## issue_list.md模板
1.问题清单描述
2.问题列表
```
| ID | 级别 | 状态 | 摘要 |
```
状态只需要几种，不要太多。

3.问题详情
```
问题状态：
代码位置：
问题详情：
修改建议：
决策结果：
人工解释：
```
