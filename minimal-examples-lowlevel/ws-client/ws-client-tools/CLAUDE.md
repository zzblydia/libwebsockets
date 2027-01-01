# ws-client-tools

以下说明适用于 `minimal-examples-lowlevel/ws-client/ws-client-tools/`. 公开接口和字段容量见该目录的 `README.md` 与 `ws-utils.h`.

## 修改流程

修改代码前先列出计划, 等用户同意后实施.

`ws-utils-main.c` 由人工维护, 随 `ws-client-tools` 默认编译. Agent 修改工具实现后, 在 `ws-utils-dt.c` 中维护所需的自测用例, 按本地回归步骤显式构建并运行 `ws-client-tools-dt`.

问题解决后, 从 `tmp/issue_list.md` 的表格和详情中删除对应条目, 并清理 README 中指向该条目的引用. 保留待决策, 待实测和保持现状的条目及其原 ID.

## C 代码格式

- 行宽上限为 120 列. 代码和 `//` 注释能在 120 列内共存时, 注释放在右侧, 与代码之间留 1 个空格. 否则注释放在所说明代码的上一行.
- 代码超过 120 列时, 在上限内尽量填满第一行, 在合适的语法边界换行. 续行相对首行多缩进 4 个空格.
- 工具实现和内置自测中的 `if` 分支即使只有一条语句也加大括号. 左大括号放在条件结束的行尾, 分支体缩进 4 个空格. 补齐现有写法后, 检查原有语句和分支归属, 再运行本地回归.

## 客户端 context 生命周期 (P1-11)

1. `WstInit()` 成功创建全局 `g_context` 后, 该 context 持续到进程退出. 再次调用 `WstInit()` 时, 有效参数下返回 `WST_DOUBLE_INIT`.
2. `WstDisconnect()` 只请求关闭指定连接. 最后一条连接关闭后仍保留 context 和 TLS vhost, 后续连接继续使用该 context.
3. 按设计不增加进程内销毁和重新初始化 context 的接口.

## URI 解析与握手头处理

1. `WstConnect()` 拒绝重复连接和越界的 serverUriType. 调用方保证 serverUri 和 certPath 在数组内以 NUL 结尾.
2. 第 3 步由 `ParseServerUrl()` 识别四种小写 scheme, 校验主机与端口, 分离路径和 query. 空路径补 /. 解析结果提供协议和实际地址类型.
3. 第 4 步由 `WstConnect()` 填充连接参数, IPv6 socket 使用裸地址, Host 和 Origin 的 authority 使用方括号. 明文使用 default, TLS 按完整 URI 查找或创建 vhost. 第 5 步运行完整回环自测, 同步 README 和评审清单.
4. P1-07. 处理 `LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER` 时读取当前自定义头, 逐项校验数组边界, HTTP token 和控制字符. 空名称终止列表, 保留兼容的尾随冒号. 校验失败记录索引并跳过该项, 后续头域照常处理. 自测覆盖连接发起后才填写头域的情况.
5. 适配 v4.3.3 时, lws 添加头域失败可能已经写入部分名称. HTTP 和 WebSocket 统一在 `append_custom_headers()` 中为每项使用临时写指针, 成功才更新请求头末尾. 写入失败时告警并跳过该项, 日志记录连接和头域索引, 不记录值. 后续头域继续处理.
6. 移除 `WstCallback()` 和 `http_prepare_request()` 中由自定义头失败触发的 `CONNECT_ERROR` 路径. POST 自动生成的 `Content-Length` 仍须写入成功. 真实连接错误继续由原终结路径处理.
7. 验证时分别覆盖自定义头校验失败和写入空间不足, 检查后续有效头域仍可送达, 未因失败项主动上报连接错误. 普通 HTTP 收到 401 或 403 时可通过响应头回调读取状态码, WebSocket 升级被拒绝会导致握手失败.

### 内部辅助函数拆分

1. 将 `ParseServerUrl()` 及其主机和域名解析函数, HTTP 头域校验和匹配函数移入 `ws-utils-internal.c`. 共用的 ASCII 字符判断仍为文件内函数.
2. 将 `ws_GetAddrInfo()` 整体移入同一文件. 调用方显式传入原有的 `g_context`, 保留参数检查, 日志和 IPv4/IPv6 地址读取流程.
3. 在 `ws-utils-internal.h` 声明跨文件使用的辅助函数, scheme 常量和地址方向, 在 CMake 目标中加入新源文件. 按本地回归步骤验证.

## 发送类型校验 (P1-15)

1. `ws_client_callback_writeable()` 先处理业务回调返回值和发送长度. 保留负返回值断开连接和零长度跳过发送的行为.
2. 长度为正时, 在记录载荷和调用 `lws_write()` 前检查 `bufDataType`. 只接受 `LWS_WRITE_TEXT` 和 `LWS_WRITE_BINARY`. 其他值记录错误并返回 `WST_SUCCESSFUL`, 丢弃本次数据并保持连接.
3. `test_invalid_send_type()` 先提交带 `LWS_WRITE_NO_FIN` 的文本, 再发送合法文本. 核对回显内容和服务端接收字节数, 确认只有合法消息送达.

## 可写请求, 二进制接收与轮询 (P1-08, P1-09, P1-12)

1. `WstSend()` 对空客户端或空 `wsi` 返回 `WST_INPUT_NULL`. `lws_callback_on_writable()` 返回正值时报告 `WST_SUCCESSFUL`, 否则报告 `WST_FAILED`. 请求可以合并, 调度结果无法确认消息送达. 调用方在连接成功后发送, 开始关闭时停止发送.
2. 二进制消息继续逐块回调, 不增加消息边界字段或重组逻辑.
3. 头文件和实现统一使用 `int WstPoll(void)`, 直接返回 `lws_service(g_context, -1)` 的结果. 自测覆盖初始化后的轮询结果和重复调度.

## WstClient 字段生命周期 (P1-10)

1. 保留现有结构体和回调接口. 在 `ws-utils.h` 和 README 中说明整个对象首次使用时零初始化, WebSocket 连接期间保持对象地址和索引不变, 进入终结回调后才可释放或复用.
2. `WRITEABLE` 期间, 调用方先检查容量再写入借用的发送缓冲区, 设置实际字节数和发送类型. 指针由库维护.
3. `RECEIVED` 和 `CONNECT_ERROR` 期间, 调用方按长度读取借用的接收数据或错误原因. 如需留存, 在回调内复制. 返回后指针可能仍非空, 但已失效. 终结回调内可以释放对象, 库不能在回调返回后再访问对象清理指针.

## 指定客户端本端 IP 和端口

1. 在 `WstConnect()` 前将网卡名或本端 IP 写入 `clientIp`, 并以 NUL 结尾. 建立新 socket 时通过 `lws_client_connect_info.iface` 绑定, 留空由系统选择. 查询成功后回填实际 IP. 重连时如需按网卡名绑定, 重新填写网卡名. 如需由系统选择, 将 `clientIp[0]` 置为 0.
2. `clientPort` 接收实际本端端口. `conn_info.local_port = wstClient->clientPort` 保留为注释, libwebsockets v4.4.0 起支持该字段.

## 回调索引 (已完成)

1. 原 153 行的 TODO "callbackIndex 定义没有意义" 和原 198 行的 TODO "callbackIndex 定义无意义" 已处理. 连接失败, 建立成功和关闭回调均直接使用 `wstClient->callbackIndex` 记录日志或投递事件.
2. 终结事件仍先解绑 opaque, 再调用业务回调并直接返回. 业务层可在回调中释放或复用客户端, 返回后不得再访问该对象.

## 本地回归

在仓库根目录执行以下命令. 需允许本地回环连接, 确保端口 17681 和 17682 空闲. 检查输出中 `Tests failed` 为 0, 并确认 TLS 用例未跳过.

```sh
cmake --fresh -S . -B build-wst-check -DLWS_WITH_MINIMAL_EXAMPLES=ON -DLWS_WITH_HTTP3=OFF -DLWS_WITH_NETLINK=OFF -DLWS_IPV6=ON
cmake --build build-wst-check --target ws-client-tools-dt -j6
(cd build-wst-check && ./bin/ws-client-tools-dt)
```

## HTTP 和 HTTPS 请求

1. `WstConnect()` 在创建 vhost 前校验 `httpMethod`. 清零时默认 POST, 显式指定 `WST_HTTP_GET` 时使用 GET. 两种协议均绑定 `HttpCallback`. 禁止自动跟随重定向, 避免向其他地址重发自定义头或正文.
2. 在 `CLIENT_APPEND_HANDSHAKE_HEADER` 中, GET 只追加自定义头. POST 先用一次 `WRITEABLE` 获取 `httpContentType` 和正文, 校验实际长度在 0 到 `MAX_PAYLOAD_SIZE` 之间. 负返回值或长度非法时上报一次 `CONNECT_ERROR`. 优先写入必需的 `Content-Length`, 再写入可选的 MIME 类型和自定义头. `httpContentType` 为空或未写入时允许使用自定义的 `Content-Type`. 两种方法均跳过重复类型, 自定义的 `Content-Length` 和 `Transfer-Encoding`.
3. 非空 POST 标记正文待发送并调度可写. `CLIENT_HTTP_WRITEABLE` 清除待发送标记并用 `LWS_WRITE_HTTP_FINAL` 写一次正文. 额外可写通知不重复发送. `WstSend()` 拒绝为 HTTP 追加数据.
4. 收到 `ESTABLISHED_CLIENT_HTTP` 时先保存 `httpStatusCode`, 逐项上报 `HTTP_RESPONSE_HEADER`, 再复用地址查询和 `CONNECT_SUCCESS`. `RECEIVE_CLIENT_HTTP` 调用 `lws_http_client_read()`, `RECEIVE_CLIENT_HTTP_READ` 将正文按二进制块交付给 `RECEIVED`.
5. `http_prepare_request()` 和 `HttpCallback()` 的本地错误分支直接调用 `ws_client_callback_connect_error()` 传递错误原因, 随即返回 `WST_FAILED`. 连接错误或响应头前断开时通知 `CONNECT_ERROR`. 响应完成或已建立后关闭时通知 `DISCONNECTED`. 终结回调前清空句柄并解绑 opaque, 后续事件不重复通知.
6. 运行本地回归. HTTP 和 HTTPS 均检查 GET 多次读取, 含 NUL 字节的 POST 回显, 头域和终结事件. HTTP 另检查空 POST, 长度超限, 不可达端口, 提前关闭和业务中止接收.

### HTTP/1.1 正常回调顺序

以下以非空 POST 和带定长正文的响应为例. 左侧是 lws 事件, 右侧是业务回调或调用的 API.

```text
CLIENT_APPEND_HANDSHAKE_HEADER
    WRITEABLE                         业务层填写 MIME 类型和请求体, 库确定 Content-Length
CLIENT_HTTP_WRITEABLE
    lws_write()                       发送请求体
ESTABLISHED_CLIENT_HTTP
    HTTP_RESPONSE_HEADER              逐项上报, 业务层按需复制字段
    CONNECT_SUCCESS                   判断 httpStatusCode, 可使用已保存的字段
RECEIVE_CLIENT_HTTP                   可重复
    lws_http_client_read()
        RECEIVE_CLIENT_HTTP_READ      每块正文触发一次
            RECEIVED
        COMPLETED_CLIENT_HTTP         最后一块处理完毕
            DISCONNECTED              先清空 wsi 并解绑 opaque
CLOSED_CLIENT_HTTP                    已解绑时不重复通知
```

GET 跳过取正文和发正文两步. 空 POST 仍取一次正文, 长度为 0 时无需发送正文. 响应无正文时可从响应头直接进入完成事件.

### HTTP GET 心跳复用

1. 在 `WstClient` 末尾增加 `uint16_t httpKeepWarmSecs`. 零初始化时禁用复用, POST 和 WebSocket 忽略此字段. GET 非零时设置 `LCCSCF_PIPELINE` 和 `keep_warm_secs`. 业务层决定心跳周期, 每次独立调用 `WstConnect()`.
2. 兼容处理仅在 ws-client-tools 内实现和验证, 禁止修改 v4.3.3 源码以通过测试. 该版本默认构建按 `host` 保存连接却按 `address` 查找. 开启复用的域名和 IPv4 GET 将两者设为同一地址, 端口通过 `port` 传入. 服务端依赖 Host 中的端口时应禁用复用. IPv6 保留带方括号和端口的 Host, 该版本可能无法匹配.
   编译启用 `LWS_WITH_SOCKS5` 时直连按地址匹配, 保留带端口的 Host. 使用独立的 vhost 避免心跳匹配已发送 Connection: close 的普通请求. HTTP 复用同一个心跳 vhost, HTTPS 使用带前缀的完整 URI 命名.
3. HTTP 响应完成后解绑客户端, 通知一次 `DISCONNECTED` 并向 lws 返回 0, 让 lws 负责底层连接的空闲超时和复用. 旧连接关闭时由于 opaque 已解绑, 不重复通知业务层.
4. 本机回环分别验证 HTTP 和 HTTPS. 统计服务端 TCP accept 次数和 GET 次数, 验证默认两次独立建连, 启用后连续三次只建一条连接, 超过 1 秒空闲期限后再发起一次请求会重新建连. 检查每次请求的 Host, 状态码和终结回调次数.

### HTTP 响应头和跨连接传递长头域

1. 构建自测程序要求启用 `LWS_WITH_CUSTOM_HEADERS`. v4.3.3 私有头读取接口不支持 HTTP/2 子流, HTTP 客户端指定 HTTP/1.1. 在客户端和本地测试服务端分别设置 `pt_serv_buf_size` 和 `max_http_header_data` 为 16384 字节, 为 10240 字节的值和其余头域留出空间. 正文和 WebSocket 消息限制不变.
2. `WstConnect()` 拒绝重复连接后再清零新请求的 `httpStatusCode`. 收到 HTTP 响应后状态码保留至下次发起连接. 在 `WstClientMsgType` 末尾追加 `WST_MSGTYPE_HTTP_RESPONSE_HEADER`, 沿用 `EventCallback` 和 `callbackIndex` 投递.
3. 对内置头读取首个 fragment. 使用 `lws_hdr_custom_name_foreach()` 遍历私有头, 按名称去重后用 `lws_hdr_custom_copy()` 取得首值. 通过 `WstClient.httpResponseHeader` 提供小写名称, 值和字节数, 名称长度不含尾随冒号. 当前回调返回前由业务层按需复制, 回调结束后清空事件指针. 回调返回负数时停止上报并通知 `CONNECT_ERROR`.
4. 业务层在 `CONNECT_SUCCESS` 中判断状态码, 使用已保存的值并指定下一次请求的字段名. `WstClient.longHeader` 借用业务层缓冲区, 在发起连接前填写并保持到建立成功或收到终结事件. WebSocket 配置长头域时禁止自动跟随重定向. 复用前由业务层更新或清空此字段. 工具层不保存厂商配置或管理 token.
5. HTTP 和 WebSocket 共用头域校验和追加逻辑. 长头域按显式长度发送, 随后处理原有 8 项短头域. 可选头域失败只告警并跳过, 不记录值. HTTP 请求体的长度仍由工具层控制.
6. 在 `ws-utils-dt.c` 验证 POST 收到 201 和空正文时复制长私有头, 改名后通过 WS 和 WSS 发送并逐字节校验. 同时检查内置头, 空值, 同名首值, 403 响应, 事件顺序和业务中止上报. 按本地回归步骤验证.
