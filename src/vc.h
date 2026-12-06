#ifndef VC_H
#define VC_H

#include <re.h>
#include <cJSON.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdint.h>

#define VC_MAX_NODES 32
#define VC_MAX_PROFILES 16
#define VC_ID 65
#define VC_URL 512
#define VC_SECRET 129
#define VC_PATH 1024
#define VC_MAX_PARTICIPANTS 100
#define VC_MAX_PEERS 512
#define VC_CAMERA_SLOTS 10
#define VC_AUDIO_SLOTS 10
#define VC_SEND_SLOTS 3
#define VC_RECV_SLOTS (VC_AUDIO_SLOTS + VC_CAMERA_SLOTS + 1)
#define VC_TOKEN_TTL 75
#define VC_PERM_AUDIO 1
#define VC_PERM_VIDEO 2
#define VC_PERM_SCREEN 4
#define VC_PERM_MODERATE 8

enum vc_role { VC_ALL, VC_CONTROL, VC_MEDIA, VC_TURN };
enum vc_kind { VC_AUDIO, VC_CAMERA, VC_SCREEN };

struct vc_profile {
    char id[VC_ID];
    int participants, ingress_mbps, egress_mbps, pps;
};

struct vc_node {
    char id[VC_ID], region[VC_ID], profile[VC_ID], signal[VC_URL];
    char key[VC_SECRET], heartbeat_key[VC_SECRET];
    char stun[VC_URL], turn_udp[VC_URL], turn_tls[VC_URL];
    int64_t last_seen;
    int ingress_kbps, egress_kbps, pps, cpu_pct, relay_pct;
    unsigned pressure;
    bool draining, configured_drain, local;
    cJSON *participants;
};

struct vc_config {
    enum vc_role role;
    char listen[100], origin[VC_URL], tls_pem[VC_PATH], database[VC_PATH];
    char api_key[VC_SECRET], node_id[VC_ID], media_bind[100], media_public[100];
    char turn_file[VC_PATH], turn_secret[VC_SECRET];
    char control_url[VC_URL], webhook_url[VC_URL], webhook_secret[VC_SECRET], ca_file[VC_PATH];
    bool demo, insecure_loopback;
    unsigned media_min, media_max;
    size_t node_count, profile_count;
    struct vc_node nodes[VC_MAX_NODES];
    struct vc_profile profiles[VC_MAX_PROFILES];
};

struct vc_claim {
    char room[VC_ID], participant[VC_ID], node[VC_ID];
    int generation, permissions, limit;
    int64_t expires;
};

struct vc_metrics {
    uint64_t ingress, egress, ingress_packets, egress_packets, drop, joins, auth_fail, plis, nacks;
};

struct vc_transport;
struct vc_app {
    struct vc_config config;
    sqlite3 *db;
    struct http_sock *http;
    struct websock *ws;
    struct tls *dtls;
    struct http_cli *client;
    struct http_req *heartbeat, *webhook;
    struct tmr timer, shutdown;
    struct list peers;
    struct vc_metrics metrics;
    char config_path[VC_PATH];
    size_t sockets, online;
    int64_t webhook_id;
    int webhook_attempts;
    uint32_t media_next;
    int relay_pid;
    bool stopping, draining, relay_failed;
};

bool vc_has_control(const struct vc_app *app);
bool vc_has_media(const struct vc_app *app);
bool vc_id(const char *str);
const char *vc_json_string(const cJSON *obj, const char *key);
int vc_json_int(const cJSON *obj, const char *key, int fallback);
cJSON *vc_parse(const void *data, size_t length);
bool vc_secret_equal(const char *a, const char *b);
struct vc_node *vc_node(struct vc_config *config, const char *id);
const struct vc_profile *vc_profile(const struct vc_config *config, const char *id);
int vc_config_read(struct vc_config *config, const char *path, enum vc_role role);
int vc_config_node(struct vc_config *c, const cJSON *entry, struct vc_node *n);
int vc_relay_start(struct vc_app *app);
bool vc_relay_config_valid(const struct vc_config *config);
int vc_coturn_main(int argc, char **argv);

int vc_http_start(struct vc_app *app);
int vc_control_open(struct vc_app *app);
void vc_control_tick(struct vc_app *app);
cJSON *vc_control_request(struct vc_app *app, const char *method, const char *path,
                          const cJSON *body, const char *bearer, int *status);
cJSON *vc_error(const char *code);
cJSON *vc_demo_credentials(struct vc_app *app, const cJSON *body, int *status);
bool vc_admit(struct vc_app *app, const char *token, struct vc_claim *claim);
bool vc_activate(struct vc_app *app, const struct vc_claim *claim);
void vc_media_validate(struct vc_app *app, const cJSON *disconnects);
cJSON *vc_media_snapshot(const struct vc_app *app);
void vc_event(struct vc_app *app, const char *type, const char *room, const char *participant, int generation);

int vc_media_start(struct vc_app *app);
void vc_media_upgrade(struct vc_app *app, struct http_conn *conn, const struct http_msg *msg);
void vc_media_end(struct vc_app *app, const char *room, const char *participant);
void vc_media_tick(struct vc_app *app);
cJSON *vc_media_participants(const struct vc_app *app, const char *room);

#endif
