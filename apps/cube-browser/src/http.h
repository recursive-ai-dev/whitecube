#ifndef CB_HTTP_H
#define CB_HTTP_H
#include <stddef.h>
#include <stdint.h>
#include "policy.h"
#define CB_HTTP_VERSION 1u
#define CB_POST_LIMIT 16384u
#define CB_COOKIE_HEADER 4096u
#define CB_COOKIE_LINES 16u
enum {
    CB_HTTP_FLAG_GZIP        = 1u << 0,
    CB_HTTP_FLAG_TLS12       = 1u << 1,
    CB_HTTP_FLAG_DNT         = 1u << 2,
    CB_HTTP_FLAG_GPC         = 1u << 3,
    CB_HTTP_FLAG_ALLOW_MIXED = 1u << 4
};
/* Fixed versioned, sealed IPC payloads; no pointers or arbitrary unsafe headers. */
struct cb_http_request {
    uint32_t version, kind, post, length, download;
    uint32_t timeout_ms, max_body, flags;
    char method[16];
    char url[4096], initiator[4096], policy[CB_POLICY_LIMIT];
    char cookie[CB_COOKIE_HEADER], etag[256], modified[128];
    char user_agent[256], accept_language[128], referer[4096];
    char content_type[128], extra_headers[1024];
    char proxy[280], dns_server[64];
    char body[CB_POST_LIMIT+1];
};
struct cb_http_metadata {
    uint32_t version, status, cookie_count;
    char policy[CB_POLICY_LIMIT], location[4096], mime[128];
    char etag[256], modified[128], cache_control[512], vary[256];
    char allow_origin[320], allow_credentials[16], disposition[512];
    char cookies[CB_COOKIE_LINES][4096];
};
int cb_http_request_valid(const struct cb_http_request *r);
int cb_http_metadata_valid(const struct cb_http_metadata *m);
/* Exact JavaScript MIME essence, or a response Content-Type with parameters. */
int cb_javascript_mime(const char *value,size_t length);
int cb_http_javascript_mime(const char *value);
#endif
