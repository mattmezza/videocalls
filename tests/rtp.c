#include "rtp.h"

#include <stdio.h>

#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "RTP assertion failed at line %d: %s\n", __LINE__, #expression); \
    return 1; \
} } while (0)

int main(void)
{
    struct vc_rtp_clock clock = { .out_sequence = 65535, .out_timestamp = UINT32_MAX - 59 };
    CHECK(vc_rtp_advance(&clock, false, 65535, UINT32_MAX - 89, 3000));
    CHECK(vc_rtp_advance(&clock, true, 0, 10, 3000));
    CHECK(clock.out_sequence == 0);
    CHECK(clock.out_timestamp == 40);

    CHECK(vc_rtp_advance(&clock, true, 3, 3010, 3000));
    CHECK(clock.out_sequence == 3);
    CHECK(!vc_rtp_advance(&clock, true, 2, 3010, 3000));
    CHECK(!vc_rtp_advance(&clock, true, 3, 3010, 3000));
    CHECK(clock.out_sequence == 3);

    CHECK(vc_rtp_advance(&clock, false, 42000, 20, 3000));
    CHECK(clock.out_sequence == 4);
    CHECK(clock.out_timestamp == 6040);
    CHECK(vc_rtp_advance(&clock, true, 42001, 20, 3000));
    CHECK(clock.out_sequence == 5);
    CHECK(clock.out_timestamp == 6040);

    struct vc_rtp_cached cache[VC_RTP_CACHE] = {0};
    uint16_t sequence = 65535;
    struct vc_rtp_cached *entry = &cache[sequence % VC_RTP_CACHE];
    entry->sequence = sequence;
    entry->size = 20;
    entry->time_ms = 100;
    CHECK(vc_rtp_cached(cache, sequence, 200) == entry);
    CHECK(!vc_rtp_cached(cache, (uint16_t)(sequence - VC_RTP_CACHE), 200));
    CHECK(!vc_rtp_cached(cache, sequence, 551));
    entry->size = 0;
    CHECK(!vc_rtp_cached(cache, sequence, 201));
    return 0;
}
