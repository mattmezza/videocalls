#ifndef VC_RTP_H
#define VC_RTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VC_RTP_PACKET 1600
#define VC_RTP_CACHE 32

struct vc_rtp_clock {
    uint32_t out_timestamp, in_timestamp;
    uint16_t out_sequence, in_sequence;
    bool started;
};

struct vc_rtp_cached {
    uint16_t sequence, size;
    uint64_t time_ms;
    uint8_t data[VC_RTP_PACKET];
};

static inline bool vc_rtp_advance(struct vc_rtp_clock *clock, bool same_source,
                                 uint16_t sequence, uint32_t timestamp,
                                 uint32_t switch_step)
{
    if (same_source) {
        uint16_t delta = (uint16_t)(sequence - clock->in_sequence);
        if (!delta || delta >= 32768)
            return false;
        clock->out_sequence = (uint16_t)(clock->out_sequence + delta);
        clock->out_timestamp += timestamp - clock->in_timestamp;
    } else if (clock->started) {
        clock->out_sequence++;
        clock->out_timestamp += switch_step;
    }
    clock->started = true;
    clock->in_sequence = sequence;
    clock->in_timestamp = timestamp;
    return true;
}

static inline struct vc_rtp_cached *vc_rtp_cached(struct vc_rtp_cached *cache,
                                                   uint16_t sequence, uint64_t now)
{
    if (!cache)
        return NULL;
    struct vc_rtp_cached *packet = &cache[sequence % VC_RTP_CACHE];
    if (!packet->size || packet->sequence != sequence || now - packet->time_ms > 450)
        return NULL;
    return packet;
}

#endif
