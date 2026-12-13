#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Same 2400ms bound/drop-oldest policy as upstream xiaozhi AudioService.
 * Caller serializes access. Storage belongs in PSRAM, never on a task stack. */
#define WS_AUDIO_QUEUE_FRAMES 40
#define WS_AUDIO_PACKET_BYTES 1536
typedef enum { WS_TX_OK, WS_TX_NOT_CONNECTED, WS_TX_LOCK_BUSY, WS_TX_NO_MEMORY,
               WS_TX_WRITE_FAILED, WS_TX_INVALID } ws_tx_result_t;
typedef struct {
    ws_tx_result_t result;
    int returned, socket_errno, tls_error;
    unsigned lock_ms, write_ms;
    bool io_started;
} ws_tx_diagnostic_t;
typedef struct { unsigned epoch; size_t size; uint8_t data[WS_AUDIO_PACKET_BYTES]; } ws_audio_packet_t;
typedef struct {
    unsigned epoch, sent, enqueued, dropped, pending, lock_retries;
    int64_t last_sent_us;
    bool failed;
    ws_tx_diagnostic_t last;
} ws_audio_stats_t;
typedef struct {
    ws_audio_packet_t slots[WS_AUDIO_QUEUE_FRAMES], flight;
    unsigned head, count;
    bool in_flight;
    ws_audio_stats_t stats;
} ws_audio_queue_t;

void ws_audio_queue_clear(ws_audio_queue_t *q);
bool ws_audio_queue_push(ws_audio_queue_t *q, const void *data, size_t size);
/* Exactly one transport consumer owns flight until complete. clear() never
 * changes its bytes while a TCP/TLS write could still be using them. */
ws_audio_packet_t *ws_audio_queue_next(ws_audio_queue_t *q);
void ws_audio_queue_complete(ws_audio_queue_t *q, const ws_tx_diagnostic_t *d, int64_t now);
ws_audio_stats_t ws_audio_queue_stats(const ws_audio_queue_t *q);
