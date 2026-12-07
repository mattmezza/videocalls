#include "transport.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <srtp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VC_SLOTS (VC_SEND_SLOTS + VC_RECV_SLOTS)
#define VC_DATAGRAM 2048
#define VC_INBOUND_SSRCS 32
#define MID_URI "urn:ietf:params:rtp-hdrext:sdes:mid"
#define RID_URI "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id"
#define LEVEL_URI "urn:ietf:params:rtp-hdrext:ssrc-audio-level"

struct vc_transport {
    struct vc_app *app;
    struct udp_sock *udp;
    struct udp_helper *filter;
    struct dtls_sock *dtls;
    struct tls_conn *conn;
    struct sa selected, checked;
    uint64_t checked_at;
    srtp_t input, output;
    uint32_t rtp_trailer, rtcp_trailer;
    struct vc_slot slots[VC_SLOTS];
    uint8_t fingerprint[32];
    char local_user[17], password[33], remote_user[257];
    uint16_t port;
    uint64_t started, consent, handshake;
    bool ready, failed;
    unsigned checks, accepted_checks, dtls_packets;
    uint32_t inbound_ssrc[VC_INBOUND_SSRCS];
    size_t inbound_count;
    vc_packet_handler *packet;
    vc_state_handler *state;
    void *arg;
};

static bool random_hex(char *out, size_t n)
{
    uint8_t bytes[32];
    if (n > sizeof(bytes) || RAND_bytes(bytes, (int)n) != 1)
        return false;
    for (size_t i = 0; i < n; i++)
        snprintf(out + 2 * i, 3, "%02x", bytes[i]);
    return true;
}

static bool attribute(const char *str, const char *allowed, size_t min, size_t max)
{
    size_t n = strlen(str);
    return n >= min && n <= max && strspn(str, allowed) == n;
}

static bool fingerprint(const char *value, uint8_t hash[32])
{
    if (strncmp(value, "sha-256 ", 8) || strlen(value + 8) != 95)
        return false;
    char byte[3] = {0};
    for (int i = 0; i < 32; i++) {
        size_t offset = 8 + (size_t)i * 3;
        memcpy(byte, value + offset, 2);
        if (!attribute(byte, "0123456789ABCDEFabcdef", 2, 2) ||
            (i < 31 && value[offset + 2] != ':'))
            return false;
        hash[i] = (uint8_t)strtol(byte, NULL, 16);
    }
    return true;
}

static bool audio_slot(int i)
{
    return i == VC_AUDIO || (i >= VC_SEND_SLOTS && i < VC_SEND_SLOTS + VC_AUDIO_SLOTS);
}

static bool parse_offer(struct vc_transport *t, const char *offer)
{
    size_t length = strlen(offer);
    if (length < 100 || length > 32768)
        return false;
    char *copy = strdup(offer), *lines = NULL;
    if (!copy)
        return false;
    char *line;
    char bundle[512] = "";
    const char *ids = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    const char *ice = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/";
    bool hash = false, ok = false, mux[VC_SLOTS] = {false}, direction[VC_SLOTS] = {false};
    bool setup = false, needs_bundle = false;
    int current = -1;
    for (line = strtok_r(copy, "\r\n", &lines); line; line = strtok_r(NULL, "\r\n", &lines)) {
        if (!strncmp(line, "m=", 2)) {
            if (needs_bundle) goto done;
            current++;
            if (current >= VC_SLOTS)
                goto done;
            const char *kind = audio_slot(current) ? "audio " : "video ";
            unsigned port = 0;
            char protocol[32] = "";
            if (strncmp(line + 2, kind, strlen(kind)) ||
                sscanf(line + 2 + strlen(kind), "%u %31s", &port, protocol) != 2 ||
                (current == 0 && !port) || strcmp(protocol, "UDP/TLS/RTP/SAVPF"))
                goto done;
            needs_bundle = !port;
        } else if (!strncmp(line, "a=group:BUNDLE ", 15)) {
            if (*bundle || strlen(line + 15) >= sizeof(bundle))
                goto done;
            strcpy(bundle, line + 15);
        } else if (!strncmp(line, "a=ice-ufrag:", 12)) {
            const char *ufrag = line + 12;
            if (!attribute(ufrag, ice, 4, 256) || (*t->remote_user && strcmp(t->remote_user, ufrag)))
                goto done;
            strcpy(t->remote_user, ufrag);
        } else if (!strncmp(line, "a=fingerprint:", 14)) {
            uint8_t bytes[32];
            if (!fingerprint(line + 14, bytes) || (hash && memcmp(t->fingerprint, bytes, sizeof(bytes))))
                goto done;
            hash = true;
            memcpy(t->fingerprint, bytes, sizeof(bytes));
        } else if (!strncmp(line, "a=setup:", 8)) {
            if (strcmp(line + 8, "actpass") && strcmp(line + 8, "active"))
                goto done;
            setup = true;
        } else if (current >= 0) {
            struct vc_slot *slot = &t->slots[current];
            if (!strcmp(line, "a=bundle-only")) {
                needs_bundle = false;
            } else if (!strncmp(line, "a=mid:", 6)) {
                if (*slot->mid || !attribute(line + 6, ids, 1, sizeof(slot->mid) - 1))
                    goto done;
                strcpy(slot->mid, line + 6);
            } else if (!strcmp(line, "a=rtcp-mux")) {
                mux[current] = true;
            } else if (!strcmp(line, current < VC_SEND_SLOTS ? "a=sendonly" : "a=recvonly")) {
                direction[current] = true;
            } else if (!strncmp(line, "a=rtpmap:", 9)) {
                unsigned pt;
                char codec[40];
                if (sscanf(line + 9, "%u %39s", &pt, codec) == 2 && pt >= 96 && pt <= 127 &&
                    !strcasecmp(codec, audio_slot(current) ? "opus/48000/2" : "VP8/90000"))
                    slot->payload = (uint8_t)pt;
            } else if (!strncmp(line, "a=extmap:", 9)) {
                unsigned id;
                char uri[128];
                char *after_id = NULL;
                unsigned long parsed = strtoul(line + 9, &after_id, 10);
                if (parsed < 1 || parsed > 255 || (*after_id != ' ' && *after_id != '/'))
                    continue;
                after_id += strcspn(after_id, " ");
                if (sscanf(after_id, "%127s", uri) != 1)
                    continue;
                id = (unsigned)parsed;
                if (!strcmp(uri, MID_URI)) slot->mid_id = (uint8_t)id;
                if (!strcmp(uri, RID_URI)) slot->rid_id = (uint8_t)id;
                if (!strcmp(uri, LEVEL_URI)) slot->level_id = (uint8_t)id;
            } else if (!strncmp(line, "a=rid:", 6) && current == VC_CAMERA) {
                char rid[8], role[8];
                if (slot->rid_count >= 3 || sscanf(line + 6, "%7s %7s", rid, role) != 2 ||
                    strcmp(role, "send") || !attribute(rid, ids, 1, sizeof(rid) - 1))
                    goto done;
                strcpy(slot->rids[slot->rid_count++], rid);
            } else if (!strncmp(line, "a=ssrc:", 7) && !slot->ssrc && current < VC_SEND_SLOTS) {
                unsigned long value = strtoul(line + 7, NULL, 10);
                if (value <= UINT32_MAX) slot->ssrc = (uint32_t)value;
            }
        }
    }
    if (needs_bundle || current != VC_SLOTS - 1 || !hash || !setup || !*t->remote_user)
        goto done;
    char *words = NULL;
    for (int i = 0; i < VC_SLOTS; i++) {
        struct vc_slot *slot = &t->slots[i];
        const char *mid = strtok_r(i ? NULL : bundle, " ", &words);
        if (!mux[i] || !direction[i] || !*slot->mid || !slot->payload || !mid || strcmp(mid, slot->mid))
            goto done;
        for (int j = 0; j < i; j++)
            if (!strcmp(slot->mid, t->slots[j].mid))
                goto done;
        if (i >= VC_SEND_SLOTS && RAND_bytes((uint8_t *)&slot->ssrc, sizeof(slot->ssrc)) != 1)
            goto done;
    }
    ok = !strtok_r(NULL, " ", &words);
done:
    free(copy);
    return ok;
}

static void stun(struct vc_transport *t, const struct sa *src, struct mbuf *mb)
{
    t->checks++;
    struct stun_msg *msg = NULL;
    char expected[280];
    snprintf(expected, sizeof(expected), "%s:%s", t->local_user, t->remote_user);
    if (stun_msg_decode(&msg, mb, NULL))
        return;
    const struct stun_attr *user = stun_msg_attr(msg, STUN_ATTR_USERNAME);
    const struct stun_attr *candidate = stun_msg_attr(msg, STUN_ATTR_USE_CAND);
    const uint8_t *password = (const uint8_t *)t->password;
    size_t password_len = strlen(t->password);
    if (stun_msg_method(msg) == STUN_METHOD_BINDING && stun_msg_class(msg) == STUN_CLASS_REQUEST &&
        user && !strcmp(user->v.username, expected) &&
        (!stun_msg_attr(msg, STUN_ATTR_FINGERPRINT) || !stun_msg_chk_fingerprint(msg)) &&
        !stun_msg_chk_mi(msg, password, password_len)) {
        t->accepted_checks++;
        uint64_t now = tmr_jiffies();
        if (candidate && stun_msg_attr(msg, STUN_ATTR_CONTROLLING) &&
            (!sa_isset(&t->selected, SA_ALL) || sa_cmp(src, &t->selected, SA_ALL)))
            t->selected = *src;
        if (sa_cmp(src, &t->selected, SA_ALL)) t->consent = now;
        t->checked = *src;
        t->checked_at = now;
        stun_reply(IPPROTO_UDP, t->udp, src, 0, msg, password, password_len, true,
                   1, STUN_ATTR_XOR_MAPPED_ADDR, src);
    }
    mem_deref(msg);
}

static bool dtls_filter(struct sa *src, struct mbuf *mb, void *arg)
{
    struct vc_transport *t = arg;
    size_t size = mbuf_get_left(mb);
    if (size > VC_DATAGRAM || size < 2)
        return true;
    uint8_t first = mbuf_buf(mb)[0];
    if (first < 4) {
        if (size >= 20)
            stun(t, src, mb);
        return true;
    }
    if (first >= 20 && first <= 63) {
        t->dtls_packets++;
        /* Some clients start DTLS after a successful check, before nomination. */
        if (sa_isset(&t->selected, SA_ALL)) return !sa_cmp(src, &t->selected, SA_ALL);
        return !(t->checked_at && tmr_jiffies() - t->checked_at < 3000 && sa_cmp(src, &t->checked, SA_ALL));
    }
    return false;
}

static void received(const struct sa *src, struct mbuf *mb, void *arg)
{
    struct vc_transport *t = arg;
    size_t size = mbuf_get_left(mb);
    if (!t->ready || !sa_cmp(src, &t->selected, SA_ALL) || size < 12 || size > VC_DATAGRAM)
        return;
    uint8_t *p = mbuf_buf(mb);
    if ((p[0] >> 6) != 2)
        return;
    bool rtcp = p[1] >= 192 && p[1] <= 223;
    /* The wildcard libSRTP policy can allocate one stream per authenticated SSRC. */
    size_t offset = rtcp ? 4 : 8;
    uint32_t ssrc = (uint32_t)p[offset] << 24 | (uint32_t)p[offset + 1] << 16 |
                    (uint32_t)p[offset + 2] << 8 | (uint32_t)p[offset + 3];
    size_t slot = 0;
    while (slot < t->inbound_count && t->inbound_ssrc[slot] != ssrc) slot++;
    if (slot == VC_INBOUND_SSRCS) return;
    int length = (int)size;
    srtp_err_status_t status = rtcp ? srtp_unprotect_rtcp(t->input, p, &length)
                                   : srtp_unprotect(t->input, p, &length);
    if (status != srtp_err_status_ok)
        return;
    if (slot == t->inbound_count)
        t->inbound_ssrc[t->inbound_count++] = ssrc;
    t->app->metrics.ingress += size;
    t->app->metrics.ingress_packets++;
    t->packet(t->arg, p, (size_t)length, rtcp);
}

static void closed(int error, void *arg)
{
    (void)error;
    struct vc_transport *t = arg;
    t->ready = false;
    t->failed = true;
    t->state(t->arg, false);
}

static bool srtp_session(srtp_t *session, const uint8_t key[46], bool incoming)
{
    srtp_policy_t p = {0};
    srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&p.rtp);
    srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&p.rtcp);
    p.ssrc.type = incoming ? ssrc_any_inbound : ssrc_any_outbound;
    p.key = (unsigned char *)key;
    p.window_size = 128;
    p.allow_repeat_tx = !incoming;
    return srtp_create(session, &p) == srtp_err_status_ok;
}

static void connected(void *arg)
{
    struct vc_transport *t = arg;
    uint8_t actual[32], client[46], server[46];
    enum srtp_suite suite;
    bool ok = !tls_peer_fingerprint(t->conn, TLS_FINGERPRINT_SHA256, actual, sizeof(actual)) &&
        !CRYPTO_memcmp(actual, t->fingerprint, sizeof(actual)) &&
        !tls_srtp_keyinfo(t->conn, &suite, client, sizeof(client), server, sizeof(server)) &&
        suite == SRTP_AES_CM_128_HMAC_SHA1_80 &&
        srtp_session(&t->input, client, true) && srtp_session(&t->output, server, false) &&
        srtp_get_protect_trailer_length(t->output, 0, 0, &t->rtp_trailer) == srtp_err_status_ok &&
        srtp_get_protect_rtcp_trailer_length(t->output, 0, 0, &t->rtcp_trailer) == srtp_err_status_ok;
    OPENSSL_cleanse(client, sizeof(client));
    OPENSSL_cleanse(server, sizeof(server));
    if (!ok) {
        closed(EPROTO, t);
        return;
    }
    t->ready = true;
    t->state(t->arg, true);
}

static void incoming(const struct sa *src, void *arg)
{
    struct vc_transport *t = arg;
    if (t->conn || t->failed || (!sa_cmp(src, &t->selected, SA_ALL) && !sa_cmp(src, &t->checked, SA_ALL)))
        return;
    t->handshake = tmr_jiffies();
    if (dtls_accept(&t->conn, t->app->dtls, t->dtls, connected, NULL, closed, t))
        closed(EPROTO, t);
}

int vc_transport_context(struct vc_app *app)
{
    if (srtp_init() != srtp_err_status_ok)
        return EINVAL;
    int err = tls_alloc(&app->dtls, TLS_METHOD_DTLS, NULL, NULL);
    if (!err) err = tls_set_min_proto_version(app->dtls, DTLS1_2_VERSION);
    if (!err) err = tls_set_selfsigned_ec(app->dtls, "videocalls media", "prime256v1");
    if (!err) err = tls_set_srtp(app->dtls, "SRTP_AES128_CM_SHA1_80");
    if (!err) {
        tls_enable_verify_client(app->dtls, true);
        tls_set_verify_client_trust_all(app->dtls);
    }
    return err;
}

struct vc_transport *vc_transport_open(struct vc_app *app, const char *offer,
        vc_packet_handler *packet, vc_state_handler *state, void *arg)
{
    struct vc_transport *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->app = app;
    t->packet = packet;
    t->state = state;
    t->arg = arg;
    t->started = tmr_jiffies();
    sa_init(&t->selected, AF_INET);
    sa_init(&t->checked, AF_INET);
    if (!parse_offer(t, offer) || !random_hex(t->local_user, 8) || !random_hex(t->password, 16))
        goto failed;
    unsigned count = app->config.media_max - app->config.media_min + 1;
    struct sa local;
    for (unsigned i = 0; i < count; i++) {
        t->port = (uint16_t)(app->config.media_min + app->media_next++ % count);
        if (sa_set_str(&local, app->config.media_bind, t->port))
            goto failed;
        int err = udp_listen(&t->udp, &local, received, t);
        if (!err) break;
        if (err != EADDRINUSE) goto failed;
    }
    if (!t->udp || dtls_listen(&t->dtls, NULL, t->udp, 4, 20, incoming, t) ||
        udp_register_helper(&t->filter, t->udp, 10, NULL, dtls_filter, t))
        goto failed;
    udp_rxsz_set(t->udp, VC_DATAGRAM + 1);
    dtls_set_mtu(t->dtls, 1200);
    dtls_set_single(t->dtls, true);
    return t;
failed:
    vc_transport_close(t);
    return NULL;
}

void vc_transport_close(struct vc_transport *t)
{
    if (!t) return;
    if (!t->ready && t->port)
        fprintf(stderr, "{\"event\":\"transport_closed\",\"checks\":%u,\"authenticatedChecks\":%u,"
                        "\"dtlsPackets\":%u,\"nominated\":%s,\"dtlsStarted\":%s}\n",
                t->checks, t->accepted_checks, t->dtls_packets,
                t->consent ? "true" : "false", t->handshake ? "true" : "false");
    if (t->input) srtp_dealloc(t->input);
    if (t->output) srtp_dealloc(t->output);
    mem_deref(t->conn);
    mem_deref(t->filter);
    mem_deref(t->dtls);
    mem_deref(t->udp);
    OPENSSL_cleanse(t->password, sizeof(t->password));
    free(t);
}

char *vc_transport_answer(const struct vc_transport *t)
{
    uint8_t hash[32];
    if (tls_fingerprint(t->app->dtls, TLS_FINGERPRINT_SHA256, hash, sizeof(hash)))
        return NULL;
    struct mbuf *sdp = mbuf_alloc(12288);
    if (!sdp) return NULL;
    int err = mbuf_printf(sdp, "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=videocalls\r\nt=0 0\r\n"
                          "a=ice-lite\r\na=ice-options:trickle\r\na=group:BUNDLE");
    for (int i = 0; i < VC_SLOTS; i++)
        err |= mbuf_printf(sdp, " %s", t->slots[i].mid);
    err |= mbuf_printf(sdp, "\r\na=msid-semantic: WMS *\r\na=fingerprint:sha-256 ");
    for (size_t i = 0; i < sizeof(hash); i++)
        err |= mbuf_printf(sdp, "%s%02X", i ? ":" : "", hash[i]);
    err |= mbuf_printf(sdp, "\r\n");
    for (int i = 0; !err && i < VC_SLOTS; i++) {
        const struct vc_slot *s = &t->slots[i];
        int pt = s->payload;
        err |= mbuf_printf(sdp, "m=%s 9 UDP/TLS/RTP/SAVPF %d\r\nc=IN IP4 0.0.0.0\r\n"
            "a=mid:%s\r\na=%s\r\na=rtcp-mux\r\na=setup:passive\r\n"
            "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\na=rtpmap:%d %s\r\n",
            audio_slot(i) ? "audio" : "video", pt, s->mid, i < VC_SEND_SLOTS ? "recvonly" : "sendonly",
            t->local_user, t->password, pt, audio_slot(i) ? "opus/48000/2" : "VP8/90000");
        if (audio_slot(i))
            err |= mbuf_printf(sdp, "a=fmtp:%d minptime=10;useinbandfec=1;usedtx=1\r\n", pt);
        else
            err |= mbuf_printf(sdp, "a=rtcp-fb:%d nack\r\na=rtcp-fb:%d nack pli\r\n", pt, pt);
        if (s->mid_id)
            err |= mbuf_printf(sdp, "a=extmap:%u %s\r\n", s->mid_id, MID_URI);
        if (i == VC_AUDIO && s->level_id)
            err |= mbuf_printf(sdp, "a=extmap:%u/recvonly %s\r\n", s->level_id, LEVEL_URI);
        if (i == VC_CAMERA && s->rid_id && s->rid_count > 1) {
            err |= mbuf_printf(sdp, "a=extmap:%u/recvonly %s\r\n", s->rid_id, RID_URI);
            for (unsigned j = 0; j < s->rid_count; j++)
                err |= mbuf_printf(sdp, "a=rid:%s recv\r\n", s->rids[j]);
            err |= mbuf_printf(sdp, "a=simulcast:recv ");
            for (unsigned j = 0; j < s->rid_count; j++)
                err |= mbuf_printf(sdp, "%s%s", j ? ";" : "", s->rids[j]);
            err |= mbuf_printf(sdp, "\r\n");
        }
        if (i >= VC_SEND_SLOTS)
            err |= mbuf_printf(sdp, "a=msid:slot%s track%s\r\na=ssrc:%u cname:videocalls\r\n"
                 "a=ssrc:%u msid:slot%s track%s\r\n", s->mid, s->mid, s->ssrc, s->ssrc, s->mid, s->mid);
    }
    char *answer = err ? NULL : strndup((const char *)sdp->buf, sdp->end);
    mem_deref(sdp);
    return answer;
}

char *vc_transport_candidate(const struct vc_transport *t)
{
    char *candidate = NULL;
    if (asprintf(&candidate, "candidate:1 1 UDP 2130706431 %s %u typ host",
                 t->app->config.media_public, t->port) < 0)
        return NULL;
    return candidate;
}

const struct vc_slot *vc_transport_slot(const struct vc_transport *t, unsigned i)
{
    return i < VC_SLOTS ? &t->slots[i] : NULL;
}

bool vc_transport_alive(const struct vc_transport *t, uint64_t now)
{
    return !t->failed && (t->ready ? t->consent && now - t->consent < 35000 : now - t->started < 25000);
}

bool vc_transport_ready(const struct vc_transport *t)
{
    return t && t->ready && t->consent && tmr_jiffies() - t->consent < 30000;
}

int vc_transport_send(struct vc_transport *t, uint8_t *packet, size_t size, size_t capacity, bool rtcp)
{
    if (!vc_transport_ready(t) || size > VC_DATAGRAM)
        return EAGAIN;
    size_t trailer = rtcp ? t->rtcp_trailer : t->rtp_trailer;
    if (capacity < size + trailer)
        return ENOSPC;
    int length = (int)size;
    srtp_err_status_t status = rtcp ? srtp_protect_rtcp(t->output, packet, &length)
                                   : srtp_protect(t->output, packet, &length);
    if (status != srtp_err_status_ok)
        return EPROTO;
    struct mbuf mb = {.buf = packet, .size = capacity, .end = (size_t)length};
    int err = udp_send(t->udp, &t->selected, &mb);
    if (!err) {
        t->app->metrics.egress += (uint64_t)length;
        t->app->metrics.egress_packets++;
    } else {
        t->app->metrics.drop++;
    }
    return err;
}
