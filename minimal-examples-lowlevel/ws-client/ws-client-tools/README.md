# ws-client-tools

基于 libwebsockets v4.3.3 适配的 WebSocket 客户端工具库(当前随主仓库 5.x 构建), 提供简洁的回调驱动接口.

用于业务层通过本接口完成 TTS/ASR/推送媒体流/接收媒体流等业务.

## 文件列表

| 文件 | 说明 |
|------|------|
| `ws-utils.h` | 公共头文件, 定义结构体, 错误码, 消息类型, 函数接口 |
| `ws-utils.c` | 工具实现 |
| `ws-utils-main.c` | 调用示例 + 全量自测(内置 echo 服务端) |
| `issue_list.md` | 评审问题清单与修复状态 |

## 构建

```bash
cmake .. -DCMAKE_BUILD_TYPE=DEBUG -DLWS_WITH_MINIMAL_EXAMPLES=ON -DLWS_WITH_NETLINK=OFF -DLWS_WITH_IPV6=ON -DLWS_WITH_ASYNC_DNS=ON
make ws-client-tools
```

本示例要求 `LWS_ROLE_WS` 与 `LWS_WITH_SERVER`(内置测试服务端), 纯客户端构建暂不支持, 见 issue_list P2-01.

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

- 填写 `WstClient.serverUri`(完整 URI, 如 `wss://ip:port/path`, 需 NUL 结尾)后调用; `serverUriType` 需与 URI 一致(当前不自动判定).
- 连接为异步: 成功上报 `WST_MSGTYPE_CONNECT_SUCCESS`, 失败上报 `WST_MSGTYPE_CONNECT_ERROR`(之后不会再收到 `WST_MSGTYPE_DISCONNECTED`).
- 设计决策: 不引入显式状态机; 连接可用性以 `wsi != NULL` 为判断. 重复调用 `WstConnect` 会返回 `WST_ALREADY_CONNECTED` 并打印 error 日志, 旧连接不受影响, 见 issue_list P0-01.
- TLS 连接(`wss://` / `https://`)会按 URI 创建/复用 vhost; 默认关闭服务器证书与主机名校验(测试用途), 生产需自行收紧, 见 issue_list P1-02/P1-04.
- `certPath` 当前只映射客户端证书文件路径; 双向认证(私钥/CA)未完整支持, 见 issue_list P1-03.
- `WstSend()`/`WstDisconnect()` 只检查 `wsi` 非 NULL. 建议只在收到 `CONNECT_SUCCESS` 后发送, 见 issue_list P0-01/P1-08.

### 事件驱动

```c
void WstPoll(void);
```

- 必须在 `WstInit` 之后调用.
- 非阻塞: 内部为 `lws_service(context, -1)`, 无事件立即返回; 调用者需自行控制休眠节奏, 避免紧凑循环占满 CPU.
- 所有 API 与 `WstPoll()` 必须在同一线程调用.

### 发送数据

```c
int WstSend(WstClient *wstClient);
```

- 触发一次可写回调. 在 `WST_MSGTYPE_WRITEABLE` 事件中, 向 `wstClient->sendBuf` 写入数据并设置 `*wstClient->sendBufLen`; 同时设置 `wstClient->bufDataType` 为 `LWS_WRITE_TEXT` 或 `LWS_WRITE_BINARY`.
- `sendBuf`/`sendBufLen`/`maxSendBufLen` 仅在该次 `WRITEABLE` 回调期间有效.
- 长度约束: 负数长度按 0 处理(不发送); 超过 `MAX_PAYLOAD_SIZE` 截断并告警.
- 多次 `WstSend` 会合并为一次 `WRITEABLE`, 没有排队/背压语义, 见 issue_list P2-07.
- `wsi` 为 NULL(未连接或已断开)时返回 `WST_INPUT_NULL`.

### 断开连接

```c
int WstDisconnect(WstClient *client);
```

- 异步断开; lws 会发送默认 1000 的 Close 帧.
- 不支持自定义关闭状态码/原因, 也不提供对端关闭状态码/原因, 见 issue_list P1-01.
- `wsi` 为 NULL 时返回 `WST_INPUT_NULL`.

## 回调消息类型

| 消息类型 | 说明 |
|----------|------|
| `WST_MSGTYPE_INIT_SUCCESS` | 保留, 当前不触发 |
| `WST_MSGTYPE_CONNECT_SUCCESS` | 连接成功; `clientIp/Port`, `serverIp/Port` 已填写 |
| `WST_MSGTYPE_CONNECT_ERROR` | 连接失败; 错误原因在 `recvBuf`, 长度为 `recvBufLen`, 仅回调期间有效 |
| `WST_MSGTYPE_RECEIVED` | 收到数据; 文本会重组为完整消息后回调, 二进制按 lws 每次 RECEIVE 逐块回调且不提供消息边界, 见 issue_list P1-09 |
| `WST_MSGTYPE_WRITEABLE` | 可以发送; 向 `sendBuf` 填写数据并设置 `*sendBufLen`, 不发送则置 0 |
| `WST_MSGTYPE_DISCONNECTED` | 连接已断开 |

### 回调返回值约定

- `EventCallback` 返回 `0`: 正常继续.
- `EventCallback` 返回负数(如 `-1`): 协议回调统一转换为 `-1`, 请求 lws 关闭连接.
- `EventCallback` 返回正数: 协议回调统一转换为 `0`, 不视为关闭请求.
- `WST_MSGTYPE_CONNECT_SUCCESS`: 返回负数会被 lws 视为拒绝建链, 后续上报 `WST_MSGTYPE_CONNECT_ERROR`, 不会上报 `WST_MSGTYPE_DISCONNECTED`.
- `WST_MSGTYPE_RECEIVED`: 返回负数会在本次回调后关闭连接, 后续上报 `WST_MSGTYPE_DISCONNECTED`.
- `WST_MSGTYPE_WRITEABLE`: 返回负数会跳过本次发送并关闭连接; 返回正数按 `0` 处理, 本次发送照常进行.
- `WST_MSGTYPE_CONNECT_ERROR` 和 `WST_MSGTYPE_DISCONNECTED`: 属于终结事件, 连接已失败或已进入关闭流程; 返回值不会阻止关闭, 也不会再次触发关闭或重复终结事件.

### WstClient 字段所有权与生命周期约定

- 调用者负责填写的配置字段: `callbackIndex`, `serverUri`, `serverUriType`, `certPath`, `customHeaders`.
- 库维护的运行时字段: `wsi`, `clientIp/Port`, `serverIp/Port`, `bufDataType`, `sendBuf/sendBufLen/maxSendBufLen`, `recvBuf/recvBufLen`. `recvBuf`/`sendBuf` 仅在对应事件回调期间有效.
- 终结事件 `CONNECT_ERROR` 和 `DISCONNECTED` 回调期间, 库已清空 `wstClient->wsi` 及收发缓冲区指针, 回调内可以释放或复用该 `WstClient`.
- 非终结事件 `CONNECT_SUCCESS`, `RECEIVED`, `WRITEABLE` 回调期间, `WstClient` 必须保持有效, 不可释放或复用, 直到收到终结事件.
- 终结事件回调期间调用 `WstSend()` / `WstDisconnect()` 会因 `wsi` 为空返回 `WST_INPUT_NULL`.
- 会话归属唯一来源是 `WstConnect` 作为 opaque 传入 lws 的 `WstClient`, 本库回调中通过 `lws_get_opaque_user_data()` 取回; 正常路径下必然可取到, 取回为 NULL 属于库内部 bug, 库会记录错误并关闭连接以暴露问题.
- `WstClient` 无初始化函数, 调用者需先清零/初始化(尤其 `customHeaders`, 以 `name` 空字符串表示结束), 见 issue_list P1-10.

### 事件顺序(当前实现)

- `WstConnect()` 之后: 要么 `CONNECT_SUCCESS`, 要么 `CONNECT_ERROR`; 两者与 `DISCONNECTED` 在连接失败路径上互斥.
- 建链成功后: `WRITEABLE`/`RECEIVED` 按需触发; 连接断开后最多上报一次 `DISCONNECTED`.
- `CONNECT_SUCCESS` 回调返回负数时, lws 按拒绝建链处理, 后续上报 `CONNECT_ERROR`.
- 断开或失败后 `wstClient->wsi` 被清空, `WstSend()`/`WstDisconnect()` 返回 `WST_INPUT_NULL`.
- 设计决策: 不引入显式状态机; 可用性判断依赖 `wsi` 是否非 NULL. 重复 `WstConnect` 会返回 `WST_ALREADY_CONNECTED`, 见 issue_list P0-01/P1-08.

### 错误码

| 错误码 | 值 | 含义 |
|--------|----|------|
| `WST_FAILED` | -1 | 通用失败; 协议回调内部亦用 -1 表示断开 |
| `WST_SUCCESSFUL` | 0 | 成功 |
| `WST_INPUT_NULL` | 1 | 入参为 NULL 或连接不存在 |
| `WST_DOUBLE_INIT` | 2 | 重复初始化 |
| `WST_CREATE_CONTEXT_FAILED` | 3 | 创建 context 失败 |
| `WST_CONNECT_FAILED` | 4 | 建链发起失败 |
| `WST_CONNECT_FAILED_IP_TYPE_WRONG` | 5 | `serverUriType` 越界 |
| `WST_ALREADY_CONNECTED` | 6 | 已有活跃连接, 重复建链被拒绝 |

### 内存与限制

- `MAX_PAYLOAD_SIZE` = 10240: 即 lws `rx_buffer_size`, 单次 RECEIVE 回调最大投递字节数.
- `MAX_MESSAGE_SIZE` = 102400: 文本消息重组上限; 超限整条消息被丢弃(仅日志, 无错误事件), 见 issue_list P0-03.
- 每连接 `SessionData` 固定约 110KB(发送缓冲约 10KB + 文本缓存约 100KB), 见 issue_list P1-13.
- 连接超时默认 3 秒, 见 issue_list P1-13.

### 日志说明

- 发送文本 payload 与完整 `serverUri` 会原样写入日志, 可能包含敏感信息; 该行为按要求保留, 代码内已加风险备注, 见 issue_list P0-05.
- 库日志尽量携带 `[idx N]` 前缀, `N` 为 `WstClient.callbackIndex`, 用于标识上层业务会话.
- `WstInit()` 设置的日志级别作用于进程内 lws 全局.

## 使用示例

```c
int MyCallback(unsigned short callbackIndex, int msgType)
{
    WstClient *client = &g_client[callbackIndex];
    switch (msgType) {
        case WST_MSGTYPE_CONNECT_SUCCESS:
            WstSend(client);  // 触发一次可写回调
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

while (1) { WstPoll(); }
```

## 自测程序

`ws-utils-main.c` 在同进程内拉起一个 ws/wss echo 服务端, 对 `ws-utils.c` 做端到端测试. 直接运行 `./bin/ws-client-tools`, 期望 `Tests failed: 0`. 覆盖:

- 参数校验: `WstInit/WstConnect/WstSend/WstDisconnect` 的 NULL/越界场景
- 生命周期: 建链, 不可达端口的 CONNECT_ERROR, 非法 URI, 主动断开, 服务端发起断开
- 数据收发: 文本, 二进制, 最大载荷, 空写(不填数据不报错), 子路径 + 查询串
- 发送长度收敛: 负数置 0, 超限截断到 `MAX_PAYLOAD_SIZE`
- 文本超限丢弃: 超限分片消息被整体丢弃, 后续正常消息不受影响
- 回调返回值: 各事件回调返回正数/负数时的归一化与关闭行为
- 自定义头域: 握手附加 HTTP 头并由服务端校验
- 多并发: 5 路连接独立 echo
- TLS: wss + 自签证书
- 性能: 100 次 round-trip 计时

尚未覆盖: 正常文本分片重组, 大二进制消息多次 RECEIVE, 重复连接/重连, TLS 错误证书, Close 状态码/原因等, 见 issue_list P2-03.

服务端使用端口 17681 (ws) 与 17682 (wss), 证书自动从常见路径查找, 找不到则打印 `[SKIP]` 并跳过 wss 用例, 见 issue_list P2-02.

## TODO

1. 在 `SessionData` 中保存 `WstClient *client`, 回调通过 `user` 访问, 终结事件前清空, 以解除 `WstClient` 与 `opaque_user_data` 的生命周期耦合.
2. WstInit返回 lws_context*指针, 以实现多线程, 每个线程都调用WstInit和WstPoll.
3. g_eventCallback由全局改为WstClient的结构体成员, 因为回调函数可能不一样.
4. g_contextInfo由全局改为参数传递, 全局的意义可能不大.
5. 当前ws和http协议的回调函数相同, 实际上回调事件不同, 应该使用不同的回调函数.
