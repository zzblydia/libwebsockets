# ws-client-tools 评审问题清单

- 评审对象: `minimal-examples-lowlevel/ws-client/ws-client-tools/`
  - `ws-utils.h`, `ws-utils.c`, `ws-utils-main.c`, `CMakeLists.txt`, `README.md`
- 评审基线: 当前仓库 `HEAD 9afe042fa` (`5.1.99`), 同时对照 `v4.3.10` 源码
- 状态说明:
  - `已修复`: 代码与测试已落地并提交
  - `部分修复`: 最小安全修复已落地, 完整方案未实施
  - `文档已同步, 代码待定`: README 已按当前行为说明, 代码改动待用户决定
  - `确认`: 复核后成立, 代码改动待用户决定
  - `修正`: 原结论部分成立, 机理已修正
  - `降级`: 风险等级降低
  - `撤回`: 原结论不成立
  - `待实测`: 需要目标平台/CI 或测试复现确认

## 1. 修改确认总表

| ID | 级别 | 状态 | 摘要 |
|---|---|---|---|
| P0-01 | P0 | 已修复 | `wsi` 悬空, 重复连接, `WstClient` 与异步关闭生命周期冲突 |
| P0-02 | P0 | 已修复 | 发送长度/类型不校验, 收发共用 `bufDataType`, `lws_write` 返回值判断错误 |
| P0-03 | P0 | 已修复 | 文本重组溢出后会把尾部碎片当作完整消息交付 |
| P0-04 | P0 | 已修复 | 事件回调返回值被忽略, 与 README 的 `-1` 断开描述冲突 |
| P0-05 | P0 | 已修复越界 | 日志打印完整载荷且使用 `%s`, 存在敏感信息和越界风险 |
| P1-01 | P1 | 确认 | `WstDisconnect` 关闭语义不完整, 缺少自定义关闭码/原因和对端关闭原因 |
| P1-02 | P1 | 确认 | TLS 默认禁用证书和主机校验证书 |
| P1-03 | P1 | 确认 | mTLS 配置不完整, `certPath` 只映射客户端证书文件 |
| P1-04 | P1 | 确认 | vhost 按完整 URI 创建/复用且不销毁, context 选项放到 vhost 上 |
| P1-05 | P1 | 修正 | URI 解析不严格, 端口/前后缀/IPv6/截断/NUL 结束约定缺失 |
| P1-06 | P1 | 确认 | IPv6 的 `Host`/`Origin` 生成错误 |
| P1-07 | P1 | 确认 | 自定义 HTTP 头缺少边界/控制字符校验, v4.3 基线存在头注入风险 |
| P1-08 | P1 | 文档已同步, 代码待定 | 事件契约/状态机不明确, `CONNECT_ERROR` 与 `CLOSED` 关系未文档化 |
| P1-09 | P1 | 文档已同步, 代码待定 | 二进制接收无消息边界信息 |
| P1-10 | P1 | 文档已同步, 代码待定 | 公开结构体混入内部状态, 回调无用户上下文, 错误码不足 |
| P1-11 | P1 | 文档已同步, 代码待定 | 无 `WstDeinit`, context/vhost 泄漏, `g_eventCallback` 失败残留 |
| P1-12 | P1 | 文档已同步, 代码待定 | `WstPoll` 契约不明确, 无初始化检查, 声明缺少 `(void)` |
| P1-13 | P1 | 文档已同步, 代码待定 | 每连接固定约 100KB 接收缓存, 默认 3 秒 timeout 偏激进 |
| P1-14 | P1 | 确认 | 全局符号/宏污染, 头文件缺少 C++ 保护和统一前缀 |
| P2-01 | P2 | 确认 | CMake 缺少客户端要求, 库和测试服务端耦合, 未注册 ctest |
| P2-02 | P2 | 确认 | 固定端口, 证书路径硬编码, TLS 测试缺失时静默跳过 |
| P2-03 | P2 | 部分修复 | 测试覆盖缺口和内置测试服务端缺陷 |
| P2-04 | P2 | 确认 | throughput 测试被 `usleep(1000)` 主导, 不是库吞吐指标 |
| P2-05 | P2 | 已修复 | README 与实现/目录/版本多处不一致 |
| P2-06 | P2 | 待实测 | Windows/跨平台编译存在明显 POSIX 依赖 |
| P2-07 | P2 | 部分修复 | 若干小问题: 错误日志描述错误, 枚举未使用, 结构体未初始化约束 |

## 2. P0 问题详述

### [x] P0-01 `wsi` 悬空, 重复连接和 `WstClient` 异步生命周期冲突

- 状态: 已修复
- 位置: `ws-utils.c`: `ws_client_callback_connect_error()`, `ws_client_callback_closed()`, `WstConnect()`, `WstSend()`, `WstDisconnect()`
- 已落地(提交 157b0b383, fd59b8aa4, c9ba5dadc 及后续):
  - `CONNECT_ERROR`/`CLOSED` 在调用用户回调前清空 `wsi`, `recvBuf`/`sendBuf`/`sendBufLen`/`maxSendBufLen`.
  - 用户回调前执行 `lws_set_opaque_user_data(wsi, NULL)`, 终结事件回调内可释放/复用 `WstClient`, 后续 `WSI_DESTROY` 不再解引用已释放对象.
  - `WSI_DESTROY` 分支有 `wstClient != NULL && wstClient->wsi == wsi` 守卫.
  - 终结回调前状态一致性有回归断言(`conn_error_state_bad`/`disconnect_state_bad`).
  - 重复 `WstConnect()` 保护: `wsi` 非 NULL 时打印 error 日志并返回 `WST_ALREADY_CONNECTED`, 新增 `test_duplicate_connect_rejected`.
  - 重复 `WstConnect()` 保护: `wsi` 非 NULL 时打印 error 日志并返回 `WST_ALREADY_CONNECTED`, 新增 `test_duplicate_connect_rejected`.
  - 终结回调 `wstClient == NULL` 路径: 按设计约定 opaque 必然可取出, 取不到说明代码存在 bug, 记录错误并关闭以便暴露问题. 曾尝试的哨兵索引, `SessionData` 保存 `WstClient`/回退 opaque, `wsi -> WstClient` 映射三个方案均已回退(方案不成熟), opaque 是会话归属的唯一来源.
  - 库日志尽量携带 `[idx N]`(callbackIndex)标识上层业务会话.
  - README 已补充 WstClient 生命周期约定.
- 不实施(设计决策): 不引入显式状态机(`IDLE/CONNECTING/CONNECTED/CLOSING/CLOSED`)与内部连接对象, 避免复杂度; 连接可用性以 `wsi != NULL` 为判断.
- 验证: 远端关闭后调用 `WstSend()`/`WstDisconnect()`; 连接失败后调用同样接口; 重复 `WstConnect()`; 收到 `DISCONNECTED` 后立即释放 `WstClient` 并继续跑事件循环, 在 ASan 下检查 UAF.

### [x] P0-02 发送长度/类型未校验, 收发共用 `bufDataType`, `lws_write` 返回值判断错误

- 状态: 已修复
- 修复状态: 已修复(提交 157b0b383). 负数发送长度置 0 跳过发送; 超限长度截断到 `MAX_PAYLOAD_SIZE` 并告警; `lws_write()` 按 `n < 0 || n < data->len` 判失败; 删除多余 `maxSendLen`; 新增 `test_clamp_send_len` 回归测试.
- 位置: `ws-utils.c`: `ws_client_callback_writeable()`, `ws_client_callback_received()`; `ws-utils.h`: `WstClient`
- 保留未实施(归入 P1-10 或单独决定):
  - `bufDataType` 未校验只能是 `LWS_WRITE_TEXT`/`LWS_WRITE_BINARY`, 用户可传任意整数.
  - 收发仍共用 `bufDataType`; 拆分 `sendDataType`/`recvDataType` 或改为 `WstSendData()` 拷贝式接口未做.
- 原事实(供追溯):
  - 修正之前的表述: 负数 `len` 不会到达 `lws_write()`, 原后果是静默忽略无错误反馈; 真正高危路径是正数且 `len > maxSendBufLen` 的越界读.
  - `sendBuf`/`sendBufLen` 是公开字段, 用户可在回调中改写, 但库实际按内部 `data->buf`/`data->len` 写入, 行为与公开字段不一致.
- 验证: 回调中返回 `len < 0`, `len == 0`, `len > maxSendBufLen`; 构造接收文本同时准备发送二进制; ASan 检查越界读.

### [x] P0-03 文本重组溢出后会把尾部碎片当作完整消息交付

- 状态: 已修复
- 修复状态: 已修复(提交 fd59b8aa4). 使用 `cacheLen = -1` 表示当前文本消息已超限, 后续分片全部丢弃; 仅在 `first` 时重置并检查首片 `len + remain_len`; 后续分片检查 `cacheLen + len`; 新增 `test_text_overflow_discard` 回归测试.
- 位置: `ws-utils.c`: `ws_client_callback_received()`, `struct session_data`
- 保留未实施: 超限时只有日志, 无错误事件, 也不关闭连接, 上层无法知道消息已被丢弃; 是否增加错误事件/`1009` 关闭策略待决定.
- 原事实(供追溯):
  - 原检查 `(len + remain_len) > sizeof(data->cache)` 没有把已缓存的 `cacheLen` 算进去; 溢出后只 `cacheLen = 0`, 无丢弃状态, 尾部内容会被当作完整消息交付.
  - `(int)(len + remain_len)` 在当前 lws `LWS_WS_MAX_RX_FRAME_LEN = 0x10000000` 约束下不会 int 溢出, 该点撤回.
- 验证: 单帧超限文本; 跨 fragment 超限文本; 超限消息之后紧接一条正常消息.

### [x] P0-04 事件回调返回值被忽略, 与 README 的 `-1` 断开描述冲突

- 状态: 已修复
- 修复状态: 已修复(提交 c9ba5dadc). 各 `ws_client_callback_*` 记录并返回业务回调返回值, 空指针等内部错误返回正数错误码; `ws_client_callback` 统一收敛为 `ret < 0` 返回 `-1`, 其他返回 `0`. `established` 的日志移到业务回调之前, 回调后不再访问 `WstClient`. README 明确回调返回值契约与 WstClient 生命周期约定; 新增 `callback-ret` 回归测试覆盖 `CONNECT_SUCCESS`, `RECEIVED`, `WRITEABLE`, `CONNECT_ERROR`, `DISCONNECTED` 的正负数返回.
- 位置: `ws-utils.c`: 所有 `g_eventCallback(...)` 调用; `README.md`
- 说明: lws 对 `CLIENT_CONNECTION_ERROR`/`CLIENT_CLOSED`/`WSI_DESTROY` 的返回值直接忽略; `CLIENT_ESTABLISHED` 返回非 0 会转为握手失败并上报 `CONNECT_ERROR`, 不是 `DISCONNECTED`.
- 验证: 回调返回 `-1` 时按文档断开; 连接错误回调返回 `-1` 不产生重复终结事件.

### [x] P0-05 日志打印完整载荷且使用 `%s`, 存在敏感信息和越界风险

- 状态: 已修复越界
- 修复状态: 已修复越界(提交 9afe042fa), 按用户要求保留载荷与 URI 打印并加风险备注. 文本 payload 日志改为 `%.*s` 且以收敛后的 `data->len` 为界, 无 NUL 结尾也不会越界; 自定义头名日志改为 `%.*s` 限长; `connect_error` 的 reason 日志此前已为 `%.*s`. 日志级别保持现状, 未改动.
- 位置: `ws-utils.c`: `ws_client_callback_writeable()`, `ws_client_callback_connect_error()`, `WstConnect()`
- 保留风险(用户要求): 完整 payload 与完整 `serverUri` 仍会写入日志, 可能包含 token 等敏感信息; 代码内已备注.
- 原事实(供追溯): lws `user_space` 由 `lws_zalloc` 分配, 初始清零, `%s` 稳定越界需要极端条件, 该点降级; 确认问题是不安全日志模式与敏感信息打印.

## 3. P1 问题详述

### [ ] P1-01 `WstDisconnect` 关闭语义不完整

- 状态: 确认(代码待定); README 已注明不支持自定义关闭码/原因和对端关闭原因.
- 位置: `ws-utils.c`: `WstDisconnect()`; `README.md`
- 事实:
  - `WstDisconnect()` 使用 `lws_set_timeout(wsi, LWS_TO_KILL_ASYNC)` 并立即 `wstClient->wsi = NULL`.
  - 修正: 当前 ws role 关闭时仍会发送 Close 帧(默认 1000), 会先 flush lws 内部 buflist, 不是完全静默杀链.
  - 真正问题: 无法指定关闭状态码/原因; 拿不到对端 Close 状态码/原因; `lws_close_reason()` 未使用; 待发送数据无保障; `wsi` 在异步关闭完成前被清空, 上层误以为可立即复用 `WstClient`.
- 修复建议: 定义立即/优雅关闭语义; 提供关闭码/原因参数或默认值; 对端关闭原因上报; 异步关闭期间保持 `CLOSING` 状态直到终结事件.
- 验证: 抓包确认 Close 状态码; 对端主动 Close 时拿到状态码/原因; 待发送数据场景不丢数据不悬空.

### [ ] P1-02 TLS 默认禁用证书和主机名校验

- 状态: 保持现状(用户决定): 改动会影响现有使用中的产品; README 已注明默认关闭校验且仅适合测试.
- 位置: `ws-utils.c`: `create_ws_connection()`
- 事实: 对 `wss://`/`https://` 固定设置 `LCCSCF_ALLOW_SELFSIGNED | LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK | LCCSCF_ALLOW_INSECURE`.
- 修复建议: 默认启用证书链和主机名校验, 仅提供显式 `allowSelfSigned`/`insecure` 测试选项; 提供 CA 路径配置.
- 验证: 自签名/错误主机名默认失败; 显式测试选项下可连接.

### [ ] P1-03 mTLS 配置不完整

- 状态: 存疑(用户决定): 当前仅使用 .pem 证书, 故仅设置客户端证书文件; 是否拆分 CA/私钥待确认. README 已改为如实描述 `certPath` 能力.
- 位置: `ws-utils.c`: `create_vhost()`, `create_ws_connection()`; `ws-utils.h`: `certPath`
- 事实: `certPath` 只映射 `client_ssl_cert_filepath`, 未设置私钥与 CA 路径; OpenSSL 客户端只有 `private_key_filepath` 非空才加载私钥; 同一 URI 复用 vhost 时新 `certPath` 被忽略.
- 修复建议: 拆分 `caPath`/`clientCertPath`/`clientKeyPath`(及可选密码/校验策略).
- 验证: mTLS 成功握手; 缺私钥/错误私钥/错误 CA 明确失败; 同 URI 两个不同证书客户端互不串用.

### [ ] P1-04 vhost 生命周期和 context 选项位置问题

- 状态: 保持现状(用户决定): vhost 创建后随 context 共享直到进程退出, 预期不销毁; 同一 URI 不会使用两套证书.
- 位置: `ws-utils.c`: `create_vhost()`, `create_ws_connection()`, `WstInit()`
- 事实: vhost 名称使用完整 `serverUri`(含 path/query); 命中已有 vhost 后不同 TLS/cert 配置被静默忽略; vhost 只增不销毁; `LWS_SERVER_OPTION_EXPLICIT_VHOSTS`/`LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT` 是 context 级选项却设置在 vhost 参数上; URI 解析失败也会留下无用 vhost.
- 修复建议: context 级选项放到 context info; 按 host + TLS 配置分组或固定 vhost; URI 解析成功后再建 vhost; `WstDeinit()` 统一销毁.
- 验证: 同 URI 不同 cert 不串用; 多次连接/断开后 vhost 数量不增长; 错误 URI 不留下 vhost.

### [ ] P1-05 URI 解析不严格

- 状态: 待修复(用户决定尝试修复); README 已注明 `serverUriType` 需与 URI 一致且不自动判定.
- 位置: `ws-utils.c`: `ParseServerUrl()`, `create_ws_connection()`; `ws-utils.h`
- 事实:
  - 端口用 `atoi()`: 不检查非数字/空/负/溢出/范围; `atoi("abc")` 得 0.
  - 多个冒号, `host:80:90`, `[::1]junk`, 未加方括号 IPv6 等未严格拒绝.
  - scheme 用前缀比较, `wssx://` 会被接受; 无 scheme 的 URI 可能通过解析但不设置 `local_protocol_name`.
  - 未处理 `user:pass@host`; `serverUriType` 是 `char`, 负值可绕过检查.
  - 修正: 正常 NUL 结尾输入下 host 段 >127 会被拒绝, `snprintf` 截断不是主要可达风险; 风险是调用方不保证 NUL 结尾及长度上限未文档化.
- 修复建议: 严格解析/状态机; 端口 `strtol` + 范围检查; 由 parser 判定地址类型; 明确拒绝 userinfo/非法 scheme/非法端口/未加方括号 IPv6.
- 验证: 无效/空/负/超大端口, `host:80:90`, `wssx://`, 无 scheme, `user:pass@host`, 截断 URI, IPv6 方括号/非方括号, 查询串.

### [ ] P1-06 IPv6 的 `Host`/`Origin` 生成错误

- 状态: 待修复(用户决定尝试修复).
- 位置: `ws-utils.c`: `create_ws_connection()`
- 事实: `authority` 用 `"%s:%d"` 拼接, IPv6 得到 `::1:443` 而非 `[::1]:443`; `origin` 只是 `host:port`, 缺少 scheme.
- 修复建议: IPv6 加方括号; `Origin` 按规范生成 `scheme://host[:port]` 或由调用者配置/置 NULL.
- 验证: IPv6 字面量 URI 连接, 服务端日志确认 `Host`/`Origin` 格式.

### [ ] P1-07 自定义 HTTP 头缺少边界/控制字符校验

- 状态: 待修复(用户决定尝试修复); 日志侧 `%.*s` 限长已随 P0-05 落地.
- 位置: `ws-utils.c`: `ws_client_callback_append_header()`; `ws-utils.h`: `WstHttpHeader`, `customHeaders`
- 事实: 头域固定容量(名称 128, 值 256, 最多 8 个); 未校验 NUL 结尾与 CR/LF/控制字符; 5.x lws 会拒绝 C0 控制字符但 v4.3.10 直接复制原始字节; 名称缺冒号时 lws 自动补, 示例可工作.
- 修复建议: wrapper 层校验 token 规则/控制字符/容量/NUL 结尾; 明确添加失败时的连接错误上报.
- 验证: `\r\n` 注入在 v4.3 和当前构建均被拒绝; 满数组不带 NUL 不越界; 正常头可到达服务端.

### [ ] P1-08 事件契约和状态机不明确

- 状态: 文档已同步, 代码待定
- 位置: `ws-utils.c`: 全部客户端回调; `ws-utils.h`: `WstClientMsgType`; `README.md`
- 文档已同步: README 新增"事件顺序与状态机(当前实现)"与线程约束说明: `CONNECT_ERROR` 与 `DISCONNECTED` 互斥; 所有 API 与 `WstPoll` 同一线程; `CONNECT_SUCCESS` 返回负数的行为; 终结事件后 `wsi` 清空.
- 代码待定:
  - 状态机方案不实施(见 P0-01 决策: 不引入状态机).
  - 线程安全队列或严格单线程约束的运行时校验.
  - 全局 `g_context`/`g_eventCallback`/`lws_set_log_level()` 作用于整个进程, 宿主同时使用 lws 时的副作用边界.
- 验证: 按状态机表测试每个事件序列; 重复 `WstConnect`/`WstSend`/`WstDisconnect`.

### [ ] P1-09 二进制接收无消息边界信息

- 状态: 文档已同步, 代码待定
- 位置: `ws-utils.c`: `ws_client_callback_received()`; `ws-utils.h`: 事件定义
- 文档已同步: README 注明文本重组为完整消息后回调, 二进制按 lws 每次 RECEIVE 逐块回调且不提供消息边界.
- 代码待定: 在事件参数或 `WstClient` 中暴露 `isFirstFragment`/`isFinalFragment`/`isBinary`, 或提供可配置的统一重组.
- 验证: 大二进制消息分片交付时上层能按边界重组; 文本/二进制切换不串类型.

### [ ] P1-10 公开结构体混入内部状态, 回调无用户上下文, 错误码不足

- 状态: 文档已同步, 代码待定
- 位置: `ws-utils.h`
- 文档已同步: README 新增字段所有权划分(调用者配置字段 vs 库运行时字段), 缓冲区仅回调期间有效, `WstClient` 无初始化函数需先清零, 错误码表.
- 代码待定:
  - 内部连接句柄/不透明指针, 或 `WstClientInit()`.
  - 回调增加 `void *userData`/连接句柄/事件参数结构.
  - 错误码拆分(`WST_ALREADY_CONNECTED` 已新增; 其余 `NOT_CONNECTED`, `INVALID_STATE`, `INVALID_URI`, `TLS_CONFIG_ERROR`, `SEND_TOO_LARGE`, `MESSAGE_TOO_LARGE` 等待定).
  - `serverUriType` 改为 enum/内部派生并校验范围.
- 验证: 未初始化结构体有明确错误; 并发连接用户数据正确路由; 回调返回后不再访问已失效缓冲区.

### [ ] P1-11 无 `WstDeinit`, context/vhost 泄漏和全局状态残留

- 状态: 文档已同步, 代码待定
- 位置: `ws-utils.c`: `WstInit()`, 全局 `g_context`/`g_eventCallback`
- 文档已同步: README 注明未提供 `WstDeinit`, context/vhost 与进程同生命周期.
- 代码待定:
  - `WstInit()` 在 `lws_create_context()` 前就给 `g_eventCallback` 赋值, 创建失败后残留, 重试规则未定义.
  - 提供 `WstDeinit()` 销毁 context 并清理 vhost/全局指针/日志状态; 测试与示例退出路径调用.
  - `lws_set_log_level()` 修改全局日志状态, 宿主进程有副作用.
- 验证: 重复 `WstInit/WstDeinit` 循环; ASan/LSan 无泄漏; context 创建失败后重试符合文档.

### [ ] P1-12 `WstPoll` 契约不明确

- 状态: 文档已同步, 代码待定
- 位置: `ws-utils.h`: `void WstPoll();`; `ws-utils.c`; `ws-utils-main.c`
- 文档已同步: README 注明必须在 `WstInit` 后调用, 非阻塞(立即返回), 调用者自行控制休眠, 所有接口同线程.
- 代码待定:
  - 头文件 `void WstPoll();` 非 `(void)` 原型.
  - 未检查 `g_context == NULL`; `WstInit()` 前调用依赖未明确行为.
  - 是否提供带 timeout 的 poll 或返回码.
- 验证: 未初始化调用不崩溃/返回预期错误; 紧凑循环 CPU 使用符合文档.

### [ ] P1-13 每连接固定缓存偏大, 默认 timeout 偏激进

- 状态: 保持现状, 记录业务需求: 业务层要求超时后强制返回; 代码待定(缓存/超时分离).
- 位置: `ws-utils.c`: `SessionData`, `WstInit()`; `ws-utils.h`: `MAX_PAYLOAD_SIZE`, `MAX_MESSAGE_SIZE`
- 文档已同步: README 新增"内存与限制"小节, 说明常量含义, 每连接约 110KB 与 3 秒超时.
- 代码待定: 接收缓存按需分配或可配置上限; 连接建立/握手/业务空闲超时分离; 评估默认值.
- 验证: 多连接内存统计; 慢链路/3 秒以上握手不误超时.

### [ ] P1-14 全局符号/宏污染和头文件规范

- 状态: 确认(代码待定)
- 位置: `ws-utils.h`, `ws-utils.c`, `ws-utils-main.c`
- 事实: 非 static 导出符号(`ws_GetAddrInfo`, `ParseServerUrl`, `create_vhost`, `create_ws_connection`, `g_protocols`, 各 `ws_client_callback_*`)进入全局命名空间; 宏名过于通用; 无 `extern "C"` 保护; 头文件无版本/API 契约注释.
- 修复建议: 非公开函数改 `static`; 公共符号/宏加 `Wst`/`WST_` 前缀; 增加 C++ 保护.
- 验证: `nm` 检查导出符号; C++ 包含头文件成功; 与宿主库同时链接无冲突.

## 4. P2 问题详述

### [ ] P2-01 CMake 配置、目标拆分和 ctest 集成

- 状态: 确认(代码待定)
- 位置: `CMakeLists.txt`
- 事实: 只要求 `LWS_ROLE_WS` 与 `LWS_WITH_SERVER`, 未要求 `LWS_WITH_CLIENT`; 库代码与内置测试服务端合成一个 executable, `LWS_WITHOUT_SERVER=1` 会跳过整个示例; 无 `add_test` 注册, 无端口/证书 fixture.
- 修复建议: 拆分客户端库目标与测试 executable; 使用 `require_lws_config(LWS_WITH_CLIENT 1 ...)`; `add_test` + 端口分配函数/编译定义.
- 验证: `-DLWS_WITHOUT_SERVER=1` 下客户端库可编译; `ctest` 能列出并执行用例.

### [ ] P2-02 固定端口、证书路径和 TLS 测试静默跳过

- 状态: 确认(代码待定); README 已如实描述 skip 行为.
- 位置: `ws-utils-main.c`, `CMakeLists.txt`
- 事实: 端口硬编码 `17681/17682`, 并行 CI 或端口占用会失败; 证书搜索含个人机器路径 `/u01/...`; 证书缺失只打印 `[SKIP]` 并可能整体通过, 掩盖 TLS 回归.
- 修复建议: `lws_get_free_port()` 或 CMake 编译定义传入端口; CMake 注入证书路径; TLS 构建缺证书应明确失败或 CI 视为异常.
- 验证: 并行 ctest 不冲突; 非 `/u01` 环境 TLS 测试可运行; 删除证书后明确失败/报告.

### [ ] P2-03 测试覆盖缺口和内置测试服务端缺陷

- 状态: 部分修复
- 已补: `test_clamp_send_len`(P0-02), `test_text_overflow_discard`(P0-03), `callback-ret` 系列(P0-04), 终结事件状态清空断言(P0-01), `test_duplicate_connect_rejected`(P0-01).
- 位置: `ws-utils-main.c`
- 未覆盖(代码待定):
  - 重复 `WstConnect()`; 断开后同一 `WstClient` 重连; 旧连接事件不串新连接.
  - 正常文本分片重组; 大二进制消息多次 RECEIVE 边界.
  - TLS 错误 CA/主机名/过期证书/mTLS; Close 状态码/原因.
  - 多次 `WstSend` 在 `WRITEABLE` 前排队/合并.
  - `bufDataType` 非法值.
- 服务端缺陷: `poll_for(50)` 在 `WstInit()` 前调用 `WstPoll()`; 服务端 `RECEIVE` 在旧 pending 回显未完成时继续累积可能拼接消息; `SERVER_WRITEABLE` 返回 `-1` 是强制关闭, 不能证明 Close 握手行为; 全局 `g_srv_*` 计数不重置, 测试顺序依赖.
- 验证: 新增用例修复前能复现缺陷, 修复后通过; ASan 下无 UAF/越界.

### [ ] P2-04 throughput 测试计时失真

- 状态: 确认(代码待定)
- 位置: `ws-utils-main.c`: `test_throughput()`
- 事实: 每次 round-trip 后 `usleep(1000)`, 平均耗时主要包含测试轮询休眠; 时间实现依赖 POSIX.
- 修复建议: 改名 round-trip/smoke 测试, 或独立线程/阻塞式等待去除固定 sleep.
- 验证: 结果不受固定 sleep 主导.

### [x] P2-05 README 与实现/目录/版本不一致

- 状态: 已修复(README 已重写)
- 修复内容:
  - 版本表述: 恢复为"基于 libwebsockets v4.3.3 适配"(原表述含义是代码针对 v4.3.3 适配), 并注明随当前主仓库(5.x)构建.
  - 删除不存在的 `ws-utils-srv-tls-main.c` 与 `ws-client-tools-srv-tls` 目标相关章节.
  - 删除 `LWS_LOG_STDOUT` 环境变量说法(代码未读取), 按实际行为描述 `log2file`.
  - 修正 `certPath` 能力描述(仅客户端证书文件, 双向认证未完整支持).
  - 修正自测覆盖描述(补回调返回值/长度收敛/超限丢弃, 移除"分片"夸大表述).
  - 示例中不存在的 `WS_GENERAL_LEN` 改为 `WS_GENERAL_LEN_256`.
  - 补充线程模型, WstClient 生命周期, 缓冲区所有权, 事件顺序/状态机, 错误码, 内存与限制, TLS 默认值, 日志风险说明.
  - 标点统一英文半角.
- 位置: `README.md`

### [ ] P2-06 Windows/跨平台可移植性

- 状态: 待实测
- 位置: `ws-utils.c`, `ws-utils-main.c`
- 事实: `#ifndef _WIN32` 只屏蔽了头文件, 函数体仍无条件使用 `getsockname`/`getpeername`/`inet_ntop`/`socklen_t`/`sockaddr_storage`; `lws_get_socket_fd()` 返回 `lws_sockfd_type`, 当前赋给 `int`; main 无条件使用 `unistd.h`/`usleep`/`clock_gettime`/`signal`.
- 修复建议: 使用 `lws_get_peer_simple`/`lws_get_peer_addresses` 等跨平台接口; 计时/休眠/信号处理改跨平台 helper 或条件编译.
- 验证: Windows/MinGW CI 编译运行基础用例; 或交叉编译检查类型.

### [ ] P2-07 若干小问题

- 状态: 部分修复
- 文档已同步: README 说明多次 `WstSend` 合并为一次 `WRITEABLE` 无队列语义; 常量与 lws rx buffer 关系; `WST_MSGTYPE_INIT_SUCCESS` 保留不触发.
- 代码待定:
  - `test_invalid_uri` 场景日志称非法 `serverUriType` "treated as URI_TYPE_IPV4", 实际返回 `WST_CONNECT_FAILED_IP_TYPE_WRONG`, 日志描述错误.
  - `WST_MSGTYPE_INIT_SUCCESS` 枚举清理或实现.
  - `WstClient` 未初始化行为约束/校验.
- 位置: `ws-utils-main.c`, `ws-utils.c`, `ws-utils.h`

## 5. 二次复核中修正/撤回/降级的原结论

| 原结论 | 复核结果 |
|---|---|
| 负数 `sendBufLen` 会被转成巨大 `size_t` 传给 `lws_write()` | 撤回主机理. `if (data->len > 0)` 挡住负数; 实际是静默不发且无错误反馈. 真正越界风险是正数且大于 `maxSendBufLen` |
| `(int)(len + remain_len)` 存在整型溢出 | 撤回. lws `LWS_WS_MAX_RX_FRAME_LEN = 0x10000000` 远小于 `INT_MAX`; 真正缺陷是预检查忽略 `cacheLen` 且无丢弃状态 |
| `WstDisconnect` 强制杀链, 不发 Close 帧/不 flush | 修正. 当前 ws role 会发 Close 帧(默认 1000)并先 flush buflist; 缺的是自定义码/原因, 对端原因, 数据保障和异步状态管理 |
| `snprintf(path/authority, 256, ...)` 截断是主要输入风险 | 修正. NUL 结尾输入下 host >127 已被拒绝, 常规截断不可达; 风险是 NUL 结尾未保证与上限未文档化 |
| 日志 `%s` 打印非 NUL 载荷必然越界读 | 降级. `user_space` 由 `lws_zalloc` 分配, 稳定越界需极端条件; 确认问题是不安全日志模式与敏感信息打印 |
| README 自定义头示例缺少冒号会失败 | 撤回. v4.3.10 和当前 lws 都会自动补冒号 |
| `ws_client_callback_connect_error` 注释"返回 WST_FAILED 触发 CLOSED 回调" | 注释不准确. 返回值不影响已进行的关闭; transport failed 路径上 `CLOSED` 与 `CONNECTION_ERROR` 互斥 |
| 客户端只检查 `lws_is_final_fragment()` 有问题 | 撤回. 两个版本都包含 `!rx_packet_length` 和扩展 draining 判断 |
| continuation 帧会串二进制/文本类型 | 撤回. `frame_is_binary` 在 continuation 帧保留原消息类型 |

## 6. 已确认无需修改的点

- `lws_is_final_fragment()` 已包含 `rx_packet_length` 和 `rx_draining_ext` 判断, final 用法无误.
- `frame_is_binary` 在 continuation 帧维持原消息类型; 需补的是把边界/类型暴露给上层(P1-09).
- `lws_add_http_header_by_name()` 自动补冒号; 需做的是 wrapper 层边界/CRLF 校验(P1-07).

## 7. `WSI_DESTROY` 补丁结论

原未提交补丁已按评审建议落地(随 P0-01 提交):

```c
case LWS_CALLBACK_WSI_DESTROY:
    if (wstClient != NULL && wstClient->wsi == wsi) {
        wstClient->wsi = NULL;
    }
```

- 已加 NULL 保护与 `wstClient->wsi == wsi` 守卫, 解决早期失败崩溃和旧连接事件误清新连接的问题.
- 终结事件前先解绑 opaque, `WSI_DESTROY` 只作为最后保险, 不再依赖用户对象存活.
- 注意: `WSI_DESTROY` 只在 `wsi->a.vhost` 存在时投递给 `protocols[0]`; restart/retarget 分支和某些上下文销毁路径可能不投递, 不能作为唯一清理点. 完整方案见 P0-01.

## 8. 两个问题的核对结论

### 8.1 什么时候收到 `LWS_CALLBACK_WSI_DESTROY`

- 投递点: `lib/sansio/close.c` 的 `_lws_close_free_wsi_final()`, 在 wsi 最终释放前, 且 `wsi->a.vhost` 存在时投递给 `protocols[0]`.
- 顺序: 在 `CLIENT_CLOSED`/`CLIENT_CONNECTION_ERROR` 等协议通知之后; 事件循环延迟释放时不保证与 `CLOSED` 同栈帧; restart/retarget 分支不投递; 上下文销毁时对未建立连接可能是唯一通知.
- 不是业务层终结事件, 不应假设 `WstClient` 仍存活; 只适合做内部指针清理的最后保险.

### 8.2 `CONNECT_ERROR` 和 `CLOSED` 收到后是否应该 destroy wsi

- 应用层不应调用任何 lws wsi destroy/free API; lws 拥有 wsi 生命周期.
- `CLIENT_CONNECTION_ERROR` 标记 transport `LTS_FAILED` 并通知, 关闭流程继续; `CLIENT_CLOSED` 由关闭流程投递, 返回后 lws 继续完成释放.
- 两者在失败路径互斥, 不要再期待 `CONNECT_ERROR` 后收到 `CLOSED`/`DISCONNECTED`, 也不要在回调中调用 `WstDisconnect()` 加速销毁.
- wrapper 层应在终结回调、调用用户回调之前清空 `wstClient->wsi` 等运行时字段并解绑 opaque, 即当前 P0-01 已落地行为.

## 9. 当前进度与后续建议

已完成:

1. P0-02 发送长度收敛与 `lws_write` 判断(157b0b383).
2. P0-03 文本超限丢弃(fd59b8aa4).
3. P0-04 事件回调返回值归一化与契约文档(c9ba5dadc).
4. P0-05 日志越界修复, 载荷/URI 打印保留并备注(9afe042fa).
5. P0-01 最小安全修复: 终结前清理/解绑, WSI_DESTROY 守卫, 回归断言; 完整状态机方案未实施.
6. P2-05 README 全面重写, 同步 P1-08/P1-09/P1-10/P1-11/P1-12/P1-13/P2-07 的文档部分.

待用户决定的代码改动(按建议顺序):

1. TLS 与输入: P1-02/P1-03/P1-04/P1-05/P1-06/P1-07.
2. API 收敛: P1-01/P1-08 线程约束/P1-09/P1-10/P1-11/P1-12/P1-14.
3. 构建/测试/可移植性: P2-01/P2-02/P2-03 剩余/P2-04/P2-06/P2-07 代码部分.

## 10. 建议的可执行验证命令

```bash
# 重建并运行自测 (工作区已有 build-agy 时)
cmake --build build-agy --target ws-client-tools -j"$(nproc)"
./build-agy/bin/ws-client-tools

# 配置一个带客户端和 TLS 的独立构建, 并按仓库约定启用 ASan 做 P0 回归
cmake -S . -B build-wst-review -DLWS_WITH_CLIENT=1 -DLWS_WITH_SERVER=1 \
      -DLWS_WITH_TLS=1 -DLWS_WITH_ASAN=1
cmake --build build-wst-review --target ws-client-tools -j"$(nproc)"
ASAN_OPTIONS=detect_leaks=1 ./build-wst-review/bin/ws-client-tools
```

补充测试点: 远端关闭后继续调用 `WstSend`/`WstDisconnect`; 收到 `DISCONNECTED` 后释放 `WstClient` 再运行服务循环; 150KB 文本消息; 非法发送长度/类型; IPv6/非法 URI; v4.3 基线下的 CRLF 自定义头.
