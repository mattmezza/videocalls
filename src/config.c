#include "vc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int no_pem_password(char *buffer, int size, int writing, void *arg)
{
    (void)buffer;
    (void)size;
    (void)writing;
    (void)arg;
    return 0;
}

static bool valid_tls_pem(const char *path)
{
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return false;
    SSL_CTX_set_default_passwd_cb(ctx, no_pem_password);
    bool valid = SSL_CTX_use_certificate_chain_file(ctx, path) == 1 &&
                 SSL_CTX_use_PrivateKey_file(ctx, path, SSL_FILETYPE_PEM) == 1 &&
                 SSL_CTX_check_private_key(ctx) == 1;
    SSL_CTX_free(ctx);
    if (!valid) ERR_clear_error();
    return valid;
}

bool vc_has_control(const struct vc_app *app)
{
    return app->config.role == VC_ALL || app->config.role == VC_CONTROL;
}

bool vc_has_media(const struct vc_app *app)
{
    return app->config.role == VC_ALL || app->config.role == VC_MEDIA;
}

bool vc_id(const char *str)
{
    if (!str || !*str || strlen(str) >= VC_ID)
        return false;
    return strspn(str, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(str);
}

const char *vc_json_string(const cJSON *obj, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
}

int vc_json_int(const cJSON *obj, const char *key, int fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint)
        return fallback;
    return item->valueint;
}

cJSON *vc_parse(const void *data, size_t length)
{
    if (!data || !length || length > 65536 || memchr(data, 0, length))
        return NULL;

    const char *bytes = data;
    for (size_t i = 0; i + 5 < length; i++) {
        if (bytes[i] == '\\' && !memcmp(bytes + i, "\\u0000", 6))
            return NULL;
        if (bytes[i] == '\\')
            i++;
    }

    const char *end = NULL;
    cJSON *json = cJSON_ParseWithLengthOpts(data, length, &end, false);
    while (end && end < bytes + length && strchr(" \t\r\n", *end))
        end++;
    if (!cJSON_IsObject(json) || end != bytes + length) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}

bool vc_secret_equal(const char *a, const char *b)
{
    if (!a || !b || !*a || !*b)
        return false;
    size_t n = strlen(a);
    return n == strlen(b) && CRYPTO_memcmp(a, b, n) == 0;
}

struct vc_node *vc_node(struct vc_config *config, const char *id)
{
    for (size_t i = 0; id && i < config->node_count; i++)
        if (!strcmp(config->nodes[i].id, id))
            return &config->nodes[i];
    return NULL;
}

const struct vc_profile *vc_profile(const struct vc_config *config, const char *id)
{
    for (size_t i = 0; id && i < config->profile_count; i++)
        if (!strcmp(config->profiles[i].id, id))
            return &config->profiles[i];
    return NULL;
}

static int string(const cJSON *obj, const char *key, char *dest, size_t size, bool required)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item)
        return required ? EINVAL : 0;
    const char *value = cJSON_GetStringValue(item);
    if (!value || strlen(value) >= size || (required && !*value) || strpbrk(value, "\r\n\t"))
        return EINVAL;
    strcpy(dest, value);
    return 0;
}
#define READ(obj, key, member, required) string(obj, key, member, sizeof(member), required)

static bool secret(const char *value)
{
    return strlen(value) >= 32 && !strchr(value, ' ');
}

static bool flag(const cJSON *body, const char *key, bool *result)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(body, key);
    if (item && !cJSON_IsBool(item))
        return false;
    *result = cJSON_IsTrue(item);
    return true;
}

static bool url(const char *value, const char *prefix)
{
    const char *rest = value + strlen(prefix);
    return !strncmp(value, prefix, strlen(prefix)) && *rest && !strpbrk(rest, " \"'\\#@");
}

static int load_profiles(struct vc_config *c, const cJSON *json)
{
    const cJSON *profiles = cJSON_GetObjectItemCaseSensitive(json, "profiles");
    if (!cJSON_IsObject(profiles))
        return EINVAL;
    const cJSON *entry;
    cJSON_ArrayForEach(entry, profiles) {
        if (!vc_id(entry->string) || vc_profile(c, entry->string) || !cJSON_IsObject(entry)
            || c->profile_count == VC_MAX_PROFILES)
            return EINVAL;
        struct vc_profile *p = &c->profiles[c->profile_count++];
        strcpy(p->id, entry->string);
        p->participants = vc_json_int(entry, "maxParticipantsPerRoom", 0);
        p->ingress_mbps = vc_json_int(entry, "ingressBudgetMbps", 0);
        p->egress_mbps = vc_json_int(entry, "egressBudgetMbps", 0);
        p->pps = vc_json_int(entry, "packetBudgetPps", 0);
        if (p->participants < 2 || p->participants > VC_MAX_PARTICIPANTS ||
            p->ingress_mbps < 1 || p->ingress_mbps > 10000 ||
            p->egress_mbps < 1 || p->egress_mbps > 10000 ||
            p->pps < 1 || p->pps > 10000000)
            return EINVAL;
    }
    return c->profile_count ? 0 : EINVAL;
}

int vc_config_node(struct vc_config *c, const cJSON *entry, struct vc_node *n)
{
    if (!cJSON_IsObject(entry)) return EINVAL;
    memset(n, 0, sizeof(*n));
    int err = READ(entry, "id", n->id, true) | READ(entry, "region", n->region, true) |
        READ(entry, "profile", n->profile, true) | READ(entry, "signalingUrl", n->signal, true) |
        READ(entry, "joinSecret", n->key, true) | READ(entry, "heartbeatSecret", n->heartbeat_key, false) |
        READ(entry, "stunUrl", n->stun, false) | READ(entry, "turnUdpUrl", n->turn_udp, false) |
        READ(entry, "turnTlsUrl", n->turn_tls, false);
    n->local = !strcmp(n->id, c->node_id) && c->role == VC_ALL;
    if (err || !vc_id(n->id) || !vc_id(n->region) || !vc_profile(c, n->profile) ||
        !flag(entry, "draining", &n->configured_drain) || !secret(n->key) ||
        (!n->local && !secret(n->heartbeat_key)) ||
        !(url(n->signal, "wss://") || (c->insecure_loopback && url(n->signal, "ws://"))) ||
        (*n->stun && !url(n->stun, "stun:")) || (*n->turn_udp && !url(n->turn_udp, "turn:")) ||
        (*n->turn_tls && !url(n->turn_tls, "turns:")) ||
        ((*n->turn_udp || *n->turn_tls) && !secret(c->turn_secret)))
        return EINVAL;
    return 0;
}

static int load_nodes(struct vc_config *c, const cJSON *json)
{
    const cJSON *nodes = cJSON_GetObjectItemCaseSensitive(json, "nodes");
    if (!cJSON_IsArray(nodes))
        return EINVAL;
    const cJSON *entry;
    cJSON_ArrayForEach(entry, nodes) {
        if (c->node_count == VC_MAX_NODES)
            return EINVAL;
        struct vc_node *n = &c->nodes[c->node_count];
        if (vc_config_node(c, entry, n) || vc_node(c, n->id))
            return EINVAL;
        c->node_count++;
    }
    return c->node_count ? 0 : EINVAL;
}

int vc_config_read(struct vc_config *c, const char *path, enum vc_role role)
{
    memset(c, 0, sizeof(*c));
    c->role = role;
    strcpy(c->listen, "127.0.0.1:8443");
    strcpy(c->media_bind, "0.0.0.0");
    strcpy(c->database, "videocalls.db");
    strcpy(c->ca_file, "/etc/ssl/certs/ca-certificates.crt");

    FILE *file = fopen(path, "rb");
    if (!file)
        return errno;
    char buffer[65537];
    size_t length = fread(buffer, 1, sizeof(buffer), file);
    bool failed = ferror(file);
    fclose(file);
    cJSON *json = failed ? NULL : vc_parse(buffer, length);
    if (!json)
        return EINVAL;

    int err = READ(json, "listen", c->listen, false) | READ(json, "origin", c->origin, false) |
        READ(json, "tlsPem", c->tls_pem, false) | READ(json, "database", c->database, false) |
        READ(json, "apiKey", c->api_key, false) | READ(json, "nodeId", c->node_id, false) |
        READ(json, "mediaBind", c->media_bind, false) | READ(json, "mediaPublicIp", c->media_public, false) |
        READ(json, "turnConfig", c->turn_file, false) | READ(json, "turnSecret", c->turn_secret, false) |
        READ(json, "caFile", c->ca_file, false) | READ(json, "controlUrl", c->control_url, false) | READ(json, "webhookUrl", c->webhook_url, false) |
        READ(json, "webhookSecret", c->webhook_secret, false);
    if (!flag(json, "demo", &c->demo) || !flag(json, "insecureLoopback", &c->insecure_loopback))
        err = EINVAL;
    if (role != VC_TURN) {
        struct sa addr;
        if (sa_decode(&addr, c->listen, strlen(c->listen)) || !sa_port(&addr) ||
            (c->insecure_loopback ? !sa_is_loopback(&addr) : !valid_tls_pem(c->tls_pem)) ||
            !(url(c->origin, "https://") || (c->insecure_loopback && url(c->origin, "http://"))) ||
            !*c->database)
            err = EINVAL;

        if (role == VC_ALL || role == VC_CONTROL) {
            if (!secret(c->api_key))
                err = EINVAL;
        }
        if (role == VC_ALL || role == VC_MEDIA) {
            struct in_addr ip;
            int min = vc_json_int(json, "mediaMinPort", 40000);
            int max = vc_json_int(json, "mediaMaxPort", 40511);
            if (!vc_id(c->node_id) || inet_pton(AF_INET, c->media_bind, &ip) != 1 ||
                inet_pton(AF_INET, c->media_public, &ip) != 1 || !ip.s_addr ||
                min < 1024 || max > 65535 || min > max)
                err = EINVAL;
            c->media_min = (unsigned)min;
            c->media_max = (unsigned)max;
        }
        if (role == VC_MEDIA && !(url(c->control_url, "https://") ||
            (c->insecure_loopback && url(c->control_url, "http://"))))
            err = EINVAL;
        if (c->demo && (role != VC_ALL || !c->insecure_loopback))
            err = EINVAL;
        if (*c->webhook_url && (!url(c->webhook_url, "https://") || !secret(c->webhook_secret)))
            err = EINVAL;
        err |= load_profiles(c, json);
        if (!err)
            err = load_nodes(c, json);
        if ((role == VC_ALL || role == VC_MEDIA) && !vc_node(c, c->node_id))
            err = EINVAL;
        for (size_t i = 0; i < c->node_count; i++)
            if ((*c->nodes[i].turn_udp || *c->nodes[i].turn_tls) && !secret(c->turn_secret))
                err = EINVAL;
    }
    if ((role == VC_TURN || *c->turn_file) && !vc_relay_config_valid(c))
        err = EINVAL;
    cJSON_Delete(json);
    return err ? EINVAL : 0;
}
