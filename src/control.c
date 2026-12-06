#include "vc.h"

#include <errno.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct room {
    char id[VC_ID], node[VC_ID], region[VC_ID], hint[VC_ID];
    int generation, seats, ingress, egress, pps;
    int64_t expires;
    bool active, ended;
};

struct statement { sqlite3_stmt *p; };

static struct statement sql(sqlite3 *db, const char *query)
{
    struct statement s = {NULL};
    if (db && sqlite3_prepare_v2(db, query, -1, &s.p, NULL) != SQLITE_OK)
        fprintf(stderr, "{\"event\":\"database_error\",\"code\":%d}\n", sqlite3_errcode(db));
    return s;
}

static void str(struct statement s, int index, const char *value)
{
    if (s.p) sqlite3_bind_text(s.p, index, value, -1, SQLITE_TRANSIENT);
}

static void num(struct statement s, int index, int64_t value)
{
    if (s.p) sqlite3_bind_int64(s.p, index, value);
}

static bool run(struct statement s)
{
    bool ok = s.p && sqlite3_step(s.p) == SQLITE_DONE;
    sqlite3_finalize(s.p);
    return ok;
}

static const char *col(sqlite3_stmt *s, int index)
{
    const unsigned char *value = sqlite3_column_text(s, index);
    return value ? (const char *)value : "";
}

static bool load_room(struct vc_app *app, const char *id, struct room *r)
{
    memset(r, 0, sizeof(*r));
    struct statement s = sql(app->db, "SELECT node,region,hint,generation,seats,ingress,egress,pps,"
                                         "expires,active,ended FROM rooms WHERE id=?");
    str(s, 1, id);
    bool found = s.p && sqlite3_step(s.p) == SQLITE_ROW;
    if (found) {
        strcpy(r->id, id);
        snprintf(r->node, sizeof(r->node), "%s", col(s.p, 0));
        snprintf(r->region, sizeof(r->region), "%s", col(s.p, 1));
        snprintf(r->hint, sizeof(r->hint), "%s", col(s.p, 2));
        r->generation = sqlite3_column_int(s.p, 3);
        r->seats = sqlite3_column_int(s.p, 4);
        r->ingress = sqlite3_column_int(s.p, 5);
        r->egress = sqlite3_column_int(s.p, 6);
        r->pps = sqlite3_column_int(s.p, 7);
        r->expires = sqlite3_column_int64(s.p, 8);
        r->active = sqlite3_column_int(s.p, 9) != 0;
        r->ended = sqlite3_column_int(s.p, 10) != 0;
    }
    sqlite3_finalize(s.p);
    return found;
}

int vc_control_open(struct vc_app *app)
{
    if (sqlite3_open_v2(app->config.database, &app->db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
        return EIO;
    sqlite3_busy_timeout(app->db, 100);
    const char *schema =
        "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;"
        "CREATE TABLE IF NOT EXISTS rooms("
        "id TEXT PRIMARY KEY,node TEXT NOT NULL,region TEXT NOT NULL,hint TEXT NOT NULL,"
        "generation INTEGER NOT NULL,seats INTEGER NOT NULL,ingress INTEGER NOT NULL,"
        "egress INTEGER NOT NULL,pps INTEGER NOT NULL,expires INTEGER NOT NULL,"
        "active INTEGER NOT NULL DEFAULT 0,ended INTEGER NOT NULL DEFAULT 0,"
        "operation TEXT NOT NULL DEFAULT '');"
        "CREATE INDEX IF NOT EXISTS rooms_node ON rooms(node,ended,active,expires);"
        "CREATE TABLE IF NOT EXISTS bans(room TEXT NOT NULL,participant TEXT NOT NULL,"
        "PRIMARY KEY(room,participant));"
        "CREATE TABLE IF NOT EXISTS outbox(id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "body TEXT NOT NULL, attempts INTEGER NOT NULL DEFAULT 0,due INTEGER NOT NULL);";
    return sqlite3_exec(app->db, schema, NULL, NULL, NULL) == SQLITE_OK ? 0 : EIO;
}

static bool exec_sql(struct vc_app *app, const char *query)
{
    return sqlite3_exec(app->db, query, NULL, NULL, NULL) == SQLITE_OK;
}

cJSON *vc_error(const char *code)
{
    cJSON *response = cJSON_CreateObject();
    cJSON_AddStringToObject(response, "error", code);
    return response;
}

static cJSON *error(int *status, int value, const char *code)
{
    *status = value;
    return vc_error(code);
}

static bool digest(const char *key, const void *message, size_t len, char hex[65])
{
    unsigned char hash[32];
    unsigned n = 0;
    if (!HMAC(EVP_sha256(), key, (int)strlen(key), message, len, hash, &n) || n != sizeof(hash))
        return false;
    for (size_t i = 0; i < sizeof(hash); i++)
        snprintf(hex + i * 2, 3, "%02x", hash[i]);
    return true;
}

static bool healthy(const struct vc_app *app, const struct vc_node *node)
{
    return node && (node->local ? !app->stopping && !app->relay_failed :
                    node->last_seen && time(NULL) - node->last_seen <= 15);
}

static bool fits(struct vc_app *app, struct vc_node *node, const struct room *r)
{
    const struct vc_profile *profile = vc_profile(&app->config, node->profile);
    if (r->seats > profile->participants || (node->draining || node->configured_drain) ||
        (node->local && app->draining) || node->cpu_pct >= 85 || node->relay_pct >= 85)
        return false;

    struct statement s = sql(app->db, "SELECT coalesce(sum(ingress),0),coalesce(sum(egress),0),"
              "coalesce(sum(pps),0) FROM rooms WHERE node=? AND ended=0 AND (active=1 OR expires>?) AND id<>?");
    str(s, 1, node->id);
    num(s, 2, time(NULL));
    str(s, 3, r->id);
    bool ok = false;
    if (s.p && sqlite3_step(s.p) == SQLITE_ROW) {
        int64_t ingress = sqlite3_column_int64(s.p, 0);
        int64_t egress = sqlite3_column_int64(s.p, 1);
        int64_t pps = sqlite3_column_int64(s.p, 2);
        if (ingress < node->ingress_kbps) ingress = node->ingress_kbps;
        if (egress < node->egress_kbps) egress = node->egress_kbps;
        if (pps < node->pps) pps = node->pps;
        ok = ingress + r->ingress <= profile->ingress_mbps * 1000 &&
             egress + r->egress <= profile->egress_mbps * 1000 &&
             pps + r->pps <= profile->pps;
    }
    sqlite3_finalize(s.p);
    return ok;
}

static struct vc_node *place(struct vc_app *app, const struct room *r, const char *omit)
{
    if (app->stopping || (app->config.role == VC_CONTROL && app->draining))
        return NULL;
    struct vc_node *best = NULL;
    for (size_t i = 0; i < app->config.node_count; i++) {
        struct vc_node *n = &app->config.nodes[i];
        if (!healthy(app, n) || (omit && !strcmp(n->id, omit)) ||
            (*r->hint && strcmp(r->hint, n->id)) || !fits(app, n, r))
            continue;
        if (best) {
            bool same = !strcmp(n->region, r->region);
            bool best_same = !strcmp(best->region, r->region);
            const struct vc_profile *a = vc_profile(&app->config, n->profile);
            const struct vc_profile *b = vc_profile(&app->config, best->profile);
            if (same != best_same ? !same :
                a->participants != b->participants ? a->participants > b->participants :
                a->egress_mbps != b->egress_mbps ? a->egress_mbps > b->egress_mbps :
                strcmp(n->id, best->id) > 0)
                continue;
        }
        best = n;
    }
    return best;
}

static void estimate(struct room *r)
{
    int cameras = r->seats - 1 < VC_CAMERA_SLOTS ? r->seats - 1 : VC_CAMERA_SLOTS;
    int audio = r->seats - 1 < VC_AUDIO_SLOTS ? r->seats - 1 : VC_AUDIO_SLOTS;
    int64_t ingress = r->seats * (720 + 45) + 2400;
    int64_t egress = r->seats * (cameras * 200 + audio * 45 + 2400);
    r->ingress = (int)(ingress * 12 / 10);
    r->egress = (int)(egress * 12 / 10);
    r->pps = r->seats * (100 + cameras * 25 + audio * 50 + 245);
}

static cJSON *room_json(const struct room *r)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "id", r->id);
    cJSON_AddStringToObject(j, "nodeId", r->node);
    cJSON_AddNumberToObject(j, "generation", r->generation);
    cJSON_AddNumberToObject(j, "expectedParticipants", r->seats);
    cJSON_AddStringToObject(j, "state", r->ended ? "ended" : r->active ? "active" :
        r->expires <= time(NULL) ? "reservation_expired" : !*r->node ? "waiting" : "reserved");
    return j;
}

void vc_event(struct vc_app *app, const char *type, const char *room, const char *participant, int generation)
{
    if (!app->db || !*app->config.webhook_url)
        return;
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "type", type);
    cJSON_AddStringToObject(j, "roomId", room);
    if (participant) cJSON_AddStringToObject(j, "participantId", participant);
    cJSON_AddNumberToObject(j, "generation", generation);
    cJSON_AddNumberToObject(j, "occurredAt", (double)time(NULL));
    char *body = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!body) return;
    struct statement s = sql(app->db, "INSERT INTO outbox(body,due) "
               "SELECT ?,? WHERE (SELECT count(*) FROM outbox)<10000");
    str(s, 1, body);
    num(s, 2, time(NULL));
    run(s);
    cJSON_free(body);
}

static cJSON *create_room(struct vc_app *app, const cJSON *body, int *status)
{
    const char *id = vc_json_string(body, "id");
    const char *region = vc_json_string(body, "region");
    const char *hint = vc_json_string(body, "nodeHint");
    int seats = vc_json_int(body, "expectedParticipants", 10);
    if (!vc_id(id) || (region && !vc_id(region)) || (hint && !vc_node(&app->config, hint)) ||
        seats < 2 || seats > VC_MAX_PARTICIPANTS)
        return error(status, 400, "invalid_room");

    if (!exec_sql(app, "BEGIN IMMEDIATE"))
        return error(status, 503, "database_busy");

    struct room r;
    if (load_room(app, id, &r)) {
        exec_sql(app, "ROLLBACK");
        if (r.seats != seats || strcmp(r.region, region ? region : "") || strcmp(r.hint, hint ? hint : ""))
            return error(status, 409, "room_id_conflict");
        return room_json(&r);
    }

    strcpy(r.id, id);
    strcpy(r.region, region ? region : "");
    strcpy(r.hint, hint ? hint : "");
    r.seats = seats;
    r.generation = 1;
    r.expires = time(NULL) + 900;
    estimate(&r);
    struct vc_node *node = place(app, &r, NULL);
    if (!node && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "allowProvisioning"))) {
        exec_sql(app, "ROLLBACK");
        return error(status, 503, "capacity_unavailable");
    }

    if (node) strcpy(r.node, node->id);
    struct statement s = sql(app->db, "INSERT INTO rooms(id,node,region,hint,generation,seats,ingress,egress,pps,expires)"
                                         " VALUES(?,?,?,?,?,?,?,?,?,?)");
    str(s, 1, r.id); str(s, 2, r.node); str(s, 3, r.region); str(s, 4, r.hint);
    num(s, 5, r.generation); num(s, 6, r.seats); num(s, 7, r.ingress); num(s, 8, r.egress);
    num(s, 9, r.pps); num(s, 10, r.expires);
    if (!run(s)) {
        exec_sql(app, "ROLLBACK");
        return error(status, 503, "database_busy");
    }
    vc_event(app, node ? "room.created" : "room.waiting", r.id, NULL, r.generation);
    if (!exec_sql(app, "COMMIT")) {
        exec_sql(app, "ROLLBACK");
        return error(status, 503, "database_busy");
    }
    *status = node ? 201 : 202;
    return room_json(&r);
}

static bool banned(struct vc_app *app, const char *room, const char *participant)
{
    struct statement s = sql(app->db, "SELECT 1 FROM bans WHERE room=? AND participant=?");
    str(s, 1, room);
    str(s, 2, participant);
    bool result = !s.p || sqlite3_step(s.p) != SQLITE_DONE;
    sqlite3_finalize(s.p);
    return result;
}

static bool relocate(struct vc_app *app, struct room *r, bool recover, const char *operation)
{
    if (!exec_sql(app, "BEGIN IMMEDIATE"))
        return false;
    struct room previous = *r;
    if (recover)
        r->hint[0] = 0;
    struct vc_node *node = place(app, r, recover ? previous.node : NULL);
    if (!node) {
        *r = previous;
        exec_sql(app, "ROLLBACK");
        return false;
    }

    strcpy(r->node, node->id);
    r->generation++;
    r->active = false;
    r->expires = time(NULL) + 900;
    struct statement s = sql(app->db, "UPDATE rooms SET node=?,generation=?,active=0,expires=?,operation=? WHERE id=?");
    str(s, 1, r->node); num(s, 2, r->generation); num(s, 3, r->expires);
    str(s, 4, operation ? operation : ""); str(s, 5, r->id);
    bool ok = run(s);
    if (ok)
        vc_event(app, "room.reassigned", r->id, NULL, r->generation);
    if (!ok || !exec_sql(app, "COMMIT")) {
        exec_sql(app, "ROLLBACK");
        *r = previous;
        return false;
    }
    if (!strcmp(previous.node, app->config.node_id))
        vc_media_end(app, r->id, NULL);
    return true;
}

static void turn_entry(cJSON *array, const char *url, const char *username, const char *password)
{
    if (!*url) return;
    cJSON *entry = cJSON_CreateObject();
    cJSON_AddStringToObject(entry, "urls", url);
    if (username) {
        cJSON_AddStringToObject(entry, "username", username);
        cJSON_AddStringToObject(entry, "credential", password);
    }
    cJSON_AddItemToArray(array, entry);
}

static cJSON *credentials(struct vc_app *app, struct room *r, const cJSON *body, int *status)
{
    const char *participant = vc_json_string(body, "participantId");
    int permissions = vc_json_int(body, "permissions", 0);
    if (!vc_id(participant) || permissions < 0 || permissions > 15)
        return error(status, 400, "invalid_participant");
    if (banned(app, r->id, participant))
        return error(status, 403, "participant_removed");
    struct vc_node *node = vc_node(&app->config, r->node);
    if (!r->active && (!healthy(app, node) || r->expires <= time(NULL))) {
        if (!relocate(app, r, false, NULL))
            return error(status, 503, !*r->node && r->expires > time(NULL) ? "room_waiting" : "capacity_unavailable");
        node = vc_node(&app->config, r->node);
    }
    if (!healthy(app, node))
        return error(status, 503, "media_node_unavailable");

    char token[384], signature[65];
    int64_t expires = time(NULL) + VC_TOKEN_TTL;
    int length = snprintf(token, sizeof(token), "vc1.%s.%s.%s.%d.%d.%d.%lld",
              r->id, participant, node->id, r->generation, permissions, r->seats, (long long)expires);
    if (length < 0 || (size_t)length + sizeof(signature) + 1 > sizeof(token) ||
        !digest(node->key, token, (size_t)length, signature))
        return error(status, 500, "token_failure");
    snprintf(token + length, sizeof(token) - (size_t)length, ".%s", signature);

    cJSON *response = cJSON_CreateObject();
    cJSON_AddStringToObject(response, "signalingUrl", node->signal);
    cJSON_AddStringToObject(response, "token", token);
    cJSON_AddNumberToObject(response, "generation", r->generation);
    cJSON *ice = cJSON_AddArrayToObject(response, "iceServers");
    turn_entry(ice, node->stun, NULL, NULL);
    if (*node->turn_udp || *node->turn_tls) {
        char username[160], password[32];
        unsigned char mac[20];
        unsigned mac_len = 0;
        int n = snprintf(username, sizeof(username), "%lld:%s:%s",
                         (long long)time(NULL) + 43200, r->id, participant);
        if (!HMAC(EVP_sha1(), app->config.turn_secret, (int)strlen(app->config.turn_secret),
                  (const unsigned char *)username, (size_t)n, mac, &mac_len) || mac_len != sizeof(mac)) {
            cJSON_Delete(response);
            return error(status, 500, "relay_credentials_failure");
        }
        EVP_EncodeBlock((unsigned char *)password, mac, (int)mac_len);
        turn_entry(ice, node->turn_udp, username, password);
        turn_entry(ice, node->turn_tls, username, password);
    }

    return response;
}

static bool verify_claim(struct vc_app *app, struct vc_node *node, const char *token,
                         struct vc_claim *claim)
{
    if (!token || strlen(token) >= 384 || strncmp(token, "vc1.", 4))
        return false;
    const char *dot = strrchr(token, '.');
    char signature[65];
    if (!node || !digest(node->key, token, (size_t)(dot - token), signature) ||
        !vc_secret_equal(signature, dot + 1))
        return false;
    long long expiry;
    int pos = 0;
    if (sscanf(token, "vc1.%64[^.].%64[^.].%64[^.].%d.%d.%d.%lld%n",
        claim->room, claim->participant, claim->node, &claim->generation,
        &claim->permissions, &claim->limit, &expiry, &pos) != 7 ||
        token + pos != dot || strcmp(node->id, claim->node) ||
        expiry < time(NULL) || expiry > time(NULL) + VC_TOKEN_TTL ||
        claim->generation < 1 || !vc_id(claim->room) || !vc_id(claim->participant) ||
        claim->permissions < 0 || claim->permissions > 15 || claim->limit < 2 ||
        claim->limit > vc_profile(&app->config, node->profile)->participants)
        return false;
    claim->expires = expiry;
    if (app->db) {
        struct room r;
        if (!load_room(app, claim->room, &r) || r.ended || r.generation != claim->generation ||
            strcmp(r.node, node->id) || banned(app, claim->room, claim->participant) ||
            (!r.active && r.expires <= time(NULL)))
            return false;
    }
    return true;
}

bool vc_admit(struct vc_app *app, const char *token, struct vc_claim *claim)
{
    return verify_claim(app, vc_node(&app->config, app->config.node_id), token, claim);
}

bool vc_activate(struct vc_app *app, const struct vc_claim *claim)
{
    if (!app->db)
        return true;
    struct statement s = sql(app->db, "UPDATE rooms SET active=1 WHERE id=? "
                "AND node=? AND generation=? AND active=0 AND ended=0 AND expires>?");
    str(s, 1, claim->room); str(s, 2, claim->node); num(s, 3, claim->generation); num(s, 4, time(NULL));
    if (!run(s))
        return false;
    if (sqlite3_changes(app->db))
        vc_event(app, "room.started", claim->room, NULL, claim->generation);
    return true;
}

static bool operation_applied(struct vc_app *app, const char *room, const char *operation)
{
    struct statement s = sql(app->db, "SELECT 1 FROM rooms WHERE id=? AND operation=?");
    str(s, 1, room); str(s, 2, operation);
    bool result = s.p && sqlite3_step(s.p) == SQLITE_ROW;
    sqlite3_finalize(s.p);
    return result;
}

static cJSON *heartbeat(struct vc_app *app, const cJSON *body, const char *bearer, int *status)
{
    struct vc_node *node = vc_node(&app->config, vc_json_string(body, "id"));
    if (!node || node->local || !vc_secret_equal(bearer, node->heartbeat_key))
        return error(status, 401, "unauthorized");
    int ingress = vc_json_int(body, "ingressKbps", -1), egress = vc_json_int(body, "egressKbps", -1);
    int pps = vc_json_int(body, "pps", -1), cpu = vc_json_int(body, "cpuPercent", 0);
    int relay = vc_json_int(body, "relayPercent", 0);
    if (ingress < 0 || egress < 0 || pps < 0 || cpu < 0 || cpu > 100 || relay < 0 || relay > 100)
        return error(status, 400, "invalid_heartbeat");
    node->ingress_kbps = ingress;
    node->egress_kbps = egress;
    node->pps = pps;
    node->cpu_pct = cpu;
    node->relay_pct = relay;
    node->draining = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "draining"));
    node->last_seen = time(NULL);
    cJSON *response = cJSON_CreateObject();
    cJSON *disconnects = cJSON_AddArrayToObject(response, "disconnect");
    cJSON *current = cJSON_CreateArray();
    const cJSON *item;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(body, "participants")) {
        const char *call = vc_json_string(item, "roomId"), *member = vc_json_string(item, "id");
        int generation = vc_json_int(item, "generation", 0);
        if (!vc_id(call) || !vc_id(member) || generation < 1) continue;
        struct room r;
        bool valid = load_room(app, call, &r) && !r.ended && !strcmp(r.node, node->id) &&
                     r.generation == generation && !banned(app, call, member);
        if (valid) cJSON_AddItemToArray(current, cJSON_Duplicate(item, true));
        else {
            cJSON *discard = cJSON_CreateObject();
            cJSON_AddStringToObject(discard, "roomId", call);
            cJSON_AddStringToObject(discard, "id", member);
            cJSON_AddNumberToObject(discard, "generation", generation);
            cJSON_AddStringToObject(discard, "reason", "room_closed");
            if (r.generation == generation && !r.ended && banned(app, call, member)) {
                cJSON_DeleteItemFromObjectCaseSensitive(discard, "reason");
                cJSON_AddStringToObject(discard, "reason", "participant_removed");
            }
            cJSON_AddItemToArray(disconnects, discard);
        }
    }
    cJSON_Delete(node->participants);
    node->participants = current;
    return response;
}

cJSON *vc_control_request(struct vc_app *app, const char *method, const char *path,
                          const cJSON *body, const char *bearer, int *status)
{
    if (!strcmp(path, "/v1/nodes/heartbeat") && !strcmp(method, "POST"))
        return heartbeat(app, body, bearer, status);
    if (!strcmp(path, "/v1/nodes/admit") && !strcmp(method, "POST")) {
        struct vc_node *node = vc_node(&app->config, vc_json_string(body, "id"));
        struct vc_claim claim;
        if (!node || node->local || !vc_secret_equal(bearer, node->heartbeat_key) ||
            !verify_claim(app, node, vc_json_string(body, "token"), &claim))
            return error(status, 401, "join_unauthorized");
        if (!vc_activate(app, &claim))
            return error(status, 503, "database_busy");
        return cJSON_CreateObject();
    }
    if (!vc_secret_equal(bearer, app->config.api_key))
        return error(status, 401, "unauthorized");

    if (!strcmp(path, "/v1/nodes") && !strcmp(method, "POST")) {
        struct vc_node added;
        if (vc_config_node(&app->config, body, &added) || added.local)
            return error(status, 400, "invalid_node");
        struct vc_node *existing = vc_node(&app->config, added.id);
        if (existing) {
            if (strcmp(existing->region, added.region) || strcmp(existing->profile, added.profile) ||
                strcmp(existing->signal, added.signal) || strcmp(existing->stun, added.stun) ||
                strcmp(existing->turn_udp, added.turn_udp) || strcmp(existing->turn_tls, added.turn_tls) ||
                !vc_secret_equal(existing->key, added.key) ||
                !vc_secret_equal(existing->heartbeat_key, added.heartbeat_key))
                return error(status, 409, "node_id_conflict");
            existing->configured_drain = added.configured_drain;
        } else {
            if (app->config.node_count == VC_MAX_NODES)
                return error(status, 503, "node_registry_full");
            app->config.nodes[app->config.node_count++] = added;
            *status = 201;
        }
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "id", added.id);
        return result;
    }

    if (!strcmp(path, "/v1/nodes") && !strcmp(method, "GET")) {
        cJSON *response = cJSON_CreateObject(), *nodes = cJSON_AddArrayToObject(response, "nodes");
        for (size_t i = 0; i < app->config.node_count; i++) {
            const struct vc_node *n = &app->config.nodes[i];
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "id", n->id);
            cJSON_AddStringToObject(item, "region", n->region);
            cJSON_AddStringToObject(item, "profile", n->profile);
            cJSON_AddBoolToObject(item, "healthy", healthy(app, n));
            cJSON_AddBoolToObject(item, "draining", n->draining || n->configured_drain || (n->local && app->draining));
            cJSON_AddNumberToObject(item, "ingressKbps", n->ingress_kbps);
            cJSON_AddNumberToObject(item, "egressKbps", n->egress_kbps);
            cJSON_AddNumberToObject(item, "pps", n->pps);
            cJSON_AddItemToArray(nodes, item);
        }
        return response;
    }
    if (!strcmp(path, "/v1/rooms") && !strcmp(method, "POST"))
        return create_room(app, body, status);
    if (strncmp(path, "/v1/rooms/", 10))
        return error(status, 404, "not_found");

    char id[VC_ID];
    size_t n = strcspn(path + 10, "/");
    if (n >= sizeof(id))
        return error(status, 404, "not_found");
    memcpy(id, path + 10, n);
    id[n] = 0;
    const char *action = path + 10 + n;
    struct room r;
    if (!vc_id(id) || !load_room(app, id, &r))
        return error(status, 404, "room_not_found");
    if (!*action && !strcmp(method, "GET"))
        return room_json(&r);
    if (!*action && !strcmp(method, "DELETE")) {
        if (!r.ended) {
            struct statement s = sql(app->db, "UPDATE rooms SET ended=1 WHERE id=?");
            str(s, 1, r.id);
            if (!run(s)) return error(status, 503, "database_busy");
            r.ended = true;
            vc_media_end(app, r.id, NULL);
            vc_event(app, "room.ended", r.id, NULL, r.generation);
        }
        return room_json(&r);
    }
    if (r.ended)
        return error(status, 410, "room_ended");
    if (!*action && !strcmp(method, "PATCH")) {
        int seats = vc_json_int(body, "expectedParticipants", 0);
        if (seats < 2 || seats > VC_MAX_PARTICIPANTS)
            return error(status, 400, "invalid_room");
        if (r.active)
            return error(status, 409, "active_reservation_immutable");
        if (!exec_sql(app, "BEGIN IMMEDIATE"))
            return error(status, 503, "database_busy");
        r.seats = seats;
        estimate(&r);
        struct vc_node *node = place(app, &r, NULL);
        if (!node) {
            exec_sql(app, "ROLLBACK");
            return error(status, 503, "capacity_unavailable");
        }
        strcpy(r.node, node->id);
        r.generation++;
        r.expires = time(NULL) + 900;
        struct statement s = sql(app->db, "UPDATE rooms SET node=?,generation=?,seats=?,"
                                "ingress=?,egress=?,pps=?,expires=? WHERE id=?");
        str(s, 1, r.node); num(s, 2, r.generation); num(s, 3, r.seats); num(s, 4, r.ingress);
        num(s, 5, r.egress); num(s, 6, r.pps); num(s, 7, r.expires); str(s, 8, r.id);
        if (!run(s) || !exec_sql(app, "COMMIT")) {
            exec_sql(app, "ROLLBACK");
            return error(status, 503, "database_busy");
        }
        return room_json(&r);
    }
    if (!strcmp(action, "/join-credentials") && !strcmp(method, "POST"))
        return credentials(app, &r, body, status);
    if (!strcmp(action, "/recover") && !strcmp(method, "POST")) {
        const char *operation = vc_json_string(body, "operationId");
        int generation = vc_json_int(body, "generation", 0);
        if (!vc_id(operation) || generation < 1)
            return error(status, 400, "invalid_recovery");
        if (operation_applied(app, r.id, operation))
            return room_json(&r);
        if (r.generation != generation)
            return error(status, 409, "generation_changed");
        if (!relocate(app, &r, true, operation))
            return error(status, 503, "capacity_unavailable");
        return room_json(&r);
    }
    if (!strcmp(action, "/participants") && !strcmp(method, "GET")) {
        if (!strcmp(r.node, app->config.node_id) && vc_has_media(app))
            return vc_media_participants(app, r.id);
        const struct vc_node *node = vc_node(&app->config, r.node);
        if (!healthy(app, node))
            return error(status, 503, "media_node_unavailable");
        cJSON *out = cJSON_CreateObject();
        cJSON *people = cJSON_AddArrayToObject(out, "participants");
        const cJSON *item;
        cJSON_ArrayForEach(item, node->participants) {
            const char *call = vc_json_string(item, "roomId");
            const char *member_id = vc_json_string(item, "id");
            if (call && member_id && !strcmp(call, r.id) && !banned(app, r.id, member_id) &&
                vc_json_int(item, "generation", 0) == r.generation)
                cJSON_AddItemToArray(people, cJSON_Duplicate(item, true));
        }
        return out;
    }
    if (!strncmp(action, "/participants/", 14) && !strcmp(method, "DELETE")) {
        const char *participant = action + 14;
        if (!vc_id(participant))
            return error(status, 400, "invalid_participant");
        struct statement s = sql(app->db, "INSERT OR IGNORE INTO bans(room,participant) VALUES(?,?)");
        str(s, 1, r.id); str(s, 2, participant);
        if (!run(s)) return error(status, 503, "database_busy");
        vc_media_end(app, r.id, participant);
        return cJSON_CreateObject();
    }
    return error(status, 404, "not_found");
}

cJSON *vc_demo_credentials(struct vc_app *app, const cJSON *body, int *status)
{
    const char *id = vc_json_string(body, "callId"), *participant = vc_json_string(body, "participantId");
    if (!vc_id(id) || !vc_id(participant))
        return error(status, 400, "invalid_room_or_participant");
    struct room r;
    if (!load_room(app, id, &r)) {
        cJSON *create = cJSON_CreateObject();
        cJSON_AddStringToObject(create, "id", id);
        int seats = vc_json_int(body, "expectedParticipants", 10);
        cJSON_AddNumberToObject(create, "expectedParticipants", seats);
        cJSON *created = create_room(app, create, status);
        cJSON_Delete(create);
        if (*status >= 400)
            return created;
        cJSON_Delete(created);
        if (!load_room(app, id, &r))
            return error(status, 503, "database_busy");
    }
    if (r.ended)
        return error(status, 410, "room_ended");
    cJSON *join = cJSON_CreateObject();
    cJSON_AddStringToObject(join, "participantId", participant);
    cJSON_AddNumberToObject(join, "permissions", VC_PERM_AUDIO | VC_PERM_VIDEO | VC_PERM_SCREEN);
    *status = 200;
    cJSON *response = credentials(app, &r, join, status);
    cJSON_Delete(join);
    return response;
}

static void webhook_result(int err, const struct http_msg *message, void *arg)
{
    struct vc_app *app = arg;
    app->webhook = NULL;
    if (!err && message && message->scode >= 200 && message->scode < 300) {
        struct statement s = sql(app->db, "DELETE FROM outbox WHERE id=?");
        num(s, 1, app->webhook_id);
        run(s);
    } else {
        struct statement s = sql(app->db, "UPDATE outbox SET attempts=min(attempts+1,9),due=? WHERE id=?");
        unsigned delay = 1u << (app->webhook_attempts < 9 ? app->webhook_attempts : 9);
        num(s, 1, time(NULL) + delay);
        num(s, 2, app->webhook_id);
        run(s);
    }
}

void vc_control_tick(struct vc_app *app)
{
    if (!app->db || !app->client || app->webhook || !*app->config.webhook_url)
        return;
    struct statement s = sql(app->db, "SELECT id,body,attempts FROM outbox WHERE due<=? ORDER BY id LIMIT 1");
    num(s, 1, time(NULL));
    if (s.p && sqlite3_step(s.p) == SQLITE_ROW) {
        app->webhook_id = sqlite3_column_int64(s.p, 0);
        app->webhook_attempts = sqlite3_column_int(s.p, 2);
        const char *body = col(s.p, 1);
        char signed_text[1024], signature[65];
        snprintf(signed_text, sizeof(signed_text), "%lld.%s", (long long)app->webhook_id, body);
        if (!digest(app->config.webhook_secret, signed_text, strlen(signed_text), signature) ||
            http_request(&app->webhook, app->client, "POST", app->config.webhook_url, webhook_result,
                         NULL, NULL, app, "X-Videocalls-Event: %lld\r\n"
                         "X-Videocalls-Signature: sha256=%s\r\nContent-Type: application/json\r\n"
                         "Content-Length: %zu\r\n\r\n%s",
                         (long long)app->webhook_id, signature, strlen(body), body))
            webhook_result(EIO, NULL, app);
    }
    sqlite3_finalize(s.p);
}
