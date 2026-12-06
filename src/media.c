#include "transport.h"
#include "rtp.h"

#include <errno.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LEASE_MS 15000

struct peer;
struct source {
    uint32_t ssrc;
    uint64_t last, pli;
    uint64_t sr_time, jitter;
    uint32_t sr_ntp, first_seq, highest_seq, received, last_expected, last_received, transit;
};
struct sub {
    struct le le;
    struct peer *viewer, *publisher;
    struct vc_rtp_cached *cache;
    struct vc_rtp_clock clock;
    uint32_t source;
    int slot, layer, requested;
    enum vc_kind kind;
    uint64_t changed, last, last_report;
    uint32_t packets, octets;
    bool current;
};
struct visible {
    char participant[VC_ID];
    int pixels;
    bool pin;
};
struct peer {
    struct le le;
    struct vc_app *app;
    const struct vc_node *node;
    struct websock_conn *socket;
    struct http_req *admission;
    struct vc_transport *transport;
    struct list subscribers[VC_SEND_SLOTS];
    struct source source[VC_SEND_SLOTS][3];
    struct sub receive[VC_RECV_SLOTS];
    struct visible visible[VC_CAMERA_SLOTS];
    struct vc_claim claim;
    size_t num_visible;
    uint64_t since, lease, last_audio, window_start, budget_at, last_rr;
    uint32_t messages, budget, camera_tokens, feedback_good;
    uint8_t level, demand;
    bool joined, dead, hidden, screen, audio, camera, may_send_demand;
};

static uint16_t u16(const uint8_t *p)
{
    return (uint16_t)((unsigned)p[0] << 8 | p[1]);
}

static uint32_t u32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void w16(uint8_t *p, uint16_t n)
{
    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)n;
}

static void w32(uint8_t *p, uint32_t n)
{
    p[0] = (uint8_t)(n >> 24);
    p[1] = (uint8_t)(n >> 16);
    p[2] = (uint8_t)(n >> 8);
    p[3] = (uint8_t)n;
}

static bool same_room(const struct peer *a, const struct peer *b)
{
    return b->joined && !b->dead && a->claim.generation == b->claim.generation &&
           !strcmp(a->claim.room, b->claim.room);
}

static struct peer *find_peer(const struct peer *in, const char *id)
{
    for (const struct le *le = in->app->peers.head; le; le = le->next) {
        struct peer *p = le->data;
        if (p != in && same_room(in, p) && !strcmp(p->claim.participant, id))
            return p;
    }
    return NULL;
}

static int send_json(struct peer *peer, cJSON *body)
{
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    int err = json ? websock_send(peer->socket, WEBSOCK_TEXT, "%s", json) : ENOMEM;
    cJSON_free(json);
    if (err)
        peer->dead = true;
    return err;
}

static cJSON *message(const char *type)
{
    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "type", type);
    return out;
}

static void signal_error(struct peer *p, const char *code, bool fatal)
{
    if (p->socket && !p->dead) {
        cJSON *body = message("error");
        cJSON_AddStringToObject(body, "code", code);
        cJSON_AddBoolToObject(body, "fatal", fatal);
        send_json(p, body);
    }
    if (fatal) {
        fprintf(stderr, "{\"event\":\"disconnect\",\"reason\":\"%s\"}\n", code);
        websock_close(p->socket, WEBSOCK_POLICY_VIOLATION, "%s", code);
        p->dead = true;
    }
}

static cJSON *participant(const struct peer *p)
{
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "id", p->claim.participant);
    cJSON_AddBoolToObject(item, "audio", p->audio);
    cJSON_AddBoolToObject(item, "camera", p->camera);
    cJSON_AddBoolToObject(item, "screen", p->screen);
    cJSON_AddBoolToObject(item, "connected", vc_transport_ready(p->transport));
    return item;
}

cJSON *vc_media_participants(const struct vc_app *app, const char *room)
{
    cJSON *response = cJSON_CreateObject();
    cJSON *people = cJSON_AddArrayToObject(response, "participants");
    for (const struct le *le = app->peers.head; le; le = le->next) {
        const struct peer *p = le->data;
        if (p->joined && !p->dead && !strcmp(p->claim.room, room))
            cJSON_AddItemToArray(people, participant(p));
    }
    return response;
}

static void announce(struct peer *p, const char *type)
{
    for (const struct le *le = p->app->peers.head; le; le = le->next) {
        struct peer *other = le->data;
        if (!same_room(p, other) || other == p)
            continue;
        cJSON *msg = message(type);
        cJSON_AddItemToObject(msg, "participant", participant(p));
        send_json(other, msg);
    }
}

static void pli(struct peer *p, enum vc_kind kind, unsigned layer, uint64_t now)
{
    struct source *s = &p->source[kind][layer];
    if (!s->ssrc || now - s->pli < 450)
        return;
    uint8_t packet[64] = {0x81, 206, 0, 2};
    w32(packet + 4, vc_transport_slot(p->transport, VC_SEND_SLOTS)->ssrc);
    w32(packet + 8, s->ssrc);
    if (!vc_transport_send(p->transport, packet, 12, sizeof(packet), true)) {
        p->app->metrics.plis++;
        s->pli = now;
    }
}

static void subscription(struct sub *s, struct peer *publisher, int layer)
{
    if (s->publisher == publisher && s->requested == layer)
        return;

    bool publisher_changed = s->publisher != publisher;
    struct peer *viewer = s->viewer;
    if (publisher_changed) {
        list_unlink(&s->le);
        s->publisher = publisher;
        s->current = false;
        s->source = 0;
        if (s->cache)
            memset(s->cache, 0, sizeof(*s->cache) * VC_RTP_CACHE);
        if (publisher)
            list_append(&publisher->subscribers[s->kind], &s->le, s);
    }
    s->requested = layer;
    if (publisher && s->kind != VC_AUDIO)
        pli(publisher, s->kind, (unsigned)layer, tmr_jiffies());

    const struct vc_slot *slot = vc_transport_slot(viewer->transport, (unsigned)s->slot);
    if (publisher_changed && slot && !viewer->dead) {
        cJSON *msg = message("subscription");
        cJSON_AddStringToObject(msg, "mid", slot->mid);
        cJSON_AddStringToObject(msg, "kind", s->kind == VC_AUDIO ? "audio" : s->kind == VC_CAMERA ? "camera" : "screen");
        if (publisher)
            cJSON_AddStringToObject(msg, "participantId", publisher->claim.participant);
        else
            cJSON_AddNullToObject(msg, "participantId");
        send_json(viewer, msg);
    }
}

static void set_subscriptions(struct peer *viewer, enum vc_kind kind, struct peer **selected,
                              const int *layers, size_t count)
{
    size_t begin = kind == VC_AUDIO ? 0 : kind == VC_CAMERA ? VC_AUDIO_SLOTS : VC_AUDIO_SLOTS + VC_CAMERA_SLOTS;
    size_t range = kind == VC_AUDIO ? VC_AUDIO_SLOTS : kind == VC_CAMERA ? VC_CAMERA_SLOTS : 1;
    bool assigned[VC_CAMERA_SLOTS] = {false};

    for (size_t i = begin; i < begin + range; i++) {
        struct sub *s = &viewer->receive[i];
        size_t j;
        for (j = 0; j < count; j++) {
            if (selected[j] == s->publisher) {
                subscription(s, selected[j], layers ? layers[j] : 0);
                assigned[j] = true;
                break;
            }
        }
        if (j == count)
            subscription(s, NULL, 0);
    }
    for (size_t j = 0; j < count; j++) {
        if (assigned[j])
            continue;
        for (size_t i = begin; i < begin + range; i++)
            if (!viewer->receive[i].publisher) {
                subscription(&viewer->receive[i], selected[j], layers ? layers[j] : 0);
                break;
            }
    }
}

static void layout(struct peer *viewer, uint64_t now)
{
    if (!viewer->transport)
        return;

    struct peer *audio[VC_AUDIO_SLOTS] = {NULL}, *screen[1] = {NULL};
    unsigned score[VC_AUDIO_SLOTS] = {0};
    size_t n = 0;
    for (const struct le *le = viewer->app->peers.head; le; le = le->next) {
        struct peer *p = le->data;
        if (p == viewer || !same_room(viewer, p)) continue;
        if (p->screen) screen[0] = p;
        if (!p->audio) continue;
        unsigned value = now - p->last_audio < 1200 ? 128 - p->level : 0;
        for (size_t i = 0; i < VC_AUDIO_SLOTS; i++)
            if (viewer->receive[i].publisher == p) {
                value += 8;
                break;
            }
        size_t pos = 0;
        while (pos < n && score[pos] >= value) pos++;
        if (pos >= VC_AUDIO_SLOTS) continue;
        if (n < VC_AUDIO_SLOTS) n++;
        for (size_t i = n - 1; i > pos; i--) {
            score[i] = score[i - 1];
            audio[i] = audio[i - 1];
        }
        score[pos] = value;
        audio[pos] = p;
    }
    set_subscriptions(viewer, VC_AUDIO, audio, NULL, n);
    set_subscriptions(viewer, VC_SCREEN, screen, NULL, screen[0] ? 1 : 0);
    struct peer *cameras[VC_CAMERA_SLOTS] = {NULL};
    int layers[VC_CAMERA_SLOTS];
    n = 0;
    unsigned pressure = viewer->node ? viewer->node->pressure : 0;
    unsigned camera_limit = viewer->budget >= 650000 ? VC_CAMERA_SLOTS :
                            viewer->budget >= 300000 ? 4 : viewer->budget >= 140000 ? 1 : 0;
    if (pressure >= 3) camera_limit = 0;
    else if (pressure == 2 && camera_limit > 4) camera_limit = 4;
    for (int pass = 0; !viewer->hidden && pass < 2; pass++) {
        for (size_t i = 0; i < viewer->num_visible && n < camera_limit; i++) {
            const struct visible *view = &viewer->visible[i];
            if (view->pin != (pass == 0)) continue;
            struct peer *p = find_peer(viewer, view->participant);
            if (!p || !p->camera || !p->transport) continue;
            const struct vc_slot *slot = vc_transport_slot(p->transport, VC_CAMERA);
            int layer = view->pin && pressure < 2 && viewer->budget >= 850000 ? 2 :
                        screen[0] || pressure || viewer->budget < 650000 || view->pixels < 240 ? 0 : 1;
            if (slot->rid_count <= 1)
                layer = 0;
            else if (layer >= slot->rid_count)
                layer = slot->rid_count - 1;
            layers[n] = layer;
            cameras[n++] = p;
        }
    }
    set_subscriptions(viewer, VC_CAMERA, cameras, layers, n);
}

static void refresh_room(struct peer *p)
{
    uint64_t now = tmr_jiffies();
    for (const struct le *le = p->app->peers.head; le; le = le->next) {
        struct peer *viewer = le->data;
        if (same_room(p, viewer))
            layout(viewer, now);
    }
}

static void close_peer(void *arg)
{
    struct peer *p = arg;
    struct vc_app *app = p->app;
    list_unlink(&p->le);
    p->dead = true;
    if (p->joined) {
        app->online--;
        if (!find_peer(p, p->claim.participant)) {
            announce(p, "participant-left");
            vc_event(app, "participant.left", p->claim.room, p->claim.participant, p->claim.generation);
        }
    }
    for (int i = 0; i < VC_SEND_SLOTS; i++) {
        struct list *list = &p->subscribers[i];
        while (list->head)
            subscription(list->head->data, NULL, 0);
    }
    for (size_t i = 0; i < VC_RECV_SLOTS; i++) {
        list_unlink(&p->receive[i].le);
        free(p->receive[i].cache);
    }
    mem_deref(p->admission);
    vc_transport_close(p->transport);
    mem_deref(p->socket);
    app->sockets--;
    if (p->joined)
        refresh_room(p);
    free(p);
}

static void socket_closed(int err, void *arg)
{
    (void)err;
    ((struct peer *)arg)->dead = true;
}

static void media_state(void *arg, bool ready)
{
    struct peer *p = arg;
    if (p->dead) return;
    if (!ready) {
        signal_error(p, "media_transport_failed", true);
        return;
    }
    send_json(p, message("media-ready"));
    announce(p, "participant-updated");
}

static size_t payload_start(const uint8_t *packet, size_t n)
{
    size_t header = 12 + (packet[0] & 15) * 4u;
    if (header > n) return 0;
    if (packet[0] & 0x10) {
        if (header + 4 > n) return 0;
        header += 4 + (size_t)u16(packet + header + 2) * 4;
    }
    return header <= n ? header : 0;
}

static const uint8_t *extension(const uint8_t *packet, size_t end, unsigned id, size_t *size)
{
    if (!(packet[0] & 0x10) || !id)
        return NULL;
    size_t start = 12 + (packet[0] & 15) * 4u;
    unsigned profile = u16(packet + start);
    size_t i = start + 4;
    while (i < end) {
        unsigned h = packet[i++], ident, n;
        if (!h) continue;
        if (profile == 0xbede) {
            ident = h >> 4;
            n = (h & 15) + 1;
            if (ident == 15) return NULL;
        } else if ((profile & 0xfff0) == 0x1000 && i < end) {
            ident = h;
            n = packet[i++];
        } else {
            return NULL;
        }
        if (i + n > end) return NULL;
        if (ident == id) {
            *size = n;
            return packet + i;
        }
        i += n;
    }
    return NULL;
}

static bool eq_bytes(const uint8_t *data, size_t n, const char *str)
{
    return data && strlen(str) == n && !memcmp(data, str, n);
}

static int find_source(struct peer *p, uint8_t *packet, size_t h, int *layer, uint32_t ssrc)
{
    unsigned pt = packet[1] & 127;
    for (int i = 0; i < VC_SEND_SLOTS; i++)
        for (int j = 0; j < 3; j++)
            if (p->source[i][j].ssrc == ssrc) {
                *layer = j;
                return vc_transport_slot(p->transport, (unsigned)i)->payload == pt ? i : -1;
            }
    for (int i = 0; i < VC_SEND_SLOTS; i++) {
        const struct vc_slot *slot = vc_transport_slot(p->transport, (unsigned)i);
        if (pt != slot->payload)
            continue;
        size_t len = 0;
        const uint8_t *mid = extension(packet, h, slot->mid_id, &len);
        if (!eq_bytes(mid, len, slot->mid) && (!slot->ssrc || ssrc != slot->ssrc))
            continue;
        *layer = 0;
        if (i == VC_CAMERA && slot->rid_count > 1) {
            const uint8_t *rid = extension(packet, h, slot->rid_id, &len);
            if (rid) {
                for (unsigned j = 0; j < slot->rid_count; j++)
                    if (eq_bytes(rid, len, slot->rids[j])) {
                        *layer = (int)j;
                        break;
                    }
            }
        }
        struct source *source = &p->source[i][*layer];
        if (source->ssrc && tmr_jiffies() - source->last < 2000)
            return -1;
        *source = (struct source){ .ssrc = ssrc };
        return i;
    }
    return -1;
}

static size_t vp8_descriptor(const uint8_t *p, size_t n, bool *key)
{
    if (n < 2) return 0;
    size_t at = 1;
    if (p[0] & 0x80) {
        unsigned flags = p[at++];
        if (flags & 0x80) {
            if (at >= n) return 0;
            at += (p[at] & 0x80) ? 2 : 1;
        }
        if (flags & 0x40) at++;
        if (flags & 0x30) at++;
    }
    if (at >= n) return 0;
    *key = (p[0] & 0x1f) == 0x10 && !(p[at] & 1);
    return at;
}

static bool camera_credit(struct peer *p, size_t size, uint64_t now)
{
    uint64_t elapsed = now - p->budget_at;
    if (elapsed > 0) {
        if (elapsed > 200) elapsed = 200;
        uint32_t replenish = (uint32_t)(p->budget * elapsed / 8000);
        uint32_t ceiling = p->budget / 40;
        uint32_t value = p->camera_tokens + replenish;
        p->camera_tokens = value < ceiling ? value : ceiling;
        p->budget_at = now;
    }
    if (size > p->camera_tokens)
        return false;
    p->camera_tokens -= (uint32_t)size;
    return true;
}

static void forward(struct sub *s, const uint8_t *input, const uint8_t *payload, size_t n,
                    size_t descriptor, uint32_t source, int layer, bool key, uint64_t now)
{
    struct peer *viewer = s->viewer;
    if (!vc_transport_ready(viewer->transport))
        return;
    bool same_source = s->current && s->source == source;
    if (!same_source) {
        bool fallback = !s->current || now - s->last > 650;
        if (s->kind != VC_AUDIO && (!key || (s->requested != layer && !fallback) ||
            (s->current && !fallback && now - s->changed < 650)))
            return;
    }
    if (s->kind == VC_CAMERA && viewer->node && viewer->node->pressure >= 3)
        return;
    if (s->kind == VC_CAMERA && !camera_credit(viewer, n + 12, now)) {
        viewer->app->metrics.drop++;
        return;
    }
    if (!s->clock.started) {
        s->clock.out_sequence = rand_u16();
        s->clock.out_timestamp = rand_u32();
    }
    if (!vc_rtp_advance(&s->clock, same_source, u16(input + 2), u32(input + 4),
                        s->kind == VC_AUDIO ? 960 : 3000))
        return;
    s->current = true;
    s->last = now;
    s->source = source;
    if (!same_source) {
        s->layer = layer;
        s->changed = now;
    }

    uint8_t packet[VC_RTP_PACKET + 64] = {0x80};
    const struct vc_slot *slot = vc_transport_slot(viewer->transport, (unsigned)s->slot);
    packet[1] = (uint8_t)((input[1] & 128) | slot->payload);
    w16(packet + 2, s->clock.out_sequence);
    w32(packet + 4, s->clock.out_timestamp);
    w32(packet + 8, slot->ssrc);
    size_t size = 12;
    if (slot->mid_id && slot->mid_id < 15) {
        size_t mid_len = strlen(slot->mid);
        size_t padded = (mid_len + 4) & ~(size_t)3;
        packet[0] |= 0x10;
        w16(packet + size, 0xbede);
        w16(packet + size + 2, (uint16_t)(padded / 4));
        packet[size + 4] = (uint8_t)(slot->mid_id << 4 | (mid_len - 1));
        memcpy(packet + size + 5, slot->mid, mid_len);
        size += 4 + padded;
    }
    if (n + size > VC_RTP_PACKET) return;
    if (descriptor) {
        packet[size++] = payload[0] & 0x7f;
        payload += descriptor;
        n -= descriptor;
    }
    memcpy(packet + size, payload, n);
    size += n;
    if (s->kind != VC_AUDIO) {
        if (!s->cache)
            s->cache = calloc(VC_RTP_CACHE, sizeof(*s->cache));
        if (s->cache) {
            struct vc_rtp_cached *slot_cache = &s->cache[s->clock.out_sequence % VC_RTP_CACHE];
            slot_cache->sequence = s->clock.out_sequence;
            slot_cache->size = (uint16_t)size;
            slot_cache->time_ms = now;
            memcpy(slot_cache->data, packet, size);
        }
    }
    if (!vc_transport_send(viewer->transport, packet, size, sizeof(packet), false)) {
        s->packets++;
        s->octets += (uint32_t)n;
    }
}

static void retransmit(struct sub *s, uint16_t seq, uint64_t now)
{
    struct vc_rtp_cached *cache = vc_rtp_cached(s->cache, seq, now);
    if (!cache || (s->kind == VC_CAMERA && !camera_credit(s->viewer, cache->size, now)))
        return;
    uint8_t packet[VC_RTP_PACKET + 64];
    memcpy(packet, cache->data, cache->size);
    if (!vc_transport_send(s->viewer->transport, packet, cache->size, sizeof(packet), false))
        s->viewer->app->metrics.nacks++;
    cache->size = 0;
}

static struct sub *feedback_target(struct peer *p, uint32_t ssrc)
{
    for (size_t i = 0; i < VC_RECV_SLOTS; i++) {
        struct sub *s = &p->receive[i];
        if (s->publisher && vc_transport_slot(p->transport, (unsigned)s->slot)->ssrc == ssrc)
            return s;
    }
    return NULL;
}

static void feedback(struct peer *p, const uint8_t *packet, size_t size, uint64_t now)
{
    unsigned loss = 0;
    bool sampled = false;
    for (size_t i = 0; i + 4 <= size;) {
        const uint8_t *header = packet + i;
        size_t n = ((size_t)u16(header + 2) + 1) * 4;
        if ((header[0] >> 6) != 2 || n > size - i) return;
        unsigned format = header[0] & 31;
        if (header[1] == 200 && n >= 28) {
            uint32_t ssrc = u32(header + 4);
            for (size_t kind = 0; kind < VC_SEND_SLOTS; kind++) {
                for (size_t layer = 0; layer < 3; layer++) {
                    struct source *source = &p->source[kind][layer];
                    if (source->ssrc && source->ssrc == ssrc) {
                        source->sr_ntp = (u32(header + 8) << 16) | (u32(header + 12) >> 16);
                        source->sr_time = now;
                    }
                }
            }
        }
        if (n >= 12 && (header[1] == 205 || header[1] == 206)) {
            struct sub *s = feedback_target(p, u32(header + 8));
            if (s && s->kind != VC_AUDIO && header[1] == 206 && format == 1)
                pli(s->publisher, s->kind, (unsigned)(s->current ? s->layer : s->requested), now);
            if (s && header[1] == 205 && format == 1) {
                for (size_t j = 12; j + 4 <= n && j < 44; j += 4) {
                    uint16_t seq = u16(header + j), mask = u16(header + j + 2);
                    retransmit(s, seq, now);
                    for (unsigned bit = 0; bit < 16; bit++)
                        if ((mask >> bit) & 1) retransmit(s, (uint16_t)(seq + 1 + bit), now);
                }
            }
        }
        if (header[1] == 201) {
            for (unsigned j = 0; j < format && 8 + (j + 1) * 24 <= n; j++) {
                const uint8_t *block = header + 8 + j * 24;
                struct sub *s = feedback_target(p, u32(block));
                if (s && s->kind != VC_AUDIO) {
                    sampled = true;
                    if (block[4] > loss) loss = block[4];
                }
            }
        }
        i += n;
    }
    if (sampled && loss >= 26) {
        p->budget = p->budget > 170000 ? p->budget * 3 / 4 : 120000;
        p->feedback_good = 0;
    } else if (sampled && loss <= 5 && ++p->feedback_good >= 3 && p->budget < 2500000) {
        p->budget += 125000;
        p->feedback_good = 0;
    }
}

static void record_arrival(struct source *source, uint16_t seq, uint32_t ts, uint32_t rate, uint64_t now)
{
    uint32_t transit = (uint32_t)(now * rate) - ts;
    if (!source->received) {
        source->first_seq = source->highest_seq = seq;
    } else {
        uint16_t delta = (uint16_t)(seq - source->highest_seq);
        if (delta < 32768) source->highest_seq += delta;
        int64_t difference = (int32_t)(transit - source->transit);
        uint64_t absolute = (uint64_t)(difference < 0 ? -difference : difference);
        source->jitter = source->jitter + absolute - ((source->jitter + 8) >> 4);
    }
    source->transit = transit;
    source->received++;
    source->last = now;
}

static void packet_received(void *arg, uint8_t *packet, size_t n, bool rtcp)
{
    struct peer *pub = arg;
    uint64_t now = tmr_jiffies();
    if (pub->dead) return;
    if (rtcp) {
        feedback(pub, packet, n, now);
        return;
    }
    if (n < 12 || n > VC_RTP_PACKET) return;
    size_t start = payload_start(packet, n);
    if (!start || start == n) return;
    if (packet[0] & 0x20) {
        if (!packet[n - 1] || packet[n - 1] > n - start) return;
        n -= packet[n - 1];
    }
    if (n <= start) return;
    uint32_t ssrc = u32(packet + 8);
    int layer = 0, kind = find_source(pub, packet, start, &layer, ssrc);
    if (kind < 0 || !(pub->claim.permissions & (1 << kind))) return;
    record_arrival(&pub->source[kind][layer], u16(packet + 2), u32(packet + 4),
                   kind == VC_AUDIO ? 48 : 90, now);
    if (kind == VC_AUDIO && pub->audio) {
        size_t len = 0;
        const struct vc_slot *slot = vc_transport_slot(pub->transport, VC_AUDIO);
        const uint8_t *level = extension(packet, start, slot->level_id, &len);
        pub->last_audio = now;
        if (level && len)
            pub->level = (uint8_t)((3 * pub->level + (level[0] & 127)) / 4);
    } else if ((kind == VC_AUDIO && !pub->audio) || (kind == VC_CAMERA && !pub->camera) ||
               (kind == VC_SCREEN && !pub->screen)) {
        return;
    }
    bool key = true;
    size_t descriptor = kind != VC_AUDIO ? vp8_descriptor(packet + start, n - start, &key) : 0;
    if (kind != VC_AUDIO && !descriptor) return;
    for (struct le *le = pub->subscribers[kind].head; le; le = le->next)
        forward(le->data, packet, packet + start, n - start, descriptor, ssrc, layer, key, now);
}

static void admitted(struct peer *p)
{
    int room_peers = 0;
    for (const struct le *le = p->app->peers.head; le; le = le->next) {
        struct peer *other = le->data;
        if (same_room(p, other)) {
            if (!strcmp(p->claim.participant, other->claim.participant))
                signal_error(other, "session_replaced", true);
            else
                room_peers++;
        }
    }
    if (room_peers >= p->claim.limit || !vc_activate(p->app, &p->claim)) {
        signal_error(p, "room_at_capacity", true);
        return;
    }
    p->joined = true;
    p->app->online++;
    p->app->metrics.joins++;
    cJSON *msg = message("joined");
    cJSON_AddNumberToObject(msg, "generation", p->claim.generation);
    cJSON_AddNumberToObject(msg, "permissions", p->claim.permissions);
    cJSON *people = cJSON_AddArrayToObject(msg, "participants");
    for (const struct le *le = p->app->peers.head; le; le = le->next) {
        const struct peer *other = le->data;
        if (p != other && same_room(p, other))
            cJSON_AddItemToArray(people, participant(other));
    }
    send_json(p, msg);
    announce(p, "participant-joined");
    vc_event(p->app, "participant.joined", p->claim.room, p->claim.participant, p->claim.generation);
}

static void admission_result(int err, const struct http_msg *response, void *arg)
{
    struct peer *p = arg;
    p->admission = NULL;
    if (p->dead) return;
    if (!err && response && response->scode == 200)
        admitted(p);
    else
        signal_error(p, err || !response || response->scode >= 500 ? "control_unavailable" : "join_unauthorized", true);
}

static void welcome(struct peer *p, const char *token)
{
    if (p->joined || p->admission || p->app->stopping || !vc_admit(p->app, token, &p->claim)) {
        p->app->metrics.auth_fail++;
        signal_error(p, "join_unauthorized", true);
        return;
    }
    if (p->app->config.role != VC_MEDIA) {
        admitted(p);
        return;
    }
    struct vc_node *node = vc_node(&p->app->config, p->app->config.node_id);
    char payload[550], url[VC_URL + 32];
    snprintf(payload, sizeof(payload), "{\"id\":\"%s\",\"token\":\"%s\"}", node->id, token);
    snprintf(url, sizeof(url), "%s/v1/nodes/admit", p->app->config.control_url);
    int err = http_request(&p->admission, p->app->client, "POST", url, admission_result, NULL, NULL, p,
             "Authorization: Bearer %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
             node->heartbeat_key, strlen(payload), payload);
    if (err) admission_result(err, NULL, p);
}

static void offer(struct peer *p, const char *sdp, bool demand)
{
    if (!sdp || p->transport) {
        signal_error(p, "invalid_negotiation", true);
        return;
    }
    p->may_send_demand = demand;
    p->transport = vc_transport_open(p->app, sdp, packet_received, media_state, p);
    if (!p->transport) {
        signal_error(p, "unsupported_offer_or_media_capacity", true);
        return;
    }
    char *answer = vc_transport_answer(p->transport), *candidate = vc_transport_candidate(p->transport);
    if (!answer || !candidate) {
        signal_error(p, "media_transport_failed", true);
    } else {
        cJSON *msg = message("answer");
        cJSON_AddStringToObject(msg, "sdp", answer);
        send_json(p, msg);
        msg = message("candidate");
        cJSON_AddStringToObject(msg, "candidate", candidate);
        cJSON_AddStringToObject(msg, "sdpMid", vc_transport_slot(p->transport, 0)->mid);
        send_json(p, msg);
        send_json(p, message("end-candidates"));
    }
    free(answer);
    free(candidate);
    refresh_room(p);
}

static void visibility(struct peer *p, const cJSON *msg)
{
    const cJSON *tiles = cJSON_GetObjectItemCaseSensitive(msg, "tiles"), *tile;
    if (!cJSON_IsArray(tiles)) return;
    p->num_visible = 0;
    p->hidden = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "hidden"));
    cJSON_ArrayForEach(tile, tiles) {
        const char *id = vc_json_string(tile, "participantId");
        int pixels = vc_json_int(tile, "height", 0);
        if (p->num_visible == VC_CAMERA_SLOTS) break;
        if (!vc_id(id) || pixels < 1 || pixels > 8192) continue;
        bool duplicate = false;
        for (size_t i = 0; i < p->num_visible; i++)
            if (!strcmp(id, p->visible[i].participant)) duplicate = true;
        if (duplicate) continue;
        struct visible *v = &p->visible[p->num_visible++];
        strcpy(v->participant, id);
        v->pixels = pixels;
        v->pin = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(tile, "pinned"));
    }
    layout(p, tmr_jiffies());
}

static void publish_state(struct peer *p, const cJSON *msg)
{
    p->audio = (p->claim.permissions & VC_PERM_AUDIO) &&
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "audio"));
    p->camera = (p->claim.permissions & VC_PERM_VIDEO) &&
                 cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "camera"));
    announce(p, "participant-updated");
    refresh_room(p);
}

static void screen_state(struct peer *p, const char *action)
{
    if (!strcmp(action, "release")) {
        if (p->screen) {
            p->screen = false;
            send_json(p, message("screen-ended"));
            announce(p, "participant-updated");
            refresh_room(p);
        }
        return;
    }
    if (!strcmp(action, "renew")) {
        if (p->screen) p->lease = tmr_jiffies() + LEASE_MS;
        return;
    }
    if (strcmp(action, "acquire") || !(p->claim.permissions & VC_PERM_SCREEN) || !p->transport) {
        signal_error(p, "screen_not_permitted", false);
        return;
    }
    for (const struct le *le = p->app->peers.head; le; le = le->next) {
        const struct peer *other = le->data;
        if (other != p && same_room(p, other) && other->screen) {
            signal_error(p, "presenter_already_sharing", false);
            return;
        }
    }
    p->screen = true;
    p->lease = tmr_jiffies() + LEASE_MS;
    send_json(p, message("screen-acquired"));
    announce(p, "participant-updated");
    refresh_room(p);
}

static void signal_message(const struct websock_hdr *header, struct mbuf *mb, void *arg)
{
    struct peer *p = arg;
    if (p->dead || header->opcode != WEBSOCK_TEXT)
        return;
    uint64_t now = tmr_jiffies();
    if (now - p->window_start > 1000) {
        p->window_start = now;
        p->messages = 0;
    }
    if (++p->messages > 100) {
        signal_error(p, "signaling_rate_limit", true);
        return;
    }
    cJSON *body = vc_parse(mbuf_buf(mb), mbuf_get_left(mb));
    const char *type = vc_json_string(body, "type");
    if (!type) {
        signal_error(p, "invalid_signaling", true);
    } else if (!strcmp(type, "join")) {
        welcome(p, vc_json_string(body, "token"));
    } else if (!p->joined) {
        signal_error(p, "join_required", true);
    } else if (!strcmp(type, "offer")) {
        offer(p, vc_json_string(body, "sdp"), cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "demand")));
    } else if (!strcmp(type, "visibility")) {
        visibility(p, body);
    } else if (!strcmp(type, "publish-state")) {
        publish_state(p, body);
    } else if (!strcmp(type, "screen")) {
        const char *action = vc_json_string(body, "action");
        if (action) screen_state(p, action);
    } else if (!strcmp(type, "leave")) {
        p->dead = true;
    } else if (strcmp(type, "candidate")) {
        signal_error(p, "unknown_signal", false);
    }
    cJSON_Delete(body);
}

static void rtcp_cname(uint8_t *packet, uint32_t ssrc)
{
    packet[0] = 0x81; packet[1] = 202; packet[3] = 5;
    w32(packet + 4, ssrc);
    packet[8] = 1; packet[9] = 10;
    memcpy(packet + 10, "videocalls", 10);
    /* The zeroed remainder supplies the end byte and alignment. */
}

static void receiver_report(struct peer *p, uint64_t now)
{
    if (now - p->last_rr < 1000 || !vc_transport_ready(p->transport)) return;
    uint8_t packet[8 + 24 * VC_SEND_SLOTS * 3 + 24 + 32] = {0x80, 201};
    uint32_t ssrc = vc_transport_slot(p->transport, VC_SEND_SLOTS)->ssrc;
    w32(packet + 4, ssrc);
    size_t offset = 8;
    unsigned count = 0;
    for (size_t kind = 0; kind < VC_SEND_SLOTS; kind++) {
        for (size_t layer = 0; layer < 3; layer++) {
            struct source *source = &p->source[kind][layer];
            if (!source->received || source->received == source->last_received) continue;
            uint32_t expected = source->highest_seq - source->first_seq + 1;
            uint32_t interval = expected - source->last_expected;
            uint32_t received = source->received - source->last_received;
            int64_t lost = (int64_t)expected - source->received;
            if (lost > 8388607) lost = 8388607;
            if (lost < -8388608) lost = -8388608;
            unsigned fraction = interval && interval > received ?
                (unsigned)(((uint64_t)(interval - received) << 8) / interval) : 0;
            w32(packet + offset, source->ssrc);
            w32(packet + offset + 4, (fraction << 24) | ((uint32_t)lost & 0xffffff));
            w32(packet + offset + 8, source->highest_seq);
            w32(packet + offset + 12, (uint32_t)(source->jitter >> 4));
            w32(packet + offset + 16, source->sr_ntp);
            if (source->sr_time)
                w32(packet + offset + 20, (uint32_t)((now - source->sr_time) * 65536 / 1000));
            source->last_expected = expected;
            source->last_received = source->received;
            offset += 24;
            count++;
        }
    }
    if (count) {
        packet[0] |= (uint8_t)count;
        w16(packet + 2, (uint16_t)(offset / 4 - 1));
        rtcp_cname(packet + offset, ssrc);
        vc_transport_send(p->transport, packet, offset + 24, sizeof(packet), true);
    }
    p->last_rr = now;
}

static void sender_reports(struct peer *p, uint64_t now)
{
    if (!vc_transport_ready(p->transport)) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts)) return;
    for (size_t i = 0; i < VC_RECV_SLOTS; i++) {
        struct sub *s = &p->receive[i];
        if (!s->publisher || !s->packets || now - s->last_report < 2000 || now - s->last > 2000)
            continue;
        uint8_t packet[80] = {0x80, 200, 0, 6};
        uint32_t ssrc = vc_transport_slot(p->transport, (unsigned)s->slot)->ssrc;
        w32(packet + 4, ssrc);
        w32(packet + 8, (uint32_t)(ts.tv_sec + 2208988800ULL));
        w32(packet + 12, (uint32_t)((uint64_t)ts.tv_nsec * 4294967296ULL / 1000000000));
        w32(packet + 16, s->clock.out_timestamp + (uint32_t)((now - s->last) * (s->kind == VC_AUDIO ? 48 : 90)));
        w32(packet + 20, s->packets);
        w32(packet + 24, s->octets);
        rtcp_cname(packet + 28, ssrc);
        if (!vc_transport_send(p->transport, packet, 52, sizeof(packet), true))
            s->last_report = now;
    }
}

void vc_media_upgrade(struct vc_app *app, struct http_conn *conn, const struct http_msg *msg)
{
    const struct http_hdr *origin = http_msg_xhdr(msg, "Origin");
    if (!origin || pl_strcmp(&origin->val, app->config.origin)) {
        http_ereply(conn, 403, "Origin denied");
        return;
    }
    if (app->stopping || app->sockets >= (app->config.role == VC_MEDIA ? 256 : VC_MAX_PEERS)) {
        http_ereply(conn, 503, "Signaling capacity");
        return;
    }
    struct peer *p = calloc(1, sizeof(*p));
    if (!p) {
        http_ereply(conn, 503, "Signaling capacity");
        return;
    }
    p->app = app;
    p->node = vc_node(&app->config, app->config.node_id);
    p->since = tmr_jiffies();
    p->budget = 2500000;
    p->camera_tokens = p->budget / 40;
    p->level = 127;
    for (size_t i = 0; i < VC_RECV_SLOTS; i++) {
        struct sub *s = &p->receive[i];
        s->viewer = p;
        s->slot = (int)i + VC_SEND_SLOTS;
        s->kind = i < VC_AUDIO_SLOTS ? VC_AUDIO : i < VC_AUDIO_SLOTS + VC_CAMERA_SLOTS ? VC_CAMERA : VC_SCREEN;
    }
    if (websock_accept(&p->socket, app->ws, conn, msg, 10000, signal_message, socket_closed, p)) {
        free(p);
        return;
    }
    tcp_conn_txqsz_set(websock_tcp(p->socket), 128 * 1024);
    p->demand = 255;
    app->sockets++;
    list_append(&app->peers, &p->le, p);
}

int vc_media_start(struct vc_app *app)
{
    int err = vc_transport_context(app);
    if (!err) err = websock_alloc(&app->ws, NULL, NULL);
    return err;
}

void vc_media_end(struct vc_app *app, const char *room, const char *participant_id)
{
    for (struct le *le = app->peers.head; le; le = le->next) {
        struct peer *p = le->data;
        if ((!room || !strcmp(p->claim.room, room)) &&
            (!participant_id || !strcmp(p->claim.participant, participant_id)))
            signal_error(p, participant_id ? "participant_removed" : "room_closed", true);
    }
    if (!room) {
        while (app->peers.head) close_peer(app->peers.head->data);
    }
}

void vc_media_tick(struct vc_app *app)
{
    uint64_t now = tmr_jiffies();
    for (struct le *le = app->peers.head; le;) {
        struct peer *p = le->data;
        le = le->next;
        if (p->dead || (!p->transport && now - p->since > 16000) ||
            (p->transport && !vc_transport_alive(p->transport, now))) {
            close_peer(p);
            continue;
        }
        if (!p->transport) continue;
        if (p->screen && p->lease <= now)
            screen_state(p, "release");
        layout(p, now);
        sender_reports(p, now);
        receiver_report(p, now);

        unsigned demand = 0;
        for (struct le *sub = p->subscribers[VC_CAMERA].head; sub; sub = sub->next) {
            struct sub *s = sub->data;
            demand |= 1u << s->requested;
            if (!s->current || s->layer != s->requested)
                pli(p, VC_CAMERA, (unsigned)s->requested, now);
        }
        for (struct le *sub = p->subscribers[VC_SCREEN].head; sub; sub = sub->next)
            if (!((struct sub *)sub->data)->current) {
                pli(p, VC_SCREEN, 0, now);
                break;
            }
        if (p->may_send_demand && p->demand != demand) {
            p->demand = (uint8_t)demand;
            cJSON *msg = message("camera-demand");
            cJSON_AddNumberToObject(msg, "mask", p->demand);
            send_json(p, msg);
        }
        struct peer *speaker = NULL;
        for (size_t i = 0; i < VC_AUDIO_SLOTS; i++) {
            struct peer *pub = p->receive[i].publisher;
            if (pub && now - pub->last_audio < 1250 && pub->level < 65 && (!speaker || speaker->level > pub->level))
                speaker = pub;
        }
        cJSON *msg = message("speaker");
        if (speaker) cJSON_AddStringToObject(msg, "participantId", speaker->claim.participant);
        else cJSON_AddNullToObject(msg, "participantId");
        send_json(p, msg);
    }
}

cJSON *vc_media_snapshot(const struct vc_app *app)
{
    cJSON *people = cJSON_CreateArray();
    for (const struct le *le = app->peers.head; le; le = le->next) {
        const struct peer *p = le->data;
        if (!p->joined || p->dead || cJSON_GetArraySize(people) >= 256) continue;
        cJSON *person = participant(p);
        cJSON_AddStringToObject(person, "roomId", p->claim.room);
        cJSON_AddNumberToObject(person, "generation", p->claim.generation);
        cJSON_AddItemToArray(people, person);
    }
    return people;
}

void vc_media_validate(struct vc_app *app, const cJSON *disconnects)
{
    const cJSON *item;
    cJSON_ArrayForEach(item, disconnects) {
        const char *call = vc_json_string(item, "roomId"), *member = vc_json_string(item, "id");
        int generation = vc_json_int(item, "generation", 0);
        const char *reason = vc_json_string(item, "reason");
        if (!vc_id(call) || !vc_id(member)) continue;
        for (const struct le *le = app->peers.head; le; le = le->next) {
            struct peer *p = le->data;
            if (p->joined && p->claim.generation == generation && !strcmp(p->claim.room, call) &&
                !strcmp(p->claim.participant, member))
                signal_error(p, reason && !strcmp(reason, "participant_removed") ?
                                   "participant_removed" : "room_closed", true);
        }
    }
}
