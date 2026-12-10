#include "assets.h"
#include "vc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

struct rate {
    struct sa ip;
    uint64_t window;
    unsigned count;
};

static struct rate rates[4096];

static const char *reason(int code)
{
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 429: return "Too Many Requests";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default: return "Internal Server Error";
    }
}

static void json(struct http_conn *conn, int status, cJSON *body)
{
    char *value = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!value) {
        http_ereply(conn, 500, reason(500));
        return;
    }
    http_reply(conn, (uint16_t)status, reason(status),
               "Content-Type: application/json\r\nContent-Length: %zu\r\n"
               "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n\r\n%s",
               strlen(value), value);
    cJSON_free(value);
}

static bool limit(struct http_conn *conn)
{
    const struct sa *ip = http_conn_peer(conn);
    if (!ip) return false;
    struct rate *r = &rates[sa_hash(ip, SA_ADDR) % (sizeof(rates) / sizeof(*rates))];
    uint64_t now = tmr_jiffies();
    if (!sa_cmp(ip, &r->ip, SA_ADDR) || now - r->window >= 1000) {
        r->ip = *ip;
        r->window = now;
        r->count = 0;
    }
    return r->count++ < 160;
}

static const char *bearer(const struct http_msg *msg, char out[VC_SECRET])
{
    const struct http_hdr *h = http_msg_hdr(msg, HTTP_HDR_AUTHORIZATION);
    if (!h || h->val.l < 8 || h->val.l - 7 >= VC_SECRET || memcmp(h->val.p, "Bearer ", 7))
        return NULL;
    memcpy(out, h->val.p + 7, h->val.l - 7);
    out[h->val.l - 7] = 0;
    return out;
}

static void metrics(struct vc_app *app, struct http_conn *conn)
{
    const struct vc_metrics *m = &app->metrics;
    http_creply(conn, 200, "OK", "text/plain; version=0.0.4; charset=utf-8",
        "# TYPE videocalls_peers gauge\nvideocalls_peers %zu\n"
        "videocalls_signaling_sockets %zu\n"
        "# TYPE videocalls_media_ingress_bytes_total counter\nvideocalls_media_ingress_bytes_total %llu\n"
        "# TYPE videocalls_media_egress_bytes_total counter\nvideocalls_media_egress_bytes_total %llu\n"
        "# TYPE videocalls_media_ingress_packets_total counter\nvideocalls_media_ingress_packets_total %llu\n"
        "# TYPE videocalls_media_egress_packets_total counter\nvideocalls_media_egress_packets_total %llu\n"
        "# TYPE videocalls_media_overload_drops_total counter\nvideocalls_media_overload_drops_total %llu\n"
        "videocalls_joins_total %llu\nvideocalls_join_auth_failures_total %llu\n"
        "videocalls_keyframe_requests_total %llu\nvideocalls_retransmits_total %llu\n"
        "videocalls_draining %d\n",
        app->online, app->sockets, (unsigned long long)m->ingress, (unsigned long long)m->egress,
        (unsigned long long)m->ingress_packets, (unsigned long long)m->egress_packets, (unsigned long long)m->drop,
        (unsigned long long)m->joins, (unsigned long long)m->auth_fail,
        (unsigned long long)m->plis, (unsigned long long)m->nacks, app->draining);
}

static bool asset(struct vc_app *app, const struct http_msg *msg, struct http_conn *conn)
{
    for (const struct vc_asset *entry = vc_assets; entry->path; entry++) {
        if (pl_strcmp(&msg->path, entry->path))
            continue;
        bool sdk = !strncmp(entry->path, "/sdk/", 5);
        bool segmenter = !strcmp(entry->path, "/sdk/v1/background-segmenter.mjs");
        if (!sdk && !app->config.demo) return false;
        http_reply(conn, 200, "OK", "Content-Type: %s\r\nContent-Length: %zu\r\n"
            "%sX-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n"
            "Content-Security-Policy: default-src 'none'; script-src 'self'%s; style-src 'self'; "
            "connect-src 'self' ws: wss:; worker-src 'self'; media-src 'self' blob:; base-uri 'none'; frame-ancestors 'none'\r\n"
            "\r\n%b", entry->mime, entry->size,
            sdk ? "Access-Control-Allow-Origin: *\r\nCache-Control: public, max-age=300\r\n" :
            "Cache-Control: no-store\r\n", segmenter ? " 'wasm-unsafe-eval'" : "", entry->data, entry->size);
        return true;
    }
    return false;
}

static void request(struct http_conn *conn, const struct http_msg *msg, void *arg)
{
    struct vc_app *app = arg;
    if (!limit(conn)) {
        json(conn, 429, vc_error("rate_limit"));
        return;
    }
    char key[VC_SECRET], path[256], method[16];
    const char *token = bearer(msg, key);
    bool get = !pl_strcmp(&msg->met, "GET");
    if (get && !pl_strcmp(&msg->path, "/healthz")) {
        bool failed = app->relay_failed;
        cJSON *j = cJSON_CreateObject();
        cJSON_AddBoolToObject(j, "live", !failed);
        json(conn, failed ? 503 : 200, j);
        return;
    }
    if (get && !pl_strcmp(&msg->path, "/readyz")) {
        const struct vc_node *node = vc_node(&app->config, app->config.node_id);
        bool ready = !app->stopping && !app->draining && !app->relay_failed &&
                     !(node && node->configured_drain);
        cJSON *j = cJSON_CreateObject();
        cJSON_AddBoolToObject(j, "ready", ready);
        json(conn, ready ? 200 : 503, j);
        return;
    }
    if (get && !pl_strcmp(&msg->path, "/metrics")) {
        struct vc_node *node = vc_node(&app->config, app->config.node_id);
        if ((app->config.insecure_loopback && app->config.demo) || vc_secret_equal(token, app->config.api_key) ||
            (node && vc_secret_equal(token, node->heartbeat_key)))
            metrics(app, conn);
        else
            json(conn, 401, vc_error("unauthorized"));
        return;
    }
    if (get && !pl_strcmp(&msg->path, "/v1/signal") && vc_has_media(app)) {
        vc_media_upgrade(app, conn, msg);
        return;
    }
    if (get && asset(app, msg, conn))
        return;
    if (pl_strcpy(&msg->path, path, sizeof(path)) || pl_strcpy(&msg->met, method, sizeof(method))) {
        json(conn, 400, vc_error("request_too_long"));
        return;
    }
    bool demo = !strcmp(path, "/demo/join") && !strcmp(method, "POST") && app->config.demo;
    bool control = vc_has_control(app) && !strncmp(path, "/v1/", 4);
    if (!demo && !control) {
        json(conn, 404, vc_error("not_found"));
        return;
    }
    if (demo) {
        const struct http_hdr *origin = http_msg_xhdr(msg, "Origin");
        if (!origin || pl_strcmp(&origin->val, app->config.origin)) {
            json(conn, 403, vc_error("origin_denied"));
            return;
        }
    }
    cJSON *body = NULL;
    if (msg->clen) {
        body = vc_parse(mbuf_buf(msg->mb), mbuf_get_left(msg->mb));
        if (!body) {
            json(conn, 400, vc_error("invalid_json"));
            return;
        }
    }
    int status = 200;
    cJSON *response = demo ? vc_demo_credentials(app, body, &status) :
        vc_control_request(app, method, path, body, token, &status);
    cJSON_Delete(body);
    json(conn, status, response);
}

int vc_http_start(struct vc_app *app)
{
    struct sa listener;
    int err = sa_decode(&listener, app->config.listen, strlen(app->config.listen));
    if (!err) {
        if (app->config.insecure_loopback)
            err = http_listen(&app->http, &listener, request, app);
        else
            err = https_listen(&app->http, &listener, app->config.tls_pem, request, app);
    }
    if (!err)
        http_set_max_body_size(app->http, 65536);
    return err;
}
