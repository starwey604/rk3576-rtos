/* SPDX-License-Identifier: BSD-3-Clause */
/* Optional CAN benchmark extension; the synthetic v1 ABI is unchanged. */
#ifndef ZENITH_AMP_CAN_H
#define ZENITH_AMP_CAN_H
#include "amp_shm.h"
#define AMP_CAN_OFFSET 42496u
#define AMP_CAN_HOST_OFFSET 256u
#define AMP_CAN_MAGIC 0x43414e31u
#define AMP_CMD_CAN_RUN 3u
#define AMP_CAN_ID 0x321u
#define AMP_CAN_XOR 0xa5c39e71u
#define AMP_CAN_BINS 256u
struct amp_can_hist {
    uint32_t count, min, max, quantum;
    uint64_t sum;
    uint32_t bins[AMP_CAN_BINS + 1];
};
struct amp_can_device {
    struct amp_word magic;
    struct amp_latest latest;
    uint32_t sent, received, bad_frames, busy, can_irqs, timer_irqs, missed, last_int;
    uint64_t first_tx, last_tx;
    struct amp_can_hist tx_body, rx_body, publish, roundtrip;
};
struct amp_can_host { struct amp_word reading; };
AMP_ASSERT(sizeof(struct amp_can_device) + AMP_CAN_OFFSET <= AMP_HOST_OFFSET, "CAN extension fits");
AMP_ASSERT(AMP_CAN_HOST_OFFSET >= sizeof(struct amp_host), "host extension disjoint");
static inline void amp_can_hist_add(struct amp_can_hist *h, uint32_t ticks, uint32_t quantum)
{
    uint32_t bin = ticks / quantum;
    if (!h->count || ticks < h->min) h->min = ticks;
    if (ticks > h->max) h->max = ticks;
    ++h->count; h->sum += ticks; h->quantum = quantum;
    ++h->bins[bin < AMP_CAN_BINS ? bin : AMP_CAN_BINS];
}
/* CAN uses a separate four-slot instance. Preserve the v1 record's checked
 * synthetic pattern, encoding TX/RX stamps in its protected metadata fields.
 * tick = RX observation; previous_* = TX lo/hi; probe = received XOR word.
 * No synthetic reader is pointed at this extension. */
static inline void amp_can_make(struct amp_record *r, uint32_t seq, uint32_t session,
                                uint64_t tx, uint64_t rx, uint32_t payload_check)
{
    amp_record_make(r, seq, session, rx, (uint32_t)tx, (uint32_t)(tx >> 32), payload_check);
}
static inline uint64_t amp_can_tx(const struct amp_record *r)
{ return (uint64_t)r->previous_fifo_ticks << 32 | r->previous_latest_ticks; }
static inline uint64_t amp_can_rx(const struct amp_record *r)
{ return (uint64_t)r->tick_hi << 32 | r->tick_lo; }
static inline int amp_can_valid(const struct amp_record *r)
{
    return amp_record_valid(r) && r->probe_ticks == (r->seq ^ AMP_CAN_XOR) &&
           amp_can_rx(r) >= amp_can_tx(r);
}
#endif
