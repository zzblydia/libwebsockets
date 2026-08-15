#include <signal.h>
#include <stdio.h>
#include <libwebsockets.h>

static volatile int exit_sig = 0;
#define MAX_PAYLOAD_SIZE 1024

#define TARGET_HOST "speech.his.google.com"
#define TARGET_PORT 8001

void signal_handle(int sig) {
    lwsl_notice("receive signal %d", sig);
    exit_sig = 1;
}

struct session_data {
    int msg_count;
    unsigned char buf[LWS_PRE + MAX_PAYLOAD_SIZE];
    int len;
};

int ws_client_callback_protocol_init(struct lws *wsi) {

    char address[] = TARGET_HOST;
    int port = TARGET_PORT;
    char addr_port[256] = {0};
    sprintf(addr_port, "%s:%u", address, port & 65535);

    struct lws_client_connect_info conn_info = {0};
    conn_info.context = lws_get_context(wsi);;
    conn_info.address = address;
    conn_info.port = port;
    conn_info.host = addr_port;
    conn_info.origin = addr_port;
    conn_info.protocol = "ws";
    conn_info.vhost = lws_get_vhost(wsi);

    conn_info.ssl_connection =
            LCCSCF_USE_SSL | LCCSCF_ALLOW_SELFSIGNED | LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK |
            LCCSCF_ALLOW_INSECURE;

    struct lws *nwsi = lws_client_connect_via_info(&conn_info);
    if (nwsi == NULL) {
        return -1;
    }
    return 0;
}

// 打印 wsi 实际绑定的对端地址, 证明连接走的是解析出来的 IP.
// 只能在 socket 还活着时调用: CONNECTION_ERROR 时 lws 已经关掉 fd, getpeername 会拿到 EBADF
static void log_peer(struct lws *wsi, const char *what)
{
    char peer[64] = {0};

    lws_get_peer_simple(wsi, peer, sizeof(peer));
    lwsl_user("%s: peer=[%s] target=%s:%d\n", what, peer, TARGET_HOST, TARGET_PORT);
}

int client_callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len) {
    switch (reason) {
        case LWS_CALLBACK_PROTOCOL_INIT:
            ws_client_callback_protocol_init(wsi);
            break;
        case LWS_CALLBACK_CLIENT_ESTABLISHED:
            log_peer(wsi, "Connected to server ok");
            break;
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            // 此处 fd 已关, 拿不到对端地址; 实际 connect 的 IP 见 INFO 级
            // lws_client_connect_3_connect: trying <ip>
            lwsl_user("Connection error: %s (target %s:%d)\n",
                      in ? (const char *) in : "(no reason)", TARGET_HOST, TARGET_PORT);
            break;
        default:
            break;
    }
    return 0;
}

struct lws_protocols protocols[] = {
        {
                "ws", client_callback, sizeof(struct session_data), MAX_PAYLOAD_SIZE, 0, NULL, 0
        },
        LWS_PROTOCOL_LIST_TERM
};

int call_context(struct lws_context *context, int count)
{
    return lws_service(context, 0);
}

// 把 /etc/resolv.conf 里的系统 DNS 从 lws 的 nameserver 列表中摘掉, 只留下 keep
static void exclude_resolv_conf_servers(struct lws_context *context, const char *keep)
{
    lws_sockaddr46 sa46_keep, sa46;
    int n = 0;

    if (lws_sa46_parse_numeric_address(keep, &sa46_keep) < 0) {
        lwsl_err("bad keep address %s\n", keep);
        return;
    }

    // 该原语每次重新读 resolv.conf, 不受 lws 内部列表增删影响, 索引不会错位
    while (lws_plat_asyncdns_get_server(context, n++, &sa46) == 0) {
        char ads[48];

        // remove 是减引用计数, 命中 keep 会把要保留的那个也减掉
        if (!lws_sa46_compare_ads(&sa46, &sa46_keep))
            continue;

        lws_sa46_write_numeric_address(&sa46, ads, sizeof(ads));
        lwsl_user("excluding system DNS %s\n", ads);
        lws_async_dns_server_remove(context, &sa46);
    }
}

int main() {
    signal(SIGTERM, signal_handle);
    signal(SIGINT, signal_handle);
    // INFO 出 async-dns 解析与 connect 目标, DEBUG 出 connect() 的 fd 与 errno
    int logs = LLL_USER | LLL_ERR | LLL_WARN | LLL_NOTICE | LLL_INFO | LLL_DEBUG;
    lws_set_log_level(logs, NULL);

    // 本地 DNS 服务器, 数组必须以 NULL 结尾
    static const char *dns_servers[] = { "127.0.0.1", NULL };

    struct lws_context_creation_info ctx_info = {0};
    ctx_info.port = CONTEXT_PORT_NO_LISTEN;
    ctx_info.iface = NULL;
    ctx_info.protocols = protocols;
    ctx_info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    ctx_info.async_dns_servers = dns_servers;
    struct lws_context *context = lws_create_context(&ctx_info);
    if (context == NULL) {
        printf("context null, exit");
        exit(-1);
    }

    // async_dns_servers 只是追加, 系统 DNS 已在列且查询会群发给所有 nameserver.
    // 必须在首次 lws_service() 前排除, 否则连接发起时查询已经出去了
    exclude_resolv_conf_servers(context, dns_servers[0]);

    int count = 0;
    while (!exit_sig) {
        count++;
        if (call_context(context, count) < 0)               // 负值表示 context 已不可服务
            break;
    }

    lws_context_destroy(context);

    return 0;
}
