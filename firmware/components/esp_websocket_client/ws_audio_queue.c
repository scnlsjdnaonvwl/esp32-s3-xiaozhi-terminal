#include "ws_audio_queue.h"
#include <string.h>

void ws_audio_queue_clear(ws_audio_queue_t *q)
{
    unsigned epoch = q->stats.epoch + 1;
    q->head = q->count = 0;
    q->stats = (ws_audio_stats_t){ .epoch = epoch };
    /* Preserve any flight bytes; the old consumer completes them under its
     * old epoch. A following listen/start is serialized by the TX lock. */
}

bool ws_audio_queue_push(ws_audio_queue_t *q, const void *data, size_t size)
{
    if (!data || !size || size > WS_AUDIO_PACKET_BYTES || q->stats.failed) return false;
    if (q->count == WS_AUDIO_QUEUE_FRAMES) {
        q->head = (q->head + 1) % WS_AUDIO_QUEUE_FRAMES;
        --q->count;
        ++q->stats.dropped;
    }
    ws_audio_packet_t *p = &q->slots[(q->head + q->count) % WS_AUDIO_QUEUE_FRAMES];
    p->epoch = q->stats.epoch; p->size = size;
    memcpy(p->data, data, size);
    ++q->count; ++q->stats.enqueued;
    return true;
}

ws_audio_packet_t *ws_audio_queue_next(ws_audio_queue_t *q)
{
    /* Retry only a previous pre-write lock miss. A cancelled old flight can
     * be retired here, once the previous transport call has returned. */
    if (q->in_flight && q->flight.epoch != q->stats.epoch) q->in_flight = false;
    if (q->in_flight) return &q->flight;
    if (!q->count || q->stats.failed) return NULL;
    q->flight = q->slots[q->head];
    q->head = (q->head + 1) % WS_AUDIO_QUEUE_FRAMES;
    --q->count;
    q->in_flight = true;
    return &q->flight;
}

void ws_audio_queue_complete(ws_audio_queue_t *q, const ws_tx_diagnostic_t *d, int64_t now)
{
    if (!q->in_flight) return;
    if (q->flight.epoch != q->stats.epoch) { q->in_flight = false; return; }
    q->stats.last = *d;
    if (d->result == WS_TX_LOCK_BUSY && !d->io_started) { ++q->stats.lock_retries; return; }
    q->in_flight = false;
    if (d->result == WS_TX_OK) { ++q->stats.sent; q->stats.last_sent_us = now; }
    else {
        q->stats.failed = true;
        q->stats.dropped += q->count;
        q->head = q->count = 0;
    }
}

ws_audio_stats_t ws_audio_queue_stats(const ws_audio_queue_t *q)
{
    ws_audio_stats_t s = q->stats;
    s.pending = q->count + (q->in_flight && q->flight.epoch == q->stats.epoch);
    return s;
}
