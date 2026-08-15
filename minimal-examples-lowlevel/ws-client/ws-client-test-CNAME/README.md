# ws-client-test-CNAME

验证 async-dns 处理「CNAME 与目标 A 记录同包返回」的行为。

<https://github.com/warmcat/libwebsockets/issues/3644>

通过**域名** `speech.his.google.com` 发起 WebSocket 连接,让解析走 lws 异步 DNS。
目标域名与端口在源码顶部 `TARGET_HOST` / `TARGET_PORT` 硬编码。

## 构建

```bash
cmake -S . -B build -DLWS_WITH_SYS_ASYNC_DNS=ON -DLWS_IPV6=ON \
      -DLWS_WITH_TLS=ON -DLWS_WITH_MINIMAL_EXAMPLES=ON -DCMAKE_BUILD_TYPE=DEBUG
cmake --build build --target ws-client-test-CNAME
```

## 运行

需要一个本地 DNS 服务器,对该域名的 A 查询应答 CNAME + 目标 A 同包返回。
`LWS_ASYNCDNS_PORT` 可指定端口,免去 sudo 抢 53:

```bash
python3 dns_cname_repro.py --port 5300
LWS_ASYNCDNS_PORT=5300 ./build/bin/ws-client-test-CNAME
```

## 判断

需要 `LLL_INFO` 级日志。解析成功的标志:

```
I: lws_async_dns_store: 0: speech.his.google.com: 192.168.170.141
I: lws_client_connect_3_connect: trying 192.168.170.141
```

两条都不出现、进程空转到超时,即 issue 描述的 query 永不完成。

**连接本身一定失败** —— `192.168.170.141:8001` 上没有服务,停在 `EINPROGRESS`
后超时是预期行为。本示例判定的是 DNS 解析阶段,不是握手结果。

## 乱序场景

`dns_cname_delay_first_A_response.py`([gist](https://gist.github.com/zzblydia/15f38dec2027c1a00c139b5922bfdd36))
扣住 A 的应答直到 AAAA 查询到达,再先回 AAAA、紧接着回 A。两个数据报同批到达,
lws 在同一次 POLLIN 里先读 AAAA(触发递归、`q->asked` 清零)再读迟到的 A ——
即 issue 中「网络延迟导致应答乱序」所需的窗口。

```bash
python3 dns_cname_delay_first_A_response.py --port 5300
LWS_ASYNCDNS_PORT=5300 ./build/bin/ws-client-test-CNAME
```

结论:迟到的 A 确实落在 `q->asked == 0` 时,但被 `async-dns-parse.c:682` 的 TID
过期校验丢弃。该校验位于 `:704` 的 `q->responded |= n` **之前**,所以 issue 描述的
`asked == 0 && responded != 0` 状态在 main 上进不去,连接照常建立。

该校验来自 a21b28c8d("async-dns: don't always drop apparant dupes"),在 main 上
但不在 v4.3-stable 上。

## 只用本地 DNS

`ctx_info.async_dns_servers` 是**追加**语义:系统 DNS 已经在列,且查询会 broadside
群发到所有 nameserver,系统 DNS 抢先应答会让结果不确定。所以 `main()` 在建 context
之后调 `exclude_resolv_conf_servers()` 把 `/etc/resolv.conf` 里的逐个摘掉 ——
必须在首次 `lws_service()` 之前完成。

启动日志确认只剩本地 DNS:

```
U: excluding system DNS <系统 DNS 地址>
I: lws_adns_server_dump: nameserver: '127.0.0.1'
```
