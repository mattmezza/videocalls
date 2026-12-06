#ifndef VC_TRANSPORT_H
#define VC_TRANSPORT_H

#include "vc.h"

struct vc_slot {
    char mid[16];
    uint32_t ssrc;
    uint8_t payload, mid_id, level_id, rid_id;
    uint8_t rid_count;
    char rids[3][8];
};

typedef void (vc_packet_handler)(void *arg, uint8_t *packet, size_t size, bool rtcp);
typedef void (vc_state_handler)(void *arg, bool ready);

int vc_transport_context(struct vc_app *app);
struct vc_transport *vc_transport_open(struct vc_app *app, const char *offer,
        vc_packet_handler *packet, vc_state_handler *state, void *arg);
void vc_transport_close(struct vc_transport *t);
char *vc_transport_answer(const struct vc_transport *t);
char *vc_transport_candidate(const struct vc_transport *t);
const struct vc_slot *vc_transport_slot(const struct vc_transport *t, unsigned i);
bool vc_transport_alive(const struct vc_transport *t, uint64_t now);
bool vc_transport_ready(const struct vc_transport *t);
int vc_transport_send(struct vc_transport *t, uint8_t *packet, size_t size, size_t capacity, bool rtcp);

#endif
