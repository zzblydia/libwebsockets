#ifndef WS_UTILS_INTERNAL_H
#define WS_UTILS_INTERNAL_H

#include <stddef.h>

#include "ws-utils.h"

#define WS_SCHEME_WSS   "wss"
#define WS_SCHEME_WS    "ws"
#define WS_SCHEME_HTTPS "https"
#define WS_SCHEME_HTTP  "http"

typedef enum {
    DIR_LOCAL,
    DIR_PEER,
    DIR_BUTT
} AddrInfoDirection;

struct lws_context;

int ws_GetAddrInfo(struct lws_context *context, int fd, int direction, char *ip, unsigned short *port);
int header_value_valid(const char *value, int len);
int header_value_length(const char *value, size_t capacity);
int header_name_length(const char *name);
int http_header_matches(const char *name, const char *lowercase);
int ParseServerUrl(const char *uri, char *address, int *port, char *path, UriType *type, const char **protocol);

#endif // WS_UTILS_INTERNAL_H
