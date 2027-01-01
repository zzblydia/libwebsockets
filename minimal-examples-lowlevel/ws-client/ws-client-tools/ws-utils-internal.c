#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/socket.h>
#include <arpa/inet.h>
#endif

#include <libwebsockets.h>

#include "ws-utils-internal.h"

// GetAddrInfo 在 Windows 下重名.
int ws_GetAddrInfo(struct lws_context *context, int fd, int direction, char *ip, unsigned short *port)
{
    (void) context; // 关闭错误日志时, lwsl_cx_err 不使用 context.
    if (ip == NULL || port == NULL) {
        return WST_INPUT_NULL;
    }

    if (fd < 0) {
        lwsl_cx_err(context, "fd is invalid");
        return WST_FAILED;
    }

    // sockaddr_storage 可容纳 IPv4(16B) 和 IPv6(28B), 避免 IPv6 时栈溢出.
    struct sockaddr_storage addr;
    socklen_t addr_len = sizeof(addr);
    int ret;
    if (direction == DIR_LOCAL) {
        ret = getsockname(fd, (struct sockaddr *) &addr, &addr_len);
    } else {
        ret = getpeername(fd, (struct sockaddr *) &addr, &addr_len);
    }
    if (ret < 0) {
        return WST_FAILED;
    }

    if (addr.ss_family == AF_INET) {
        struct sockaddr_in *s = (struct sockaddr_in *) &addr;
        *port = ntohs(s->sin_port);
        inet_ntop(AF_INET, &s->sin_addr, ip, INET6_ADDRSTRLEN);
    } else if (addr.ss_family == AF_INET6) {
        struct sockaddr_in6 *s = (struct sockaddr_in6 *) &addr;
        *port = ntohs(s->sin6_port);
        inet_ntop(AF_INET6, &s->sin6_addr, ip, INET6_ADDRSTRLEN);
    } else {
        return WST_FAILED;
    }
    return WST_SUCCESSFUL;
}

static int ws_ascii_alnum(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

int header_value_valid(const char *value, int len)
{
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char) value[i];
        if (c < 0x20 || c == 0x7f) {
            return 0;
        }
    }
    return 1;
}

int header_value_length(const char *value, size_t capacity)
{
    const char *end = memchr(value, '\0', capacity);
    if (!end) {
        return -1;
    }
    int len = (int) (end - value);
    return header_value_valid(value, len) ? len : -1;
}

// 发送和查询使用相同的 HTTP token 规则. 返回值不含可选的尾随冒号.
int header_name_length(const char *name)
{
    for (int i = 0; i < WS_GENERAL_LEN_128; i++) {
        unsigned char c = (unsigned char) name[i];
        if (!c) {
            return i ? i : -1;
        }
        if (c == ':') {
            return i && i + 1 < WS_GENERAL_LEN_128 && !name[i + 1] ? i : -1;
        }
        if (!ws_ascii_alnum(c) && !strchr("!#$%&'*+-.^_`|~", c)) {
            return -1;
        }
    }
    return -1;
}

// 仅比较已验证的 ASCII token, 兼容调用方在字段名末尾附加冒号.
int http_header_matches(const char *name, const char *lowercase)
{
    while (*lowercase) {
        char c = *name++;
        if (c >= 'A' && c <= 'Z') {
            c = (char) (c - 'A' + 'a');
        }
        if (c != *lowercase++) {
            return 0;
        }
    }
    return !*name || *name == ':';
}

static int ws_domain_valid(const char *address)
{
    const char *label = address;
    while (*label) {
        size_t len = strcspn(label, ".");
        if (!len || len > 63 || label[0] == '-' || label[len - 1] == '-') {
            return 0;
        }
        for (size_t i = 0; i < len; i++) {
            if (!ws_ascii_alnum((unsigned char) label[i]) && label[i] != '-') {
                return 0;
            }
        }
        label += len;
        if (*label) {
            label++; // 完全限定域名允许以一个点结尾.
        }
    }
    return 1;
}

static int ws_parse_host(const char *host, const char *end, char *address, UriType *type, const char **port_start)
{
    int bracketed = *host == '[';
    const char *addr_end;
    if (bracketed) {
        host++;
        addr_end = memchr(host, ']', (size_t) (end - host));
        if (!addr_end) {
            return -1;
        }
        *port_start = addr_end + 1;
    } else {
        addr_end = memchr(host, ':', (size_t) (end - host));
        if (!addr_end) {
            addr_end = end;
        }
        *port_start = addr_end;
    }

    size_t len = (size_t) (addr_end - host);
    if (!len || len >= WS_GENERAL_LEN_128) {
        return -1;
    }
    memcpy(address, host, len);
    address[len] = '\0';

    struct in_addr ipv4;
    struct in6_addr ipv6;
    if (bracketed) {
        if (inet_pton(AF_INET6, address, &ipv6) != 1) {
            return -1;
        }
        *type = URI_TYPE_IPV6;
    } else if (inet_pton(AF_INET, address, &ipv4) == 1) {
        *type = URI_TYPE_IPV4;
    } else {
        if (strspn(address, "0123456789.") == len || !ws_domain_valid(address)) {
            return -1;
        }
        *type = URI_TYPE_DOMAIN;
    }
    return 0;
}

int ParseServerUrl(const char *uri, char *address, int *port, char *path, UriType *type, const char **protocol)
{
    static const char *const schemes[] = {WS_SCHEME_WS, WS_SCHEME_WSS, WS_SCHEME_HTTP, WS_SCHEME_HTTPS};
    const char *host = NULL;
    for (size_t i = 0; i < LWS_ARRAY_SIZE(schemes); i++) {
        size_t len = strlen(schemes[i]);
        if (!strncmp(uri, schemes[i], len) && !strncmp(uri + len, "://", 3)) {
            *protocol = schemes[i];
            host = uri + len + 3;
            break;
        }
    }
    if (!host) {
        return -1;
    }

    const char *target = host + strcspn(host, "/?");
    const char *port_start;
    if (ws_parse_host(host, target, address, type, &port_start)) {
        return -1;
    }
    *port = !strcmp(*protocol, WS_SCHEME_WSS) || !strcmp(*protocol, WS_SCHEME_HTTPS) ? 443 : 80;
    if (port_start != target) {
        if (*port_start++ != ':' || *port_start < '0' || *port_start > '9') {
            return -1;
        }
        char *end;
        errno = 0;
        long value = strtol(port_start, &end, 10);
        if (errno || end != target || value < 1 || value > 65535) {
            return -1;
        }
        *port = (int) value;
    }

    for (const char *p = target; *p; p++) {
        if (*p == '%') {
            if (!isxdigit((unsigned char) p[1]) || !isxdigit((unsigned char) p[2])) {
                return -1;
            }
            p += 2;
        } else if (!ws_ascii_alnum((unsigned char) *p) && !strchr("-._~!$&'()*+,;=:@/?", *p)) {
            return -1;
        }
    }
    int n = snprintf(path, WS_GENERAL_LEN_256, "%s%s", *target == '/' ? "" : "/", target);
    return n < 0 || n >= WS_GENERAL_LEN_256 ? -1 : 0;
}
